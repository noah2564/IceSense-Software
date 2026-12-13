// ICE-SENSE node, edge-first.
//
//   sensor task (core 1): read LM75A / MCP3426 on Wire and FDC2214 + LM75A on Wire1 -> aggregate one window;
//                         board heater thermostat
//   main loop           : web server, optional MQTT, detection (icedetect), relay, history
//
// The device detects ice by itself and works without any server. The technician reaches it at
// http://<ip>/ (access point "icesense-xxxx" is always on). MQTT is optional (research phase).
// Detection logic: lib/icedetect (C++ port of algorithm/icedetect.py).

#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <Wire.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_rom_sys.h>
#include <esp_sntp.h>
#include <mdns.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>
#include <stdarg.h>
#include <sys/time.h>

#include "config.h"
#include "console_ring.h"
#include "datalog.h"
#include "fdc2214.h"
#include "heater.h"
#include "icedetect.h"
#include "lfsguard.h"
#include "lm75a.h"
#include "mcp3426.h"
#include "resistive_model.h"
#include "secrets.h"
#include "statusled.h"
#ifndef SKIP_LOGIN          // testing switch, set in secrets.h (see secrets.h.example); off unless defined there
#define SKIP_LOGIN 0
#endif

#if MQTT_ENABLED
  #include <PubSubClient.h>
  #include <deque>
  #ifdef MQTT_USE_TLS
    #include <WiFiClientSecure.h>
    static WiFiClientSecure netClient;
  #else
    static WiFiClient netClient;
  #endif
  static PubSubClient mqtt(netClient);
  static bool mqttUp() { return mqtt.connected(); }
#else
  static bool mqttUp() { return false; }
#endif

// ============================================================================ serial console mirror
// Everything printed on the serial port is also kept in conRing and shown on the web page (/api/console):
// Console.printf/println in this file, the Arduino core's log_x() lines (ets_printf -> ROM putc channel 2) and
// ESP-IDF ESP_LOGx lines (esp_log_set_vprintf). The ring lives in .noinit RAM, so after a software reset,
// watchdog or panic the page still shows the last lines of the previous run (power-on clears it).
// Not captured: ROM bootloader text and the panic backtrace itself (printed straight to the UART).
__NOINIT_ATTR static con::Ring<CONSOLE_RING_BYTES> conRing;
static portMUX_TYPE conMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t conBootStart = 0;   // ring position where this run's output begins
static vprintf_like_t conPrevVprintf = nullptr;
static void conWrite(const char* s, size_t n) {
  portENTER_CRITICAL_SAFE(&conMux); conRing.write(s, n); portEXIT_CRITICAL_SAFE(&conMux);
}
static void conPutc(char c) { portENTER_CRITICAL_SAFE(&conMux); conRing.put(c); portEXIT_CRITICAL_SAFE(&conMux); }
static int conVprintf(const char* fmt, va_list a) {
  char b[256]; va_list c; va_copy(c, a);
  const int n = vsnprintf(b, sizeof b, fmt, c); va_end(c);
  if (n > 0) conWrite(b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
  return conPrevVprintf ? conPrevVprintf(fmt, a) : vprintf(fmt, a);
}
// Drop-in for Serial in this file: prints to the UART and to the ring.
struct ConsoleOut {
  void begin(unsigned long baud) { Serial.begin(baud); }
  void println(const char* s) { printf("%s\n", s); }   // one ring write, so other tasks cannot split the line
  void printf(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
    char sb[256]; char* b = sb; va_list a;
    va_start(a, fmt); int n = vsnprintf(sb, sizeof sb, fmt, a); va_end(a);
    if (n < 0) return;
    if ((size_t)n >= sizeof sb) {
      char* big = (char*)malloc((size_t)n + 1);
      if (big) { va_start(a, fmt); vsnprintf(big, (size_t)n + 1, fmt, a); va_end(a); b = big; }
      else n = sizeof sb - 1;
    }
    Serial.write((const uint8_t*)b, (size_t)n); conWrite(b, (size_t)n);
    if (b != sb) free(b);
  }
};
static ConsoleOut Console;

using icedetect::State;
static Preferences prefs;
static WebServer web(80);
static DNSServer dnsServer;

static LM75A lm75(Wire, LM75_MAIN_ADDRESS);
static LM75A lm75Sensor(Wire1, LM75_SENSOR_ADDRESS);
static MCP3426 mcp3426(Wire, MCP3426_I2C_ADDRESS, MCP3426_RESOLUTION_BITS, MCP3426_GAIN, MCP3426_REFERENCE_V);
static FDC2214 fdc2214(Wire1, FDC2214_I2C_ADDRESS, PIN_FDC2214_SD);
static const uint8_t RES_CHANNEL[2] = {MCP3426_CHANNEL_FRONT, MCP3426_CHANNEL_BACK};   // index 0 front, 1 back

// Manual output test from the web page: 0 = automatic, 1 = forced on, -1 = forced off.
// RAM only, never saved; ends by itself after MANUAL_OUTPUT_MS.
struct ManualOut { int8_t mode; uint32_t untilMs; };   // globals start zeroed
static ManualOut relayMan, heaterMan;   // heaterMan: under sensorMux (sensor task + web)
static bool manualEnded(ManualOut& m, uint32_t now) {   // true once, when a forced state runs out
  if (!m.mode || (int32_t)(now - m.untilMs) < 0) return false;
  m.mode = 0;
  return true;
}
static uint32_t manualLeftS(const ManualOut& m, uint32_t now) {
  const int32_t left = (int32_t)(m.untilMs - now);
  return m.mode && left > 0 ? (uint32_t)left / 1000 : 0;
}

// Board heater. Runs in the sensor task, next to its temperature reading, so a long web request in the main loop
// cannot hold the output in one state. `heat` and heaterMan are shared with the web handlers under sensorMux.
static HeaterThermostat heater({HEATER_ENABLED != 0, HEATER_ON_BELOW_C, HEATER_OFF_ABOVE_C, HEATER_HARD_MAX_C,
                                HEATER_MIN_ON_MS, HEATER_MIN_OFF_MS, HEATER_MAX_ON_MS, HEATER_COOLDOWN_MS});
struct HeaterNow { float tempC = NAN; uint32_t tempMs = 0; bool tempSeen = false, on = false; };
static HeaterNow heat;   // tempC/tempMs = last good reading of the thermostat sensor; on = the pin as driven

// ============================================================================ settings
struct Settings {
  uint32_t version = 0;
  uint32_t windowMs = DEFAULT_WINDOW_S * 1000UL;
  float capBase = NAN;      // FDC2214 channel-0 code of the clean sensor; NAN = never captured
  bool relayEnabled = false;   // default OFF: the relay never switches until a technician enables it
  bool logEnabled = LOG_DEFAULT_ENABLED != 0;
  uint32_t logIntervalS = LOG_DEFAULT_INTERVAL_S;
  uint32_t logRetentionH = LOG_DEFAULT_RETENTION_H;
} cfg;

// ---- on-device data log (own LittleFS partition, untouched by uploadfs) and wall clock
static fs::LittleFSFS LogFS;
// A LittleFS image bigger than its partition (left over after the partition table shrank it) makes
// esp_littlefs assert at mount -> endless reboots. Erase its two superblock blocks instead: the mount
// then fails cleanly and LittleFS.begin(true) formats the partition. Returns true if it erased.
static bool dropOversizedFs(const char* label) {
  const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
  if (!p) return false;
  uint8_t* blk = (uint8_t*)malloc(2 * 4096);   // boot only: freed again right away
  if (!blk) return false;
  const bool read = esp_partition_read(p, 0, blk, 4096) == ESP_OK && esp_partition_read(p, 4096, blk + 4096, 4096) == ESP_OK;
  const uint32_t have = read ? lfsguard::blockCount(blk, blk + 4096, 4096) : 0, fit = p->size / 4096;
  free(blk);
  if (have <= fit) return false;
  Console.printf("WARNING: filesystem \"%s\" is from an older, bigger partition layout (%lu > %lu blocks): "
                "formatting it, its old content is lost\n", label, (unsigned long)have, (unsigned long)fit);
  return esp_partition_erase_range(p, 0, 2 * 4096) == ESP_OK;
}
static size_t fsFreeBytes() {
  const size_t total = LogFS.totalBytes(), used = LogFS.usedBytes();
  return total > used ? total - used : 0;
}
static DataLog dataLog(LogFS, LOG_DIR, LOG_FS_RESERVE_BYTES, fsFreeBytes);
static bool logReady = false, logBootPending = true;
enum class ClockSource : uint8_t { None, Manual, Ntp };   // Manual = set from the technician's browser
static volatile ClockSource clockSource = ClockSource::None;

static icedetect::Detector det;
static volatile uint32_t gWindowMs = DEFAULT_WINDOW_S * 1000UL;   // read by the sensor task

// Parameter table: API name, NVS key (<= 15 chars), member, limits. Mirrors PARAM_LIMITS in
// algorithm/icedetect.py (tests/test_firmware_sync.py checks this). Keep one entry per line.
struct ParamDef { const char* name; const char* key; double icedetect::Params::* d; int icedetect::Params::* i; double lo, hi; };
using P = icedetect::Params;
static const ParamDef PARAMS[] = {
  {"deposit_pct", "p_deposit_pct", &P::deposit_pct, nullptr, 0.5, 100.0},
  {"ice_pct", "p_ice_pct", &P::ice_pct, nullptr, 1.0, 500.0},
  {"liquid_log10", "p_liquid_log10", &P::liquid_log10, nullptr, 2.0, 8.0},
  {"mm_per_pct", "p_mm_per_pct", &P::mm_per_pct, nullptr, 0.001, 10.0},
  {"max_mm", "p_max_mm", &P::max_mm, nullptr, 1.0, 100.0},
  {"confirm_windows", "p_confirm_win", nullptr, &P::confirm_windows, 1, 20},
  {"defrost_on_mm", "p_defr_on_mm", &P::defrost_on_mm, nullptr, 0.1, 100.0},
  {"defrost_on_windows", "p_defr_on_win", nullptr, &P::defrost_on_windows, 1, 100},
  {"defrost_off_mm", "p_defr_off_mm", &P::defrost_off_mm, nullptr, 0.0, 100.0},
  {"defrost_off_windows", "p_defr_off_win", nullptr, &P::defrost_off_windows, 1, 100},
};
static const int NPARAMS = sizeof(PARAMS) / sizeof(PARAMS[0]);

static double paramGet(const P& p, const ParamDef& d) { return d.d ? p.*(d.d) : (double)(p.*(d.i)); }
static void paramSet(P& p, const ParamDef& d, double v) { if (d.d) p.*(d.d) = v; else p.*(d.i) = (int)v; }

// ============================================================================ state
struct Stats {              // running mean/std/min/max (Welford), no sample buffer needed
  uint32_t n = 0;
  double mean = 0, m2 = 0, mn = 0, mx = 0;
  void reset() { n = 0; mean = m2 = mn = mx = 0; }
  void add(double x) {
    n++;
    double d = x - mean;
    mean += d / n;
    m2 += d * (x - mean);
    if (n == 1 || x < mn) mn = x;
    if (n == 1 || x > mx) mx = x;
  }
  double stddev() const { return n > 1 ? sqrt(m2 / (n - 1)) : 0.0; }
};
struct RStats { uint32_t n; float mean, mn, mx, sd; };
static RStats snap(const Stats& s) { return {s.n, (float)s.mean, (float)s.mn, (float)s.mx, (float)s.stddev()}; }

struct ResWindow {          // one resistive channel over a window (index 0 front, 1 back)
  RStats v;                 // MCP3426 differential voltage
  uint32_t failures;        // failed reads in the window (+1 if the model rejected the mean)
  double ohm, log10;        // NAN until processWindow() converts the mean voltage
  bool open, shortCircuit;
};
struct RawWindow {          // sensor task -> main loop
  uint64_t startStamp, endStamp;
  uint32_t durationMs;
  bool fdcFault;
  RStats cap, temp;
  ResWindow res[2];
};

static Stats stCap, stResV[2], stTemp;
static uint32_t windowStartMs = 0, windowResFailures[2] = {0, 0};
static bool windowFdcFault = false;
static uint64_t windowStartStamp = 0;
static float rollCap[ROLL_LEN];   // latest raw capacitance codes, for capturing the baseline
static int rollN = 0, rollPos = 0;
static SemaphoreHandle_t sensorMux;   // rollCap, rawNow, heat, heaterMan: sensor task <-> main loop
// Latest single sample of every sensor, not averaged, for the page's "Raw readings" tab (GET /api/raw).
// Written by the sensor task under sensorMux. Index 0 = front / main-PCB LM75A, 1 = back / sensor-board LM75A.
struct RawNow {
  uint32_t samples;                                   // sensorTick() calls since boot
  // *Ms = millis() of the last GOOD reading (0 = none yet); *Ok / *Err describe the latest attempt.
  uint32_t capMs; bool capOk, capAmp; uint8_t capErr; uint32_t capCode; uint16_t capStatus;
  uint32_t resMs[2]; bool resOk[2], resSat[2]; uint8_t resErr[2]; int32_t resCode[2]; float resV[2];
  uint32_t tMs[2]; bool tOk[2]; float tC[2];
};
static RawNow rawNow{};
static QueueHandle_t winQueue;
static volatile uint32_t winDropped = 0;

// One detection window: a row of the chart history and of the data log (CSV_ROW_HEADER).
struct Hist { uint32_t ms; uint8_t state, defrost, heater; float thick, cap, counts, resl, temp, chipTemp, capTemp; };
static Hist hist[HISTORY_LEN];
static int histN = 0, histHead = 0;

struct Last {
  bool valid = false;
  State state = State::Unknown;
  double thick = 0, cap = NAN, resl = NAN, temp = NAN, counts = NAN;
  bool defrost = false, relayOn = false;
  uint32_t sinceMs = 0;
} last;
static bool tempFaultActive = false, resFaultActive[2] = {false, false}, fdcFaultActive = false;
static bool capNoData = false, capSomeFailed = false;   // last window: no capacitive sample / some reads failed

static char deviceId[24];
// ---- WiFi: own access point (always on) + optional station on another network (factory WiFi).
// Station credentials and the mDNS name live in NVS; the password is never sent back to a browser.
static char apSsid[40], staSsid[33], staPass[65], hostName[33];
static bool staApplyPending = false;
static uint32_t staApplyAt = 0, staLastTry = 0;
static uint8_t staTries = 0;
static uint32_t netBadSince = 0;   // millis() since the WiFi / broker is missing (status LED), 0 = fine
static volatile uint8_t staLastReason = 0;   // last disconnect reason from the WiFi driver, 0 = none
static uint32_t bootCount = 0;
static uint32_t rebootAt = 0;   // millis() of a requested restart, 0 = none
// What loop() was doing, when each task last checked in with the watchdog and why a software restart was asked
// for. In .noinit RAM: it survives the reset, so the next boot can say how the previous run ended.
enum LoopStep : uint8_t { STEP_PASS, STEP_CHIP_TEMP, STEP_CONSOLE, STEP_DNS, STEP_WEB, STEP_NETWORK, STEP_WINDOWS,
                          STEP_MQTT, STEP_LED, STEP_COUNT };
struct WdtTrace { uint32_t magic, loopMs, sensorMs; uint8_t loopStep; char note[39]; };
static __NOINIT_ATTR WdtTrace wdtTrace;
static constexpr uint32_t WDT_TRACE_MAGIC = 0x57445431;   // "WDT1"; anything else = power-on garbage
static void scheduleReboot(const char* why) {             // in 1.5 s, so the reply gets out first
  snprintf(wdtTrace.note, sizeof wdtTrace.note, "%s", why);
  rebootAt = millis() + 1500; if (!rebootAt) rebootAt = 1;
}
// ESP32-S3 on-die temperature sensor: the chip itself (runs above ambient), not the coil or the room.
static float chipTempC = NAN;
static uint32_t chipTempMs = 0;   // millis() of the last valid chipTempC, 0 = none yet
// Sensor-board LM75A (Wire1, "capacitive temperature" on the page): latest raw reading, NAN when it failed.
// Written by the sensor task, read by the main loop (a float store is atomic on the ESP32).
static volatile float capTempC = NAN;
static uint32_t nextChipTempMs = 0;
static void readChipTemp(uint32_t now) {
  if ((int32_t)(now - nextChipTempMs) < 0) return;
  nextChipTempMs = now + CHIP_TEMP_INTERVAL_MS;
  const float t = temperatureRead();
  chipTempC = (isnan(t) || t < -40 || t > 150) ? NAN : t;   // raw reading, no averaging
  if (!isnan(chipTempC)) chipTempMs = now ? now : 1;
}

// ============================================================================ helpers
static double rnd(double x, int decimals) { double f = pow(10.0, decimals); return round(x * f) / f; }
static bool timeSynced() { return time(nullptr) > 1700000000; }
static const char* clockSourceName() {
  if (!timeSynced()) return "none";
  return clockSource == ClockSource::Manual ? "manual" : "ntp";
}
static void utcIso(char* out, size_t n) {   // "" while the clock is not set
  out[0] = 0;
  if (!timeSynced()) return;
  time_t t = time(nullptr);
  struct tm tm;
  gmtime_r(&t, &tm);
  strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}
static uint64_t epochMs() { struct timeval tv; gettimeofday(&tv, nullptr); return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000; }
static uint64_t stampMs() { return timeSynced() ? epochMs() : (uint64_t)millis(); }
static bool haveBaseline() { return cfg.capBase > 0; }   // loadSettings() turns anything else into NAN

static const char* resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT: return "other_watchdog";
    case ESP_RST_DEEPSLEEP: return "deep_sleep_wake";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_EXT: return "external_pin";
    default: return "unknown";
  }
}

// First thing in setup(): keep the ring if it survived a reset, then hook the core's log output into it.
static void consoleBegin() {
  const esp_reset_reason_t r = esp_reset_reason();
  const bool keep = conRing.valid() && r != ESP_RST_POWERON && r != ESP_RST_BROWNOUT;
  if (!keep) conRing.clear();
  if (keep && conRing.total) {
    char m[96];
    const int n = snprintf(m, sizeof m, "\n---- restart (%s) ----\n", resetReasonStr());
    conWrite(m, (size_t)n);
  }
  conBootStart = conRing.total;
  esp_rom_install_channel_putc(2, conPutc);
  conPrevVprintf = esp_log_set_vprintf(conVprintf);
}

// ============================================================================ watchdog / self-restart
// A crash restarts the chip by itself (panic) and the interrupt watchdog catches code stuck with interrupts off.
// A hang without a crash (endless loop, a lock or socket that never returns) is caught by the ESP-IDF task
// watchdog: loop() and the sensor task each check in at least every WDT_TIMEOUT_S, else the IDF prints the
// hung task ("task_wdt: ... - loopTask (CPU 1)", lands in the console ring) and resets the chip.
static const char* const LOOP_STEP_NAME[STEP_COUNT] = {"between passes", "chip temperature", "console", "DNS",
                                                       "web request", "WiFi", "sensor windows", "MQTT", "status LED"};
static char lastRestart[96] = "";   // how the previous run ended, if known ("" = nothing to add to the reason)

static void loopStep(LoopStep s) { wdtTrace.loopStep = s; }
// loop()'s check-in; long downloads call it per chunk too.
static void wdtLoopAlive() { wdtTrace.loopMs = millis(); esp_task_wdt_reset(); }

// Early in setup(): say how the previous run ended, then start a fresh trace.
static void restartReport() {
  const esp_reset_reason_t r = esp_reset_reason();
  const bool valid = wdtTrace.magic == WDT_TRACE_MAGIC;
  lastRestart[0] = 0;
  if (r == ESP_RST_TASK_WDT && valid) {
    // The task that hung stopped checking in; the other one went on until the reset, ~WDT_TIMEOUT_S later.
    const int32_t d = (int32_t)(wdtTrace.sensorMs - wdtTrace.loopMs), half = WDT_TIMEOUT_S * 500;
    const char* step = LOOP_STEP_NAME[wdtTrace.loopStep < STEP_COUNT ? wdtTrace.loopStep : STEP_PASS];
    if (d > half) snprintf(lastRestart, sizeof lastRestart, "loop() hung in: %s", step);
    else if (d < -half) snprintf(lastRestart, sizeof lastRestart, "sensor task hung");
    else snprintf(lastRestart, sizeof lastRestart, "loop() (in: %s) and sensor task hung", step);
  } else if (r == ESP_RST_SW && valid && wdtTrace.note[0]) {
    wdtTrace.note[sizeof wdtTrace.note - 1] = 0;
    snprintf(lastRestart, sizeof lastRestart, "%s", wdtTrace.note);
  }
  if (lastRestart[0]) Console.printf("[wdt] previous run ended: %s, %s\n", resetReasonStr(), lastRestart);
  memset(&wdtTrace, 0, sizeof wdtTrace);
  wdtTrace.magic = WDT_TRACE_MAGIC;
}
// End of setup(), right before the sensor task starts: longer timeout, reset instead of only a warning (this also
// applies to the IDF's own core-0 idle task check), and watch loop() (= this task).
static void wdtArm() {
  wdtTrace.loopMs = wdtTrace.sensorMs = millis();
  if (esp_task_wdt_init(WDT_TIMEOUT_S, true) != ESP_OK || esp_task_wdt_add(nullptr) != ESP_OK)
    Console.println("WARNING: task watchdog not armed, a hang will not restart the device");
}
// Free heap below WDT_MIN_FREE_HEAP for WDT_LOW_HEAP_MS (a leak or fragmentation): restart before allocations
// start failing in odd places. A short dip (a big download, a WiFi scan) is fine.
static void heapCheck(uint32_t now) {
  static uint32_t lowSince = 0, warnedAt = 0;   // 0 = heap fine / never warned
  const uint32_t freeB = ESP.getFreeHeap();
  if (freeB >= WDT_MIN_FREE_HEAP) { lowSince = 0; return; }
  if (!lowSince) {
    lowSince = now ? now : 1;
    if (!warnedAt || now - warnedAt >= WDT_LOW_HEAP_MS) {
      warnedAt = now ? now : 1;
      Console.printf("[wdt] free heap low: %lu bytes\n", (unsigned long)freeB);
    }
  } else if (now - lowSince >= WDT_LOW_HEAP_MS && !rebootAt) {
    Console.printf("[wdt] free heap below %lu bytes for %lu s, restarting\n", (unsigned long)WDT_MIN_FREE_HEAP,
                   (unsigned long)(WDT_LOW_HEAP_MS / 1000));
    scheduleReboot("free heap low");
  }
}
static void setNum(JsonObject o, const char* k, double v, int dec) {
  if (isnan(v)) o[k] = nullptr; else o[k] = rnd(v, dec);
}

// ============================================================================ persistence
// getFloat() on a key that was never saved logs "nvs_get_blob len fail ... NOT_FOUND" on the device.
static float prefFloat(const char* key, float def) { return prefs.isKey(key) ? prefs.getFloat(key, def) : def; }
static void loadSettings() {
  cfg.version = prefs.getUInt("cfgver", 0);
  cfg.windowMs = prefs.getUInt("winms", DEFAULT_WINDOW_S * 1000UL);
  if (cfg.windowMs < MIN_WINDOW_S * 1000UL || cfg.windowMs > MAX_WINDOW_S * 1000UL) cfg.windowMs = DEFAULT_WINDOW_S * 1000UL;
  cfg.capBase = prefFloat("capbase", NAN);
  if (!(cfg.capBase > 0)) cfg.capBase = NAN;
  cfg.relayEnabled = prefs.getUInt("relayen", 0) == 1;
  cfg.logEnabled = prefs.getUInt("log_en", LOG_DEFAULT_ENABLED) == 1;
  cfg.logIntervalS = prefs.getUInt("log_int", LOG_DEFAULT_INTERVAL_S);
  cfg.logRetentionH = prefs.getUInt("log_ret_h", LOG_DEFAULT_RETENTION_H);
  if (!DataLog::validConfig({cfg.logEnabled, cfg.logIntervalS, cfg.logRetentionH})) {
    cfg.logIntervalS = LOG_DEFAULT_INTERVAL_S;
    cfg.logRetentionH = LOG_DEFAULT_RETENTION_H;
  }
  P p;
  for (int i = 0; i < NPARAMS; i++) paramSet(p, PARAMS[i], prefFloat(PARAMS[i].key, (float)paramGet(p, PARAMS[i])));
  det.setParams(p);
  gWindowMs = cfg.windowMs;
}
static bool validHostname(const char* h) {
  const size_t n = strlen(h);
  if (n < 1 || n > 32 || h[0] == '-' || h[n - 1] == '-') return false;
  for (size_t i = 0; i < n; i++)
    if (!((h[i] >= 'a' && h[i] <= 'z') || (h[i] >= '0' && h[i] <= '9') || h[i] == '-')) return false;
  return true;
}
// secrets.h WIFI_SSID/WIFI_PASS are the default until the web page has saved a network (or "none").
static void loadNet() {
  const bool saved = prefs.isKey("sta_ssid");
  snprintf(staSsid, sizeof staSsid, "%s", saved ? prefs.getString("sta_ssid").c_str() : WIFI_SSID);
  snprintf(staPass, sizeof staPass, "%s", saved ? prefs.getString("sta_pass").c_str() : WIFI_PASS);
  snprintf(hostName, sizeof hostName, "%s", prefs.isKey("mdns_host") ? prefs.getString("mdns_host").c_str() : MDNS_DEFAULT_HOSTNAME);
  if (!validHostname(hostName)) snprintf(hostName, sizeof hostName, "%s", MDNS_DEFAULT_HOSTNAME);
}
static void saveNet() {
  prefs.putString("sta_ssid", staSsid);
  prefs.putString("sta_pass", staPass);
  prefs.putString("mdns_host", hostName);
}
static const char* staStatusText() {
  if (!staSsid[0]) return "not configured";
  if (WiFi.status() == WL_CONNECTED) return "connected";
  switch (staLastReason) {                   // esp_wifi_types.h wifi_err_reason_t
    case 201: return "network not found";
    case 15: case 202: case 204: return "rejected, wrong password?";
    case 0: break;
    default: return "connection failed, retrying";
  }
  return WiFi.status() == WL_NO_SSID_AVAIL ? "network not found" : "connecting";
}
// mDNS: the configurable name (default icesense.local) is the main hostname and answers on both
// interfaces with their own IP. The fixed per-device name icesense-xxxx.local (= access point name) is a
// delegate hostname, which ESP-IDF announces with one address list for all interfaces: the factory-network
// IP while joined (where it is needed), otherwise 192.168.4.1.
static bool mdnsStarted = false;
static uint32_t uniqueNameIp = 0;   // address announced for apSsid.local, 0 = not announced
static void updateUniqueName() {
  if (!mdnsStarted) return;
  const bool wanted = strcmp(apSsid, hostName) != 0;
  const IPAddress ip = WiFi.status() == WL_CONNECTED && staSsid[0] ? WiFi.localIP() : WiFi.softAPIP();
  const uint32_t v = wanted ? (uint32_t)ip : 0;
  if (v == uniqueNameIp) return;
  if (uniqueNameIp) mdns_delegate_hostname_remove(apSsid);
  uniqueNameIp = 0;
  if (!v) return;
  mdns_ip_addr_t a = {};
  a.addr.type = ESP_IPADDR_TYPE_V4;
  a.addr.u_addr.ip4.addr = v;                       // IPAddress keeps network byte order, like lwIP
  if (mdns_delegate_hostname_add(apSsid, &a) == ESP_OK) uniqueNameIp = v;
  else Console.printf("WARNING: mDNS name %s.local not announced\n", apSsid);
}
static void startMdns() {
  if (mdnsStarted) MDNS.end();                      // also drops the delegate name
  uniqueNameIp = 0;
  mdnsStarted = MDNS.begin(hostName);
  if (mdnsStarted) MDNS.addService("http", "tcp", 80);
  else Console.println("WARNING: mDNS failed to start");
  updateUniqueName();
}
// Serial overview of the network setup (boot and after every change from the page). No passwords.
static void printNetSummary() {
  Console.println("WiFi setup:");
  Console.printf("  own access point : \"%s\" (password AP_PASS in secrets.h), http://%s, %u device(s) connected\n",
                apSsid, WiFi.softAPIP().toString().c_str(), WiFi.softAPgetStationNum());
  if (!staSsid[0]) Console.println("  other network    : none (access point only; add one on the web page)");
  else if (WiFi.status() == WL_CONNECTED)
    Console.printf("  other network    : \"%s\" connected, http://%s, RSSI %d dBm, channel %u\n", staSsid,
                  WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
  else Console.printf("  other network    : \"%s\" %s\n", staSsid, staStatusText());
  char second[80] = "";
  if (strcmp(apSsid, hostName))
    snprintf(second, sizeof second, ", http://%s.local (%s)", apSsid,
             WiFi.status() == WL_CONNECTED && staSsid[0] ? "other network" : "own access point");
  Console.printf("  names            : http://%s.local (both networks)%s\n", hostName, second);
}
// (Re)start the station with the current credentials; an empty SSID just disconnects.
static void staStart() {
  WiFi.disconnect();
  staTries = 0; staLastReason = 0; staLastTry = millis(); netBadSince = 0;
  if (staSsid[0]) WiFi.begin(staSsid, staPass);
}
// Every settings change: new config_version (reported over MQTT), everything written to NVS.
static void saveConfig() {
  cfg.version++;
  prefs.putUInt("cfgver", cfg.version);
  prefs.putUInt("winms", cfg.windowMs);
  prefs.putUInt("relayen", cfg.relayEnabled ? 1 : 0);
  prefs.putUInt("log_en", cfg.logEnabled ? 1 : 0);
  prefs.putUInt("log_int", cfg.logIntervalS);
  prefs.putUInt("log_ret_h", cfg.logRetentionH);
  prefs.putFloat("capbase", isnan(cfg.capBase) ? 0.0f : cfg.capBase);   // 0 = not captured
  const P& p = det.params();
  for (int i = 0; i < NPARAMS; i++) prefs.putFloat(PARAMS[i].key, (float)paramGet(p, PARAMS[i]));
}

// ============================================================================ sensors (sensor task)
// Boot line per sensor: "<name> (<part>, <bus> 0x<address>) ok", or "... failed: <reason>".
static void initLine(const char* name, const char* part, const char* bus, uint8_t address, const char* error) {
  Console.printf("%s (%s, %s 0x%02X) %s%s\n", name, part, bus, address, error ? "failed: " : "ok", error ? error : "");
}
static const char* const LM75_NO_ANSWER = "I2C error (no answer)";
static void initSensors() {
  Wire.begin(PIN_I2C_A_SDA, PIN_I2C_A_SCL, I2C_CLOCK_HZ);
  Wire1.begin(PIN_I2C_B_SDA, PIN_I2C_B_SCL, I2C_CLOCK_HZ);
  Wire.setTimeOut(I2C_TIMEOUT_MS);
  Wire1.setTimeOut(I2C_TIMEOUT_MS);

  float t;
  initLine("Main PCB temperature sensor", "LM75A", "Wire", LM75_MAIN_ADDRESS,
           lm75.readTemperatureC(t) ? nullptr : LM75_NO_ANSWER);
  initLine("Sensor board temperature sensor", "LM75A", "Wire1", LM75_SENSOR_ADDRESS,
           lm75Sensor.readTemperatureC(t) ? nullptr : LM75_NO_ANSWER);
  MCP3426::Error adcError;
  initLine("Resistance ADC", "MCP3426", "Wire", MCP3426_I2C_ADDRESS,
           mcp3426.reset(adcError) ? nullptr : MCP3426::errorName(adcError));
  const FDC2214::Config fdcConfig{FDC2214_RCOUNT_CH0, FDC2214_SETTLECOUNT_CH0, FDC2214_CLOCK_DIVIDERS_CH0,
                                  FDC2214_DRIVE_CURRENT_CH0, FDC2214_CONFIG_CH0, FDC2214_MUX_CONFIG_CH0,
                                  FDC2214_ERROR_CONFIG};
  FDC2214::Error fdcError;
  initLine("Capacitance sensor", "FDC2214", "Wire1", FDC2214_I2C_ADDRESS,
           fdc2214.begin(fdcConfig, fdcError) ? nullptr : FDC2214::errorName(fdcError));
}

static resistive_model::Model resistanceModel() {
  return {RES_VDD_V, RES_R_FIXED_OHM, RES_R_REF_TOP_OHM, RES_R_REF_BOTTOM_OHM,
          MCP3426_ZIN_DIFF_OHM_X1, MCP3426_ZIN_CM_OHM, RES_VDIFF_OFFSET_V,
          RES_MIN_OHM, RES_MAX_OHM};
}

static double combineResistance(double frontOhm, double backOhm) {
  // TODO: the lower resistance is assumed to represent the wetter side; confirm this fusion rule on real data.
  const bool frontValid = isfinite(frontOhm) && frontOhm > 0;
  const bool backValid = isfinite(backOhm) && backOhm > 0;
  if (frontValid && backValid) return log10(frontOhm < backOhm ? frontOhm : backOhm);
  if (frontValid) return log10(frontOhm);
  if (backValid) return log10(backOhm);
  return NAN;
}

static double capacitiveDeltaPct(double baselineCode, double windowCode) {
  if (!(baselineCode > 0) || !(windowCode > 0) || !isfinite(baselineCode) || !isfinite(windowCode)) return NAN;
  const double ratio = baselineCode / windowCode;
  return (ratio * ratio - 1.0) * 100.0;
}

static void resetWindow() {
  stCap.reset(); stResV[0].reset(); stResV[1].reset(); stTemp.reset();
  windowResFailures[0] = windowResFailures[1] = 0;
  windowFdcFault = false;
  windowStartMs = millis();
  windowStartStamp = stampMs();
}

// Why FDC2214 reads fail: first failure, a change of reason, then at most every 10 s (bring-up aid).
static void reportFdcFailure(FDC2214::Error e) {
  static uint32_t lastMs = 0, count = 0;
  static int lastKind = -1;
  count++;
  if ((int)e == lastKind && millis() - lastMs < 10000) return;
  const uint16_t st = fdc2214.lastStatus(), msb = fdc2214.lastDataMsb();
  const char* why = FDC2214::errorName(e);
  if (e == FDC2214::Error::Timeout)
    why = "no conversion ready in time (STATUS.CH0_UNREADCONV not set: asleep or no clock?)";
  else if (e == FDC2214::Error::DeviceStatus && ((st & FDC2214::STATUS_ERR_WD) || (msb & FDC2214::DATA_ERR_WD)))
    why = "watchdog timeout: sensor not oscillating (coil/electrode, IDRIVE, FIN_SEL)";
  else if (e == FDC2214::Error::OutOfRange)
    why = (msb & 0x0FFF) == 0 ? "result 0x0000000 (under range)" : "result 0xFFFFFFF (over range)";
  Console.printf("FDC2214 read failed (%u x since last report): %s. STATUS 0x%04X%s%s, DATA_MSB 0x%04X\n",
                 (unsigned)count, why, st, (st & FDC2214::STATUS_ERR_WD) ? " [ERR_WD]" : "",
                 (st & FDC2214::STATUS_CH0_UNREADCONV) ? " [CH0_UNREADCONV]" : "", msb);
  lastKind = (int)e; lastMs = millis(); count = 0;
}

// Sensor amplitude outside 1.2-1.8 Vpk (DATA_CH0.CH0_ERR_AW): the sample is kept, only reported (first, then every 60 s).
static void reportFdcAmplitudeWarning() {
  static uint32_t lastMs = 0, count = 0;
  static bool once = false;
  count++;
  if (once && millis() - lastMs < 60000) return;
  Console.printf("FDC2214 amplitude warning (%u x since last report): sensor oscillation outside 1.2-1.8 Vpk, "
                 "adjust IDRIVE (DRIVE_CURRENT_CH0). Samples are still used.\n", (unsigned)count);
  once = true; lastMs = millis(); count = 0;
}

// Drives the heater from the last thermostat reading. Caller holds sensorMux and takes `now` after locking, so
// heat.tempMs is never newer than now. Returns true once, when a manual heater test runs out.
static bool heaterApply(uint32_t now) {
  const bool valid = heat.tempSeen && now - heat.tempMs <= HEATER_SENSOR_TIMEOUT_MS;
  bool on = heater.update(now, valid, valid ? heat.tempC : NAN);   // keeps running during a manual test
  const bool ended = manualEnded(heaterMan, now);
  if (heaterMan.mode) on = heaterMan.mode > 0 && valid && heat.tempC < HEATER_HARD_MAX_C;
  heat.on = on;
  digitalWrite(PIN_HEATER, on ? HEATER_ACTIVE_LEVEL : !HEATER_ACTIVE_LEVEL);
  return ended;
}
static_assert(TEMP_SOURCE_HEATER == 0 || TEMP_SOURCE_HEATER == 1, "TEMP_SOURCE_HEATER: 0 main board, 1 sensor board");

// One sample of every sensor, then the heater; closes the window when its time is up.
// Called by the sensor task (or by the host test).
static void sensorTick() {
  uint32_t capCode = 0;
  FDC2214::Error fdcError;
  const bool capOk = fdc2214.readCode(FDC2214_CONVERSION_TIMEOUT_MS, capCode, fdcError);
  const bool capAmp = capOk && fdc2214.lastAmplitudeWarning();
  if (capOk) { stCap.add(capCode); if (capAmp) reportFdcAmplitudeWarning(); }
  else { windowFdcFault = true; reportFdcFailure(fdcError); }

  float resV[2] = {NAN, NAN};
  int32_t resCode[2] = {0, 0};
  bool resOk[2], resSat[2] = {false, false};
  MCP3426::Error resErr[2];
  for (int i = 0; i < 2; i++) {
    resOk[i] = mcp3426.readVoltage(RES_CHANNEL[i], resCode[i], resV[i], resSat[i], resErr[i]);
    if (resOk[i]) stResV[i].add(resV[i]); else windowResFailures[i]++;
  }

  // Both LM75As (index 0 main PCB = temp_c, 1 sensor board = cap_temp_c) every TEMP_READ_INTERVAL_MS.
  static uint32_t lastTempReadMs = 0;
  static bool tempReadYet = false;
  const bool tempRead = !tempReadYet || millis() - lastTempReadMs >= TEMP_READ_INTERVAL_MS;
  bool tOk[2] = {false, false};
  float tC[2] = {NAN, NAN};
  if (tempRead) {
    tempReadYet = true;
    lastTempReadMs = millis();
    tOk[0] = lm75.readTemperatureC(tC[0]);
    tOk[1] = lm75Sensor.readTemperatureC(tC[1]);
    if (tOk[0]) stTemp.add(tC[0]);
    capTempC = tOk[1] ? tC[1] : NAN;
  }

  xSemaphoreTake(sensorMux, portMAX_DELAY);
  const uint32_t now = millis(), seen = now ? now : 1;   // *Ms: 0 = never
  rollCap[rollPos] = capOk ? (float)capCode : NAN;
  rollPos = (rollPos + 1) % ROLL_LEN;
  if (rollN < ROLL_LEN) rollN++;
  rawNow.samples++;
  rawNow.capOk = capOk; rawNow.capErr = (uint8_t)fdcError;
  if (capOk) { rawNow.capCode = capCode; rawNow.capAmp = capAmp; rawNow.capMs = seen; }
  rawNow.capStatus = fdc2214.lastStatus();
  for (int i = 0; i < 2; i++) {
    rawNow.resOk[i] = resOk[i]; rawNow.resErr[i] = (uint8_t)resErr[i];
    if (resOk[i]) { rawNow.resCode[i] = resCode[i]; rawNow.resV[i] = resV[i]; rawNow.resSat[i] = resSat[i]; rawNow.resMs[i] = seen; }
    if (!tempRead) continue;
    rawNow.tOk[i] = tOk[i];
    if (tOk[i]) { rawNow.tC[i] = tC[i]; rawNow.tMs[i] = seen; }
  }
  if (tempRead && tOk[TEMP_SOURCE_HEATER]) { heat.tempC = tC[TEMP_SOURCE_HEATER]; heat.tempMs = now; heat.tempSeen = true; }
  const bool heaterTestEnded = heaterApply(now);
  xSemaphoreGive(sensorMux);
  if (heaterTestEnded) Console.println("[out] manual heater test ended: heater automatic");

  if (millis() - windowStartMs >= gWindowMs) {
    RawWindow w{};
    w.startStamp = windowStartStamp; w.endStamp = stampMs(); w.durationMs = millis() - windowStartMs;
    w.fdcFault = windowFdcFault;
    w.cap = snap(stCap); w.temp = snap(stTemp);
    for (int i = 0; i < 2; i++) {
      w.res[i].v = snap(stResV[i]);
      w.res[i].failures = windowResFailures[i];
      w.res[i].ohm = w.res[i].log10 = NAN;
    }
    if (xQueueSend(winQueue, &w, 0) != pdTRUE) winDropped++;
    resetWindow();
  }
}
#ifndef ICE_HOST_TEST
static void sensorTask(void*) {
  const TickType_t period = pdMS_TO_TICKS(1000 / SAMPLE_RATE_HZ);
  if (esp_task_wdt_add(nullptr) != ESP_OK)      // the heater runs here: a hung sensor task must restart the device
    Console.println("WARNING: sensor task not watched by the task watchdog");
  initSensors();
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    wdtTrace.sensorMs = millis();
    esp_task_wdt_reset();
    sensorTick();
    vTaskDelayUntil(&wake, period);
  }
}
#endif

// ============================================================================ outputs / history
static void relayApply() {
  last.relayOn = relayMan.mode ? relayMan.mode > 0 : cfg.relayEnabled && last.defrost;
  if (PIN_RELAY >= 0) digitalWrite(PIN_RELAY, last.relayOn ? RELAY_ACTIVE_LEVEL : !RELAY_ACTIVE_LEVEL);
}
// Heater state and test as the sensor task last left them.
static void heaterSnapshot(HeaterNow& h, ManualOut& m) {
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  h = heat; m = heaterMan;
  xSemaphoreGive(sensorMux);
}
// Web page "Output test": output "relay" | "heater", mode "auto" | "on" | "off". Returns an error text or nullptr.
static const char* const ERR_NO_RELAY = "no relay output on this board (PIN_RELAY in config.h)";
static const char* setManual(const char* output, const char* mode) {
  int8_t m;
  if (!strcmp(mode, "auto")) m = 0;
  else if (!strcmp(mode, "on")) m = 1;
  else if (!strcmp(mode, "off")) m = -1;
  else return "'mode' must be auto, on or off";
  const bool relay = !strcmp(output, "relay");
  if (!relay && strcmp(output, "heater")) return "'output' must be relay or heater";
  if (relay && PIN_RELAY < 0) return ERR_NO_RELAY;
  const ManualOut set{m, (uint32_t)(millis() + MANUAL_OUTPUT_MS)};
  if (relay) {
    relayMan = set;
    relayApply();
  } else {
    xSemaphoreTake(sensorMux, portMAX_DELAY);
    heaterMan = set;
    heaterApply(millis());
    xSemaphoreGive(sensorMux);
  }
  if (m) Console.printf("[out] manual %s test: %s (automatic again in %lu min)\n", output, mode, MANUAL_OUTPUT_MS / 60000UL);
  else Console.printf("[out] manual %s test: auto\n", output);
  return nullptr;
}

static DataLog::Config logConfig() { return {cfg.logEnabled, cfg.logIntervalS, cfg.logRetentionH}; }

// "" for a missing value, else the number in the given format.
static const char* num(char* b, size_t n, float v, const char* fmt) {
  if (isnan(v)) b[0] = 0; else snprintf(b, n, fmt, v);
  return b;
}
// One window as the CSV_ROW_HEADER columns, with '\n'. The history and the data log both use it.
static void csvRow(const Hist& h, char* out, size_t n) {
  char c[6][16];
  snprintf(out, n, "%u,%s,%.3f,%u,%u,%s,%s,%s,%s,%s,%s\n", h.state, icedetect::stateName((State)h.state), h.thick,
           h.defrost, h.heater, num(c[0], 16, h.cap, "%.3f"), num(c[1], 16, h.counts, "%.1f"),
           num(c[2], 16, h.resl, "%.4f"), num(c[3], 16, h.temp, "%.2f"), num(c[4], 16, h.chipTemp, "%.1f"),
           num(c[5], 16, h.capTemp, "%.2f"));
}
// Uptime in s with one decimal, from whole tenths so /api/history.csv?since= compares exactly.
static int uptimeField(char* out, size_t n, uint32_t ms) {
  return snprintf(out, n, "%lu.%lu,", (unsigned long)(ms / 1000), (unsigned long)(ms / 100 % 10));
}

// One CSV record per due interval, plus one on every state or defrost-request change. The first record
// after power-up is marked "boot", so power cycles are visible in the log.
static void logWindow(const Hist& h, bool changed) {
  if (!logReady || !cfg.logEnabled) return;
  const char* trigger;
  if (logBootPending) trigger = "boot";
  else if (changed) trigger = "change";
  else if (dataLog.periodicDue(h.ms)) trigger = "periodic";
  else return;
  char ts[24], line[240];
  utcIso(ts, sizeof ts);
  int k = snprintf(line, sizeof line, "%lu,", (unsigned long)bootCount);
  k += uptimeField(line + k, sizeof line - k, h.ms);
  k += snprintf(line + k, sizeof line - k, "%s,%s,", ts, trigger);
  csvRow(h, line + k, sizeof line - k);
  dataLog.append(line);
  if (strcmp(trigger, "change") != 0) dataLog.markPeriodic(h.ms);
  logBootPending = false;
}

static void histPush(const Hist& h) {
  hist[(histHead + histN) % HISTORY_LEN] = h;
  if (histN < HISTORY_LEN) histN++; else histHead = (histHead + 1) % HISTORY_LEN;
}

// ============================================================================ messages (optional MQTT)
#if MQTT_ENABLED
struct OutMsg { String topic; String payload; };
static std::deque<OutMsg> outq;
static uint32_t seqCounter = 0, txOk = 0, txFail = 0, dropped = 0, reconnects = 0, nextStatusMs = 0;
static bool bootEventSent = false;
static String topicFor(const char* suffix) { return String(MQTT_TOPIC_PREFIX "/") + deviceId + "/" + suffix; }

static void beginMessage(JsonDocument& doc, const char* type) {
  uint32_t s = seqCounter++;
  doc["schema_version"] = SCHEMA_VERSION;
  doc["message_type"] = type;
  char id[64];
  snprintf(id, sizeof id, "%s-%lu-%lu", deviceId, (unsigned long)bootCount, (unsigned long)s);
  doc["message_id"] = String(id);   // a char array would be stored by pointer (ArduinoJson 7.4): copy it
  doc["device_id"] = deviceId;
  doc["seq"] = s;
  doc["boot_count"] = bootCount;
  doc["ts"] = stampMs();
  doc["ts_source"] = timeSynced() ? clockSourceName() : "uptime_only";
  doc["uptime_ms"] = (uint64_t)millis();
  doc["config_version"] = cfg.version;
  if (!mqttUp()) doc["buffered"] = true;
}
static void addFirmware(JsonDocument& doc) {
  JsonObject f = doc["firmware"].to<JsonObject>();
  f["version"] = FW_VERSION;
  f["chip"] = "ESP32-S3";   // config.h refuses to build for anything else
  char sdk[32];
  snprintf(sdk, sizeof sdk, "%.31s", ESP.getSdkVersion());
  f["idf_version"] = String(sdk);
}
static void enqueue(const char* type, const JsonDocument& doc) {
  OutMsg m;
  m.topic = topicFor(type);
  serializeJson(doc, m.payload);
  if (doc.overflowed() || m.payload.length() + m.topic.length() + 16 > MQTT_BUFFER_BYTES) { dropped++; return; }
  if (outq.size() >= OUTQ_MAX) { outq.pop_front(); dropped++; }
  outq.push_back(std::move(m));
}
static void flushQueue() {
  int budget = 3;
  while (budget-- > 0 && mqtt.connected() && !outq.empty()) {
    OutMsg& m = outq.front();
    if (mqtt.publish(m.topic.c_str(), m.payload.c_str())) { txOk++; outq.pop_front(); } else { txFail++; break; }
  }
}
static void addQuality(JsonObject ch, const char* status, const char* const* flags, int n) {
  JsonObject q = ch["quality"].to<JsonObject>();
  q["status"] = status;
  if (n > 0) { JsonArray a = q["flags"].to<JsonArray>(); for (int i = 0; i < n; i++) a.add(flags[i]); }
}
static void addStats(JsonObject ch, const RStats& s, int dec) {
  JsonObject o = ch["statistics"].to<JsonObject>();
  o["n"] = s.n; o["mean"] = rnd(s.mean, dec); o["min"] = rnd(s.mn, dec); o["max"] = rnd(s.mx, dec); o["std"] = rnd(s.sd, dec + 1);
}
static void addIce(JsonObject parent, const char* prev = nullptr) {
  JsonObject a = parent["ice_assessment"].to<JsonObject>();
  a["state"] = icedetect::stateName(last.state);
  if (prev) a["previous_state"] = prev;
  a["thickness_mm_est"] = rnd(last.thick, 2);
  a["defrost_recommended"] = last.defrost;
  a["state_duration_s"] = (millis() - last.sinceMs) / 1000;
  JsonObject al = a["algorithm"].to<JsonObject>();
  al["name"] = ICEDETECT_NAME; al["version"] = ICEDETECT_VERSION; al["type"] = "rule_based";
  JsonObject f = a["features"].to<JsonObject>();
  if (!isnan(last.cap)) f["cap_delta_pct"] = rnd(last.cap, 2);
  if (!isnan(last.resl)) f["res_log10"] = rnd(last.resl, 3);
  if (!isnan(last.temp)) f["temp_c"] = rnd(last.temp, 2);
}
static void sendEvent(const char* type, const char* severity, const char* lifecycle, const char* msg, const char* prevState = nullptr) {
  JsonDocument doc;
  beginMessage(doc, "event");
  JsonObject e = doc["event"].to<JsonObject>();
  e["event_type"] = type; e["severity"] = severity; e["state"] = lifecycle; e["message"] = msg;
  if (prevState) addIce(e, prevState);
  enqueue("event", doc);
}

static void addResistiveChannel(JsonArray channels, const char* channelId, const ResWindow& r) {
  JsonObject channel = channels.add<JsonObject>();
  channel["channel_id"] = channelId;
  channel["kind"] = "resistive";
  JsonObject values = channel["resistive"].to<JsonObject>();
  if (r.v.n) values["voltage_v"] = rnd(r.v.mean, 4);
  if (isfinite(r.ohm)) values["resistance_ohm"] = rnd(r.ohm, 0);
  if (isfinite(r.log10)) values["log10_resistance"] = rnd(r.log10, 3);
  if (r.open) values["open_circuit"] = true;
  if (r.shortCircuit) values["short_circuit"] = true;

  const char* flags[3];
  int flagCount = 0;
  if (r.open) flags[flagCount++] = "open_circuit";
  if (r.shortCircuit) flags[flagCount++] = "short_circuit";
  if (r.failures) flags[flagCount++] = "sensor_disconnected";
  const char* quality = !r.v.n ? "bad" : ((r.shortCircuit || r.failures || !isfinite(r.ohm)) ? "uncertain" : "good");
  addQuality(channel, quality, flags, flagCount);
}

static void sendTelemetry(const RawWindow& w) {
  JsonDocument doc;
  beginMessage(doc, "telemetry");
  JsonObject t = doc["telemetry"].to<JsonObject>();
  JsonObject win = t["window"].to<JsonObject>();
  win["start_ts"] = w.startStamp; win["end_ts"] = w.endStamp; win["duration_ms"] = w.durationMs;
  win["sample_rate_hz"] = SAMPLE_RATE_HZ; win["sample_count"] = w.cap.n; win["aggregation"] = "mean"; win["trigger"] = "periodic";
  JsonArray chs = t["channels"].to<JsonArray>();
  {
    JsonObject c = chs.add<JsonObject>();
    c["channel_id"] = "cap-1"; c["kind"] = "capacitive";
    JsonObject k = c["capacitive"].to<JsonObject>();
    if (w.cap.n) k["raw_counts"] = rnd(w.cap.mean, 1);
    if (haveBaseline() && w.cap.n) k["delta_pct"] = rnd(capacitiveDeltaPct(cfg.capBase, w.cap.mean), 2);
    addStats(c, w.cap, 1);
    const char* fl[2]; int nf = 0;
    if (!haveBaseline()) fl[nf++] = "baseline_invalid";
    if (!w.cap.n) fl[nf++] = "sensor_disconnected";
    addQuality(c, !w.cap.n ? "bad" : (haveBaseline() ? "good" : "uncertain"), fl, nf);
  }
  for (int i = 0; i < 2; i++) addResistiveChannel(chs, i ? "res-2" : "res-1", w.res[i]);
  {
    JsonObject c = chs.add<JsonObject>();
    c["channel_id"] = "temp-coil"; c["kind"] = "temperature";
    JsonObject th = c["thermal"].to<JsonObject>();
    th["sensor_type"] = "lm75a"; th["location"] = "coil_surface";
    if (w.temp.n > 0) {
      th["temperature_c"] = rnd(w.temp.mean, 2);
      th["below_freezing"] = w.temp.mean <= 0.0;
      addStats(c, w.temp, 2);
      addQuality(c, "good", nullptr, 0);
    } else {
      const char* fl[] = {"sensor_disconnected"};
      addQuality(c, "bad", fl, 1);
    }
  }
  addIce(t);
  JsonObject s = t["status_summary"].to<JsonObject>();
  s["rssi_dbm"] = WiFi.RSSI() < 0 ? WiFi.RSSI() : -127;
  s["free_heap_bytes"] = ESP.getFreeHeap();
  s["queue_depth"] = (uint32_t)outq.size();
  enqueue("telemetry", doc);
}

static void sendStatus() {
  JsonDocument doc;
  beginMessage(doc, "status");
  addFirmware(doc);
  JsonObject st = doc["status"].to<JsonObject>();
  st["health"] = (tempFaultActive || fdcFaultActive || resFaultActive[0] || resFaultActive[1]) ? "degraded" : "ok";
  JsonObject c = st["connectivity"].to<JsonObject>();
  c["link"] = "wifi"; c["connected"] = mqttUp(); c["rssi_dbm"] = WiFi.RSSI() < 0 ? WiFi.RSSI() : -127;
  c["transport"] = "mqtt"; c["broker_connected"] = mqttUp(); c["reconnect_count"] = reconnects;
  c["tx_messages"] = txOk; c["tx_failures"] = txFail;
#ifdef MQTT_USE_TLS
  c["tls"] = true;
#else
  c["tls"] = false;
#endif
  JsonObject sys = st["system"].to<JsonObject>();
  sys["free_heap_bytes"] = ESP.getFreeHeap(); sys["min_free_heap_bytes"] = ESP.getMinFreeHeap();
  sys["cpu_freq_mhz"] = ESP.getCpuFreqMHz(); sys["reset_reason"] = resetReasonStr();
  if (!isnan(chipTempC)) sys["internal_temp_c"] = rnd(chipTempC, 1);
  const float capT = capTempC;
  if (!isnan(capT)) sys["cap_temp_c"] = rnd(capT, 2);
  JsonObject b = st["buffering"].to<JsonObject>();
  b["storage"] = "ram"; b["queued_messages"] = (uint32_t)outq.size(); b["capacity_messages"] = OUTQ_MAX;
  b["dropped_messages"] = dropped + winDropped; b["overflow_policy"] = "drop_oldest";
  JsonArray sensors = st["sensors"].to<JsonArray>();
  JsonObject s1 = sensors.add<JsonObject>(); s1["channel_id"] = "cap-1"; s1["state"] = fdcFaultActive ? "fault" : "ok"; s1["baseline_valid"] = haveBaseline();
  for (int i = 0; i < 2; i++) {
    JsonObject s = sensors.add<JsonObject>(); s["channel_id"] = i ? "res-2" : "res-1"; s["state"] = resFaultActive[i] ? "degraded" : "ok";
  }
  JsonObject s4 = sensors.add<JsonObject>(); s4["channel_id"] = "temp-coil"; s4["state"] = tempFaultActive ? "fault" : "ok";
  enqueue("status", doc);
}
#else   // MQTT compiled out: no message is built at all
static void sendEvent(const char*, const char*, const char*, const char*, const char* = nullptr) {}
static void sendTelemetry(const RawWindow&) {}
static void sendStatus() {}
#endif

// ============================================================================ detection per window (main loop)
static void processWindow(RawWindow& w) {
  const resistive_model::Model model = resistanceModel();
  for (ResWindow& r : w.res) {
    resistive_model::Estimate estimate;
    if (!r.v.n) continue;
    if (!resistive_model::resistanceFromVoltageDiff(r.v.mean, MCP3426_GAIN, model, estimate)) { r.failures++; continue; }
    r.ohm = estimate.resistanceOhm;
    r.log10 = log10(estimate.resistanceOhm);
    r.open = estimate.openCircuit;
    r.shortCircuit = estimate.shortCircuit;
  }

  icedetect::Input in;
  if (haveBaseline() && w.cap.n) in.cap_delta_pct = capacitiveDeltaPct(cfg.capBase, w.cap.mean);
  in.res_log10 = combineResistance(w.res[0].ohm, w.res[1].ohm);
  // Temperature is reported, but not used for detection: the sensors sit in heated cases, not on the coil.
  const float tempC = w.temp.n ? w.temp.mean : NAN;

  icedetect::Output out = det.step(in);
  const State prev = last.state;
  const bool prevDefrost = last.defrost;
  if (!last.valid || out.state != prev) last.sinceMs = millis();
  last.valid = true; last.state = out.state; last.thick = out.thickness_mm; last.defrost = out.defrost_request;
  last.cap = in.cap_delta_pct; last.resl = in.res_log10; last.temp = tempC;
  last.counts = w.cap.n ? w.cap.mean : NAN;
  relayApply();

  HeaterNow ht; ManualOut hm;
  heaterSnapshot(ht, hm);
  const Hist h{millis(), (uint8_t)out.state, (uint8_t)out.defrost_request, (uint8_t)ht.on, (float)out.thickness_mm,
               (float)last.cap, (float)last.counts, (float)last.resl, tempC, chipTempC, capTempC};
  logWindow(h, out.state != prev || out.defrost_request != prevDefrost);
  histPush(h);

  Console.printf("%s thick=%.2f mm defrost=%d cap=%.2f%% R=%.2f temp=%.1f counts=%.0f\n", icedetect::stateName(last.state),
                 last.thick, last.defrost, last.cap, last.resl, last.temp, last.counts);

  const bool tempFault = w.temp.n == 0;
  if (tempFault != tempFaultActive) {
    tempFaultActive = tempFault;
    sendEvent("sensor_fault", tempFault ? "warning" : "info", tempFault ? "raised" : "cleared", "coil temperature sensor");
  }
  const bool fdcFault = w.fdcFault || w.cap.n == 0;
  capNoData = w.cap.n == 0; capSomeFailed = w.fdcFault && w.cap.n > 0;
  if (fdcFault != fdcFaultActive) {
    fdcFaultActive = fdcFault;
    sendEvent("sensor_fault", fdcFault ? "warning" : "info", fdcFault ? "raised" : "cleared", "FDC2214 capacitive sensor");
  }
  const bool resFault[2] = {w.res[0].shortCircuit || w.res[0].failures > 0, w.res[1].shortCircuit || w.res[1].failures > 0};
  if (resFault[0] != resFaultActive[0] || resFault[1] != resFaultActive[1]) {
    resFaultActive[0] = resFault[0];
    resFaultActive[1] = resFault[1];
    const bool any = resFault[0] || resFault[1];
    sendEvent("sensor_fault", any ? "warning" : "info", any ? "raised" : "cleared",
              "resistive sensor short or MCP3426 read failure");
  }
  if (out.state != prev) {
    char m[64];
    snprintf(m, sizeof m, "%s -> %s", icedetect::stateName(prev), icedetect::stateName(out.state));
    sendEvent("ice_state_changed", "info", "instant", m, icedetect::stateName(prev));
  }
  if (out.defrost_request != prevDefrost)
    sendEvent("defrost_recommended", out.defrost_request ? "warning" : "info", out.defrost_request ? "raised" : "cleared",
              out.defrost_request ? "defrost requested" : "defrost request released");
  sendTelemetry(w);
}

// ============================================================================ status LED
// The DevKit's RGB LED: the ice state as the colour, device health as short ticks every ~4 s (lib/statusled).
// Driven from loop(): a long web download pauses the animation, and a stuck firmware shows as a frozen colour.
static statusled::StatusLed led({LED_AWAKE_MS, LED_BOOT_SHOW_MS, LED_IDENTIFY_MS});
static statusled::Mode ledMode = statusled::Mode::On;   // NVS led_mode
static bool ledHigh = false;                            // NVS led_bri: brightness high instead of low
static bool webPageOk = false;                          // web filesystem mounted and index.html.gz on it (boot)
static statusled::Inputs ledIn;                         // last inputs, for /api/state
static uint32_t winDroppedSeen = 0, winDroppedMs = 0;
static uint8_t ledLevel() { return ledHigh ? LED_LEVEL_HIGH : LED_LEVEL_LOW; }
static void ledWrite(statusled::Rgb c) {
#if PIN_STATUS_LED >= 0
  neopixelWrite(PIN_STATUS_LED, c.r, c.g, c.b);   // RMT, ~30 us; the first call sets the channel up
#else
  (void)c;
#endif
}
static statusled::Main ledMain() {
  using statusled::Main;
  if (capNoData) return Main::CapFault;
  if (!haveBaseline()) return Main::NoBaseline;
  if (!last.valid) return Main::Starting;
  if (last.defrost) return Main::Defrost;
  switch (last.state) {
    case State::Clear: return Main::Clear;
    case State::Condensation: return Main::Condensation;
    case State::Melting: return Main::Melting;
    case State::Frost: return Main::Frost;
    case State::Ice: return Main::Ice;
    default: return Main::Starting;   // Unknown: just after boot or a baseline capture
  }
}
static uint8_t ledHealth(uint32_t now) {
  uint8_t h = 0;
  if (capNoData) h |= statusled::H_CAP;
  if (!webPageOk) h |= statusled::H_WEB;
  const bool staUp = WiFi.status() == WL_CONNECTED;
  bool netBad = staSsid[0] && !staUp;
#if MQTT_ENABLED
  netBad = netBad || (staUp && !mqttUp());
#endif
  if (!netBad) netBadSince = 0;
  else if (!netBadSince) netBadSince = now ? now : 1;
  if (netBadSince && now - netBadSince >= LED_NET_GRACE_MS) h |= statusled::H_NET;
  const float capT = capTempC;
  if (capSomeFailed || tempFaultActive || resFaultActive[0] || resFaultActive[1] || isnan(capT)) h |= statusled::H_SENSOR;
  HeaterNow ht; ManualOut hm;
  heaterSnapshot(ht, hm);
  const uint32_t dropped = winDropped;
  if (dropped != winDroppedSeen) { winDroppedSeen = dropped; winDroppedMs = now ? now : 1; }
  const bool droppedLately = winDroppedMs && now - winDroppedMs < LED_DROPPED_SHOW_MS;
  if (relayMan.mode || hm.mode || (cfg.logEnabled && !logReady) || droppedLately || SKIP_LOGIN) h |= statusled::H_ATTENTION;
  return h;
}
static void ledService(uint32_t now) {
  static uint32_t next = 0;
  static statusled::Rgb shown{1, 1, 1};   // never a real frame: the first one is always written
  if ((int32_t)(now - next) < 0) return;
  next = now + LED_SERVICE_MS;
  ledIn.main = ledMain(); ledIn.health = ledHealth(now); ledIn.restarting = rebootAt != 0;
  ledIn.mode = ledMode; ledIn.level = ledLevel();
  const statusled::Rgb c = led.frame(ledIn, now);
  if (c != shown) { shown = c; ledWrite(c); }
}
static void ledJson(JsonObject o) {
  o["fitted"] = PIN_STATUS_LED >= 0;
  o["mode"] = statusled::modeName(ledMode); o["brightness"] = ledHigh ? "high" : "low";
  o["lit"] = led.lit(); o["main"] = statusled::mainName(ledIn.main);
  JsonArray hc = o["health"].to<JsonArray>();
  for (int i = 0; i < statusled::HEALTH_CODES; i++) if (ledIn.health & (1u << i)) hc.add(statusled::healthName(i));
  const char* sp = statusled::specialName(led.special());
  if (sp) o["special"] = sp; else o["special"] = nullptr;
}

// ============================================================================ operations shared by web and MQTT
// Checks a (partial) parameter object and merges it into p. Nothing is applied yet: the caller does that.
static bool parseParams(JsonObjectConst o, P& p, String& err) {
  for (JsonPairConst kv : o) {
    const ParamDef* d = nullptr;
    for (int i = 0; i < NPARAMS; i++) if (!strcmp(PARAMS[i].name, kv.key().c_str())) d = &PARAMS[i];
    if (!d) { err = String("unknown parameter '") + kv.key().c_str() + "'"; return false; }
    if (kv.value().is<bool>() || !kv.value().is<double>()) { err = String("'") + d->name + "' must be a number"; return false; }
    double v = kv.value().as<double>();
    if (!isfinite(v) || v < d->lo || v > d->hi) { err = String("'") + d->name + "' out of range"; return false; }
    if (d->i && v != floor(v)) { err = String("'") + d->name + "' must be an integer"; return false; }
    paramSet(p, *d, v);
  }
  if (p.defrost_off_mm >= p.defrost_on_mm) { err = "defrost_off_mm must be below defrost_on_mm (hysteresis)"; return false; }
  return true;
}
static bool captureBaseline(String& err) {
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  int capN = 0;
  double sum = 0;
  for (int i = 0; i < rollN; i++)
    if (isfinite(rollCap[i])) { sum += rollCap[i]; capN++; }
  xSemaphoreGive(sensorMux);
  if (capN < BASELINE_MIN_SAMPLES) { err = "not enough capacitive samples yet, retry in a few seconds"; return false; }
  cfg.capBase = (float)(sum / capN);
  saveConfig();
  det.reset();
  last.state = State::Unknown; last.defrost = false; last.thick = 0; last.cap = NAN; last.sinceMs = millis();
  relayApply();
  sendEvent("baseline_updated", "notice", "instant", "baseline captured");
  return true;
}
static void setRelay(bool en) { cfg.relayEnabled = en; saveConfig(); relayApply(); }

// ============================================================================ web server
static void stateJson(String& out) {
  JsonDocument d;
  d["device_id"] = deviceId; d["simulated"] = false; d["fw"] = FW_VERSION;
  d["algorithm"]["name"] = ICEDETECT_NAME; d["algorithm"]["version"] = ICEDETECT_VERSION;
  const uint32_t now = millis();
  d["uptime_s"] = now / 1000; d["boot_count"] = bootCount;
  d["last_restart"]["reason"] = resetReasonStr();
  if (lastRestart[0]) d["last_restart"]["note"] = (const char*)lastRestart;
  d["state"] = (int)last.state; d["state_name"] = icedetect::stateName(last.state);
  d["thickness_mm"] = rnd(last.thick, 3); d["thickness_calibrated"] = false; d["defrost_request"] = last.defrost;
  JsonObject r = d["raw"].to<JsonObject>();
  setNum(r, "cap_delta_pct", last.cap, 3); setNum(r, "cap_counts", last.counts, 1);
  setNum(r, "res_log10", last.resl, 4);
  setNum(r, "temp_c", last.temp, 3);
  d["baseline"]["captured"] = haveBaseline();
  d["baseline"]["cap_counts"] = haveBaseline() ? (double)cfg.capBase : 0.0;
  d["relay"]["enabled"] = cfg.relayEnabled; d["relay"]["on"] = last.relayOn;
  d["relay"]["fitted"] = PIN_RELAY >= 0;
  if (relayMan.mode) { d["relay"]["manual"] = relayMan.mode > 0 ? "on" : "off"; d["relay"]["manual_left_s"] = manualLeftS(relayMan, now); }

  char iso[24];
  utcIso(iso, sizeof iso);
  d["clock"]["set"] = timeSynced();
  d["clock"]["source"] = clockSourceName();
  if (iso[0]) d["clock"]["utc"] = iso; else d["clock"]["utc"] = nullptr;
  JsonObject lg = d["log"].to<JsonObject>();
  lg["ready"] = logReady; lg["enabled"] = cfg.logEnabled;
  lg["interval_s"] = cfg.logIntervalS; lg["retention_h"] = cfg.logRetentionH;
  lg["records"] = dataLog.records(); lg["bytes"] = dataLog.bytes(); lg["segments"] = dataLog.segments();
  lg["write_errors"] = dataLog.writeErrors();
  lg["capacity_h"] = rnd((double)dataLog.capacityRecords() * cfg.logIntervalS / 3600.0, 1);
  lg["fs_total_bytes"] = (uint64_t)LogFS.totalBytes(); lg["fs_used_bytes"] = (uint64_t)LogFS.usedBytes();

  HeaterNow h; ManualOut hm;
  heaterSnapshot(h, hm);
  JsonObject ht = d["heater"].to<JsonObject>();
  ht["on"] = h.on; ht["enabled"] = HEATER_ENABLED != 0;
  ht["on_below_c"] = HEATER_ON_BELOW_C; ht["off_above_c"] = HEATER_OFF_ABOVE_C; ht["hard_max_c"] = HEATER_HARD_MAX_C;
  if (h.tempSeen) ht["temp_c"] = rnd(h.tempC, 2);
  if (hm.mode) { ht["manual"] = hm.mode > 0 ? "on" : "off"; ht["manual_left_s"] = manualLeftS(hm, now); }
  if (!isnan(chipTempC)) d["internal_temp_c"] = rnd(chipTempC, 1);
  const float capT = capTempC;
  if (!isnan(capT)) d["cap_temp_c"] = rnd(capT, 2);

  JsonObject pr = d["params"].to<JsonObject>();
  for (int i = 0; i < NPARAMS; i++) pr[PARAMS[i].name] = paramGet(det.params(), PARAMS[i]);
  JsonObject net = d["net"].to<JsonObject>();
  const bool staUp = WiFi.status() == WL_CONNECTED;
  char staIp[16], apIp[16];
  snprintf(staIp, sizeof staIp, "%s", WiFi.localIP().toString().c_str());
  snprintf(apIp, sizeof apIp, "%s", WiFi.softAPIP().toString().c_str());
  net["sta_ssid"] = (const char*)staSsid; net["sta_status"] = staStatusText(); net["sta_connected"] = staUp;
  if (staUp) { net["sta_ip"] = (const char*)staIp; net["rssi_dbm"] = WiFi.RSSI(); }
  net["ap_ssid"] = (const char*)apSsid; net["ap_ip"] = (const char*)apIp; net["hostname"] = (const char*)hostName;
  net["device_name"] = (const char*)apSsid;         // also answers as <device_name>.local
  net["mqtt_connected"] = mqttUp();
  ledJson(d["led"].to<JsonObject>());
  serializeJson(d, out);
}
// ---- login: own page + session cookie (the browser's basic-auth popup cannot be styled)
struct Session { char tok[33]; uint32_t ms; };
static Session sessions[SESSION_SLOTS];
static const uint32_t SESSION_MS = SESSION_DAYS * 86400000UL;
static uint8_t loginFails = 0;
static bool lockActive = false;
static uint32_t lockedAt = 0;

static bool sameStr(const char* a, const char* b) {      // no early exit on the first differing char
  size_t n = strlen(a);
  if (n != strlen(b)) return false;
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
  return d == 0;
}
static Session* findSession() {
  const String header = web.header("Cookie");
  const char* c = header.c_str();
  const char* t = nullptr;                                // our cookie: at the start or after "; ", not "x_ice_sess="
  for (const char* q = strstr(c, "ice_sess="); q && !t; q = strstr(q + 1, "ice_sess="))
    if (q == c || q[-1] == ' ' || q[-1] == ';') t = q + 9;
  if (!t || strnlen(t, 32) != 32) return nullptr;
  char tok[33];
  memcpy(tok, t, 32); tok[32] = 0;
  const uint32_t now = millis();
  for (auto& s : sessions)
    if (s.tok[0] && now - s.ms < SESSION_MS && sameStr(s.tok, tok)) return &s;
  return nullptr;
}
static bool loggedIn() { return SKIP_LOGIN || findSession(); }   // SKIP_LOGIN: testing only, see secrets.h
static void redirect(const char* to, int code = 302) {
  web.sendHeader("Location", to);
  web.send(code, "text/plain", "");
}
static bool authed() {
  if (loggedIn()) return true;
  if (web.authenticate(UI_USER, UI_PASS)) return true;   // scripts can still use: curl -u user:pass
  web.send(401, "text/plain", "login required");          // no WWW-Authenticate header -> no browser popup
  return false;
}
static void handleLogin() {
  uint32_t now = millis();
  if (lockActive && now - lockedAt < LOGIN_LOCKOUT_S * 1000UL) { redirect("/login?e=locked", 303); return; }
  lockActive = false;
  bool ok = sameStr(web.arg("user").c_str(), UI_USER);
  ok = sameStr(web.arg("pass").c_str(), UI_PASS) && ok;
  if (!ok) {
    if (++loginFails >= LOGIN_MAX_FAILS) { loginFails = 0; lockActive = true; lockedAt = now; }
    redirect("/login?e=wrong", 303);
    return;
  }
  loginFails = 0;
  Session* s = nullptr;                                   // free or expired slot, else the oldest one
  for (auto& x : sessions) if (!x.tok[0] || now - x.ms >= SESSION_MS) { s = &x; break; }
  if (!s) { s = &sessions[0]; for (auto& x : sessions) if (now - x.ms > now - s->ms) s = &x; }
  for (int i = 0; i < 4; i++) snprintf(s->tok + i * 8, 9, "%08lx", (unsigned long)esp_random());
  s->ms = now;
  web.sendHeader("Set-Cookie", String("ice_sess=") + s->tok + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=" + String(SESSION_DAYS * 86400UL));
  redirect("/", 303);
}
static void servePage(const char* gzPath) {
  if (!LittleFS.exists(gzPath)) { web.send(200, "text/plain", "UI not uploaded. Run: pio run -t uploadfs (the /api endpoints work)."); return; }
  File f = LittleFS.open(gzPath, "r");
  web.streamFile(f, "text/html");
  f.close();
}
// ---- console saving (opt-in, NVS "con_save"): one text file per boot in CONSOLE_DIR on the log partition,
// appended every CONSOLE_FLUSH_MS; the newest CONSOLE_KEEP_FILES boots are kept, each up to CONSOLE_FILE_MAX.
static bool conSave = false, logFsMounted = false, conFileFull = false, conRotated = false;
static uint32_t conNextFlush = 0;
static void conPath(char* p, size_t n, uint32_t boot) { snprintf(p, n, CONSOLE_DIR "/%lu.txt", (unsigned long)boot); }
static void conMarkSaved(uint32_t pos) { portENTER_CRITICAL(&conMux); conRing.markSaved(pos); portEXIT_CRITICAL(&conMux); }
// Saved boots, oldest first. Returns the count (at most max).
static int conFiles(uint32_t* boots, uint32_t* sizes, int max) {
  if (!LogFS.exists(CONSOLE_DIR)) return 0;   // open() of a missing path logs an [E] line from vfs_api
  File d = LogFS.open(CONSOLE_DIR);
  if (!d || !d.isDirectory()) return 0;
  int n = 0;
  for (File f = d.openNextFile(); f && n < max; f = d.openNextFile()) {
    const char* nm = strrchr(f.name(), '/'); nm = nm ? nm + 1 : f.name();
    char* end; const unsigned long b = strtoul(nm, &end, 10);
    if (end == nm || strcmp(end, ".txt")) continue;
    int i = n++;
    for (; i > 0 && boots[i - 1] > b; i--) { boots[i] = boots[i - 1]; sizes[i] = sizes[i - 1]; }
    boots[i] = (uint32_t)b; sizes[i] = (uint32_t)f.size();
  }
  return n;
}
// Appends ring bytes [from, to) to the file of `boot`. Returns false once the file is full.
static bool conAppend(uint32_t boot, uint32_t from, uint32_t to) {
  if (!LogFS.exists(CONSOLE_DIR) && !LogFS.mkdir(CONSOLE_DIR)) return true;
  char p[40]; conPath(p, sizeof p, boot);
  File f = LogFS.open(p, "a");
  if (!f) return true;
  size_t size = f.size();
  char b[256];
  while (from < to) {
    uint32_t at = from; size_t n;
    portENTER_CRITICAL(&conMux);
    if (at < conRing.start()) at = conRing.start();
    n = at < to ? conRing.read(at, b, to - at < sizeof b ? to - at : sizeof b) : 0;
    portEXIT_CRITICAL(&conMux);
    if (at > from) {
      char m[64]; const int k = snprintf(m, sizeof m, "\n[... %lu bytes overwritten before saving ...]\n", (unsigned long)(at - from));
      size += f.write((const uint8_t*)m, (size_t)k);
    }
    if (!n) break;
    if (size + n > CONSOLE_FILE_MAX) { f.print("\n[... file full, the rest of this run is not saved ...]\n"); f.close(); return false; }
    size += f.write((const uint8_t*)b, n);
    from = at + n;
  }
  f.close();
  return true;
}
static void consoleService(uint32_t now) {
  if ((int32_t)(now - conNextFlush) < 0) return;
  conNextFlush = now + CONSOLE_FLUSH_MS;
  portENTER_CRITICAL(&conMux);
  const uint32_t total = conRing.total; uint32_t saved = conRing.saved;
  portEXIT_CRITICAL(&conMux);
  if (!conSave || !logFsMounted) { conMarkSaved(total); return; }
  if (saved < conBootStart) {                 // the previous run's last lines (before a reset) go to its own file
    if (bootCount > 1) conAppend(bootCount - 1, saved, conBootStart);
    saved = conBootStart;
  }
  if (saved < total && !conFileFull) {
    if (!conRotated) {                        // first write of this boot: make room for its file
      conRotated = true;
      uint32_t boots[16], sizes[16];
      const int n = conFiles(boots, sizes, 16);
      char p[40];
      for (int i = 0; i < n && n - i >= CONSOLE_KEEP_FILES; i++)
        if (boots[i] != bootCount) { conPath(p, sizeof p, boots[i]); LogFS.remove(p); }
    }
    conFileFull = !conAppend(bootCount, saved, total);
  }
  conMarkSaved(total);
}
static void consoleJson(JsonDocument& d, bool files) {
  d["save"] = conSave; d["boot"] = bootCount;
  if (!files) return;
  uint32_t boots[16], sizes[16];
  const int n = conFiles(boots, sizes, 16);
  JsonArray a = d["files"].to<JsonArray>();
  for (int i = 0; i < n; i++) { JsonObject o = a.add<JsonObject>(); o["boot"] = boots[i]; o["bytes"] = sizes[i]; }
}

// One entry of /api/raw: ok = the latest attempt worked; values are from the last good reading, age_ms its age.
static JsonObject rawEntry(JsonArray a, const char* id, const char* name, const char* part, bool ok,
                           const char* err, uint32_t goodMs, uint32_t now) {
  JsonObject o = a.add<JsonObject>();
  o["id"] = id; o["name"] = name; o["part"] = part; o["ok"] = ok;
  if (ok) o["error"] = nullptr; else o["error"] = err;
  if (goodMs) o["age_ms"] = now - goodMs; else o["age_ms"] = nullptr;
  return o["values"].to<JsonObject>();
}
// GET /api/raw: the latest single sample of every sensor, not averaged ("Raw readings" tab).
static void rawJson(JsonDocument& d) {
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  const RawNow r = rawNow;
  xSemaphoreGive(sensorMux);
  const uint32_t now = millis();
  d["uptime_ms"] = now; d["samples"] = r.samples; d["sample_rate_hz"] = SAMPLE_RATE_HZ;
  JsonArray a = d["sensors"].to<JsonArray>();
  char part[48];

  for (int i = 0; i < 2; i++) {
    snprintf(part, sizeof part, "LM75A, %s 0x%02X", i ? "Wire1" : "Wire", i ? LM75_SENSOR_ADDRESS : LM75_MAIN_ADDRESS);
    JsonObject v = rawEntry(a, i ? "temp_cap" : "temp_main", i ? "Capacitive temperature" : "Main PCB temperature", part,
                            r.tOk[i], LM75_NO_ANSWER, r.tMs[i], now);
    setNum(v, "temp_c", r.tMs[i] ? r.tC[i] : NAN, 3);
  }
  const float chipT = chipTempC;
  JsonObject v = rawEntry(a, "temp_chip", "SoC temperature", "ESP32-S3 internal sensor", !isnan(chipT), "no reading", chipTempMs, now);
  setNum(v, "temp_c", chipTempMs ? chipT : NAN, 2);

  snprintf(part, sizeof part, "FDC2214 CH0, Wire1 0x%02X", FDC2214_I2C_ADDRESS);
  v = rawEntry(a, "cap", "Capacitance", part, r.capOk, FDC2214::errorName((FDC2214::Error)r.capErr), r.capMs, now);
  const float freqHz = r.capMs ? FDC2214::codeToFrequency(r.capCode, FDC2214_REFERENCE_CLOCK_HZ, FDC2214_CLOCK_DIVIDERS_CH0) : NAN;
  if (r.capMs) v["code"] = r.capCode; else v["code"] = nullptr;
  setNum(v, "freq_hz", freqHz, 1);
  setNum(v, "tank_pf", FDC2214::frequencyToCapacitancePf(freqHz, FDC_TANK_L_UH, 0.0f), 3);
  setNum(v, "sensor_pf", FDC2214::frequencyToCapacitancePf(freqHz, FDC_TANK_L_UH, FDC_TANK_C_PF), 3);
  char st[8];
  snprintf(st, sizeof st, "0x%04X", r.capStatus);
  v["status"] = st;
  if (r.capMs && r.capAmp) v["amplitude_warning"] = true;   // DATA_CH0.CH0_ERR_AW on the last good sample

  const resistive_model::Model model = resistanceModel();
  for (int i = 0; i < 2; i++) {
    snprintf(part, sizeof part, "MCP3426 CH%d, Wire 0x%02X", RES_CHANNEL[i] + 1, MCP3426_I2C_ADDRESS);
    v = rawEntry(a, i ? "res_back" : "res_front", i ? "Resistance back" : "Resistance front", part, r.resOk[i],
                 MCP3426::errorName((MCP3426::Error)r.resErr[i]), r.resMs[i], now);
    double ohm = NAN;
    if (r.resMs[i]) {
      v["adc_code"] = r.resCode[i];
      v["volts"] = rnd(r.resV[i], 6);
      v["saturated"] = r.resSat[i];
      resistive_model::Estimate est;
      if (resistive_model::resistanceFromVoltageDiff(r.resV[i], MCP3426_GAIN, model, est)) {
        ohm = est.resistanceOhm;
        v["open"] = est.openCircuit; v["short"] = est.shortCircuit;
      }
    } else { v["adc_code"] = nullptr; v["volts"] = nullptr; }
    setNum(v, "ohm", ohm, 1);
  }
}
static void sendJson(const JsonDocument& d, int code = 200) { String s; serializeJson(d, s); web.send(code, "application/json", s); }
static void sendState() { String s; stateJson(s); web.send(200, "application/json", s); }
static bool bodyJson(JsonDocument& d) {
  const String body = web.arg("plain");
  if (body.length() > 1024) { web.send(400, "text/plain", "body too large"); return false; }
  if (body.length() && deserializeJson(d, body)) { web.send(400, "text/plain", "invalid JSON"); return false; }
  return true;
}
// GET /api/history.csv[?since=<uptime_s>]: the chart history, or only the rows after `since` (the page polls that).
static void historyCsv() {
  const bool all = !web.hasArg("since");
  const uint32_t sinceDs = all ? 0 : (uint32_t)lround(strtod(web.arg("since").c_str(), nullptr) * 10);   // tenths of s
  web.setContentLength(CONTENT_LENGTH_UNKNOWN);
  web.send(200, "text/csv", "");
  web.sendContent(HISTORY_CSV_HEADER);
  String chunk;
  char line[200];
  for (int i = 0; i < histN; i++) {
    const Hist& h = hist[(histHead + i) % HISTORY_LEN];
    if (!all && h.ms / 100 <= sinceDs) continue;
    const int k = uptimeField(line, sizeof line, h.ms);
    csvRow(h, line + k, sizeof line - k);
    chunk += line;
    if (chunk.length() > 1200) { web.sendContent(chunk); chunk = ""; wdtLoopAlive(); }
  }
  if (chunk.length()) web.sendContent(chunk);
  web.sendContent("");
}
static void setupWeb() {
  static const char* cookieHeader[] = {"Cookie"};
  web.collectHeaders(cookieHeader, 1);
  web.on("/", HTTP_GET, []() {
    if (loggedIn()) servePage("/index.html.gz"); else redirect("/login");
  });
  web.on("/login", HTTP_GET, []() {
    if (loggedIn()) redirect("/"); else servePage("/login.html.gz");
  });
  web.on("/login", HTTP_POST, handleLogin);
  web.on("/logout", HTTP_POST, []() {
    if (Session* s = findSession()) s->tok[0] = 0;
    web.sendHeader("Set-Cookie", "ice_sess=; Path=/; HttpOnly; SameSite=Lax; Max-Age=0");
    redirect("/login", 303);
  });
  auto redirectToRoot = []() { redirect("/"); };
  web.on("/generate_204", HTTP_GET, redirectToRoot);
  web.on("/hotspot-detect.html", HTTP_GET, redirectToRoot);
  web.on("/connecttest.txt", HTTP_GET, redirectToRoot);
  web.on("/redirect", HTTP_GET, []() {
    web.sendHeader("Location", "http://www.msftconnecttest.com/");
    web.send(302, "text/plain", "");
  });
  web.on("/api/state", HTTP_GET, []() { if (authed()) sendState(); });
  web.on("/api/raw", HTTP_GET, []() {
    if (!authed()) return;
    JsonDocument d; rawJson(d); sendJson(d);
  });
  web.on("/api/history.csv", HTTP_GET, []() { if (authed()) historyCsv(); });
  web.on("/api/baseline", HTTP_POST, []() {
    if (!authed()) return;
    String err;
    if (captureBaseline(err)) sendState(); else web.send(400, "text/plain", err);
  });
  web.on("/api/params", HTTP_POST, []() {
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    if (!d.is<JsonObject>()) { web.send(400, "text/plain", "JSON object expected"); return; }
    P p = det.params();
    String err;
    if (!parseParams(d.as<JsonObjectConst>(), p, err)) { web.send(400, "text/plain", err); return; }
    det.setParams(p);
    saveConfig();
    sendState();
  });
  web.on("/api/params/defaults", HTTP_POST, []() {
    if (!authed()) return;
    det.setParams(P());
    saveConfig();
    sendState();
  });
  web.on("/api/relay", HTTP_POST, []() {
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    if (!d["enabled"].is<bool>()) { web.send(400, "text/plain", "'enabled' must be true or false"); return; }
    setRelay(d["enabled"].as<bool>());
    sendState();
  });
  web.on("/api/manual", HTTP_POST, []() {      // {"output": "relay"|"heater", "mode": "auto"|"on"|"off"}
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    const char* err = setManual(d["output"] | "", d["mode"] | "");
    if (err) { web.send(err == ERR_NO_RELAY ? 409 : 400, "text/plain", err); return; }
    sendState();
  });
  web.on("/api/restart", HTTP_POST, []() {
    if (!authed()) return;
    Console.println("[web] restart requested from the web page");
    web.send(200, "application/json", "{\"restarting\":true}");
    scheduleReboot("restart from the web page");
  });
  // Status LED (Settings > Device): {"mode": "on"|"auto"|"off", "brightness": "low"|"high"}, either or both. NVS only.
  web.on("/api/led", HTTP_POST, []() {
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    if (!d.is<JsonObject>()) { web.send(400, "text/plain", "JSON object expected"); return; }
    JsonVariantConst mo = d["mode"], br = d["brightness"];
    statusled::Mode m = ledMode;
    bool high = ledHigh;
    if (!mo.isNull() && !(mo.is<const char*>() && statusled::parseMode(mo.as<const char*>(), m))) {
      web.send(400, "text/plain", "'mode' must be on, auto or off"); return;
    }
    if (!br.isNull()) {
      const char* b = br.is<const char*>() ? br.as<const char*>() : "";
      if (!strcmp(b, "low")) high = false;
      else if (!strcmp(b, "high")) high = true;
      else { web.send(400, "text/plain", "'brightness' must be low or high"); return; }
    }
    ledMode = m; ledHigh = high;
    prefs.putUInt("led_mode", (uint32_t)m); prefs.putUInt("led_bri", high ? 1 : 0);
    sendState();
  });
  web.on("/api/led/identify", HTTP_POST, []() {   // rainbow for LED_IDENTIFY_MS, to find this unit among several
    if (!authed()) return;
    led.identify(millis());
    Console.println("[web] identify: status LED shows a rainbow");
    sendState();
  });
  web.on("/api/log", HTTP_POST, []() {
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    if (!d.is<JsonObject>()) { web.send(400, "text/plain", "JSON object expected"); return; }
    DataLog::Config c = logConfig();
    JsonVariantConst en = d["enabled"], in = d["interval_s"], re = d["retention_h"];
    if (!en.isNull()) { if (!en.is<bool>()) { web.send(400, "text/plain", "'enabled' must be true or false"); return; } c.enabled = en.as<bool>(); }
    if (!in.isNull()) { if (!in.is<uint32_t>()) { web.send(400, "text/plain", "'interval_s' must be a whole number"); return; } c.intervalS = in.as<uint32_t>(); }
    if (!re.isNull()) { if (!re.is<uint32_t>()) { web.send(400, "text/plain", "'retention_h' must be a whole number"); return; } c.retentionH = re.as<uint32_t>(); }
    if (!DataLog::validConfig(c)) {
      char m[96];
      snprintf(m, sizeof m, "interval_s must be %lu..%lu, retention_h %lu..%lu",
               (unsigned long)DataLog::kMinIntervalS, (unsigned long)DataLog::kMaxIntervalS,
               (unsigned long)DataLog::kMinRetentionH, (unsigned long)DataLog::kMaxRetentionH);
      web.send(400, "text/plain", m);
      return;
    }
    cfg.logEnabled = c.enabled; cfg.logIntervalS = c.intervalS; cfg.logRetentionH = c.retentionH;
    saveConfig();
    dataLog.setConfig(c);
    sendState();
  });
  web.on("/api/log/clear", HTTP_POST, []() {
    if (!authed()) return;
    dataLog.clear();
    sendState();
  });
  web.on("/api/log.csv", HTTP_GET, []() {
    if (!authed()) return;
    char disp[80];
    snprintf(disp, sizeof disp, "attachment; filename=\"%s-log.csv\"", deviceId);
    web.sendHeader("Content-Disposition", disp);
    web.setContentLength(CONTENT_LENGTH_UNKNOWN);
    web.send(200, "text/csv", "");
    web.sendContent(LOG_CSV_HEADER);
    dataLog.stream([](const char* b, size_t n) { web.sendContent(b, n); wdtLoopAlive(); });   // MBs: minutes
    web.sendContent("");
  });
  // Serial console mirror. GET ?from=<position> returns up to CONSOLE_CHUNK bytes from there ("from" in the reply
  // is moved up if that part was already overwritten, or down to the end after a power cycle); &files=1 adds
  // the saved boots.
  web.on("/api/console", HTTP_GET, []() {
    if (!authed()) return;
    static char b[CONSOLE_CHUNK + 1];
    uint32_t at = (uint32_t)strtoul(web.arg("from").c_str(), nullptr, 10);
    portENTER_CRITICAL(&conMux);
    const size_t n = conRing.read(at, b, CONSOLE_CHUNK);
    const uint32_t total = conRing.total, start = conRing.start();
    portEXIT_CRITICAL(&conMux);
    for (size_t i = 0; i < n; i++) if (!b[i]) b[i] = ' ';
    b[n] = 0;
    JsonDocument d;
    d["start"] = start; d["boot_start"] = conBootStart; d["from"] = at; d["next"] = at + (uint32_t)n;
    d["more"] = at + n < total; d["text"] = (const char*)b;
    consoleJson(d, web.arg("files") == "1");
    sendJson(d);
  });
  web.on("/api/console", HTTP_POST, []() {      // {"save": bool}
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    if (!d["save"].is<bool>()) { web.send(400, "text/plain", "'save' must be true or false"); return; }
    const bool on = d["save"].as<bool>();
    if (on && !conSave) {                       // start with everything since boot that is still in RAM
      char p[40]; conPath(p, sizeof p, bootCount);
      if (!LogFS.exists(p)) { conMarkSaved(conBootStart); conFileFull = false; }
      conNextFlush = millis();
    }
    conSave = on; prefs.putUInt("con_save", on ? 1 : 0);
    JsonDocument r; consoleJson(r, true);
    sendJson(r);
  });
  web.on("/api/console/file", HTTP_GET, []() {  // ?boot=N: one saved boot as a text file
    if (!authed()) return;
    const uint32_t boot = (uint32_t)strtoul(web.arg("boot").c_str(), nullptr, 10);
    char p[40]; conPath(p, sizeof p, boot);
    File f = LogFS.exists(p) ? LogFS.open(p, "r") : File();
    if (!f) { web.send(404, "text/plain", "no saved console for that boot"); return; }
    char disp[96];
    snprintf(disp, sizeof disp, "attachment; filename=\"%s-console-boot%lu.txt\"", deviceId, (unsigned long)boot);
    web.sendHeader("Content-Disposition", disp);
    web.setContentLength(CONTENT_LENGTH_UNKNOWN);
    web.send(200, "text/plain", "");
    char b[512]; size_t n;
    while ((n = f.read((uint8_t*)b, sizeof b)) > 0) { web.sendContent(b, n); wdtLoopAlive(); }
    f.close();
    web.sendContent("");
  });
  web.on("/api/console/clear", HTTP_POST, []() {  // delete all saved boots (the live view is not affected)
    if (!authed()) return;
    uint32_t boots[16], sizes[16];
    const int n = conFiles(boots, sizes, 16);
    char p[40];
    for (int i = 0; i < n; i++) { conPath(p, sizeof p, boots[i]); LogFS.remove(p); }
    portENTER_CRITICAL(&conMux); const uint32_t total = conRing.total; portEXIT_CRITICAL(&conMux);
    conMarkSaved(total); conFileFull = false;
    JsonDocument r; consoleJson(r, true);
    sendJson(r);
  });
  // Join another WiFi (factory network) and/or rename the device on the network (<hostname>.local).
  // {"ssid": "", ...} forgets the network. "pass" may be left out to keep the stored one for the same SSID.
  web.on("/api/wifi", HTTP_POST, []() {
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    if (!d.is<JsonObject>()) { web.send(400, "text/plain", "JSON object expected"); return; }
    JsonVariantConst ss = d["ssid"], pw = d["pass"], hn = d["hostname"];
    char host[33]; snprintf(host, sizeof host, "%s", hostName);
    if (!hn.isNull()) {
      if (!hn.is<const char*>() || strlen(hn.as<const char*>()) > 32) { web.send(400, "text/plain", "'hostname' must be text of at most 32 characters"); return; }
      snprintf(host, sizeof host, "%s", hn.as<const char*>());
      for (char* c = host; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 'a' - 'A';
      if (!validHostname(host)) { web.send(400, "text/plain", "'hostname': letters, digits and '-' only, not starting or ending with '-'"); return; }
    }
    char ssid[33], pass[65];
    snprintf(ssid, sizeof ssid, "%s", staSsid); snprintf(pass, sizeof pass, "%s", staPass);
    if (!pw.isNull() && ss.isNull()) { web.send(400, "text/plain", "'pass' needs 'ssid'"); return; }
    if (!ss.isNull()) {
      if (!ss.is<const char*>() || strlen(ss.as<const char*>()) > 32) { web.send(400, "text/plain", "'ssid' must be text of at most 32 characters"); return; }
      const bool same = !strcmp(ss.as<const char*>(), staSsid);
      snprintf(ssid, sizeof ssid, "%s", ss.as<const char*>());
      if (!ssid[0]) pass[0] = 0;
      else if (!pw.isNull()) {
        const size_t n = pw.is<const char*>() ? strlen(pw.as<const char*>()) : 0;
        if (!pw.is<const char*>() || (n != 0 && (n < 8 || n > 64))) {
          web.send(400, "text/plain", "'pass' must be empty (open network) or 8-64 characters"); return;
        }
        snprintf(pass, sizeof pass, "%s", pw.as<const char*>());
      } else if (!same) { web.send(400, "text/plain", "'pass' is required for a new network (\"\" for an open one)"); return; }
    }
    const bool staChanged = strcmp(ssid, staSsid) || strcmp(pass, staPass), hostChanged = strcmp(host, hostName);
    snprintf(staSsid, sizeof staSsid, "%s", ssid); snprintf(staPass, sizeof staPass, "%s", pass);
    snprintf(hostName, sizeof hostName, "%s", host);
    saveNet();
    if (hostChanged) { WiFi.setHostname(hostName); startMdns(); }   // DHCP name follows at the next (re)connect
    if (staChanged || (!pw.isNull() && ssid[0])) {   // also retry when the same credentials are saved again
      staApplyPending = true; staApplyAt = millis() + STA_APPLY_DELAY_MS;
      staLastReason = 0;
    }
    Console.printf("WiFi settings saved from the web page%s\n", staApplyPending ? ", switching network" : "");
    printNetSummary();
    sendState();
  });
  // Networks in range. Asynchronous: the first calls answer {"running":true}; poll until the list comes.
  web.on("/api/wifi/scan", HTTP_GET, []() {
    if (!authed()) return;
    int16_t n = WiFi.scanComplete();
    if (n == WIFI_SCAN_FAILED) n = WiFi.scanNetworks(true);
    if (n == WIFI_SCAN_RUNNING) { web.send(200, "application/json", "{\"running\":true}"); return; }
    if (n < 0) { web.send(503, "text/plain", "WiFi busy, search again in a few seconds"); return; }
    JsonDocument d;
    d["running"] = false;
    JsonArray arr = d["networks"].to<JsonArray>();
    for (int i = 0; i < n && arr.size() < 30; i++) {          // strongest entry per SSID, hidden ones skipped
      String name = WiFi.SSID(i);
      if (!name.length()) continue;
      bool best = true;
      for (int j = 0; j < n && best; j++)
        if (j != i && WiFi.SSID(j) == name.c_str() && (WiFi.RSSI(j) > WiFi.RSSI(i) || (WiFi.RSSI(j) == WiFi.RSSI(i) && j < i))) best = false;
      if (!best) continue;
      JsonObject o = arr.add<JsonObject>();
      o["ssid"] = name; o["rssi_dbm"] = WiFi.RSSI(i); o["open"] = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    }
    WiFi.scanDelete();
    sendJson(d);
  });
  // The access point has no internet, so without a WiFi network the device never gets NTP time. The
  // page sends the browser's clock; NTP, when available, always wins.
  web.on("/api/time", HTTP_POST, []() {
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    JsonVariantConst ms = d["epoch_ms"];
    if (!ms.is<double>() || ms.as<double>() < 1.7e12 || ms.as<double>() > 4.1e12) {
      web.send(400, "text/plain", "'epoch_ms' must be the current time in ms since 1970");
      return;
    }
    if (clockSource != ClockSource::Ntp) {
      const uint64_t v = (uint64_t)ms.as<double>();
      struct timeval tv;
      tv.tv_sec = (time_t)(v / 1000ULL);
      tv.tv_usec = (suseconds_t)((v % 1000ULL) * 1000ULL);
      if (settimeofday(&tv, nullptr) == 0) clockSource = ClockSource::Manual;
    }
    sendState();
  });
  web.onNotFound([]() { web.send(404, "text/plain", "not found"); });
  web.begin();
  if (SKIP_LOGIN) Console.println("[web] WARNING: SKIP_LOGIN=1, no login required (testing build only)");
}

// ============================================================================ MQTT commands and connection
#if MQTT_ENABLED
static void sendAck(const char* cmdId, const char* result, const char* errCode = nullptr, const char* msg = nullptr, bool withCfg = false) {
  JsonDocument doc;
  beginMessage(doc, "command_ack");
  doc["in_reply_to"] = cmdId;
  JsonObject a = doc["command_ack"].to<JsonObject>();
  a["command_id"] = cmdId; a["result"] = result;
  if (errCode) a["error_code"] = errCode;
  if (msg) a["message"] = msg;
  if (withCfg) a["applied_config_version"] = cfg.version;
  enqueue("command_ack", doc);
}
// Runs inside mqtt.loop(), i.e. in the main loop. Replies are only queued (flushQueue() publishes them later),
// so nothing is published from inside the client's callback.
static void handleCommand(const char* raw, size_t len) {
  JsonDocument d;
  if (deserializeJson(d, raw, len)) return;
  const char* cmdId = d["command"]["command_id"] | "";
  const char* type = d["command"]["command_type"] | "";
  const char* target = d["device_id"] | "";
  if (!*cmdId) return;
  if (strcmp(target, deviceId) != 0) { sendAck(cmdId, "rejected", "E_WRONG_DEVICE"); return; }
  uint64_t expires = d["command"]["expires_ts"] | (uint64_t)0;
  if (expires && timeSynced() && epochMs() > expires) { sendAck(cmdId, "expired"); return; }
  String err;
  if (!strcmp(type, "set_config")) {
    JsonObjectConst c = d["command"]["config"].as<JsonObjectConst>();
    JsonVariantConst wi = c["reporting"]["telemetry_interval_s"];
    float win = wi.isNull() ? 0 : wi.as<float>();
    if (!wi.isNull() && (!wi.is<float>() || win < MIN_WINDOW_S || win > MAX_WINDOW_S)) { sendAck(cmdId, "rejected", "E_BAD_CONFIG", "telemetry_interval_s out of range"); return; }
    P p = det.params();
    JsonVariantConst pv = c["algorithm"]["parameters"];
    if (!pv.isNull() && !parseParams(pv.as<JsonObjectConst>(), p, err)) { sendAck(cmdId, "rejected", "E_BAD_CONFIG", err.c_str()); return; }
    det.setParams(p);
    if (!wi.isNull()) { cfg.windowMs = (uint32_t)(win * 1000); gWindowMs = cfg.windowMs; }
    saveConfig();                                  // one new config_version for the whole command
    sendAck(cmdId, "completed", nullptr, nullptr, true);
  } else if (!strcmp(type, "capture_baseline")) {
    if (captureBaseline(err)) sendAck(cmdId, "completed"); else sendAck(cmdId, "rejected", "E_NOT_READY", err.c_str());
  } else if (!strcmp(type, "set_output")) {
    JsonVariantConst en = d["command"]["params"]["enabled"];
    if (strcmp(d["command"]["params"]["output"] | "", "relay") || !en.is<bool>()) { sendAck(cmdId, "rejected", "E_BAD_PARAMS", "need params.output=relay and params.enabled=true|false"); return; }
    setRelay(en.as<bool>());
    sendAck(cmdId, "completed");
  } else if (!strcmp(type, "get_status")) {
    sendStatus(); sendAck(cmdId, "completed");
  } else if (!strcmp(type, "reboot")) {
    sendAck(cmdId, "accepted");
    scheduleReboot("MQTT reboot command");
  } else {
    sendAck(cmdId, "unsupported", "E_UNSUPPORTED");
  }
}
static void onMqttMessage(char*, byte* payload, unsigned int len) { handleCommand((const char*)payload, len); }
static void connectMqtt() {
  String online = topicFor("online");
  const char* user = strlen(MQTT_USER) ? MQTT_USER : nullptr;
  const char* pass = strlen(MQTT_USER) ? MQTT_PASS : nullptr;
  if (!mqtt.connect(deviceId, user, pass, online.c_str(), 1, true, "0")) return;
  reconnects++;
  mqtt.publish(online.c_str(), "1", true);
  mqtt.subscribe(topicFor("cmd").c_str(), 1);
  if (!bootEventSent) {
    JsonDocument doc;
    beginMessage(doc, "event");
    addFirmware(doc);
    JsonObject e = doc["event"].to<JsonObject>();
    e["event_type"] = "boot"; e["severity"] = "info"; e["state"] = "instant"; e["message"] = "device booted";
    e["details"]["reset_reason"] = resetReasonStr();
    if (lastRestart[0]) e["details"]["restart_note"] = (const char*)lastRestart;
    enqueue("event", doc);
    bootEventSent = true;
  }
  nextStatusMs = millis();
}
static void mqttBegin() {
  #ifdef MQTT_USE_TLS
  netClient.setCACert(MQTT_CA_CERT);
  netClient.setTimeout(8);              // s, TCP connect (default 30)  } a connect blocks loop(): keep it well
  netClient.setHandshakeTimeout(8);     // s, TLS handshake (default 120) } under WDT_TIMEOUT_S
  #endif
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(MQTT_BUFFER_BYTES);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(5);
  nextStatusMs = millis() + STATUS_INTERVAL_S * 1000UL;
}
// Every loop pass: (re)connect while the station is up, receive commands, periodic status, send the queue.
static void mqttService(uint32_t now) {
  static uint32_t lastTry = (uint32_t)-5000;
  if (WiFi.status() == WL_CONNECTED) {
    if (mqtt.connected()) mqtt.loop();
    else if (now - lastTry > 5000) { lastTry = now; connectMqtt(); }
  }
  if ((int32_t)(now - nextStatusMs) >= 0) { sendStatus(); nextStatusMs = now + STATUS_INTERVAL_S * 1000UL; }
  flushQueue();
}
#else
static void mqttBegin() {}
static void mqttService(uint32_t) {}
#endif

// ============================================================================ WiFi station
static void serviceNetwork(uint32_t now) {
  static bool staUp = false;
  static uint8_t apClients = 0;
  updateUniqueName();                               // follows the station IP
  const uint8_t nowClients = WiFi.softAPgetStationNum();
  if (nowClients != apClients) {
    Console.printf("WiFi: %u device(s) connected to the access point \"%s\"\n", nowClients, apSsid);
    apClients = nowClients;
  }
  if (staApplyPending && (int32_t)(now - staApplyAt) >= 0) { staApplyPending = false; staStart(); }
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != staUp) {
    staUp = up;
    if (up && !staSsid[0]) {
      // stale link while the station is being switched off: nothing to report
    } else if (up) {
      staTries = 0; staLastReason = 0;
      Console.printf("WiFi: joined \"%s\": http://%s.local or http://%s, RSSI %d dBm, channel %u "
                    "(the access point follows this channel)\n", staSsid, hostName,
                    WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
    } else if (staSsid[0]) Console.printf("WiFi: lost \"%s\", reconnecting\n", staSsid);
    else Console.println("WiFi: left the network");
  }
  // Reconnects are ours only (WiFi.setAutoReconnect(false)): every attempt scans all channels and briefly
  // disturbs the access point, so they are spaced out, and never started while a page-triggered scan runs.
  if (staSsid[0] && !up) {
    const uint32_t every = staTries < STA_FAST_TRIES ? STA_RETRY_FAST_MS : STA_RETRY_SLOW_MS;
    if (now - staLastTry > every && WiFi.scanComplete() != WIFI_SCAN_RUNNING) {
      staLastTry = now;
      if (staTries < 255) staTries++;
      Console.printf("WiFi: not connected to \"%s\" (%s), retrying\n", staSsid, staStatusText());
      WiFi.disconnect(); WiFi.begin(staSsid, staPass);
    }
  }
}

// ============================================================================ arduino entry points
void setup() {
  consoleBegin();
  Console.begin(115200);
  ledWrite(statusled::booting(LED_LEVEL_LOW));   // dim white until loop() runs: the firmware is starting
  delay(200);

  if (PIN_RELAY >= 0) {
    pinMode(PIN_RELAY, OUTPUT);
    digitalWrite(PIN_RELAY, !RELAY_ACTIVE_LEVEL);
  }
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, !HEATER_ACTIVE_LEVEL);
  sensorMux = xSemaphoreCreateMutex();

  prefs.begin("ice", false);
  loadSettings();
  conSave = prefs.getUInt("con_save", 0) == 1;
  const uint32_t lm = prefs.getUInt("led_mode", 0);
  ledMode = lm <= 2 ? (statusled::Mode)lm : statusled::Mode::On;
  ledHigh = prefs.getUInt("led_bri", 0) == 1;
  bootCount = prefs.getUInt("boot", 0) + 1;
  prefs.putUInt("boot", bootCount);
  snprintf(deviceId, sizeof deviceId, "esp32-%012llx", (unsigned long long)ESP.getEfuseMac());
  readChipTemp(millis());
  Console.printf("\n%s fw %s boot #%lu, chip %.1f C\n", deviceId, FW_VERSION, (unsigned long)bootCount, chipTempC);
  if (!strcmp(UI_PASS, "change-me-now")) Console.println("WARNING: default UI password, change it in secrets.h");
  restartReport();

  dropOversizedFs("spiffs");
  dropOversizedFs(LOG_PARTITION_LABEL);
  const bool webFs = LittleFS.begin(true);
  webPageOk = webFs && LittleFS.exists("/index.html.gz");
  if (!webFs) Console.println("WARNING: web filesystem mount failed, no web page");
  else if (!webPageOk) Console.println("WARNING: web page not uploaded, run: pio run -t uploadfs");
  logFsMounted = LogFS.begin(true, LOG_MOUNT_PATH, 5, LOG_PARTITION_LABEL);
  logReady = logFsMounted && dataLog.begin(logConfig());
  if (!logFsMounted)
    Console.println("WARNING: log filesystem mount failed (partition \"" LOG_PARTITION_LABEL "\" missing?), no data log");
  else if (!logReady)
    Console.println("WARNING: data log directory not usable, no data log");
  else
    Console.printf("Data log ready: %lu records, %lu bytes, %s every %lu s, keep %lu h; flash %lu/%lu bytes used\n",
                   (unsigned long)dataLog.records(), (unsigned long)dataLog.bytes(), cfg.logEnabled ? "on" : "off",
                   (unsigned long)cfg.logIntervalS, (unsigned long)cfg.logRetentionH,
                   (unsigned long)LogFS.usedBytes(), (unsigned long)LogFS.totalBytes());

  loadNet();
  WiFi.persistent(false);              // credentials live in our NVS keys only, not in the WiFi driver's
  WiFi.setHostname(hostName);          // DHCP name on the factory network; must be set before WiFi.mode()
  WiFi.mode(WIFI_AP_STA);
  snprintf(apSsid, sizeof apSsid, "%s%s", AP_SSID_PREFIX, deviceId + strlen(deviceId) - 4);
  WiFi.softAP(apSsid, AP_PASS);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    const uint8_t reason = info.wifi_sta_disconnected.reason;
    if (reason != 8) staLastReason = reason;   // 8 = ASSOC_LEAVE: our own WiFi.disconnect(), not a failure
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  if (!dnsServer.start(53, "*", IPAddress(192, 168, 4, 1)))
    Console.println("WARNING: DNS responder failed to start");
  sntp_set_time_sync_notification_cb([](struct timeval*) { clockSource = ClockSource::Ntp; });
  configTime(0, 0, "pool.ntp.org", "time.google.com");   // syncs whenever a network with internet is joined
  WiFi.setAutoReconnect(false);        // serviceNetwork() retries with its own spacing
  if (staSsid[0]) WiFi.begin(staSsid, staPass);
  staLastTry = millis();
  startMdns();
  printNetSummary();
  mqttBegin();
  setupWeb();

  winQueue = xQueueCreate(WIN_QUEUE_LEN, sizeof(RawWindow));
  resetWindow();
  wdtArm();                            // after the slow boot steps (a first LittleFS format takes a while)
#ifdef ICE_HOST_TEST
  initSensors();
#else
  xTaskCreatePinnedToCore(sensorTask, "sensor", SENSOR_TASK_STACK_BYTES, nullptr, 3, nullptr, 1);
#endif
  if (PIN_STATUS_LED >= 0)
    Console.printf("Status LED on GPIO%d: %s, %s brightness\n", PIN_STATUS_LED,
                   ledMode == statusled::Mode::On ? "on" : ledMode == statusled::Mode::AutoOff ? "auto-off" : "off",
                   ledHigh ? "high" : "low");
  led.begin(millis());                 // lamp test (red, green, blue), then the status
}

void loop() {
  wdtLoopAlive();
  const uint32_t now = millis();
  if (manualEnded(relayMan, now)) { relayApply(); Console.println("[out] manual relay test ended: relay automatic"); }
  heapCheck(now);
  loopStep(STEP_CHIP_TEMP); readChipTemp(now);
  loopStep(STEP_CONSOLE);   consoleService(now);
  loopStep(STEP_DNS);       dnsServer.processNextRequest();
  loopStep(STEP_WEB);       web.handleClient();
  loopStep(STEP_NETWORK);   serviceNetwork(now);
  loopStep(STEP_WINDOWS);
  RawWindow w;
  while (xQueueReceive(winQueue, &w, 0) == pdTRUE) processWindow(w);
  loopStep(STEP_MQTT);      mqttService(now);
  loopStep(STEP_LED);       ledService(millis());
  loopStep(STEP_PASS);
  if (rebootAt && (int32_t)(millis() - rebootAt) >= 0) ESP.restart();
  delay(2);
}
