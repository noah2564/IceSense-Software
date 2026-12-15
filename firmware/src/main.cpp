// ICE-SENSE node, edge-first.
//
//   sensor task (core 1): read LM75A on Wire, FDC2214 + LM75A on Wire1 and the
//                         auto-ranging resistance board (ADC + 3 range pins) -> aggregate one window;
//                         two heater thermostats (main PCB, capacitive PCB), each on its own LM75A
//   main loop           : web server, optional MQTT, detection (icedetect), relay, history, raw-capture files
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
#include "rawcapture.h"
#include "resrange.h"
#include "secrets.h"
#include "serverlink.h"
#include "statusled.h"
#ifndef SKIP_LOGIN          // testing switch, set in secrets.h (see secrets.h.example); off unless defined there
#define SKIP_LOGIN 0
#endif
#ifndef SERVER_URL          // data-server defaults from secrets.h (optional); the page's saved settings win
#define SERVER_URL ""
#endif
#ifndef SERVER_TOKEN
#define SERVER_TOKEN ""
#endif
#ifndef SERVER_UPLOAD_ON
#define SERVER_UPLOAD_ON 0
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
#if SERVER_UPLOAD_ENABLED
  #include <HTTPClient.h>
  #include <WiFiClientSecure.h>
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
static FDC2214 fdc2214(Wire1, FDC2214_I2C_ADDRESS, PIN_FDC2214_SD);
// Resistive board (lib/resrange): Signal pin LOW = that pull-up on. Only setup() (before the sensor task) and the
// sensor task touch the pins and resRange.
static const int RES_SIGNAL_PIN[3] = {PIN_RES_SIGNAL_10K, PIN_RES_SIGNAL_100K, PIN_RES_SIGNAL_1M};
static const bool RES_WIRED = PIN_RES_ADC >= 0 && PIN_RES_SIGNAL_10K >= 0 && PIN_RES_SIGNAL_100K >= 0 && PIN_RES_SIGNAL_1M >= 0;
static const resrange::Config RES_CFG{RES_VDD_V, RES_OFFSET_V, RES_SERIES_OHM, RES_PULLUP_OHMS, 3,
                                      RES_OPEN_V, RES_SHORT_V};
static uint8_t resRange = 2;           // range chosen by the last measurement
static uint8_t resPin = 3;             // pull-up switched on right now (3 = none)
static bool resChosenYet = false;      // a measurement has chosen a range (the first choice is no switch)
static uint32_t resSwitches = 0;       // changes of the chosen range between measurements since boot (raw tab)
static const char* const RES_RANGE_KEY[3] = {"10k", "100k", "1m"};
// Diagnostics hold test (POST /api/res/hold): pull-up `range` (0..2, -1 = off) stays on until untilMs.
// Written by the web handler, read by the sensor task, both under sensorMux.
struct ResTest { int8_t range; uint32_t untilMs; };
static ResTest resTest{-1, 0};
static uint32_t resOnMs = 0;           // how long the sensor was powered in the last measurement (raw tab)
struct ResHeld { bool valid; uint32_t ms; double log10; bool open, shortCircuit; };
static ResHeld resHeld{};              // last good measurement, reused by windows without a new one
enum ResErr : uint8_t { RES_OK, RES_NOT_WIRED, RES_NO_FIT };
static const char* resErrName(uint8_t e) {
  return e == RES_NOT_WIRED ? "not configured (PIN_RES_* = -1 in config.h)"
       : e == RES_NO_FIT ? "no usable reading (chosen range at a rail)" : "ok";
}

// Manual output test from the web page: 0 = automatic, 1 = forced on, -1 = forced off.
// RAM only, never saved; ends by itself after MANUAL_OUTPUT_MS.
struct ManualOut { int8_t mode; uint32_t untilMs; };   // globals start zeroed
static ManualOut relayMan;
static bool manualEnded(ManualOut& m, uint32_t now) {   // true once, when a forced state runs out
  if (!m.mode || (int32_t)(now - m.untilMs) < 0) return false;
  m.mode = 0;
  return true;
}
static uint32_t manualLeftS(const ManualOut& m, uint32_t now) {
  const int32_t left = (int32_t)(m.untilMs - now);
  return m.mode && left > 0 ? (uint32_t)left / 1000 : 0;
}

// Heaters, one per PCB (config.h), each a thermostat on its own PCB's LM75A. Index = LM75A index in sensorTick():
// 0 main PCB (Wire, temp_c; data heater_on), 1 capacitive PCB (Wire1, cap_temp_c; data cap_heater_on).
// They run in the sensor task, next to their temperature readings, so a long web request in the main loop cannot
// hold an output in one state. heat[] and heaterMan[] are shared with the web handlers under sensorMux.
// pin -1 = not fitted: never written, refused by the output test, empty data column.
enum { HEAT_MAIN = 0, HEAT_CAP = 1, HEATERS = 2 };
struct HeaterDef {
  const char* key;        // /api/state object, /api/manual "output", console
  const char* name;       // console
  const char* notFitted;  // /api/manual reply (409)
  const char* pinName;    // config.h macro
  int pin;
  uint8_t activeLevel;
  bool enabled;
  float onBelowC, offAboveC, hardMaxC;
  float powerW;           // while on; energy = on-time x power
};
static_assert(PIN_HEATER_MAIN < 0 || HEATER_MAIN_POWER_W > 0,
              "the main PCB heater is fitted: set HEATER_MAIN_POWER_W in config.h (W while on)");
static_assert(PIN_HEATER_CAP < 0 || HEATER_CAP_POWER_W > 0,
              "the capacitive PCB heater is fitted: set HEATER_CAP_POWER_W in config.h (W while on)");
static const HeaterDef HEATER_DEF[HEATERS] = {
    {"heater", "main PCB heater", "no main PCB heater on this board (PIN_HEATER_MAIN in config.h)", "PIN_HEATER_MAIN",
     PIN_HEATER_MAIN,
     HEATER_MAIN_ACTIVE_LEVEL, HEATER_MAIN_ENABLED != 0, HEATER_MAIN_ON_BELOW_C, HEATER_MAIN_OFF_ABOVE_C,
     HEATER_MAIN_HARD_MAX_C, HEATER_MAIN_POWER_W},
    {"cap_heater", "capacitive PCB heater", "no capacitive PCB heater on this board (PIN_HEATER_CAP in config.h)",
     "PIN_HEATER_CAP", PIN_HEATER_CAP, HEATER_CAP_ACTIVE_LEVEL, HEATER_CAP_ENABLED != 0, HEATER_CAP_ON_BELOW_C, HEATER_CAP_OFF_ABOVE_C,
     HEATER_CAP_HARD_MAX_C, HEATER_CAP_POWER_W}};
static HeaterConfig heaterCfg(const HeaterDef& d) {
  return {d.enabled && d.pin >= 0, d.onBelowC, d.offAboveC, d.hardMaxC,
          HEATER_MIN_ON_MS, HEATER_MIN_OFF_MS, HEATER_MAX_ON_MS, HEATER_COOLDOWN_MS};
}
static HeaterThermostat heater[HEATERS] = {HeaterThermostat(heaterCfg(HEATER_DEF[HEAT_MAIN])),
                                           HeaterThermostat(heaterCfg(HEATER_DEF[HEAT_CAP]))};
// onMs = total on-time since boot (energy = onMs x heater power): the pin only changes inside heaterApply(), which
// adds the time since its previous call while the pin was on, so it is exact to the millisecond. uint32 like millis():
// it cannot wrap before the uptime does.
struct HeaterNow { float tempC = NAN; uint32_t tempMs = 0, onMs = 0, appliedMs = 0; bool tempSeen = false, on = false; };
static HeaterNow heat[HEATERS];   // tempC/tempMs = last good reading of its LM75A; on = the pin as driven
static ManualOut heaterMan[HEATERS];
static bool heaterFitted(int i) { return HEATER_DEF[i].pin >= 0; }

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
static bool logReady = false, logBootPending = true, logFsMounted = false;
// Manual = set from the technician's browser, Server = from a data-server reply (only while nothing else set it)
enum class ClockSource : uint8_t { None, Manual, Ntp, Server };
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

struct ResWindow {          // the resistive channel over a window
  RStats l;                 // log10(ohm) of the usable samples (open / short count at their limit)
  uint32_t failures;        // samples without a usable reading
  uint32_t openN, shortN;   // samples at the open / short limit
  float volts;              // last sample: ADC volts, NAN if none
  uint8_t range;            // pull-up in use at the end of the window
  double ohm, log10;        // NAN without usable samples (set in sensorTick)
  bool open, shortCircuit;  // more than half of the usable samples at that limit
  bool held;                // no measurement in this window: values are the last one's (RES_HOLD_MS)
  float scanLog10[3];       // mean log10 ohm of each range's scan reading (chart lines), NAN = none usable
};
struct RawWindow {          // sensor task -> main loop
  uint64_t startStamp, endStamp;
  uint32_t durationMs;
  bool fdcFault;
  RStats cap, temp;
  ResWindow res;
};

static Stats stCap, stResL, stTemp, stScanL[3];   // stScanL: log10 ohm of each range's scan reading
static uint32_t windowStartMs = 0, windowResFailures = 0, windowResOpen = 0, windowResShort = 0;
static float windowResVolts = NAN;
static bool windowFdcFault = false;
static uint64_t windowStartStamp = 0;
static float rollCap[ROLL_LEN];   // latest raw capacitance codes, for capturing the baseline
static int rollN = 0, rollPos = 0;
static SemaphoreHandle_t sensorMux;   // rollCap, rawNow, heat[], heaterMan[]: sensor task <-> main loop
// Latest single sample of every sensor, not averaged, for the page's "Raw readings" tab (GET /api/raw).
// Written by the sensor task under sensorMux. t*: index 0 = main-PCB LM75A, 1 = sensor-board LM75A.
struct RawNow {
  uint32_t samples;                                   // sensorTick() calls since boot
  // *Ms = millis() of the last GOOD reading (0 = none yet); *Ok / *Err describe the latest attempt.
  uint32_t capMs; bool capOk, capAmp; uint8_t capErr; uint32_t capCode; uint16_t capStatus;
  uint32_t resMs; bool resOk, resOpen, resShort; uint8_t resErr, resRange; float resV; double resOhm, resScanOhm[3];
  int8_t testRange; uint32_t testUntilMs; float testV;   // hold test: pull-up held on (-1 = none), its latest reading
  uint32_t tMs[2]; bool tOk[2]; float tC[2];
};
static RawNow rawNow{};
static QueueHandle_t winQueue;
static volatile uint32_t winDropped = 0;

// One detection window: a row of the chart history and of the data log (CSV_ROW_HEADER). trig = serverlink::TRIG_*
// (boot / change / periodic, for the data-server upload). heater / capHeater / relay: the outputs as driven at the
// end of the window, 0 off, 1 on, -1 not fitted (empty field). heaterOnMs / capHeaterOnMs: total on-time since boot
// at the end of the window (HeaterNow.onMs; UINT32_MAX = not fitted).
struct Hist {
  uint32_t ms; uint8_t state, defrost; int8_t heater, capHeater, relay; uint8_t trig;
  float thick, cap, counts, resl, temp, chipTemp, capTemp;
  uint32_t heaterOnMs, capHeaterOnMs;
  int16_t scan[3];   // each range's log10 ohm x 1000, HIST_NO_SCAN = none (history CSV and live upload)
  int8_t range;      // pull-up range behind resl (index into RES_PULLUP_OHMS), -1 = none (live upload)
};
static const uint32_t ON_MS_NONE = UINT32_MAX;
static const int16_t HIST_NO_SCAN = INT16_MIN;
static int16_t histScan(float log10) { return isnan(log10) ? HIST_NO_SCAN : (int16_t)lroundf(log10 * 1000.0f); }
static Hist hist[HISTORY_LEN];
static int histN = 0, histHead = 0;
static uint32_t histSeq = 0;          // windows pushed since boot = sequence number of the next one
static SemaphoreHandle_t histMux;     // hist: loop() writes, the upload task copies (loop() reads it without the lock)

struct Last {
  bool valid = false;
  State state = State::Unknown;
  double thick = 0, cap = NAN, resl = NAN, temp = NAN, counts = NAN;
  bool defrost = false, relayOn = false;
  int8_t resRange = -1;   // pull-up range behind resl (index into RES_PULLUP_OHMS), -1 = no resistance value
  uint32_t sinceMs = 0;
} last;
static bool tempFaultActive = false, resFaultActive = false, fdcFaultActive = false;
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
                          STEP_MQTT, STEP_LED, STEP_RAW, STEP_COUNT };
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
  return clockSource == ClockSource::Manual ? "manual" : clockSource == ClockSource::Server ? "server" : "ntp";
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
                                                       "web request", "WiFi", "sensor windows", "MQTT", "status LED",
                                                       "raw capture"};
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
  // "win_ms", not the old "winms": every settings save stored the former 2 s default there (ignored since 2026-12-15).
  cfg.windowMs = prefs.getUInt("win_ms", DEFAULT_WINDOW_S * 1000UL);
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
  prefs.putUInt("win_ms", cfg.windowMs);
  prefs.putUInt("relayen", cfg.relayEnabled ? 1 : 0);
  prefs.putUInt("log_en", cfg.logEnabled ? 1 : 0);
  prefs.putUInt("log_int", cfg.logIntervalS);
  prefs.putUInt("log_ret_h", cfg.logRetentionH);
  prefs.putFloat("capbase", isnan(cfg.capBase) ? 0.0f : cfg.capBase);   // 0 = not captured
  const P& p = det.params();
  for (int i = 0; i < NPARAMS; i++) prefs.putFloat(PARAMS[i].key, (float)paramGet(p, PARAMS[i]));
}

// ---- resistive board: range pins, ADC, one sample
// All Signal pins HIGH (every pull-up off), then the range pins as outputs. Called first in setup(): until then the
// Signal inputs float, read LOW on the board and all three pull-ups are on.
static void resPinsInit() {
  if (!RES_WIRED) return;
  for (int pin : RES_SIGNAL_PIN) { digitalWrite(pin, HIGH); pinMode(pin, OUTPUT); digitalWrite(pin, HIGH); }
  analogSetPinAttenuation(PIN_RES_ADC, ADC_11db);   // 0..~3.1 V
}
static void resOff() { for (int pin : RES_SIGNAL_PIN) digitalWrite(pin, HIGH); resPin = 3; }
// Never two pull-ups on at once: the others off first.
static void resSelect(uint8_t range) {
  for (uint8_t i = 0; i < 3; i++) if (i != range) digitalWrite(RES_SIGNAL_PIN[i], HIGH);
  digitalWrite(RES_SIGNAL_PIN[range], LOW);
  resPin = range;
}
static void resInitLine() {
  if (!RES_WIRED) { Console.println("Resistance board (10k/100k/1M) failed: " "not configured (PIN_RES_* = -1 in config.h)"); return; }
  if (!resrange::configOk(RES_CFG)) Console.println("Resistance board: WARNING RES_PULLUP_OHMS/RES_OPEN_V/RES_SHORT_V in config.h are not usable");
  Console.printf("Resistance board (10k/100k/1M, ADC GPIO%d, Signal GPIO%d/%d/%d) ok: %.0f ohm .. %.1f Mohm\n",
                 PIN_RES_ADC, PIN_RES_SIGNAL_10K, PIN_RES_SIGNAL_100K, PIN_RES_SIGNAL_1M,
                 resrange::lowestOhm(RES_CFG), resrange::highestOhm(RES_CFG) / 1e6);
}
static float resReadVolts() {
  uint32_t mv = 0;
  for (int i = 0; i < RES_ADC_READS; i++) mv += analogReadMilliVolts(PIN_RES_ADC);
  return mv / 1000.0f / RES_ADC_READS;
}
// One resistance measurement (the sensor is powered only during it: corrosion, see config.h):
// 1. scan: every pull-up in turn (10k, 100k, 1M): on, settle, read -> scanV[] (kept for the chart);
// 2. the range whose reading is closest to Vcc/2 (resrange::bestRange) is read RES_FINAL_READS more times
//    (re-selected and settled first unless it is still on) and averaged -> volts;
// 3. every pull-up off.
static resrange::Reading resSample(float& volts, float scanV[3], ResErr& err) {
  resrange::Reading r{NAN, false, false, false};
  volts = NAN;
  for (int i = 0; i < 3; i++) scanV[i] = NAN;
  if (!RES_WIRED) { err = RES_NOT_WIRED; return r; }
  const uint32_t start = millis();
  double v[3];
  for (uint8_t i = 0; i < 3; i++) {
    resSelect(i);
    if (RES_SETTLE_MS) delay(RES_SETTLE_MS);
    v[i] = scanV[i] = resReadVolts();
  }
  const uint8_t best = resrange::bestRange(v, RES_CFG);
  if (best < 3) {   // compare with the previous measurement's choice, not with the pin the scan left on
    if (resChosenYet && best != resRange) resSwitches++;
    resRange = best;
    resChosenYet = true;
  }
  if (resPin != resRange) {   // the 1M pull-up (last in the scan) is still on and settled
    resSelect(resRange);
    if (RES_SETTLE_MS) delay(RES_SETTLE_MS);
  }
  float sum = 0;
  for (int i = 0; i < RES_FINAL_READS; i++) sum += resReadVolts();
  volts = sum / RES_FINAL_READS;
  resOff();
  resOnMs = millis() - start;
  r = resrange::convert(volts, resRange, RES_CFG);
  err = r.valid ? RES_OK : RES_NO_FIT;
  return r;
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
  resInitLine();
  const FDC2214::Config fdcConfig{FDC2214_RCOUNT_CH0, FDC2214_SETTLECOUNT_CH0, FDC2214_CLOCK_DIVIDERS_CH0,
                                  FDC2214_DRIVE_CURRENT_CH0, FDC2214_CONFIG_CH0, FDC2214_MUX_CONFIG_CH0,
                                  FDC2214_ERROR_CONFIG};
  FDC2214::Error fdcError;
  initLine("Capacitance sensor", "FDC2214", "Wire1", FDC2214_I2C_ADDRESS,
           fdc2214.begin(fdcConfig, fdcError) ? nullptr : FDC2214::errorName(fdcError));
}

static double capacitiveDeltaPct(double baselineCode, double windowCode) {
  if (!(baselineCode > 0) || !(windowCode > 0) || !isfinite(baselineCode) || !isfinite(windowCode)) return NAN;
  const double ratio = baselineCode / windowCode;
  return (ratio * ratio - 1.0) * 100.0;
}

static void resetWindow() {
  stCap.reset(); stResL.reset(); stTemp.reset();
  for (Stats& st : stScanL) st.reset();
  windowResFailures = windowResOpen = windowResShort = 0;
  windowResVolts = NAN;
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

// Drives heater i from the last reading of its own LM75A. Caller holds sensorMux and takes `now` after locking, so
// heat[i].tempMs is never newer than now. Returns true once, when a manual test of that heater runs out.
static bool heaterApply(int i, uint32_t now) {
  const HeaterDef& d = HEATER_DEF[i];
  HeaterNow& h = heat[i];
  const bool valid = h.tempSeen && now - h.tempMs <= HEATER_SENSOR_TIMEOUT_MS;
  bool on = heater[i].update(now, valid, valid ? h.tempC : NAN);   // keeps running during a manual test
  const bool ended = manualEnded(heaterMan[i], now);
  if (heaterMan[i].mode) on = heaterMan[i].mode > 0 && valid && h.tempC < d.hardMaxC;
  if (HEATER_FORCE_OFF) on = false;                                  // config.h: heaters held off for now
  if (d.pin < 0) { h.on = false; return ended; }                  // not fitted: never touch a pin
  if (h.on) h.onMs += now - h.appliedMs;                           // on since the previous call
  h.appliedMs = now;
  h.on = on;
  digitalWrite(d.pin, on ? d.activeLevel : !d.activeLevel);
  return ended;
}

// ---- raw data capture, sensor side (lib/rawcapture, schema/rawcapture-format.md). While a capture runs, the single
// readings of every (SAMPLE_RATE_HZ / rate)-th tick go into the block being filled; a full block goes to rawQueue and
// loop() writes it to flash (rawService()), so a slow flash write never holds up the heater. rawRun, rawOut and
// rawEnc are under sensorMux: the sensor task adds samples, loop() starts, stops and flushes.
static_assert(SAMPLE_RATE_HZ % 10 == 0, "raw capture rates 1, 2, 5 and 10 Hz must divide SAMPLE_RATE_HZ");
struct RawRun {
  bool on; uint8_t rate, div, tick;
  uint32_t session, seq;               // seq = number of the block being filled
  uint32_t samples, lostSamples;       // this session: samples taken; samples lost because rawQueue was full
};
static RawRun rawRun = {};
struct RawMsg { uint16_t len; uint8_t rec[rawcapture::blockRecordMax(RAW_BLOCK_SAMPLES)]; };
static RawMsg rawOut;                  // the block being filled
static rawcapture::BlockEncoder rawEnc(rawOut.rec, sizeof rawOut.rec, RAW_BLOCK_SAMPLES);
static QueueHandle_t rawQueue = nullptr;   // full blocks -> loop(); created at the first start
// Closes the block being filled and queues it. Caller holds sensorMux. A block that does not fit into the queue
// (loop() blocked for minutes) is lost and its seq number is used again, so the blocks on flash have no gaps.
static void rawQueueBlock() {
  rawOut.len = (uint16_t)rawEnc.finish();
  if (!rawOut.len) return;
  if (rawQueue && xQueueSend(rawQueue, &rawOut, 0) == pdTRUE) rawRun.seq++;
  else rawRun.lostSamples += rawEnc.count();
}
static int16_t clamp16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
// This tick's readings into the block. Caller holds sensorMux; rawNow and heat[] are already updated.
// F_HEATER = either heater driven (the format has one heater bit; both disturb the readings).
// Resistance (measured only every RES_MEASURE_INTERVAL_MS, so like the temperatures: the latest reading, ok = latest
// attempt ok): res0 = ADC mV of the chosen range (mean of the final reads, before RES_OFFSET_V), res1 = that range's
// index into RES_PULLUP_OHMS; F_RES_SAT = open or short.
static void rawSample(uint32_t now, bool capOk, bool capAmp, uint32_t capCode) {
  using namespace rawcapture;
  if (!rawEnc.open()) {
    BlockHead h;
    h.session = rawRun.session; h.seq = rawRun.seq; h.boot = bootCount; h.uptimeMs = now;
    h.utcMs = timeSynced() ? epochMs() : 0; h.periodMs = (uint16_t)(1000 / rawRun.rate); h.n = 0;
    rawEnc.begin(h);
  }
  Sample x;   // temperatures: the latest LM75A readings (every TEMP_READ_INTERVAL_MS), ok = latest attempt ok
  const bool resOk = rawNow.resOk && !isnan(rawNow.resV);
  x.flags = (uint8_t)((capOk ? F_CAP_OK : 0) | (capOk && capAmp ? F_CAP_AMP : 0) | (resOk ? F_RES0_OK | F_RES1_OK : 0) |
                      (rawNow.tOk[0] ? F_T0_OK : 0) | (rawNow.tOk[1] ? F_T1_OK : 0) |
                      (heat[0].on || heat[1].on ? F_HEATER : 0) | (resOk && (rawNow.resOpen || rawNow.resShort) ? F_RES_SAT : 0));
  x.cap = capCode;
  x.res0 = resOk ? clamp16(lroundf(rawNow.resV * 1000.0f)) : 0; x.res1 = resOk ? rawNow.resRange : 0;
  x.t0 = tempQ8(rawNow.tC[0]); x.t1 = tempQ8(rawNow.tC[1]);
  if (rawEnc.add(x)) rawRun.samples++;
  if (rawEnc.full()) rawQueueBlock();
}

// One sample of every sensor, then the heaters; closes the window when its time is up.
// Called by the sensor task (or by the host test).
static void sensorTick() {
  uint32_t capCode = 0;
  FDC2214::Error fdcError;
  const bool capOk = fdc2214.readCode(FDC2214_CONVERSION_TIMEOUT_MS, capCode, fdcError);
  const bool capAmp = capOk && fdc2214.lastAmplitudeWarning();
  if (capOk) { stCap.add(capCode); if (capAmp) reportFdcAmplitudeWarning(); }
  else { windowFdcFault = true; reportFdcFailure(fdcError); }

  // Hold test from the Diagnostics tab: one pull-up stays on and is read every tick, normal readings pause.
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  if (resTest.range >= 0 && (int32_t)(millis() - resTest.untilMs) >= 0) resTest.range = -1;
  const int8_t testRange = RES_WIRED ? resTest.range : -1;
  const uint32_t testUntilMs = resTest.untilMs;
  xSemaphoreGive(sensorMux);
  static int8_t testWas = -1;
  float testV = NAN;
  if (testRange >= 0) {
    if (resPin != (uint8_t)testRange) { resSelect(testRange); if (RES_SETTLE_MS) delay(RES_SETTLE_MS); }
    testV = resReadVolts();
  } else if (testWas >= 0) {
    resOff();
    Console.println("[res] pull-up hold test ended: sensor unpowered, normal readings again");
  }
  testWas = testRange;

  // Resistance only every RES_MEASURE_INTERVAL_MS: the sensor is powered just for that measurement.
  static uint32_t lastResMs = 0;
  static bool resYet = false;
  const bool resDue = testRange < 0 && (!resYet || millis() - lastResMs >= RES_MEASURE_INTERVAL_MS);
  float resV = NAN, scanV[3] = {NAN, NAN, NAN};
  double scanOhm[3] = {NAN, NAN, NAN};
  ResErr resErr = RES_OK;
  resrange::Reading res{NAN, false, false, false};
  if (resDue) {
    resYet = true;
    lastResMs = millis();
    res = resSample(resV, scanV, resErr);
    for (uint8_t i = 0; i < 3; i++) {
      scanOhm[i] = resrange::rangeOhm(scanV[i], i, RES_CFG);
      if (isfinite(scanOhm[i]) && scanOhm[i] > 0) stScanL[i].add(log10(scanOhm[i]));
    }
    if (res.valid) {
      stResL.add(log10(res.ohm));
      if (res.open) windowResOpen++;
      if (res.shortCircuit) windowResShort++;
      resHeld = {true, millis(), log10(res.ohm), res.open, res.shortCircuit};
    } else windowResFailures++;
    if (!isnan(resV)) windowResVolts = resV;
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
  if (resDue) {
    rawNow.resOk = res.valid; rawNow.resErr = resErr;
    for (int i = 0; i < 3; i++) rawNow.resScanOhm[i] = scanOhm[i];
  }
  if (!isnan(resV)) { rawNow.resV = resV; rawNow.resRange = resRange; }
  if (res.valid) { rawNow.resOhm = res.ohm; rawNow.resOpen = res.open; rawNow.resShort = res.shortCircuit; rawNow.resMs = seen; }
  rawNow.testRange = testRange; rawNow.testUntilMs = testUntilMs; rawNow.testV = testV;
  for (int i = 0; i < 2; i++) {
    if (!tempRead) continue;
    rawNow.tOk[i] = tOk[i];
    if (tOk[i]) { rawNow.tC[i] = tC[i]; rawNow.tMs[i] = seen; }
  }
  bool heaterTestEnded[HEATERS];
  for (int i = 0; i < HEATERS; i++) {   // heater i <- LM75A i (main PCB / sensor board)
    if (tempRead && tOk[i]) { heat[i].tempC = tC[i]; heat[i].tempMs = now; heat[i].tempSeen = true; }
    heaterTestEnded[i] = heaterApply(i, now);
  }
  if (rawRun.on && ++rawRun.tick >= rawRun.div) {
    rawRun.tick = 0;
    rawSample(now, capOk, capAmp, capCode);
  }
  xSemaphoreGive(sensorMux);
  for (int i = 0; i < HEATERS; i++)
    if (heaterTestEnded[i])
      Console.printf("[out] manual %s test ended: %s automatic\n", HEATER_DEF[i].key, HEATER_DEF[i].key);

  if (millis() - windowStartMs >= gWindowMs) {
    RawWindow w{};
    w.startStamp = windowStartStamp; w.endStamp = stampMs(); w.durationMs = millis() - windowStartMs;
    w.fdcFault = windowFdcFault;
    w.cap = snap(stCap); w.temp = snap(stTemp);
    ResWindow& r = w.res;
    r.l = snap(stResL);
    r.failures = windowResFailures; r.openN = windowResOpen; r.shortN = windowResShort;
    r.volts = windowResVolts; r.range = resRange;
    for (int i = 0; i < 3; i++) r.scanLog10[i] = stScanL[i].n ? (float)stScanL[i].mean : NAN;
    r.log10 = r.l.n ? (double)r.l.mean : NAN;
    r.ohm = r.l.n ? pow(10.0, r.log10) : NAN;
    r.open = r.l.n && r.openN * 2 > r.l.n;
    r.shortCircuit = r.l.n && r.shortN * 2 > r.l.n;
    // No measurement fell in this window (interval >= window): reuse the last one while it is recent.
    if (!r.l.n && !r.failures && resHeld.valid && millis() - resHeld.ms <= RES_HOLD_MS) {
      r.held = true;
      r.log10 = resHeld.log10; r.ohm = pow(10.0, r.log10);
      r.open = resHeld.open; r.shortCircuit = resHeld.shortCircuit;
    }
    if (xQueueSend(winQueue, &w, 0) != pdTRUE) winDropped++;
    resetWindow();
  }
}
#ifndef ICE_HOST_TEST
static void sensorTask(void*) {
  const TickType_t period = pdMS_TO_TICKS(1000 / SAMPLE_RATE_HZ);
  if (esp_task_wdt_add(nullptr) != ESP_OK)      // the heaters run here: a hung sensor task must restart the device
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
// Heater states and tests as the sensor task last left them.
struct HeaterSnap { HeaterNow now[HEATERS]; ManualOut man[HEATERS]; };
static HeaterSnap heaterSnapshot() {
  HeaterSnap s;
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  const uint32_t now = millis();
  for (int i = 0; i < HEATERS; i++) {
    s.now[i] = heat[i]; s.man[i] = heaterMan[i];
    if (s.now[i].on) s.now[i].onMs += now - s.now[i].appliedMs;   // on-time up to this moment, not the last tick
  }
  xSemaphoreGive(sensorMux);
  return s;
}
// Data column values of heater i: 0 off, 1 on, -1 not fitted (empty field / null); on-time since boot or ON_MS_NONE.
static int8_t heaterFlag(const HeaterSnap& s, int i) { return heaterFitted(i) ? (int8_t)s.now[i].on : (int8_t)-1; }
static uint32_t heaterOnMs(const HeaterSnap& s, int i) { return heaterFitted(i) ? s.now[i].onMs : ON_MS_NONE; }
// Web page "Output test": output "relay" | "heater" | "cap_heater", mode "auto" | "on" | "off".
// Returns an error text or nullptr; notFitted = the output is not on this board (HTTP 409).
static const char* setManual(const char* output, const char* mode, bool& notFitted) {
  notFitted = false;
  int8_t m;
  if (!strcmp(mode, "auto")) m = 0;
  else if (!strcmp(mode, "on")) m = 1;
  else if (!strcmp(mode, "off")) m = -1;
  else return "'mode' must be auto, on or off";
  const bool relay = !strcmp(output, "relay");
  int hi = -1;
  for (int i = 0; i < HEATERS; i++) if (!strcmp(output, HEATER_DEF[i].key)) hi = i;
  if (!relay && hi < 0) return "'output' must be relay, heater or cap_heater";
  notFitted = relay ? PIN_RELAY < 0 : !heaterFitted(hi);
  if (notFitted) return relay ? "no relay output on this board (PIN_RELAY in config.h)" : HEATER_DEF[hi].notFitted;
  if (!relay && HEATER_FORCE_OFF && m > 0) {
    notFitted = true;                                                  // 409 like a missing output
    return "heaters are held off in this firmware (HEATER_FORCE_OFF in config.h)";
  }
  const ManualOut set{m, (uint32_t)(millis() + MANUAL_OUTPUT_MS)};
  if (relay) {
    relayMan = set;
    relayApply();
  } else {
    xSemaphoreTake(sensorMux, portMAX_DELAY);
    heaterMan[hi] = set;
    heaterApply(hi, millis());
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
// "" for -1 (not fitted), else "0" / "1".
static const char* flagField(int8_t v) { return v < 0 ? "" : v ? "1" : "0"; }
// "" for ON_MS_NONE, else the milliseconds.
static const char* msField(char* b, size_t n, uint32_t v) {
  if (v == ON_MS_NONE) b[0] = 0; else snprintf(b, n, "%lu", (unsigned long)v);
  return b;
}
// One window as the CSV_ROW_HEADER columns, with '\n'. The history and the data log both use it; the history adds
// the three per-range resistance columns (scan = true, HISTORY_CSV_HEADER).
static void csvRow(const Hist& h, char* out, size_t n, bool scan = false) {
  char c[8][16];
  int k = snprintf(out, n, "%u,%s,%.3f,%u,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s", h.state, icedetect::stateName((State)h.state),
           h.thick, h.defrost, flagField(h.heater), num(c[0], 16, h.cap, "%.3f"), num(c[1], 16, h.counts, "%.1f"),
           num(c[2], 16, h.resl, "%.4f"), num(c[3], 16, h.temp, "%.2f"), num(c[4], 16, h.chipTemp, "%.1f"),
           num(c[5], 16, h.capTemp, "%.2f"), flagField(h.capHeater), flagField(h.relay),
           msField(c[6], 16, h.heaterOnMs), msField(c[7], 16, h.capHeaterOnMs));
  if (k < 0 || (size_t)k >= n) return;
  if (scan)
    for (int i = 0; i < 3 && (size_t)k < n; i++) {
      if (h.scan[i] == HIST_NO_SCAN) k += snprintf(out + k, n - k, ",");
      else k += snprintf(out + k, n - k, ",%.3f", h.scan[i] / 1000.0);
    }
  if ((size_t)k < n) snprintf(out + k, n - k, "\n");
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
  xSemaphoreTake(histMux, portMAX_DELAY);
  hist[(histHead + histN) % HISTORY_LEN] = h;
  if (histN < HISTORY_LEN) histN++; else histHead = (histHead + 1) % HISTORY_LEN;
  histSeq++;
  xSemaphoreGive(histMux);
}
#if SERVER_UPLOAD_ENABLED
// Copies up to `max` windows from sequence number `from` on, oldest first. first = sequence number of out[0]: later
// than `from` when those windows already left the ring (lost for the upload). Any task.
static size_t histCopy(uint32_t from, Hist* out, size_t max, uint32_t& first) {
  xSemaphoreTake(histMux, portMAX_DELAY);
  const uint32_t oldest = histSeq - (uint32_t)histN;
  if (from < oldest || from > histSeq) from = oldest;
  first = from;
  size_t n = 0;
  for (uint32_t q = from; q < histSeq && n < max; q++) out[n++] = hist[(histHead + (q - oldest)) % HISTORY_LEN];
  xSemaphoreGive(histMux);
  return n;
}
#endif

// ============================================================================ raw data capture: files (main loop)
// On-demand recording of the single, un-averaged samples (Diagnostics > Raw data capture; schema/rawcapture-format.md).
// One session per start, files RAW_DIR/<session>-<part>.bin on the log partition, each starting with the session
// record. Over rawBudget, or when the data log needs the room (raw capture keeps RAW_FS_RESERVE_BYTES free, the data
// log trims only below LOG_FS_RESERVE_BYTES, so the log always wins), the oldest part is deleted. The upload task sends
// the blocks to <url>/api/raw.php (rawRound()). The table, the capture's identity and the upload cursor are shared
// with the upload task under rawMux; only loop() writes or deletes files and changes the table.
struct RawPart {                      // one part file
  uint32_t session, boot, startUp, startUtc;   // session: boot, start uptime (ms), start UTC (s, 0 = clock not set)
  uint32_t firstSeq, bytes;           // first block in it; bytes of complete records (the file may be longer)
  uint16_t part, blocks, sesBytes;    // part number; blocks in it; size of its session record
  uint8_t rate;
};
static RawPart rawParts[RAW_MAX_PARTS];   // oldest first: (boot, start uptime, session, part)
static int rawNParts = 0;
struct RawCap {                       // the running (or last) capture of this boot
  bool active, partOpen, noRoom;      // partOpen: the last part takes more blocks; noRoom: flash full, stop
  uint8_t rate;
  uint32_t session, startMs, endMs;   // endMs = millis() at the end, 0 = until stopped
  uint32_t startUtc, blocks, writeErrors;
  uint16_t nextPart, sesLen;
};
static RawCap rawCap = {};
static uint8_t rawSesRec[RAW_SESSION_BYTES];   // the active session's record, written at the head of every part
static const uint32_t RAW_CAUGHT_UP = 0xFFFFFFFFu;   // upload cursor: every session on the board is sent
struct RawUp {                        // upload cursor (NVS rawup_ses / rawup_seq) and counters since boot
  uint32_t ses, seq, sent, lost;
  bool dirty;                         // cursor changed: loop() writes it to NVS
  char lastOk[21], lastErr[96];
};
static RawUp rawUp = {};
static SemaphoreHandle_t rawMux;
static RawMsg rawIn;                  // loop(): block taken from rawQueue
static uint32_t rawResumeEnd = 0;     // timed capture to resume once the clock is set (UTC end s), 0 = none
static uint8_t rawResumeRate = 0;
// Budget and part size as variables only so the host check can make them small.
static uint32_t rawBudget = RAW_MAX_BYTES, rawPartMax = RAW_PART_BYTES;
static bool rawUploadEnabled();       // data server section

static void rawLock() { xSemaphoreTake(rawMux, portMAX_DELAY); }
static void rawUnlock() { xSemaphoreGive(rawMux); }
static void rawHex(char* out, uint32_t ses) { snprintf(out, 9, "%08lx", (unsigned long)ses); }
static void rawPath(char* out, size_t n, uint32_t ses, uint16_t part) {
  snprintf(out, n, RAW_DIR "/%08lx-%04u.bin", (unsigned long)ses, (unsigned)part);
}
static bool rawParseSes(const char* s, uint32_t& v) {   // exactly 8 hex digits
  if (strlen(s) != 8) return false;
  char* end;
  v = (uint32_t)strtoul(s, &end, 16);
  return *end == 0 && strspn(s, "0123456789abcdefABCDEF") == 8;
}
static uint32_t rawGet32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static int rawFind(uint32_t ses) {    // first part of a session, -1 = none
  for (int i = 0; i < rawNParts; i++) if (rawParts[i].session == ses) return i;
  return -1;
}
static uint32_t rawBytesUsed() {
  uint32_t b = 0;
  for (int i = 0; i < rawNParts; i++) b += rawParts[i].bytes;
  return b;
}
// Blocks of part i the server has not accepted yet. Under rawMux.
static uint32_t rawPendingIn(int i) {
  const RawPart& p = rawParts[i];
  const int c = rawFind(rawUp.ses);
  if (c < 0)   // nothing older than the cursor is left: all sent, or a new session that has no part yet; else unknown
    return rawUp.ses == RAW_CAUGHT_UP || (rawCap.active && rawUp.ses == rawCap.session) ? 0 : p.blocks;
  if (i < c) return 0;
  if (p.session != rawUp.ses) return p.blocks;
  const uint32_t end = p.firstSeq + p.blocks, from = rawUp.seq > p.firstSeq ? rawUp.seq : p.firstSeq;
  return end > from ? end - from : 0;
}
static uint32_t rawPending() {
  uint32_t n = 0;
  for (int i = 0; i < rawNParts; i++) n += rawPendingIn(i);
  return n;
}
// Moves the upload cursor past sessions that have ended and are completely sent. Under rawMux.
static void rawNormalize() {
  for (;;) {
    const int c = rawFind(rawUp.ses);
    if (c < 0 || (rawCap.active && rawUp.ses == rawCap.session)) return;
    uint32_t end = 0;
    int last = c;
    for (int i = c; i < rawNParts && rawParts[i].session == rawUp.ses; i++) {
      last = i;
      if (rawParts[i].firstSeq + rawParts[i].blocks > end) end = rawParts[i].firstSeq + rawParts[i].blocks;
    }
    if (rawUp.seq < end) return;
    rawUp.ses = last + 1 < rawNParts ? rawParts[last + 1].session : RAW_CAUGHT_UP;
    rawUp.seq = 0;
    rawUp.dirty = true;
  }
}
// Deletes part i (file and table entry). lostCounts: blocks not uploaded yet count as lost. Under rawMux.
static void rawDropPart(int i, bool lostCounts) {
  const RawPart p = rawParts[i];
  if (lostCounts) rawUp.lost += rawPendingIn(i);
  char path[40];
  rawPath(path, sizeof path, p.session, p.part);
  LogFS.remove(path);
  for (int k = i; k + 1 < rawNParts; k++) rawParts[k] = rawParts[k + 1];
  rawNParts--;
  if (p.session == rawUp.ses) {
    if (rawUp.seq < p.firstSeq + p.blocks) rawUp.seq = p.firstSeq + p.blocks;
    if (rawFind(p.session) < 0 && !(rawCap.active && p.session == rawCap.session)) {   // the whole session is gone
      rawUp.ses = i < rawNParts ? rawParts[i].session : RAW_CAUGHT_UP;
      rawUp.seq = 0;
    }
    rawUp.dirty = true;
  }
  if (rawCap.active && p.session == rawCap.session && i == rawNParts) rawCap.partOpen = false;   // was the last part
}

// A number as exact JSON text: ArduinoJson 7 keeps a double that fits a float as a float and prints ~6 digits
// (12345678.0 -> 1.23457e7), too few for a baseline or 1/256.
static void rawNum(JsonObject o, const char* key, double x, const char* fmt = "%.10g") {
  char b[32];
  snprintf(b, sizeof b, fmt, x);
  o[key] = serialized(String(b));
}
// The session record: what the blocks need to be read and replayed on a PC (sensor settings, baseline, parameters).
static size_t rawSessionRecord(uint32_t ses, uint8_t rate, uint8_t* out, size_t cap) {
  JsonDocument d;
  char hex[9], iso[24];
  rawHex(hex, ses);
  utcIso(iso, sizeof iso);
  d["format"] = rawcapture::FORMAT; d["device_id"] = deviceId; d["session"] = hex; d["fw"] = FW_VERSION;
  d["boot"] = bootCount; d["start_uptime_ms"] = millis();
  if (iso[0]) d["start_utc"] = iso; else d["start_utc"] = nullptr;
  d["clock"] = clockSourceName();
  d["rate_hz"] = rate; d["period_ms"] = 1000 / rate; d["block_samples"] = RAW_BLOCK_SAMPLES;
  d["window_s"] = cfg.windowMs / 1000.0;
  JsonObject c = d["cap"].to<JsonObject>();
  c["chip"] = "FDC2214"; c["rcount"] = FDC2214_RCOUNT_CH0; c["settlecount"] = FDC2214_SETTLECOUNT_CH0;
  c["clock_dividers"] = FDC2214_CLOCK_DIVIDERS_CH0; c["fref_hz"] = FDC2214_REFERENCE_CLOCK_HZ;
  c["drive_current"] = FDC2214_DRIVE_CURRENT_CH0;
  rawNum(c, "tank_l_uh", FDC_TANK_L_UH); rawNum(c, "tank_c_pf", FDC_TANK_C_PF, "%.1f");
  if (haveBaseline()) rawNum(c, "baseline_counts", cfg.capBase, "%.1f"); else c["baseline_counts"] = nullptr;
  JsonObject r = d["res"].to<JsonObject>();
  // lib/resrange divider, to turn res0 (mV) + res1 (range) into ohms: ohm = (pullup + series) * v / (vdd - v),
  // v = mV / 1000 - offset; at/above open_v on the largest range = open, at/below short_v on range 0 = short
  r["board"] = "autorange"; r["res0"] = "mv"; r["res1"] = "range";
  JsonArray pu = r["pullup_ohm"].to<JsonArray>();
  const double pullups[3] = RES_PULLUP_OHMS;
  for (double o : pullups) pu.add(o);
  rawNum(r, "series_ohm", RES_SERIES_OHM); rawNum(r, "vdd_v", RES_VDD_V); rawNum(r, "offset_v", RES_OFFSET_V);
  rawNum(r, "open_v", RES_OPEN_V); rawNum(r, "short_v", RES_SHORT_V);
  JsonObject t = d["temp"].to<JsonObject>();
  t["chip"] = "LM75A"; rawNum(t, "lsb_c", 1.0 / 256);
  JsonObject pr = d["params"].to<JsonObject>();
  for (int i = 0; i < NPARAMS; i++) rawNum(pr, PARAMS[i].name, paramGet(det.params(), PARAMS[i]), "%.6g");   // NVS floats
  const size_t n = measureJson(d);
  if (d.overflowed() || n > rawcapture::SESSION_JSON_MAX || n + rawcapture::REC_OVERHEAD + 1 > cap) return 0;
  serializeJson(d, (char*)out + rawcapture::REC_HEAD_BYTES, cap - rawcapture::REC_HEAD_BYTES);
  return rawcapture::frame(rawcapture::TYPE_SESSION, out + rawcapture::REC_HEAD_BYTES, n, out, cap);
}

static bool rawWrite(const char* path, const char* mode, const uint8_t* b, size_t n) {
  File f = LogFS.open(path, mode);
  if (!f) return false;
  const size_t w = f.write(b, n);
  f.close();
  return w == n;
}
// Writes one block record of the active session (loop()). Opens a new part when the last one is full; makes room
// first by deleting the oldest parts. Returns false when there is no room at all (the capture is then stopped).
static bool rawAppend(const uint8_t* rec, size_t len) {
  rawcapture::BlockHead h;
  if (len < rawcapture::REC_OVERHEAD + rawcapture::BLOCK_HEAD_BYTES ||
      !rawcapture::parseBlockHead(rec + rawcapture::REC_HEAD_BYTES, len - rawcapture::REC_OVERHEAD, h)) return true;
  const bool lostCounts = rawUploadEnabled();   // before rawMux: never take srvMux while holding rawMux
  char path[40];
  bool ok = true;
  rawLock();
  RawPart* cur = rawCap.partOpen && rawNParts ? &rawParts[rawNParts - 1] : nullptr;
  const bool newPart = !cur || cur->bytes + len > rawPartMax;
  const size_t need = len + (newPart ? rawCap.sesLen : 0);
  for (;;) {                                    // room: own budget, the data log's free space, table size
    const bool fits = rawBytesUsed() + need <= rawBudget && fsFreeBytes() >= need + RAW_FS_RESERVE_BYTES &&
                      (!newPart || rawNParts < RAW_MAX_PARTS);
    if (fits) break;
    if (!rawNParts || (!newPart && rawNParts == 1)) { ok = false; break; }   // only the part being written is left
    const RawPart old = rawParts[0];
    const uint32_t notSent = rawPendingIn(0);
    rawDropPart(0, lostCounts);
    char hex[9]; rawHex(hex, old.session);
    Console.printf("[raw] storage full: oldest part %s-%04u deleted (%u blocks, %lu not uploaded%s)\n", hex,
                   (unsigned)old.part, (unsigned)old.blocks, (unsigned long)notSent,
                   notSent && lostCounts ? ", counted as lost" : "");
    cur = rawCap.partOpen && rawNParts ? &rawParts[rawNParts - 1] : nullptr;
  }
  if (ok && newPart) {
    rawPath(path, sizeof path, rawCap.session, rawCap.nextPart);
    if (rawWrite(path, "w", rawSesRec, rawCap.sesLen)) {
      RawPart p = {rawCap.session, bootCount, rawCap.startMs, rawCap.startUtc, h.seq, rawCap.sesLen, rawCap.nextPart, 0,
                   rawCap.sesLen, rawCap.rate};
      rawParts[rawNParts++] = p;
      rawCap.nextPart++;
      rawCap.partOpen = true;
      cur = &rawParts[rawNParts - 1];
    } else {
      LogFS.remove(path);
      cur = nullptr;
    }
  }
  if (ok && cur) {
    rawPath(path, sizeof path, cur->session, cur->part);
    if (rawWrite(path, "a", rec, len)) { cur->bytes += len; cur->blocks++; rawCap.blocks++; }
    else { cur = nullptr; rawCap.partOpen = false; }   // a broken record may end the file: next block in a new part
  }
  const bool failed = ok && !cur;
  if (failed) rawCap.writeErrors++;
  const uint32_t errors = rawCap.writeErrors;
  rawUnlock();
  if (failed && (errors == 1 || errors % 100 == 0))
    Console.printf("[raw] write to the log partition failed (%lu blocks lost so far)\n", (unsigned long)errors);
  return ok;
}
// Writes the blocks waiting in rawQueue (loop()).
static void rawDrain() {
  if (!rawQueue) return;
  while (xQueueReceive(rawQueue, &rawIn, 0) == pdTRUE)
    if (!rawAppend(rawIn.rec, rawIn.len)) rawCap.noRoom = true;
}

// Starts a session. duration 0 = until stopped. Returns an error text or nullptr.
static const char* rawStart(uint8_t rate, uint32_t durationS, bool resumed) {
  if (rawCap.active) return "a capture is already running";
  if (!logFsMounted) return "no log partition (flash filesystem failed)";
  if (!rawQueue) rawQueue = xQueueCreate(RAW_QUEUE_BLOCKS, sizeof(RawMsg));
  if (!rawQueue) return "not enough memory";
  if (!LogFS.exists(RAW_DIR) && !LogFS.mkdir(RAW_DIR)) return "cannot create " RAW_DIR " on the log partition";
  // Unique per device: the server keys blocks by (device, session, seq). Before WiFi runs (a resume in setup())
  // esp_random() is only pseudo-random, so the boot counter and the uptime are mixed in.
  uint32_t ses = 0;
  for (uint32_t k = 0; !ses || ses == RAW_CAUGHT_UP || rawFind(ses) >= 0 || ses == rawCap.session; k++)
    ses = esp_random() ^ (bootCount * 0x9E3779B1u) ^ ((millis() + k) * 0x85EBCA6Bu);
  const size_t n = rawSessionRecord(ses, rate, rawSesRec, sizeof rawSesRec);
  if (!n) return "session record too big (RAW_SESSION_BYTES)";
  const uint32_t now = millis();
  rawLock();
  rawCap = {};
  rawCap.active = true; rawCap.rate = rate; rawCap.session = ses; rawCap.sesLen = (uint16_t)n;
  rawCap.startMs = now; rawCap.endMs = durationS ? (now + durationS * 1000UL) | 1 : 0;
  rawCap.startUtc = timeSynced() ? (uint32_t)time(nullptr) : 0;
  if (rawFind(rawUp.ses) < 0) { rawUp.ses = ses; rawUp.seq = 0; rawUp.dirty = true; }   // nothing older waits
  rawUnlock();
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  rawEnc.reset();
  rawRun = {};
  rawRun.on = true; rawRun.rate = rate; rawRun.div = (uint8_t)(SAMPLE_RATE_HZ / rate); rawRun.tick = rawRun.div - 1;
  rawRun.session = ses;
  xSemaphoreGive(sensorMux);
  // Resume after a restart: no end time, or (clock set) an end in the future. A timed capture without a clock
  // stores an end in the past (1), so it does not resume.
  rawResumeEnd = 0;
  prefs.putUInt("raw_on", 1);
  prefs.putUInt("raw_rate", rate);
  prefs.putUInt("raw_end", !durationS ? 0 : timeSynced() ? (uint32_t)time(nullptr) + durationS : 1);
  char hex[9]; rawHex(hex, ses);
  char dur[32] = "until stopped";
  if (durationS) snprintf(dur, sizeof dur, "for %lu s", (unsigned long)durationS);
  Console.printf("[raw] capture %s: session %s, %u per second, %s\n", resumed ? "resumed after the restart" : "started",
                 hex, (unsigned)rate, dur);
  return nullptr;
}
// Ends the session: the block being filled is written too. keepResume: a restart follows (raw_on stays set).
static void rawStop(const char* why, bool keepResume) {
  if (!rawCap.active) return;
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  rawRun.on = false;
  xSemaphoreGive(sensorMux);
  rawDrain();                                   // full blocks first, so the partial one stays last
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  rawQueueBlock();
  const RawRun run = rawRun;
  xSemaphoreGive(sensorMux);
  rawDrain();
  rawLock();
  rawCap.active = false;
  rawNormalize();
  const uint32_t blocks = rawCap.blocks;
  uint32_t bytes = 0;
  for (int i = 0; i < rawNParts; i++) if (rawParts[i].session == rawCap.session) bytes += rawParts[i].bytes;
  rawUnlock();
  if (!keepResume) { prefs.putUInt("raw_on", 0); rawResumeEnd = 0; }
  char hex[9]; rawHex(hex, rawCap.session);
  Console.printf("[raw] capture stopped (%s): session %s, %lu samples in %lu blocks, %lu bytes%s\n", why, hex,
                 (unsigned long)run.samples, (unsigned long)blocks, (unsigned long)bytes,
                 run.lostSamples ? " (some samples lost: the main loop was blocked)" : "");
}
// Deletes one session ("all": every session but the active one). Returns the number of sessions deleted, -1 if the
// session is the active one.
static int rawDelete(uint32_t ses, bool all) {
  if (!all && rawCap.active && ses == rawCap.session) return -1;
  int n = 0;
  rawLock();
  for (int i = rawNParts - 1; i >= 0; i--) {
    const uint32_t s = rawParts[i].session;
    if ((all && !(rawCap.active && s == rawCap.session)) || (!all && s == ses)) {
      rawDropPart(i, false);
      if (rawFind(s) < 0) n++;
    }
  }
  rawNormalize();
  rawUnlock();
  return n;
}

// Boot: the part files on the log partition into the table (session record parsed, records walked by their headers;
// CRCs are checked when the data is read for an upload or a download).
static void rawScan() {
  if (!LogFS.exists(RAW_DIR)) return;
  File d = LogFS.open(RAW_DIR);
  if (!d || !d.isDirectory()) return;
  for (File f = d.openNextFile(); f; f = d.openNextFile()) {
    const char* nm = strrchr(f.name(), '/'); nm = nm ? nm + 1 : f.name();
    char hexs[9] = ""; unsigned part = 0; char tail[8] = "";
    uint32_t ses;
    const bool named = sscanf(nm, "%8[0-9a-f]-%4u%7s", hexs, &part, tail) == 3 && !strcmp(tail, ".bin") &&
                       rawParseSes(hexs, ses);
    const size_t size = f.size();
    uint8_t* b = rawSesRec;                     // scratch: no session is active yet
    size_t sl = 0;
    uint8_t type = 0, ver = 0; const uint8_t* pl = nullptr; uint16_t plen = 0;
    if (named && f.read(b, 4) == 4) {
      sl = rawcapture::recordSize(b);
      if (sl > sizeof rawSesRec || sl > size || f.read(b + 4, sl - 4) != sl - 4 ||
          !rawcapture::readRecord(b, sl, type, ver, pl, plen) || type != rawcapture::TYPE_SESSION) sl = 0;
    }
    JsonDocument js;
    if (!sl || deserializeJson(js, (const char*)pl, plen) || strcmp(js["session"] | "", hexs) ||
        rawNParts >= RAW_MAX_PARTS) {
      char path[48]; snprintf(path, sizeof path, RAW_DIR "/%s", nm);
      f.close();
      Console.printf("[raw] %s: not a raw capture part (or too many parts), deleted\n", nm);
      LogFS.remove(path);
      continue;
    }
    RawPart p = {};
    p.session = ses; p.part = (uint16_t)part; p.sesBytes = (uint16_t)sl;
    p.boot = js["boot"] | 0u; p.startUp = js["start_uptime_ms"] | 0u; p.rate = js["rate_hz"] | 1;
    int64_t t;
    if (serverlink::parseIsoUtc(js["start_utc"] | "", t) && t > 0) p.startUtc = (uint32_t)t;
    uint32_t pos = sl;
    uint8_t h[12];
    while (pos + 12 <= size) {
      f.seek(pos);
      if (f.read(h, 12) != 12) break;
      const uint32_t rs = rawcapture::recordSize(h);
      if (pos + rs > size) break;
      if (h[0] == rawcapture::TYPE_BLOCK) { if (!p.blocks) p.firstSeq = rawGet32(h + 8); p.blocks++; }
      pos += rs;
    }
    p.bytes = pos;
    f.close();
    int i = rawNParts++;                        // keep the table ordered
    auto before = [](const RawPart& a, const RawPart& b) {
      if (a.boot != b.boot) return a.boot < b.boot;
      if (a.startUp != b.startUp) return a.startUp < b.startUp;
      if (a.session != b.session) return a.session < b.session;
      return a.part < b.part;
    };
    for (; i > 0 && before(p, rawParts[i - 1]); i--) rawParts[i] = rawParts[i - 1];
    rawParts[i] = p;
  }
}
// setup(), after the log partition is mounted: table, upload cursor, resume an interrupted capture.
static void rawBegin() {
  rawMux = xSemaphoreCreateMutex();
  rawUp.ses = prefs.getUInt("rawup_ses", 0);
  rawUp.seq = prefs.getUInt("rawup_seq", 0);
  if (!logFsMounted) return;
  rawScan();
  if (rawUp.ses != RAW_CAUGHT_UP && rawFind(rawUp.ses) < 0 && rawNParts) {   // cursor unknown: from the oldest
    rawUp.ses = rawParts[0].session; rawUp.seq = 0; rawUp.dirty = true;
  }
  rawNormalize();
  if (rawNParts) {
    int sessions = 0;
    for (int i = 0; i < rawNParts; i++) sessions += !i || rawParts[i].session != rawParts[i - 1].session;
    Console.printf("Raw capture: %d session(s) on flash, %lu bytes, %lu blocks not uploaded\n", sessions,
                   (unsigned long)rawBytesUsed(), (unsigned long)rawPending());
  }
  if (prefs.getUInt("raw_on", 0) != 1) return;
  uint32_t rate = prefs.getUInt("raw_rate", RAW_DEFAULT_RATE_HZ);
  if (rate != 1 && rate != 2 && rate != 5 && rate != 10) rate = RAW_DEFAULT_RATE_HZ;
  const uint32_t end = prefs.getUInt("raw_end", 0);
  if (!end) rawStart((uint8_t)rate, 0, true);
  else { rawResumeEnd = end; rawResumeRate = (uint8_t)rate; }   // decided by rawService() once the clock is set
}
// loop(): write queued blocks, end timed captures, resume a timed capture, save the upload cursor.
static void rawService(uint32_t now) {
  rawDrain();
  if (rawCap.active && rawCap.noRoom) rawStop("no room on the log partition", false);
  if (rawCap.active && rawCap.endMs && (int32_t)(now - rawCap.endMs) >= 0) rawStop("duration over", false);
  if (rawResumeEnd && timeSynced()) {
    const uint32_t t = (uint32_t)time(nullptr), end = rawResumeEnd;
    rawResumeEnd = 0;
    if (!rawCap.active && end > t + 1) rawStart(rawResumeRate, end - t, true);
    else if (!rawCap.active) { prefs.putUInt("raw_on", 0); Console.println("[raw] capture not resumed: its end time has passed"); }
  }
  static uint32_t lostShown = 0;
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  const uint32_t lost = rawRun.lostSamples;
  xSemaphoreGive(sensorMux);
  if (lost != lostShown && (!lostShown || lost < lostShown)) {   // first loss of a session only
    if (lost) Console.printf("[raw] %lu samples lost: the main loop was blocked too long (RAW_QUEUE_BLOCKS)\n", (unsigned long)lost);
    lostShown = lost;
  }
  rawLock();
  const bool dirty = rawUp.dirty;
  const uint32_t ses = rawUp.ses, seq = rawUp.seq;
  rawUp.dirty = false;
  rawUnlock();
  if (dirty) { prefs.putUInt("rawup_ses", ses); prefs.putUInt("rawup_seq", seq); }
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
  doc["ts_source"] = !timeSynced() ? "uptime_only" : clockSource == ClockSource::Server ? "server_sync" : clockSourceName();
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
  if (!isnan(r.volts)) values["voltage_v"] = rnd(r.volts, 4);
  if (RES_WIRED) values["pullup_ohm"] = RES_CFG.pullupOhm[r.range];
  if (isfinite(r.ohm)) values["resistance_ohm"] = rnd(r.ohm, 0);
  if (isfinite(r.log10)) values["log10_resistance"] = rnd(r.log10, 3);
  if (r.open) values["open_circuit"] = true;
  if (r.shortCircuit) values["short_circuit"] = true;

  const char* flags[3];
  int flagCount = 0;
  if (r.open) flags[flagCount++] = "open_circuit";
  if (r.shortCircuit) flags[flagCount++] = "short_circuit";
  if (r.failures) flags[flagCount++] = "sensor_disconnected";
  const char* quality = !r.l.n && !r.held ? "bad" : ((r.shortCircuit || r.failures || !isfinite(r.ohm)) ? "uncertain" : "good");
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
  addResistiveChannel(chs, "res-1", w.res);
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
  st["health"] = (tempFaultActive || fdcFaultActive || resFaultActive) ? "degraded" : "ok";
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
  JsonObject s2 = sensors.add<JsonObject>(); s2["channel_id"] = "res-1"; s2["state"] = resFaultActive ? "degraded" : "ok";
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
  icedetect::Input in;
  if (haveBaseline() && w.cap.n) in.cap_delta_pct = capacitiveDeltaPct(cfg.capBase, w.cap.mean);
  in.res_log10 = w.res.log10;
  // Temperature is reported, but not used for detection: the sensors sit in heated cases, not on the coil.
  const float tempC = w.temp.n ? w.temp.mean : NAN;

  icedetect::Output out = det.step(in);
  const State prev = last.state;
  const bool prevDefrost = last.defrost;
  if (!last.valid || out.state != prev) last.sinceMs = millis();
  last.valid = true; last.state = out.state; last.thick = out.thickness_mm; last.defrost = out.defrost_request;
  last.cap = in.cap_delta_pct; last.resl = in.res_log10; last.temp = tempC;
  last.resRange = isfinite(in.res_log10) && w.res.range < 3 ? (int8_t)w.res.range : -1;
  last.counts = w.cap.n ? w.cap.mean : NAN;
  relayApply();

  const HeaterSnap hs = heaterSnapshot();
  const bool changed = out.state != prev || out.defrost_request != prevDefrost;
  const uint8_t trig = !histSeq ? serverlink::TRIG_BOOT : changed ? serverlink::TRIG_CHANGE : serverlink::TRIG_PERIODIC;
  const int8_t relayFlag = PIN_RELAY >= 0 ? (int8_t)last.relayOn : (int8_t)-1;
  const Hist h{millis(), (uint8_t)out.state, (uint8_t)out.defrost_request, heaterFlag(hs, HEAT_MAIN),
               heaterFlag(hs, HEAT_CAP), relayFlag, trig, (float)out.thickness_mm, (float)last.cap, (float)last.counts,
               (float)last.resl, tempC, chipTempC, capTempC, heaterOnMs(hs, HEAT_MAIN), heaterOnMs(hs, HEAT_CAP),
               {histScan(w.res.scanLog10[0]), histScan(w.res.scanLog10[1]), histScan(w.res.scanLog10[2])}, last.resRange};
  logWindow(h, changed);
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
  const bool resFault = w.res.shortCircuit || w.res.failures > 0;
  if (resFault != resFaultActive) {
    resFaultActive = resFault;
    sendEvent("sensor_fault", resFault ? "warning" : "info", resFault ? "raised" : "cleared",
              "resistive sensor: 0 V on every range (below ~150 ohm, no supply or Out not wired), not configured or no stable range");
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
  if (capSomeFailed || tempFaultActive || resFaultActive || isnan(capT)) h |= statusled::H_SENSOR;
  const HeaterSnap hs = heaterSnapshot();
  bool heaterTest = false;
  for (int i = 0; i < HEATERS; i++) heaterTest = heaterTest || hs.man[i].mode;
  const uint32_t dropped = winDropped;
  if (dropped != winDroppedSeen) { winDroppedSeen = dropped; winDroppedMs = now ? now : 1; }
  const bool droppedLately = winDroppedMs && now - winDroppedMs < LED_DROPPED_SHOW_MS;
  if (relayMan.mode || heaterTest || (cfg.logEnabled && !logReady) || droppedLately || SKIP_LOGIN) h |= statusled::H_ATTENTION;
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

// ============================================================================ data server upload (optional)
// Live upload of every detection window to the IceSense data server (server/, schema/upload.schema.json): every
// interval the upload task sends the windows the server has not accepted yet, straight from the hist ring (30 min),
// to <url>/api/ingest.php with the API token in the headers. It is its own task on core 0, so DNS, TLS and a slow
// server never hold up loop() or the web page; it is not on the task watchdog (every call has a timeout).
// Retry policy: serverlink::next(). Settings: Settings > Data server (NVS srv_*). Without internet the phone relay
// (/api/phone-relay, setupServerRoutes()) carries the data log instead.
#if SERVER_UPLOAD_ENABLED
static double heaterPowerW(int i) { return heaterFitted(i) ? HEATER_DEF[i].powerW : -1; }   // batch field; -1 = null
struct SrvCfg {
  bool enabled, insecure; uint32_t intervalS; char url[121], token[65];
  bool fromFw;                     // true = nothing saved on the page: secrets.h defaults (SERVER_URL ...) apply
};
enum SrvState : uint8_t { SRV_OFF, SRV_STARTING, SRV_OK, SRV_ERROR, SRV_WAITING_WIFI };
static const char* const SRV_STATE_NAME[] = {"off", "starting", "ok", "error", "waiting_wifi"};
enum SrvTest : uint8_t { TEST_NONE, TEST_RUNNING, TEST_OK, TEST_FAILED };
static const char* const SRV_TEST_NAME[] = {"none", "running", "ok", "failed"};
struct SrvStatus {
  SrvState state; SrvTest test;
  int lastHttp;                    // last HTTP status, or a negative HTTPClient error; 0 = nothing sent yet
  uint32_t sentRows, lostRows, retryAtMs;
  char lastOkUtc[21], lastError[128], testMsg[128];
};
static SrvCfg srvCfg = {false, false, SERVER_INTERVAL_DEFAULT_S, "", "", true};
static const char* const SRV_NVS_KEYS[] = {"srv_en", "srv_ins", "srv_int", "srv_url", "srv_tok"};
static SrvStatus srv = {};
static SemaphoreHandle_t srvMux;            // srvCfg, srv: web handlers (loop) <-> upload task
static volatile bool srvKick = false, srvTestReq = false;
static volatile uint32_t srvNextSeq = 0;    // first window the server has not accepted yet (upload task writes)
static uint32_t srvDueMs = 0;               // upload task only
static serverlink::Retry srvRetry;          // upload task only
// Last back-off, kept over software resets, panics and watchdog resets (like wdtTrace): a boot loop must not
// make the board ask the server more often than the retry policy allows.
struct SrvHold { uint32_t magic, waitMs; };
static __NOINIT_ATTR SrvHold srvHold;
static constexpr uint32_t SRV_HOLD_MAGIC = 0x53524831;   // "SRH1"
// Mozilla's CA list in the esp_crt_bundle format (firmware/certs/, board_build.embed_files in platformio.ini).
extern const uint8_t srvCaBundle[] asm("_binary_certs_x509_crt_bundle_bin_start");

static_assert(sizeof(SERVER_URL) <= sizeof(SrvCfg::url), "secrets.h SERVER_URL: at most 120 characters");
static_assert(sizeof(SERVER_TOKEN) <= sizeof(SrvCfg::token), "secrets.h SERVER_TOKEN: at most 64 characters");

static void srvLock() { xSemaphoreTake(srvMux, portMAX_DELAY); }
static void srvUnlock() { xSemaphoreGive(srvMux); }
static bool validToken(const char* t) {   // AT-... from the server; printable, no quotes, spaces or backslashes
  const size_t n = strlen(t);
  if (n < 8 || n > 64) return false;
  for (size_t i = 0; i < n; i++) if (t[i] <= ' ' || t[i] > '~' || t[i] == '"' || t[i] == '\\') return false;
  return true;
}
// Settings saved on the page (NVS srv_*), else the secrets.h defaults. Also used by "Use firmware defaults".
static void srvReadCfg(SrvCfg& c) {
  c.insecure = prefs.getUInt("srv_ins", 0) == 1;
  c.intervalS = prefs.getUInt("srv_int", SERVER_INTERVAL_DEFAULT_S);
  if (c.intervalS < SERVER_INTERVAL_MIN_S || c.intervalS > SERVER_INTERVAL_MAX_S) c.intervalS = SERVER_INTERVAL_DEFAULT_S;
  // secrets.h SERVER_URL / SERVER_TOKEN / SERVER_UPLOAD_ON are the default until the page has saved its settings
  // (srvSave() always writes srv_url), like WIFI_SSID for the network.
  const bool saved = prefs.isKey("srv_url");
  c.fromFw = !saved;
  if (saved) {
    c.enabled = prefs.getUInt("srv_en", 0) == 1;
    snprintf(c.url, sizeof c.url, "%s", prefs.getString("srv_url").c_str());
    snprintf(c.token, sizeof c.token, "%s", prefs.isKey("srv_tok") ? prefs.getString("srv_tok").c_str() : "");
  } else {
    snprintf(c.url, sizeof c.url, "%s", SERVER_URL);
    if (const char* e = serverlink::checkUrl(c.url)) {   // also strips a trailing slash
      Console.printf("[server] secrets.h SERVER_URL ignored: %s\n", e);
      c.url[0] = 0;
    }
    if (validToken(SERVER_TOKEN)) snprintf(c.token, sizeof c.token, "%s", SERVER_TOKEN);
    else if (SERVER_TOKEN[0]) Console.println("[server] secrets.h SERVER_TOKEN ignored: not an API token (AT-..., 8-64 characters, no spaces)");
    c.enabled = SERVER_UPLOAD_ON && c.url[0] && c.token[0];
    if (SERVER_UPLOAD_ON && !c.enabled) Console.println("[server] secrets.h SERVER_UPLOAD_ON ignored: needs SERVER_URL and SERVER_TOKEN");
  }
}
static void srvLoad() {
  srvMux = xSemaphoreCreateMutex();
  SrvCfg& c = srvCfg;
  srvReadCfg(c);
  srv.state = c.enabled ? SRV_STARTING : SRV_OFF;
  srvRetry.rows = SERVER_BATCH_ROWS;
  // First round one interval after boot; after a software reset or crash also not before the last back-off is over.
  const esp_reset_reason_t r = esp_reset_reason();
  const bool held = srvHold.magic == SRV_HOLD_MAGIC && r != ESP_RST_POWERON && r != ESP_RST_BROWNOUT;
  const uint32_t wait = held && srvHold.waitMs > c.intervalS * 1000UL ? srvHold.waitMs : c.intervalS * 1000UL;
  srvDueMs = millis() + wait;
  srvHold.magic = SRV_HOLD_MAGIC; srvHold.waitMs = held ? srvHold.waitMs : 0;
  if (c.enabled)
    Console.printf("Data server upload: on, %s, every %lu s%s%s\n", c.url[0] ? c.url : "no URL set",
                   (unsigned long)c.intervalS, c.token[0] ? "" : ", no API token set", c.fromFw ? " (secrets.h defaults)" : "");
}
static void srvSave(const SrvCfg& c) {   // the token only goes to NVS, never to the console or a reply
  prefs.putUInt("srv_en", c.enabled ? 1 : 0);
  prefs.putUInt("srv_ins", c.insecure ? 1 : 0);
  prefs.putUInt("srv_int", c.intervalS);
  prefs.putString("srv_url", c.url);
  prefs.putString("srv_tok", c.token);
}
// Clock from a server reply, only while nothing else has set it (no NTP: e.g. a factory network that blocks it).
static void srvClockFrom(const char* iso) {
  int64_t s;
  if (clockSource != ClockSource::None || !serverlink::parseIsoUtc(iso, s) || s < 1700000000) return;
  struct timeval tv;
  tv.tv_sec = (time_t)s; tv.tv_usec = 0;
  if (settimeofday(&tv, nullptr) != 0) return;
  clockSource = ClockSource::Server;
  Console.printf("[server] clock set from the data server: %s\n", iso);
}
static serverlink::Row srvRow(const Hist& h, uint32_t nowMs, uint64_t nowEpochMs /* 0 = clock not set */) {
  serverlink::Row r;
  r.boot = bootCount; r.uptimeMs = h.ms;
  if (nowEpochMs) serverlink::formatIsoUtc((int64_t)((nowEpochMs - (nowMs - h.ms)) / 1000), r.timeUtc);
  snprintf(r.trigger, sizeof r.trigger, "%s", serverlink::triggerName(h.trig));
  r.state = (int8_t)h.state; r.defrost = (int8_t)h.defrost; r.heater = h.heater; r.capHeater = h.capHeater;
  r.relay = h.relay;
  r.heaterOnMs = h.heaterOnMs == ON_MS_NONE ? -1 : (int64_t)h.heaterOnMs;
  r.capHeaterOnMs = h.capHeaterOnMs == ON_MS_NONE ? -1 : (int64_t)h.capHeaterOnMs;
  r.thick = h.thick; r.cap = h.cap; r.counts = h.counts; r.resl = h.resl;
  r.temp = h.temp; r.chipTemp = h.chipTemp; r.capTemp = h.capTemp;
  for (int i = 0; i < 3; i++) r.resScan[i] = h.scan[i] == HIST_NO_SCAN ? NAN : h.scan[i] / 1000.0;
  r.resPullupOhm = RES_WIRED && h.range >= 0 && h.range < 3 ? (int32_t)lround(RES_CFG.pullupOhm[h.range]) : -1;
  return r;
}
// One HTTPS request to <url><path> with the token headers. The server answers small JSON; anything else (an HTML
// page = wrong URL) is not read into RAM.
struct SrvReply { int code; serverlink::Kind kind; char msg[128], serverTime[32], label[48]; };
// extra: more request headers as name, value, ..., nullptr.
static void srvRequest(HTTPClient& http, WiFiClient& client, const SrvCfg& c, const char* path, const char* body,
                       size_t n, SrvReply& r, const char* ctype = "application/json", const char* const* extra = nullptr) {
  memset(&r, 0, sizeof r);
  char url[160], auth[80];
  snprintf(url, sizeof url, "%s%s", c.url, path);
  snprintf(auth, sizeof auth, "Bearer %s", c.token);
  if (!http.begin(client, url)) { r.code = HTTPC_ERROR_CONNECTION_REFUSED; }
  else {
    static const char* keys[] = {"Content-Type"};
    http.setReuse(true);
    http.setConnectTimeout(SERVER_TIMEOUT_MS);
    http.setTimeout(SERVER_TIMEOUT_MS);
    http.collectHeaders(keys, 1);
    http.addHeader("Authorization", auth);
    http.addHeader("X-Api-Token", c.token);   // some shared hosts drop Authorization
    http.addHeader("User-Agent", "IceSense/" FW_VERSION);
    for (; extra && extra[0]; extra += 2) http.addHeader(extra[0], extra[1]);
    if (body) { http.addHeader("Content-Type", ctype); r.code = http.POST((uint8_t*)body, n); }
    else r.code = http.GET();
  }
  r.kind = serverlink::classify(r.code);
  const char* err = nullptr;
  JsonDocument d;
  if (r.code > 0) {
    const bool json = http.header("Content-Type").startsWith("application/json");
    const int size = http.getSize();
    if (json && size <= 4096 && !deserializeJson(d, http.getString())) {
      err = d["error"].as<const char*>();
      snprintf(r.serverTime, sizeof r.serverTime, "%s", d["server_time"] | "");
      snprintf(r.label, sizeof r.label, "%s", d["token"] | "");
    } else if (r.kind == serverlink::Kind::Ok) {
      r.kind = serverlink::Kind::Config;     // 200 with an HTML page: not the data server
      err = "the reply is not from the IceSense data server: check the URL";
    }
    if (r.kind != serverlink::Kind::Ok)
      snprintf(r.msg, sizeof r.msg, "HTTP %d: %s", r.code, err ? err : serverlink::kindName(r.kind));
  } else {
    snprintf(r.msg, sizeof r.msg, "%s", r.code == HTTPC_ERROR_CONNECTION_REFUSED
             ? "cannot connect (server name, internet access or TLS certificate)" : HTTPClient::errorToString(r.code).c_str());
  }
  http.end();
}
// The TLS (or plain, for an http:// test server) connection of one round.
struct SrvConn {
  WiFiClientSecure tls;
  WiFiClient plain;
  bool https;
  explicit SrvConn(const SrvCfg& c) : https(!strncmp(c.url, "https://", 8)) {
    if (!https) return;
    if (c.insecure) tls.setInsecure(); else tls.setCACertBundle(srvCaBundle);
    tls.setHandshakeTimeout(SERVER_TLS_TIMEOUT_S);
    tls.setTimeout(SERVER_TIMEOUT_MS / 1000);
  }
  WiFiClient& client() { return https ? (WiFiClient&)tls : plain; }
  ~SrvConn() { client().stop(); }
};
// Status for the page plus one console line when the state (or the kind of error) changes, never per batch.
static void srvShow(SrvState s, serverlink::Kind k, const char* err, uint32_t waitMs) {
  static SrvState shown = SRV_OFF;
  static serverlink::Kind shownKind = serverlink::Kind::Ok;
  static bool reported = false;   // first success: report stack and heap use once
  srvLock();
  srv.state = s;
  if (err) snprintf(srv.lastError, sizeof srv.lastError, "%s", err);
  srv.retryAtMs = s == SRV_ERROR && waitMs ? millis() + waitMs : 0;
  const uint32_t sent = srv.sentRows;
  srvUnlock();
  if (s == shown && (s != SRV_ERROR || k == shownKind)) return;
  shown = s; shownKind = k;
  if (s == SRV_OK) {
    Console.printf("[server] upload ok (%lu rows sent since boot)\n", (unsigned long)sent);
    if (!reported) {
      reported = true;
      Console.printf("[server] upload task: %u bytes stack left, heap %lu bytes free (lowest since boot %lu)\n",
                     (unsigned)uxTaskGetStackHighWaterMark(nullptr), (unsigned long)ESP.getFreeHeap(),
                     (unsigned long)ESP.getMinFreeHeap());
    }
  } else if (s == SRV_ERROR) {
    if (waitMs) Console.printf("[server] upload failed: %s; next try in %lu s\n", err ? err : "?", (unsigned long)(waitMs / 1000));
    else Console.printf("[server] upload stopped: %s\n", err ? err : "?");
  } else if (s == SRV_WAITING_WIFI) Console.println("[server] upload waiting for the WiFi network");
  else if (s == SRV_OFF) Console.println("[server] upload off");
}
// ---- raw capture upload: blocks of the raw-capture files (raw data capture section) to <url>/api/raw.php, after the
// windows of the same round, on the same connection. Own back-off (rawRetry, serverlink::next() like the windows), so
// a server without raw.php or a bad raw batch never delays the windows.
static bool rawUploadEnabled() { srvLock(); const bool e = srvCfg.enabled; srvUnlock(); return e; }
static serverlink::Retry rawRetry;            // upload task only
static uint32_t rawRetryAtMs = 0;             // no raw upload before this millis(), 0 = any time
static uint32_t rawUpBytes = RAW_UPLOAD_MAX_BYTES;   // body limit, halved after a 413
// The part the next upload reads from, -1 = nothing to send now (a session still recording waits for
// RAW_UPLOAD_MIN_BLOCKS). Under rawMux.
static int rawUploadPart() {
  rawNormalize();
  int c = rawFind(rawUp.ses);
  if (c < 0) {
    if (rawUp.ses == RAW_CAUGHT_UP || (rawCap.active && rawUp.ses == rawCap.session) || !rawNParts) return -1;
    rawUp.ses = rawParts[0].session; rawUp.seq = 0; rawUp.dirty = true; c = 0;   // cursor lost: from the oldest
  }
  uint32_t pending = 0;
  int j = -1;
  for (int i = c; i < rawNParts && rawParts[i].session == rawUp.ses; i++) {
    const uint32_t p = rawPendingIn(i);
    pending += p;
    if (p && j < 0) j = i;
  }
  const bool recording = rawCap.active && rawUp.ses == rawCap.session;
  return j < 0 || (recording && pending < RAW_UPLOAD_MIN_BLOCKS) ? -1 : j;
}
// One upload body: the part's session record, then its blocks from the cursor on, at most `cap` bytes (a session
// record and one block always). Returns the length, 0 = nothing to send. A record that cannot be read at the cursor
// (bad CRC) skips the rest of its part, counted as lost. Upload task, under rawMux (loop() cannot delete the file).
static size_t rawReadBody(uint8_t* buf, size_t cap, uint32_t& ses, uint32_t& k, uint32_t& lastSeq) {
  for (int guard = 0; guard <= RAW_MAX_PARTS; guard++) {
    const int j = rawUploadPart();
    if (j < 0) return 0;
    const RawPart pt = rawParts[j];
    ses = pt.session; k = 0; lastSeq = 0;
    char path[40];
    rawPath(path, sizeof path, pt.session, pt.part);
    File f = LogFS.open(path, "r");
    size_t len = 0;
    if (f && pt.sesBytes <= cap && f.read(buf, pt.sesBytes) == pt.sesBytes) {
      len = pt.sesBytes;
      uint32_t pos = pt.sesBytes;
      uint8_t h[12];
      while (pos + 12 <= pt.bytes) {
        f.seek(pos);
        if (f.read(h, 12) != 12) break;
        const uint32_t rs = rawcapture::recordSize(h);
        if (pos + rs > pt.bytes) break;
        const uint32_t seq = rawGet32(h + 8);
        if (h[0] == rawcapture::TYPE_BLOCK && seq >= rawUp.seq) {
          if (len + rs > cap && k) break;
          uint8_t t, v; const uint8_t* pl; uint16_t pll;
          if (len + rs > cap || !f.seek(pos) || f.read(buf + len, rs) != rs || !rawcapture::readRecord(buf + len, rs, t, v, pl, pll)) break;
          len += rs; k++; lastSeq = seq;
        }
        pos += rs;
      }
      f.close();
    }
    if (k) return len;
    const uint32_t end = pt.firstSeq + pt.blocks, from = rawUp.seq > pt.firstSeq ? rawUp.seq : pt.firstSeq;
    rawUp.lost += end > from ? end - from : 0;
    rawUp.seq = end; rawUp.dirty = true;
    snprintf(rawUp.lastErr, sizeof rawUp.lastErr, "unreadable data in %s, %lu blocks skipped", path,
             (unsigned long)(end > from ? end - from : 0));
    Console.printf("[raw] %s\n", rawUp.lastErr);
  }
  return 0;
}
// After the windows of a round: up to RAW_POSTS_PER_ROUND bodies of raw blocks.
static void rawRound(const SrvCfg& c, HTTPClient& http, WiFiClient& client) {
  if (rawRetryAtMs && (int32_t)(millis() - rawRetryAtMs) < 0) return;
  rawRetryAtMs = 0;
  uint8_t* body = nullptr;
  size_t cap = 0;
  for (int i = 0; i < RAW_POSTS_PER_ROUND; i++) {
    rawLock();
    const bool work = rawUploadPart() >= 0;
    rawUnlock();
    if (!work) break;
    if (!body) {
      for (cap = rawUpBytes; cap >= RAW_UPLOAD_MIN_BYTES && !(body = (uint8_t*)malloc(cap)); cap /= 2) {}
      if (!body) {
        rawLock(); snprintf(rawUp.lastErr, sizeof rawUp.lastErr, "not enough free memory"); rawUnlock();
        rawRetryAtMs = (millis() + serverlink::BACKOFF_MIN_MS) | 1;
        break;
      }
    }
    uint32_t ses = 0, k = 0, lastSeq = 0;
    rawLock();
    const size_t len = rawReadBody(body, cap < rawUpBytes ? cap : rawUpBytes, ses, k, lastSeq);
    rawUnlock();
    if (!len) break;
    char bootH[12], upH[12];
    snprintf(bootH, sizeof bootH, "%lu", (unsigned long)bootCount);
    snprintf(upH, sizeof upH, "%lu", (unsigned long)millis());
    const char* const hdrs[] = {"X-Ice-Boot", bootH, "X-Ice-Uptime-Ms", upH, nullptr};
    SrvReply r;
    srvRequest(http, client, c, "/api/raw.php", (const char*)body, len, r, "application/octet-stream", hdrs);
    char now[24];
    utcIso(now, sizeof now);
    const bool shrink = r.kind == serverlink::Kind::TooLarge && rawUpBytes > RAW_UPLOAD_MIN_BYTES;
    const bool drop = !shrink && (r.kind == serverlink::Kind::BadRequest || r.kind == serverlink::Kind::TooLarge);
    if (shrink) {
      rawUpBytes = rawUpBytes / 2 > RAW_UPLOAD_MIN_BYTES ? rawUpBytes / 2 : RAW_UPLOAD_MIN_BYTES;
      Console.printf("[raw] %s (at most %lu bytes per upload from now on)\n", r.msg, (unsigned long)rawUpBytes);
      continue;
    }
    rawLock();
    if (r.kind == serverlink::Kind::Ok || drop) {
      if (rawUp.ses == ses && rawUp.seq <= lastSeq) { rawUp.seq = lastSeq + 1; rawUp.dirty = true; }
      if (drop) rawUp.lost += k; else rawUp.sent += k;
      rawNormalize();
    }
    if (r.kind == serverlink::Kind::Ok) { snprintf(rawUp.lastOk, sizeof rawUp.lastOk, "%s", now); rawUp.lastErr[0] = 0; }
    else snprintf(rawUp.lastErr, sizeof rawUp.lastErr, "%s", r.msg);
    rawUnlock();
    if (r.kind == serverlink::Kind::Ok) { serverlink::next(rawRetry, r.kind); srvClockFrom(r.serverTime); continue; }
    if (drop) { Console.printf("[raw] %lu blocks dropped: %s\n", (unsigned long)k, r.msg); continue; }
    const serverlink::Next nx = serverlink::next(rawRetry, r.kind);
    const uint32_t wait = nx.waitMs > c.intervalS * 1000UL ? nx.waitMs : c.intervalS * 1000UL;
    rawRetryAtMs = (millis() + wait) | 1;
    Console.printf("[raw] upload failed: %s; next try in %lu s\n", r.msg, (unsigned long)(wait / 1000));
    break;
  }
  free(body);
}

// One round: all windows the server has not accepted yet, in batches of up to srvRetry.rows, then raw-capture blocks;
// one connection.
static void srvRound(const SrvCfg& c) {
  char* body = (char*)malloc(SERVER_BODY_BYTES);
  Hist* rows = (Hist*)malloc(sizeof(Hist) * SERVER_BATCH_ROWS);
  uint32_t wait = 0;
  SrvConn conn(c);
  HTTPClient http;
  if (!body || !rows) {
    wait = serverlink::BACKOFF_MIN_MS;
    srvShow(SRV_ERROR, serverlink::Kind::Network, "not enough free memory for a batch", wait);
  } else {
    for (int i = 0; i < SERVER_POSTS_PER_ROUND; i++) {
      uint32_t first;
      const size_t n = histCopy(srvNextSeq, rows, srvRetry.rows, first);
      if (first != srvNextSeq) { srvLock(); srv.lostRows += first - srvNextSeq; srvUnlock(); srvNextSeq = first; }
      if (!n) break;
      char now[24];
      utcIso(now, sizeof now);
      const uint32_t nowMs = millis();
      serverlink::Batch b;
      b.deviceId = deviceId; b.fw = FW_VERSION; b.boot = bootCount; b.uptimeMs = nowMs; b.timeUtc = now;
      b.clock = clockSourceName(); b.windowS = cfg.windowMs / 1000.0; b.status = true;
      b.heaterPowerW = heaterPowerW(HEAT_MAIN); b.capHeaterPowerW = heaterPowerW(HEAT_CAP);
      b.rssi = WiFi.RSSI(); b.freeHeap = ESP.getFreeHeap();
      serverlink::BatchWriter w(body, SERVER_BODY_BYTES);
      w.begin(b);
      const uint64_t ep = timeSynced() ? epochMs() : 0;
      size_t k = 0;
      while (k < n && w.add(srvRow(rows[k], nowMs, ep))) k++;
      const size_t len = w.finish();
      if (!k || !len) break;                         // cannot happen: one row always fits
      SrvReply r;
      srvRequest(http, conn.client(), c, "/api/ingest.php", body, len, r);
      const serverlink::Next nx = serverlink::next(srvRetry, r.kind);
      srvLock();
      srv.lastHttp = r.code;
      if (r.kind == serverlink::Kind::Ok) { srv.sentRows += k; snprintf(srv.lastOkUtc, sizeof srv.lastOkUtc, "%s", now); }
      else if (nx.drop) srv.lostRows += k;
      srvUnlock();
      if (r.kind == serverlink::Kind::Ok || nx.drop) srvNextSeq = first + (uint32_t)k;
      if (r.kind == serverlink::Kind::Ok) {
        srvClockFrom(r.serverTime);
        srvShow(SRV_OK, r.kind, "", 0);
      } else if (nx.drop) {
        Console.printf("[server] %lu rows dropped: %s\n", (unsigned long)k, r.msg);   // rare: a 400 per batch, not per round
      } else if (r.kind == serverlink::Kind::TooLarge) {
        Console.printf("[server] %s: at most %u rows per request from now on\n", r.msg, (unsigned)srvRetry.rows);
      } else {
        srvShow(SRV_ERROR, r.kind, r.msg, nx.waitMs > c.intervalS * 1000UL ? nx.waitMs : c.intervalS * 1000UL);
      }
      if (!nx.more) { wait = nx.waitMs; break; }
    }
  }
  free(body);
  free(rows);
  if (!wait) rawRound(c, http, conn.client());   // windows first; the raw blocks only while the server takes windows
  srvHold.waitMs = wait;
  srvDueMs = millis() + (wait > c.intervalS * 1000UL ? wait : c.intervalS * 1000UL);
}
// "Test" on the page: GET <url>/api/ping.php with the token, result on the card. Also works while upload is off.
static void srvTestNow(const SrvCfg& c) {
  char msg[128];
  SrvTest st = TEST_FAILED;
  if (!c.url[0] || !c.token[0]) snprintf(msg, sizeof msg, "Enter the server URL and the API token first.");
  else if (WiFi.status() != WL_CONNECTED) snprintf(msg, sizeof msg, "Not connected to a WiFi network (Settings > Network).");
  else {
    SrvConn conn(c);
    HTTPClient http;
    SrvReply r;
    srvRequest(http, conn.client(), c, "/api/ping.php", nullptr, 0, r);
    if (r.kind == serverlink::Kind::Ok && r.label[0]) {
      st = TEST_OK;
      snprintf(msg, sizeof msg, "Server reached, token \"%s\" accepted.", r.label);
      srvClockFrom(r.serverTime);
    } else if (r.kind == serverlink::Kind::Ok) snprintf(msg, sizeof msg, "The server answered, but not like the IceSense data server: check the URL.");
    else snprintf(msg, sizeof msg, "%s", r.msg);
  }
  srvLock(); srv.test = st; snprintf(srv.testMsg, sizeof srv.testMsg, "%s", msg); srvUnlock();
  Console.printf("[server] test: %s\n", msg);
}
// One pass of the upload task (every 200 ms); the host check calls it directly.
static void srvStep(uint32_t now) {
  srvLock();
  const SrvCfg c = srvCfg;
  const bool kick = srvKick, test = srvTestReq;
  srvKick = srvTestReq = false;
  srvUnlock();
  if (test) srvTestNow(c);
  if (kick) {
    srvRetry = serverlink::Retry(); srvRetry.rows = SERVER_BATCH_ROWS; srvDueMs = now;
    rawRetry = serverlink::Retry(); rawRetryAtMs = 0; rawUpBytes = RAW_UPLOAD_MAX_BYTES;
  }
  if (!c.enabled) {                                  // off: windows that leave the ring now are not "lost"
    uint32_t first; Hist none;
    histCopy(srvNextSeq, &none, 0, first);
    srvNextSeq = first;
    srvShow(SRV_OFF, serverlink::Kind::Ok, nullptr, 0);
    return;
  }
  if (!c.url[0] || !c.token[0]) { srvShow(SRV_ERROR, serverlink::Kind::Config, "no server URL or API token set", 0); return; }
  if (WiFi.status() != WL_CONNECTED) { srvShow(SRV_WAITING_WIFI, serverlink::Kind::Network, nullptr, 0); return; }
  if ((int32_t)(now - srvDueMs) < 0) return;
  srvRound(c);
}
#ifndef ICE_HOST_TEST
static void srvTask(void*) {
  for (;;) { srvStep(millis()); vTaskDelay(pdMS_TO_TICKS(200)); }
}
#endif
static void srvStart() {
#ifndef ICE_HOST_TEST
  if (xTaskCreatePinnedToCore(srvTask, "upload", SERVER_TASK_STACK_BYTES, nullptr, 1, nullptr, 0) != pdPASS)
    Console.println("WARNING: data server upload task not started");
#endif
}
// /api/state "server" (flat) and GET /api/server (settings + "status"). Never the token.
static void srvJson(JsonObject o, bool nested) {
  srvLock();
  const SrvCfg c = srvCfg;
  const SrvStatus s = srv;
  srvUnlock();
  uint32_t first; Hist none;
  histCopy(srvNextSeq, &none, 0, first);
  const uint32_t now = millis();
  o["enabled"] = c.enabled; o["url"] = String(c.url); o["token_set"] = c.token[0] != 0;
  o["interval_s"] = c.intervalS; o["insecure"] = c.insecure;
  o["firmware_defaults"] = c.fromFw;          // nothing saved on the page: the values built into the firmware apply
  JsonObject t = nested ? o["status"].to<JsonObject>() : o;
  t["state"] = SRV_STATE_NAME[s.state];
  if (s.lastOkUtc[0]) t["last_ok_utc"] = String(s.lastOkUtc); else t["last_ok_utc"] = nullptr;
  if (s.state == SRV_ERROR && s.lastError[0]) t["last_error"] = String(s.lastError); else t["last_error"] = nullptr;
  if (s.lastHttp) t["last_http"] = s.lastHttp; else t["last_http"] = nullptr;
  if (s.retryAtMs && (int32_t)(s.retryAtMs - now) > 0) t["retry_in_s"] = (s.retryAtMs - now + 999) / 1000;
  t["queued_rows"] = histSeq - first; t["lost_rows"] = s.lostRows; t["sent_rows"] = s.sentRows;
  t["test"]["state"] = SRV_TEST_NAME[s.test];
  if (s.testMsg[0]) t["test"]["message"] = String(s.testMsg); else t["test"]["message"] = nullptr;
}
#else
static void srvLoad() {}
static void srvStart() {}
static bool rawUploadEnabled() { return false; }
#endif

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
  setNum(r, "res_pullup_ohm", RES_WIRED && last.resRange >= 0 ? RES_CFG.pullupOhm[last.resRange] : NAN, 0);   // range in use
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

  const HeaterSnap hs = heaterSnapshot();
  for (int i = 0; i < HEATERS; i++) {   // "heater" = main PCB, "cap_heater" = capacitive PCB
    const HeaterDef& hd = HEATER_DEF[i];
    const HeaterNow& h = hs.now[i];
    const ManualOut& hm = hs.man[i];
    JsonObject ht = d[hd.key].to<JsonObject>();
    ht["fitted"] = heaterFitted(i); ht["on"] = h.on; ht["enabled"] = hd.enabled;
    ht["on_below_c"] = hd.onBelowC; ht["off_above_c"] = hd.offAboveC; ht["hard_max_c"] = hd.hardMaxC;
    if (h.tempSeen) ht["temp_c"] = rnd(h.tempC, 2);
    if (heaterFitted(i)) {   // totals since boot; energy = exact on-time x power
      ht["on_time_ms"] = h.onMs;
      ht["power_w"] = hd.powerW;
      ht["energy_wh"] = rnd((double)h.onMs * hd.powerW / 3.6e6, 6);   // to 1 uWh
    }
    if (hm.mode) { ht["manual"] = hm.mode > 0 ? "on" : "off"; ht["manual_left_s"] = manualLeftS(hm, now); }
  }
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
#if SERVER_UPLOAD_ENABLED
  srvJson(d["server"].to<JsonObject>(), false);
#endif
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
static bool conSave = false, conFileFull = false, conRotated = false;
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

  if (RES_WIRED) snprintf(part, sizeof part, "10k/100k/1M scan, ADC GPIO%d", PIN_RES_ADC);
  else snprintf(part, sizeof part, "10k/100k/1M scan, pins not set");
  v = rawEntry(a, "res", "Resistance", part, r.resOk, resErrName(r.resErr), r.resMs, now);
  setNum(v, "volts", r.resMs || r.resErr == RES_NO_FIT ? r.resV : NAN, 4);
  setNum(v, "pullup_ohm", RES_WIRED ? RES_CFG.pullupOhm[r.resRange] : NAN, 0);
  setNum(v, "ohm", r.resMs ? r.resOhm : NAN, 1);
  setNum(v, "ohm_10k", r.resScanOhm[0], 1);    // the scan: each range's single reading, null at a rail
  setNum(v, "ohm_100k", r.resScanOhm[1], 1);
  setNum(v, "ohm_1m", r.resScanOhm[2], 1);
  if (r.resMs) { v["open"] = r.resOpen; v["short"] = r.resShort; }
  v["switches"] = resSwitches;
  v["on_ms"] = resOnMs;
  v["interval_ms"] = RES_MEASURE_INTERVAL_MS;
  if (r.testRange >= 0) {   // hold test running (the page shows it under the table, not as a value row)
    JsonObject h = v["hold"].to<JsonObject>();
    h["range"] = RES_RANGE_KEY[r.testRange];
    setNum(h, "pullup_ohm", RES_CFG.pullupOhm[r.testRange], 0);
    setNum(h, "volts", r.testV, 4);
    setNum(h, "ohm", resrange::rangeOhm(r.testV, r.testRange, RES_CFG), 1);   // null at a rail
    h["left_ms"] = (int32_t)(r.testUntilMs - now) > 0 ? r.testUntilMs - now : 0;
  }
}
// GET /api/live: the page's 4 Hz view. Capacitance = mean of the newest LIVE_CAP_SAMPLES good samples (rollCap),
// resistance = the latest measurement (still one every RES_MEASURE_INTERVAL_MS, the sensor is not powered more
// often), temperatures = latest reads. Detection, chart history, log, upload and MQTT keep the window means.
static_assert(LIVE_CAP_SAMPLES >= 1 && LIVE_CAP_SAMPLES <= ROLL_LEN, "LIVE_CAP_SAMPLES must be 1..ROLL_LEN");
static void liveJson(JsonDocument& d) {
  double sum = 0;
  int n = 0;
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  for (int i = 1; i <= LIVE_CAP_SAMPLES && i <= rollN; i++) {   // newest ticks only; failed reads are NAN
    const float c = rollCap[(rollPos - i + ROLL_LEN) % ROLL_LEN];
    if (!isnan(c)) { sum += c; n++; }
  }
  const RawNow r = rawNow;
  xSemaphoreGive(sensorMux);
  const uint32_t now = millis();
  const double counts = n ? sum / n : NAN;
  JsonObject o = d.to<JsonObject>();
  o["boot_count"] = bootCount;
  o["uptime_ms"] = now;
  setNum(o, "cap_counts", counts, 1);
  setNum(o, "cap_delta_pct", haveBaseline() ? capacitiveDeltaPct(cfg.capBase, counts) : NAN, 3);
  const bool resFresh = RES_WIRED && r.resMs && now - r.resMs <= RES_HOLD_MS;
  setNum(o, "res_log10", resFresh && r.resOhm > 0 ? log10(r.resOhm) : NAN, 3);
  setNum(o, "res_pullup_ohm", resFresh ? RES_CFG.pullupOhm[r.resRange] : NAN, 0);
  static const char* const SCAN_KEY[3] = {"res_10k_log10", "res_100k_log10", "res_1m_log10"};
  for (int i = 0; i < 3; i++)   // the scan of that measurement, null at a rail (like history.csv)
    setNum(o, SCAN_KEY[i], resFresh && r.resScanOhm[i] > 0 ? log10(r.resScanOhm[i]) : NAN, 3);
  if (r.resMs) o["res_age_ms"] = now - r.resMs; else o["res_age_ms"] = nullptr;
  const char* const T_KEY[2] = {"temp_c", "cap_temp_c"};
  for (int i = 0; i < 2; i++) setNum(o, T_KEY[i], r.tMs[i] && now - r.tMs[i] <= LIVE_STALE_MS ? r.tC[i] : NAN, 2);
  const float chipT = chipTempC;
  setNum(o, "chip_temp_c", chipTempMs && now - chipTempMs <= LIVE_STALE_MS ? chipT : NAN, 1);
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
    csvRow(h, line + k, sizeof line - k, true);
    chunk += line;
    if (chunk.length() > 1200) { web.sendContent(chunk); chunk = ""; wdtLoopAlive(); }
  }
  if (chunk.length()) web.sendContent(chunk);
  web.sendContent("");
}
#if SERVER_UPLOAD_ENABLED
// GET /api/phone-relay?since=last|all: the data log as signed relay lines (schema/relay-format.md), oldest first, for the
// page to carry to the server ("Send via this phone", "Save file"). Two passes over the log: the first only counts,
// so the totals go out as headers before the lines. Blocks loop() while it streams, like /api/log.csv.
static void relayStream() {
  if (!timeSynced()) {
    web.send(409, "text/plain", "the device clock is not set: reload this page (it sends this phone's time) and try again");
    return;
  }
  srvLock();
  const SrvCfg c = srvCfg;
  srvUnlock();
  if (!c.token[0]) { web.send(409, "text/plain", "no API token set on the device (Settings > Data server)"); return; }
  if (!logReady) { web.send(409, "text/plain", "no data log on this device (flash filesystem failed)"); return; }
  if (ESP.getMaxAllocHeap() < serverlink::batchBytesMax(RELAY_ROWS_PER_LINE) + RELAY_HEAP_RESERVE) {
    web.send(503, "text/plain", "not enough free memory right now, try again in a minute");
    return;
  }
  char now[24];
  utcIso(now, sizeof now);
  serverlink::Batch m;
  m.deviceId = deviceId; m.fw = FW_VERSION; m.boot = bootCount; m.uptimeMs = millis(); m.timeUtc = now;
  m.clock = clockSourceName(); m.windowS = cfg.logIntervalS;
  m.heaterPowerW = heaterPowerW(HEAT_MAIN); m.capHeaterPowerW = heaterPowerW(HEAT_CAP);
  const bool all = web.arg("since") == "all";
  // rly_*: the last row a page has stored (POST /api/phone-relay/ack). A boot counter below it means NVS was erased.
  const bool havePos = !all && prefs.isKey("rly_boot") && prefs.getUInt("rly_boot", 0) <= bootCount;
  const uint32_t posBoot = havePos ? prefs.getUInt("rly_boot", 0) : 0, posUp = havePos ? prefs.getUInt("rly_up", 0) : 0;
  serverlink::RelayWriter count;
  count.begin(m, c.token, RELAY_ROWS_PER_LINE, true, nullptr);
  if (havePos) count.skipUpTo(posBoot, posUp);
  dataLog.stream([&](const char* b, size_t n) { count.feed(b, n); wdtLoopAlive(); });
  count.finish();
  char v[24];
  snprintf(v, sizeof v, "%lu", (unsigned long)count.rows);
  web.sendHeader("X-Relay-Rows", v);
  snprintf(v, sizeof v, "%lu", (unsigned long)count.lines);
  web.sendHeader("X-Relay-Lines", v);
  if (count.rows) {
    snprintf(v, sizeof v, "%lu:%lu", (unsigned long)count.lastBoot, (unsigned long)count.lastUptimeMs);
    web.sendHeader("X-Relay-Last", v);
  }
  web.sendHeader("Cache-Control", "no-store");
  web.setContentLength(CONTENT_LENGTH_UNKNOWN);
  web.send(200, "text/plain; charset=utf-8", "");
  serverlink::RelayWriter w;
  if (count.rows && w.begin(m, c.token, RELAY_ROWS_PER_LINE, false,
                            [](const char* b, size_t n) { web.sendContent(b, n); wdtLoopAlive(); })) {
    if (havePos) w.skipUpTo(posBoot, posUp);
    dataLog.stream([&](const char* b, size_t n) { w.feed(b, n); wdtLoopAlive(); });
    w.finish();
  }
  web.sendContent("");
  Console.printf("[relay] %lu rows in %lu signed lines for the page (%s)\n", (unsigned long)w.rows,
                 (unsigned long)w.lines, all ? "everything" : "since the last download");
}
// POST /api/server {"enabled", "url", "token", "interval_s", "insecure"} (partial). An empty token keeps the stored one.
static void handleServerSettings() {
  JsonDocument d;
  if (!bodyJson(d)) return;
  if (!d.is<JsonObject>()) { web.send(400, "text/plain", "JSON object expected"); return; }
  srvLock();
  SrvCfg c = srvCfg;
  srvUnlock();
  JsonVariantConst en = d["enabled"], url = d["url"], tok = d["token"], in = d["interval_s"], ins = d["insecure"];
  if (!en.isNull()) { if (!en.is<bool>()) { web.send(400, "text/plain", "'enabled' must be true or false"); return; } c.enabled = en.as<bool>(); }
  if (!ins.isNull()) { if (!ins.is<bool>()) { web.send(400, "text/plain", "'insecure' must be true or false"); return; } c.insecure = ins.as<bool>(); }
  if (!in.isNull()) {
    if (!in.is<uint32_t>() || in.as<uint32_t>() < SERVER_INTERVAL_MIN_S || in.as<uint32_t>() > SERVER_INTERVAL_MAX_S) {
      char m[64];
      snprintf(m, sizeof m, "'interval_s' must be a whole number %d..%d", SERVER_INTERVAL_MIN_S, SERVER_INTERVAL_MAX_S);
      web.send(400, "text/plain", m);
      return;
    }
    c.intervalS = in.as<uint32_t>();
  }
  if (!url.isNull()) {
    if (!url.is<const char*>() || strlen(url.as<const char*>()) > 120) { web.send(400, "text/plain", "'url' must be text of at most 120 characters"); return; }
    snprintf(c.url, sizeof c.url, "%s", url.as<const char*>());
    if (const char* e = serverlink::checkUrl(c.url)) { web.send(400, "text/plain", e); return; }
  }
  if (!tok.isNull()) {
    if (!tok.is<const char*>()) { web.send(400, "text/plain", "'token' must be text"); return; }
    const char* t = tok.as<const char*>();
    if (*t) {
      if (!validToken(t)) { web.send(400, "text/plain", "'token': the API token from the server (AT-..., 8-64 characters, no spaces)"); return; }
      snprintf(c.token, sizeof c.token, "%s", t);
    }
  }
  if (c.enabled && (!c.url[0] || !c.token[0])) {
    web.send(400, "text/plain", "enter the server URL and the API token before switching the upload on");
    return;
  }
  c.fromFw = false;                          // saved on the page: wins over secrets.h until "Use firmware defaults"
  srvLock();
  srvCfg = c;
  srvKick = true;                            // new settings: try now, with a fresh retry policy
  if (c.enabled && srv.state == SRV_OFF) srv.state = SRV_STARTING;
  srvUnlock();
  srvSave(c);
  Console.printf("[server] settings saved: upload %s, %s, every %lu s%s%s\n", c.enabled ? "on" : "off",
                 c.url[0] ? c.url : "no URL", (unsigned long)c.intervalS, c.token[0] ? "" : ", no API token",
                 c.insecure ? ", server certificate NOT checked" : "");
  sendState();
}
static void setupServerRoutes() {
  web.on("/api/server", HTTP_GET, []() {
    if (!authed()) return;
    JsonDocument d; srvJson(d.to<JsonObject>(), true); sendJson(d);
  });
  web.on("/api/server", HTTP_POST, []() { if (authed()) handleServerSettings(); });
  web.on("/api/server/defaults", HTTP_POST, []() {   // "Use firmware defaults": forget the settings saved on the page
    if (!authed()) return;
    for (const char* k : SRV_NVS_KEYS) if (prefs.isKey(k)) prefs.remove(k);   // remove() logs an error for a missing key
    SrvCfg c;
    srvReadCfg(c);
    srvLock();
    srvCfg = c;
    srvKick = true;
    srv.state = c.enabled ? SRV_STARTING : SRV_OFF;
    srvUnlock();
    Console.printf("[server] saved settings removed, firmware defaults (secrets.h) apply: upload %s, %s\n",
                   c.enabled ? "on" : "off", c.url[0] ? c.url : "no URL");
    sendState();
  });
  web.on("/api/server/test", HTTP_POST, []() {   // runs in the upload task; the result shows in /api/state
    if (!authed()) return;
    srvLock(); srvTestReq = true; srv.test = TEST_RUNNING; srv.testMsg[0] = 0; srvUnlock();
    sendState();
  });
  web.on("/api/phone-relay", HTTP_GET, []() { if (authed()) relayStream(); });
  web.on("/api/phone-relay/ack", HTTP_POST, []() {      // {"boot", "uptime_ms"}: the page has stored the lines up to there
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    JsonVariantConst b = d["boot"], u = d["uptime_ms"];
    if (!b.is<uint32_t>() || !u.is<uint32_t>()) { web.send(400, "text/plain", "'boot' and 'uptime_ms' must be whole numbers"); return; }
    prefs.putUInt("rly_boot", b.as<uint32_t>());
    prefs.putUInt("rly_up", u.as<uint32_t>());
    JsonDocument r; r["boot"] = b.as<uint32_t>(); r["uptime_ms"] = u.as<uint32_t>();
    sendJson(r);
  });
}
#else
static void setupServerRoutes() {}
#endif
// ---- raw data capture API (Diagnostics > Raw data capture; schema/rawcapture-format.md "Board web API")
static void rawStatusJson(JsonDocument& d) {
  xSemaphoreTake(sensorMux, portMAX_DELAY);
  const uint32_t samples = rawRun.samples;
  xSemaphoreGive(sensorMux);
  const bool upOn = rawUploadEnabled();
  const uint32_t now = millis();
  char hex[9], iso[21];
  rawLock();
  const RawCap c = rawCap;
  d["active"] = c.active;
  if (c.active) {
    rawHex(hex, c.session);
    d["session"] = String(hex);
    d["started_uptime_s"] = rnd(c.startMs / 1000.0, 1);
    if (c.endMs) d["ends_in_s"] = (int32_t)(c.endMs - now) > 0 ? (c.endMs - now + 999) / 1000 : 0;
    else d["ends_in_s"] = nullptr;
  } else { d["session"] = nullptr; d["started_uptime_s"] = nullptr; d["ends_in_s"] = nullptr; }
  d["rate_hz"] = c.rate ? c.rate : RAW_DEFAULT_RATE_HZ;   // idle: the last one used
  d["samples"] = c.active ? samples : 0; d["blocks"] = c.active ? c.blocks : 0;
  d["bytes_used"] = rawBytesUsed(); d["bytes_max"] = rawBudget;
  JsonArray a = d["sessions"].to<JsonArray>();
  for (int i = 0; i < rawNParts;) {
    const RawPart& p = rawParts[i];
    uint32_t blocks = 0, bytes = 0;
    int k = i;
    for (; k < rawNParts && rawParts[k].session == p.session; k++) { blocks += rawParts[k].blocks; bytes += rawParts[k].bytes; }
    JsonObject o = a.add<JsonObject>();
    rawHex(hex, p.session);
    o["session"] = String(hex); o["boot"] = p.boot;
    if (p.startUtc) { serverlink::formatIsoUtc(p.startUtc, iso); o["start_utc"] = String(iso); } else o["start_utc"] = nullptr;
    o["rate_hz"] = p.rate; o["blocks"] = blocks; o["bytes"] = bytes; o["active"] = c.active && p.session == c.session;
    i = k;
  }
  if (c.active && rawFind(c.session) < 0) {    // recording, nothing on flash yet
    JsonObject o = a.add<JsonObject>();
    rawHex(hex, c.session);
    o["session"] = String(hex); o["boot"] = bootCount;
    if (c.startUtc) { serverlink::formatIsoUtc(c.startUtc, iso); o["start_utc"] = String(iso); } else o["start_utc"] = nullptr;
    o["rate_hz"] = c.rate; o["blocks"] = 0; o["bytes"] = 0; o["active"] = true;
  }
  JsonObject u = d["upload"].to<JsonObject>();
  u["enabled"] = upOn; u["pending_blocks"] = rawPending(); u["sent_blocks"] = rawUp.sent; u["lost_blocks"] = rawUp.lost;
  u["last_ok_utc"] = String(rawUp.lastOk); u["last_error"] = String(rawUp.lastErr);
  rawUnlock();
}
static void rawSendStatus(int code = 200) { JsonDocument r; rawStatusJson(r); sendJson(r, code); }
// POST /api/rawcap {"action": "start" | "stop" | "delete", ...}
static void rawHandlePost() {
  JsonDocument d;
  if (!bodyJson(d)) return;
  if (!d.is<JsonObject>()) { web.send(400, "text/plain", "JSON object expected"); return; }
  const char* act = d["action"] | "";
  if (!strcmp(act, "start")) {
    JsonVariantConst r = d["rate_hz"], du = d["duration_s"];
    uint32_t rate = RAW_DEFAULT_RATE_HZ, dur = 0;
    if (!r.isNull()) {
      rate = r.is<uint32_t>() ? r.as<uint32_t>() : 0;
      if (rate != 1 && rate != 2 && rate != 5 && rate != 10) { web.send(400, "text/plain", "'rate_hz' must be 1, 2, 5 or 10"); return; }
    }
    if (!du.isNull()) {
      if (!du.is<uint32_t>() || du.as<uint32_t>() > RAW_MAX_DURATION_S) {
        web.send(400, "text/plain", "'duration_s' must be a whole number of seconds, 0 (until stopped) to 2592000 (30 days)");
        return;
      }
      dur = du.as<uint32_t>();
    }
    if (rawCap.active) { web.send(409, "text/plain", "a capture is already running: stop it first"); return; }
    if (const char* err = rawStart((uint8_t)rate, dur, false)) { web.send(logFsMounted ? 500 : 409, "text/plain", err); return; }
  } else if (!strcmp(act, "stop")) {
    rawStop("stopped from the web page", false);   // idle: nothing to do
  } else if (!strcmp(act, "delete")) {
    const char* sv = d["session"] | "";
    uint32_t ses = 0;
    const bool all = !strcmp(sv, "all");
    if (!all && !rawParseSes(sv, ses)) { web.send(400, "text/plain", "'session' must be a session id (8 hex digits) or \"all\""); return; }
    if (!all && rawCap.active && ses == rawCap.session) { web.send(409, "text/plain", "this session is recording: stop it first"); return; }
    if (!all && rawFind(ses) < 0) { web.send(404, "text/plain", "no such session on the device"); return; }
    const int n = rawDelete(ses, all);
    Console.printf("[raw] %d session(s) deleted from the web page\n", n);
  } else { web.send(400, "text/plain", "'action' must be start, stop or delete"); return; }
  rawSendStatus();
}
// GET /api/rawcap/download?session=<id>: all parts of the session in order, one session record, as one .bin file.
// Blocks loop() while it streams (checks in with the watchdog per chunk), like /api/log.csv.
static void rawDownload() {
  if (!web.hasArg("session")) { web.send(400, "text/plain", "'session' is missing"); return; }
  uint32_t ses;
  if (!rawParseSes(web.arg("session").c_str(), ses)) { web.send(400, "text/plain", "'session' must be 8 hex digits"); return; }
  if (rawCap.active && ses == rawCap.session) rawDrain();   // queued blocks too
  const int first = rawFind(ses);                // only loop() changes the table: no lock needed to read it here
  if (first < 0) { web.send(404, "text/plain", "no such session on the device"); return; }
  size_t total = 0;
  for (int i = first; i < rawNParts && rawParts[i].session == ses; i++)
    total += rawParts[i].bytes - (i == first ? 0 : rawParts[i].sesBytes);
  char hex[9], disp[96];
  rawHex(hex, ses);
  snprintf(disp, sizeof disp, "attachment; filename=\"%s-raw-%s.bin\"", deviceId, hex);
  web.sendHeader("Content-Disposition", disp);
  web.sendHeader("Cache-Control", "no-store");
  web.setContentLength(total);
  web.send(200, "application/octet-stream", "");
  uint8_t b[1024];
  for (int i = first; i < rawNParts && rawParts[i].session == ses; i++) {
    const RawPart& p = rawParts[i];
    char path[40];
    rawPath(path, sizeof path, p.session, p.part);
    File f = LogFS.open(path, "r");
    uint32_t pos = i == first ? 0 : p.sesBytes;  // later parts: without their copy of the session record
    if (!f || !f.seek(pos)) break;
    while (pos < p.bytes) {
      const size_t want = p.bytes - pos < sizeof b ? p.bytes - pos : sizeof b;
      const size_t n = f.read(b, want);
      if (!n) break;
      web.sendContent((const char*)b, n);
      pos += n;
      wdtLoopAlive();
    }
    f.close();
  }
}
static void setupRawRoutes() {
  web.on("/api/rawcap", HTTP_GET, []() { if (authed()) rawSendStatus(); });
  web.on("/api/rawcap", HTTP_POST, []() { if (authed()) rawHandlePost(); });
  web.on("/api/rawcap/download", HTTP_GET, []() { if (authed()) rawDownload(); });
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
  web.on("/api/live", HTTP_GET, []() {
    if (!authed()) return;
    JsonDocument d; liveJson(d); sendJson(d);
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
  web.on("/api/manual", HTTP_POST, []() {      // {"output": "relay"|"heater"|"cap_heater", "mode": "auto"|"on"|"off"}
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    bool notFitted;
    const char* err = setManual(d["output"] | "", d["mode"] | "", notFitted);
    if (err) { web.send(notFitted ? 409 : 400, "text/plain", err); return; }
    sendState();
  });
  // Diagnostics: {"range": "10k"|"100k"|"1m"|"off"} holds that pull-up on for RES_TEST_MS (RAM only).
  web.on("/api/res/hold", HTTP_POST, []() {
    if (!authed()) return;
    JsonDocument d;
    if (!bodyJson(d)) return;
    const char* s = d["range"] | "";
    int8_t range = strcmp(s, "off") ? -2 : -1;
    for (int8_t i = 0; i < 3; i++) if (!strcmp(s, RES_RANGE_KEY[i])) range = i;
    if (range == -2) { web.send(400, "text/plain", "'range' must be 10k, 100k, 1m or off"); return; }
    if (!RES_WIRED) { web.send(409, "text/plain", "resistive board not configured (PIN_RES_* = -1 in config.h)"); return; }
    xSemaphoreTake(sensorMux, portMAX_DELAY);
    resTest = {range, millis() + RES_TEST_MS};
    xSemaphoreGive(sensorMux);
    if (range >= 0) Console.printf("[res] pull-up hold test: %s on for %lu s, normal readings paused\n", s, (unsigned long)(RES_TEST_MS / 1000));
    JsonDocument o;
    if (range >= 0) { o["hold"] = s; o["for_ms"] = RES_TEST_MS; } else o["hold"] = nullptr;
    sendJson(o);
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
  setupServerRoutes();
  setupRawRoutes();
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
  resPinsInit();   // first: until the Signal pins are driven, all three resistance pull-ups are on
  consoleBegin();
  Console.begin(115200);
  ledWrite(statusled::booting(LED_LEVEL_LOW));   // dim white until loop() runs: the firmware is starting
  delay(200);

  // Off level first, then output: an ESP32 output starts LOW, which is ON for the active-low heaters.
  if (PIN_RELAY >= 0) {
    digitalWrite(PIN_RELAY, !RELAY_ACTIVE_LEVEL);
    pinMode(PIN_RELAY, OUTPUT);
    digitalWrite(PIN_RELAY, !RELAY_ACTIVE_LEVEL);
  }
  for (int i = 0; i < HEATERS; i++) {
    if (!heaterFitted(i)) continue;
    digitalWrite(HEATER_DEF[i].pin, !HEATER_DEF[i].activeLevel);
    pinMode(HEATER_DEF[i].pin, OUTPUT);
    digitalWrite(HEATER_DEF[i].pin, !HEATER_DEF[i].activeLevel);
  }
  sensorMux = xSemaphoreCreateMutex();
  histMux = xSemaphoreCreateMutex();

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
  for (int i = 0; i < HEATERS; i++) {   // heater i follows LM75A i
    if (heaterFitted(i))
      Console.printf("Output: %s on GPIO%d, thermostat on the %s LM75A%s\n", HEATER_DEF[i].name, HEATER_DEF[i].pin,
                     i == HEAT_MAIN ? "main PCB" : "sensor board", HEATER_DEF[i].enabled ? "" : " (disabled in config.h)");
    else Console.printf("Output: %s not fitted (%s -1)\n", HEATER_DEF[i].name, HEATER_DEF[i].pinName);
  }
  if (HEATER_FORCE_OFF && (heaterFitted(HEAT_MAIN) || heaterFitted(HEAT_CAP)))
    Console.println("[out] HEATER_FORCE_OFF=1: both heaters held off (pins at the off level), thermostats not used");
  if (PIN_RELAY >= 0) Console.printf("Output: relay on GPIO%d\n", PIN_RELAY);
  else Console.println("Output: relay not fitted (PIN_RELAY -1)");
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
  rawBegin();                          // raw-capture files; resumes a capture a restart interrupted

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
  srvLoad();
  setupWeb();

  winQueue = xQueueCreate(WIN_QUEUE_LEN, sizeof(RawWindow));
  resetWindow();
  wdtArm();                            // after the slow boot steps (a first LittleFS format takes a while)
#ifdef ICE_HOST_TEST
  initSensors();
#else
  xTaskCreatePinnedToCore(sensorTask, "sensor", SENSOR_TASK_STACK_BYTES, nullptr, 3, nullptr, 1);
#endif
  srvStart();                          // data server upload task (core 0)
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
  loopStep(STEP_RAW);       rawService(millis());
  loopStep(STEP_PASS);
  if (rebootAt && (int32_t)(millis() - rebootAt) >= 0) {
    rawStop("restart", true);          // the block being filled goes to flash; the capture resumes after boot
    ESP.restart();
  }
  delay(2);
}
