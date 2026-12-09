// ICE-SENSE node, edge-first.
//
//   sensor task (core 1): read LM75A / MCP3426 on Wire and FDC2214 on Wire1 -> aggregate one window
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
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>
#include <stdarg.h>
#include <sys/time.h>
#include <deque>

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
#ifndef SKIP_LOGIN          // testing switch, set in secrets.h (see secrets.h.example); off unless defined there
#define SKIP_LOGIN 0
#endif

#if MQTT_ENABLED
  #include <PubSubClient.h>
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
  void println(const char* s) { Serial.println(s); conWrite(s, strlen(s)); conWrite("\n", 1); }
  void printf(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
    char sb[256]; char* b = sb; va_list a;
    va_start(a, fmt); int n = vsnprintf(sb, sizeof sb, fmt, a); va_end(a);
    if (n < 0) return;
    if ((size_t)n >= sizeof sb) {
      char* big = (char*)malloc((size_t)n + 1);
      if (big) { va_start(a, fmt); vsnprintf(big, (size_t)n + 1, fmt, a); va_end(a); b = big; }
      else n = sizeof sb - 1;
    }
    Serial.printf("%s", b); conWrite(b, (size_t)n);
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
static HeaterThermostat heater({HEATER_ENABLED != 0, HEATER_ON_BELOW_C, HEATER_OFF_ABOVE_C, HEATER_HARD_MAX_C,
                                HEATER_MIN_ON_MS, HEATER_MIN_OFF_MS, HEATER_MAX_ON_MS, HEATER_COOLDOWN_MS});
static volatile float gHeaterTempC = NAN;
static volatile uint32_t gHeaterTempMs = 0;   // 0 = no reading yet
static bool heaterOn = false;                  // the heater pin as driven (thermostat or manual test)

// Manual output test from the web page: 0 = automatic, 1 = forced on, -1 = forced off.
// RAM only, never saved; ends by itself after MANUAL_OUTPUT_MS.
struct ManualOut { int8_t mode = 0; uint32_t untilMs = 0; };
static ManualOut relayMan, heaterMan;
static bool manualEnded(ManualOut& m, uint32_t now) {   // true once, when a forced state runs out
  if (!m.mode || (int32_t)(now - m.untilMs) < 0) return false;
  m.mode = 0;
  return true;
}
static uint32_t manualLeftS(const ManualOut& m) { return m.mode ? (uint32_t)(m.untilMs - millis()) / 1000 : 0; }

static MCP3426 mcp3426(Wire, MCP3426_I2C_ADDRESS);
static FDC2214 fdc2214(Wire1, FDC2214_I2C_ADDRESS, PIN_FDC2214_SD);

// ============================================================================ settings
struct Settings {
  uint32_t version = 0;
  uint32_t windowMs = DEFAULT_WINDOW_S * 1000UL;
  float capBase = NAN;      // FDC2214 channel-0 code of the clean sensor; NAN = never captured
  float resBase = NAN;      // mean front/back MCP3426 differential voltage at baseline (informational)
  uint64_t baseTs = 0;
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
  static uint8_t blk[2][4096];
  if (esp_partition_read(p, 0, blk[0], 4096) != ESP_OK || esp_partition_read(p, 4096, blk[1], 4096) != ESP_OK) return false;
  const uint32_t have = lfsguard::blockCount(blk[0], blk[1], 4096), fit = p->size / 4096;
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

struct RawWindow {          // sensor task -> main loop
  uint64_t startStamp, endStamp;
  uint32_t durationMs, tempFailures, resFrontFailures, resBackFailures;
  bool fdcFault;
  bool resFrontOpen, resFrontShort, resBackOpen, resBackShort;
  double resFrontOhm, resBackOhm, resFrontLog10, resBackLog10;
  RStats cap, resFrontV, resBackV, temp;
};

static Stats stCap, stResVFront, stResVBack, stTemp;
static uint32_t tempFailures = 0, windowStartMs = 0;
static uint32_t windowResFrontFailures = 0, windowResBackFailures = 0;
static bool windowFdcFault = false;
static uint64_t windowStartStamp = 0;
static float rollCap[ROLL_LEN], rollResVFront[ROLL_LEN], rollResVBack[ROLL_LEN];
static int rollN = 0, rollPos = 0;
static SemaphoreHandle_t rollMux;
// Latest single sample of every sensor, not averaged, for the page's "Raw readings" tab (GET /api/raw).
// Written by the sensor task under rollMux. Index 0 = front / main-PCB LM75A, 1 = back / sensor-board LM75A.
struct RawNow {
  uint32_t samples;                                   // sensorTick() calls since boot
  // *Ms = millis() of the last GOOD reading (0 = none yet); *Ok / *Err describe the latest attempt.
  uint32_t capMs; bool capOk; uint8_t capErr; uint32_t capCode; uint16_t capStatus;
  uint32_t resMs[2]; bool resOk[2], resSat[2]; uint8_t resErr[2]; int32_t resCode[2]; float resV[2];
  uint32_t tMs[2]; bool tOk[2]; uint8_t tErr[2]; float tC[2];
};
static RawNow rawNow{};
static QueueHandle_t winQueue;
static volatile uint32_t winDropped = 0;

struct Hist { uint32_t ms; uint8_t state, defrost; float thick, cap, resl, temp, counts, chipTemp, capTemp; };
static Hist hist[HISTORY_LEN];
static int histN = 0, histHead = 0;

struct Last {
  bool valid = false;
  State state = State::Unknown;
  double thick = 0, cap = NAN, resl = NAN, resFrontLog10 = NAN, resBackLog10 = NAN, temp = NAN, counts = NAN;
  bool defrost = false, relayOn = false;
  uint32_t sinceMs = 0;
} last;
static bool tempFaultActive = false, resFrontFaultActive = false, resBackFaultActive = false, fdcFaultActive = false;

static char deviceId[24];
// ---- WiFi: own access point (always on) + optional station on another network (factory WiFi).
// Station credentials and the mDNS name live in NVS; the password is never sent back to a browser.
static char apSsid[40], staSsid[33], staPass[65], hostName[33];
static bool staApplyPending = false;
static uint32_t staApplyAt = 0, staLastTry = 0;
static uint8_t staTries = 0;
static volatile uint8_t staLastReason = 0;   // last disconnect reason from the WiFi driver, 0 = none
static uint32_t bootCount = 0, seqCounter = 0;

struct OutMsg { String topic; String payload; };
static std::deque<OutMsg> outq;
static uint32_t txOk = 0, txFail = 0, dropped = 0, reconnects = 0;
static String cmdInbox;
static uint32_t rebootAt = 0, nextStatusMs = 0;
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
[[maybe_unused]] static bool bootEventSent = false;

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
[[maybe_unused]] static String topicFor(const char* suffix) { return String("ice/v1/") + deviceId + "/" + suffix; }

static const char* chipName() {
  String m = ESP.getChipModel();
  if (m.startsWith("ESP32-S3")) return "ESP32-S3";
  if (m.startsWith("ESP32-S2")) return "ESP32-S2";
  if (m.startsWith("ESP32-C3")) return "ESP32-C3";
  if (m.startsWith("ESP32")) return "ESP32";
  return "other";
}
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
  cfg.resBase = prefFloat("resbase", NAN);
  cfg.baseTs = prefs.getULong64("basets", 0);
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
  staTries = 0; staLastReason = 0; staLastTry = millis();
  if (staSsid[0]) WiFi.begin(staSsid, staPass);
}
static void saveSettings() {
  prefs.putUInt("cfgver", cfg.version);
  prefs.putUInt("winms", cfg.windowMs);
  prefs.putUInt("relayen", cfg.relayEnabled ? 1 : 0);
  prefs.putUInt("log_en", cfg.logEnabled ? 1 : 0);
  prefs.putUInt("log_int", cfg.logIntervalS);
  prefs.putUInt("log_ret_h", cfg.logRetentionH);
  prefs.putFloat("capbase", isnan(cfg.capBase) ? 0.0f : cfg.capBase);   // 0 = not captured
  prefs.putFloat("resbase", isnan(cfg.resBase) ? 0.0f : cfg.resBase);
  prefs.putULong64("basets", cfg.baseTs);
  const P& p = det.params();
  for (int i = 0; i < NPARAMS; i++) prefs.putFloat(PARAMS[i].key, (float)paramGet(p, PARAMS[i]));
}

// ============================================================================ sensors (sensor task)
// Error names for the console and /api/raw (index = the driver's Error value).
static const char* fdcErrorName(uint8_t e) {
  static const char* const n[] = {"ok", "I2C error", "no conversion ready (timeout)", "wrong manufacturer ID",
                                  "wrong device ID", "sensor not oscillating / error flag", "invalid config", "not configured",
                                  "result out of range"};
  return e < sizeof n / sizeof *n ? n[e] : "error";
}
static const char* mcpErrorName(uint8_t e) {
  static const char* const n[] = {"ok", "I2C error (no answer)", "no conversion ready (timeout)", "invalid config", "saturated"};
  return e < sizeof n / sizeof *n ? n[e] : "error";
}
static const char* lm75ErrorName(uint8_t e) {
  static const char* const n[] = {"ok", "I2C error (no answer)", "timeout", "invalid data"};
  return e < sizeof n / sizeof *n ? n[e] : "error";
}
static void initSensors() {
  pinMode(PIN_FDC2214_INTB, INPUT);
  Wire.begin(PIN_I2C_A_SDA, PIN_I2C_A_SCL, I2C_CLOCK_HZ);
  Wire1.begin(PIN_I2C_B_SDA, PIN_I2C_B_SCL, I2C_CLOCK_HZ);
  Wire.setTimeOut(I2C_TIMEOUT_MS);
  Wire1.setTimeOut(I2C_TIMEOUT_MS);

  LM75A::Error temperatureError;
  if (lm75.begin(I2C_TIMEOUT_MS, temperatureError))
    Console.printf("Main PCB temperature sensor (LM75A, Wire 0x%02X) ok\n", LM75_MAIN_ADDRESS);
  else
    Console.printf("Main PCB temperature sensor (LM75A, Wire 0x%02X) first read failed: %s\n", LM75_MAIN_ADDRESS,
                   lm75ErrorName((uint8_t)temperatureError));

  LM75A::Error sensorTempError;
  if (lm75Sensor.begin(I2C_TIMEOUT_MS, sensorTempError))
    Console.printf("Sensor board temperature sensor (LM75A, Wire1 0x%02X) ok\n", LM75_SENSOR_ADDRESS);
  else
    Console.printf("Sensor board temperature sensor (LM75A, Wire1 0x%02X) first read failed: %s\n",
                   LM75_SENSOR_ADDRESS, lm75ErrorName((uint8_t)sensorTempError));

  MCP3426::Error adcError;
  if (!mcp3426.begin(I2C_TIMEOUT_MS, adcError))
    Console.printf("Resistance ADC (MCP3426, Wire 0x%02X) reset failed: %s\n", mcp3426.address(),
                   mcpErrorName((uint8_t)adcError));
  FDC2214::Config fdcConfig{FDC2214_RCOUNT_CH0, FDC2214_SETTLECOUNT_CH0,
                            FDC2214_CLOCK_DIVIDERS_CH0, FDC2214_DRIVE_CURRENT_CH0,
                            FDC2214_CONFIG_CH0, FDC2214_MUX_CONFIG_CH0,
                            FDC2214_ERROR_CONFIG, FDC2214_TANK_SETTINGS_VALID != 0};
  FDC2214::Error fdcError;
  const uint8_t a = FDC2214_I2C_ADDRESS;
  bool fdcReady = fdc2214.begin(fdcConfig, I2C_TIMEOUT_MS, FDC2214_POWERUP_DELAY_MS,
                                FDC2214_RESET_DELAY_MS, fdcError);
  if (!fdcReady) {
    if (fdcError == FDC2214::Error::NotConfigured)
      Console.printf("FDC2214 detected at 0x%02X but tank settings are not configured\n", a);
    else
      Console.printf("FDC2214 init failed at 0x%02X (%u)\n", a, (unsigned)fdcError);
  }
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

static bool readResistiveVoltage(uint8_t channel, float& volts, int32_t& code, bool& saturated,
                                 MCP3426::Error& error) {
  code = 0;
  saturated = false;
  return mcp3426.readVoltage(channel, MCP3426_RESOLUTION_BITS, MCP3426_GAIN,
                             MCP3426_CONTINUOUS, MCP3426_CONVERSION_TIMEOUT_MS,
                             MCP3426_REFERENCE_V, code, volts, saturated, error);
}

static void resetWindow() {
  stCap.reset(); stResVFront.reset(); stResVBack.reset(); stTemp.reset();
  tempFailures = 0;
  windowResFrontFailures = windowResBackFailures = 0;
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
  const char* why;
  switch (e) {
    case FDC2214::Error::I2c: why = "I2C read failed"; break;
    case FDC2214::Error::Timeout: why = "no conversion ready in time (STATUS.CH0_UNREADCONV not set: asleep or no clock?)"; break;
    case FDC2214::Error::DeviceStatus:
      why = (st & (1u << 11)) || (msb & (1u << 13))
                ? "watchdog timeout: sensor not oscillating (coil/electrode, IDRIVE, FIN_SEL)"
                : "error flag set";
      break;
    case FDC2214::Error::OutOfRange:
      why = (msb & 0x0FFF) == 0 ? "result 0x0000000 (under range)" : "result 0xFFFFFFF (over range)";
      break;
    default: why = "other"; break;
  }
  Console.printf("FDC2214 read failed (%u x since last report): %s. STATUS 0x%04X [ERR_CHAN %u%s%s%s%s%s], DATA_MSB 0x%04X\n",
                 (unsigned)count, why, st, (unsigned)(st >> 14), (st & (1u << 11)) ? " WD" : "",
                 (st & (1u << 10)) ? " AMP_HIGH" : "", (st & (1u << 9)) ? " AMP_LOW" : "",
                 (st & (1u << 6)) ? " DRDY" : "", (st & (1u << 3)) ? " UNREAD0" : "", msb);
  lastKind = (int)e; lastMs = millis(); count = 0;
}

// Sensor amplitude outside 1.2-1.8 Vpk (DATA_CH0.CH0_ERR_AW): the sample is kept, only reported (first, then every 60 s).
static void reportFdcAmplitudeWarning() {
  static uint32_t lastMs = 0, count = 0;
  static bool once = false;
  count++;
  if (once && millis() - lastMs < 60000) return;
  const uint16_t st = fdc2214.lastStatus();
  Console.printf("FDC2214 amplitude warning (%u x since last report): sensor oscillation outside 1.2-1.8 Vpk%s, "
                 "adjust IDRIVE (DRIVE_CURRENT_CH0). Samples are still used.\n", (unsigned)count,
                 (st & (1u << 10)) ? " (too high)" : (st & (1u << 9)) ? " (too low)" : "");
  once = true; lastMs = millis(); count = 0;
}

// One sample; closes the window when its time is up. Called by the sensor task (or by the host test).
static void sensorTick() {
  uint32_t capCode = 0;
  FDC2214::Error fdcError;
  const bool capOk = fdc2214.readCode(FDC2214_CONVERSION_TIMEOUT_MS, capCode, fdcError);
  if (capOk) { stCap.add(capCode); if (fdc2214.lastAmplitudeWarning()) reportFdcAmplitudeWarning(); }
  else { windowFdcFault = true; reportFdcFailure(fdcError); }

  float frontVolts = NAN, backVolts = NAN;
  int32_t resCode[2] = {0, 0};
  bool resSat[2] = {false, false};
  MCP3426::Error resErr[2];
  const bool frontOk = readResistiveVoltage(MCP3426_CHANNEL_FRONT, frontVolts, resCode[0], resSat[0], resErr[0]);
  if (frontOk) stResVFront.add(frontVolts); else windowResFrontFailures++;
  const bool backOk = readResistiveVoltage(MCP3426_CHANNEL_BACK, backVolts, resCode[1], resSat[1], resErr[1]);
  if (backOk) stResVBack.add(backVolts); else windowResBackFailures++;
  bool tempRead = false, tOk[2] = {false, false};
  float tC[2] = {NAN, NAN};
  LM75A::Error tErr[2] = {LM75A::Error::None, LM75A::Error::None};

  static uint32_t lastTempReadMs = 0;
  static bool tempReadYet = false;
  if (!tempReadYet || millis() - lastTempReadMs >= TEMP_READ_INTERVAL_MS) {
    tempReadYet = true;
    lastTempReadMs = millis();
    float mainC = NAN, sensorC = NAN;
    LM75A::Error mainError, sensorError;
    const bool mainOk = lm75.readTemperatureC(mainC, mainError);
    const bool sensorOk = lm75Sensor.readTemperatureC(sensorC, sensorError);
    tempRead = true;
    tOk[0] = mainOk; tOk[1] = sensorOk; tC[0] = mainC; tC[1] = sensorC; tErr[0] = mainError; tErr[1] = sensorError;
    capTempC = sensorOk ? sensorC : NAN;
    const bool detectorOk = (TEMP_SOURCE_DETECTOR == 0) ? mainOk : sensorOk;
    const float detectorC = (TEMP_SOURCE_DETECTOR == 0) ? mainC : sensorC;
    if (detectorOk) stTemp.add(detectorC); else tempFailures++;
    const bool heaterOk = (TEMP_SOURCE_HEATER == 0) ? mainOk : sensorOk;
    if (heaterOk) {
      gHeaterTempC = (TEMP_SOURCE_HEATER == 0) ? mainC : sensorC;
      gHeaterTempMs = millis();
    }
  }

  xSemaphoreTake(rollMux, portMAX_DELAY);
  rollCap[rollPos] = capOk ? (float)capCode : NAN;
  rollResVFront[rollPos] = isfinite(frontVolts) ? frontVolts : NAN;
  rollResVBack[rollPos] = isfinite(backVolts) ? backVolts : NAN;
  rollPos = (rollPos + 1) % ROLL_LEN;
  if (rollN < ROLL_LEN) rollN++;
  const uint32_t now = millis();
  rawNow.samples++;
  rawNow.capOk = capOk; rawNow.capErr = (uint8_t)(capOk ? FDC2214::Error::None : fdcError);
  if (capOk) { rawNow.capCode = capCode; rawNow.capMs = now ? now : 1; }
  rawNow.capStatus = fdc2214.lastStatus();
  const bool resOk[2] = {frontOk, backOk};
  const float resV[2] = {frontVolts, backVolts};
  for (int i = 0; i < 2; i++) {
    rawNow.resOk[i] = resOk[i]; rawNow.resErr[i] = (uint8_t)resErr[i];
    if (resOk[i]) { rawNow.resCode[i] = resCode[i]; rawNow.resV[i] = resV[i]; rawNow.resSat[i] = resSat[i]; rawNow.resMs[i] = now ? now : 1; }
  }
  if (tempRead) {
    for (int i = 0; i < 2; i++) {
      rawNow.tOk[i] = tOk[i]; rawNow.tErr[i] = (uint8_t)tErr[i];
      if (tOk[i]) { rawNow.tC[i] = tC[i]; rawNow.tMs[i] = now ? now : 1; }
    }
  }
  xSemaphoreGive(rollMux);

  if (millis() - windowStartMs >= gWindowMs) {
    RawWindow w{};
    w.startStamp = windowStartStamp; w.endStamp = stampMs(); w.durationMs = millis() - windowStartMs;
    w.tempFailures = tempFailures; w.resFrontFailures = windowResFrontFailures;
    w.resBackFailures = windowResBackFailures; w.fdcFault = windowFdcFault;
    w.resFrontOhm = w.resBackOhm = w.resFrontLog10 = w.resBackLog10 = NAN;
    w.cap = snap(stCap); w.resFrontV = snap(stResVFront); w.resBackV = snap(stResVBack); w.temp = snap(stTemp);
    if (xQueueSend(winQueue, &w, 0) != pdTRUE) winDropped++;
    resetWindow();
  }
}
#ifndef ICE_HOST_TEST
static void sensorTask(void*) {
  const TickType_t period = pdMS_TO_TICKS(1000 / SAMPLE_RATE_HZ);
  initSensors();
  TickType_t wake = xTaskGetTickCount();
  for (;;) { sensorTick(); vTaskDelayUntil(&wake, period); }
}
#endif

// ============================================================================ outputs / history
static void relayApply() {
  last.relayOn = relayMan.mode ? relayMan.mode > 0 : cfg.relayEnabled && last.defrost;
  if (PIN_RELAY >= 0) digitalWrite(PIN_RELAY, last.relayOn ? RELAY_ACTIVE_LEVEL : !RELAY_ACTIVE_LEVEL);
}
static void heaterTick(uint32_t now) {
  const uint32_t sampleMs = gHeaterTempMs;
  const bool valid = sampleMs != 0 && (uint32_t)(now - sampleMs) <= HEATER_SENSOR_TIMEOUT_MS;
  bool on = heater.update(now, valid, valid ? gHeaterTempC : NAN);   // keeps running during a manual test
  if (manualEnded(heaterMan, now)) Console.println("[out] manual heater test ended: heater automatic");
  if (heaterMan.mode) on = heaterMan.mode > 0 && valid && gHeaterTempC < HEATER_HARD_MAX_C;
  heaterOn = on;
  digitalWrite(PIN_HEATER, on ? HEATER_ACTIVE_LEVEL : !HEATER_ACTIVE_LEVEL);
}
// Web page "Output test": output "relay" | "heater", mode "auto" | "on" | "off". Returns an error text or nullptr.
static const char* const ERR_NO_RELAY = "no relay output on this board (PIN_RELAY in config.h)";
static const char* setManual(const char* output, const char* mode) {
  int8_t m;
  if (!strcmp(mode, "auto")) m = 0;
  else if (!strcmp(mode, "on")) m = 1;
  else if (!strcmp(mode, "off")) m = -1;
  else return "'mode' must be auto, on or off";
  ManualOut* o;
  if (!strcmp(output, "relay")) {
    if (PIN_RELAY < 0) return ERR_NO_RELAY;
    o = &relayMan;
  } else if (!strcmp(output, "heater")) o = &heaterMan;
  else return "'output' must be relay or heater";
  o->mode = m;
  o->untilMs = millis() + MANUAL_OUTPUT_MS;
  if (o == &relayMan) relayApply(); else heaterTick(millis());
  if (m) Console.printf("[out] manual %s test: %s (automatic again in %lu min)\n", output, mode, MANUAL_OUTPUT_MS / 60000UL);
  else Console.printf("[out] manual %s test: auto\n", output);
  return nullptr;
}

static DataLog::Config logConfig() { return {cfg.logEnabled, cfg.logIntervalS, cfg.logRetentionH}; }

// One CSV record per due interval, plus one on every state or defrost-request change. The first record
// after power-up is marked "boot", so power cycles are visible in the log.
static void logWindow(bool changed) {
  if (!logReady || !cfg.logEnabled) return;
  const uint32_t now = millis();
  const char* trigger;
  if (logBootPending) trigger = "boot";
  else if (changed) trigger = "change";
  else if (dataLog.periodicDue(now)) trigger = "periodic";
  else return;
  char ts[24], cap[16] = "", counts[16] = "", resl[16] = "", temp[16] = "", chip[16] = "", capt[16] = "", line[240];
  utcIso(ts, sizeof ts);
  if (!isnan(last.cap)) snprintf(cap, sizeof cap, "%.3f", last.cap);
  if (!isnan(last.counts)) snprintf(counts, sizeof counts, "%.1f", last.counts);
  if (!isnan(last.resl)) snprintf(resl, sizeof resl, "%.4f", last.resl);
  if (!isnan(last.temp)) snprintf(temp, sizeof temp, "%.2f", last.temp);
  if (!isnan(chipTempC)) snprintf(chip, sizeof chip, "%.1f", chipTempC);
  const float capT = capTempC;
  if (!isnan(capT)) snprintf(capt, sizeof capt, "%.2f", capT);
  snprintf(line, sizeof line, "%lu,%.1f,%s,%s,%d,%s,%.3f,%d,%d,%s,%s,%s,%s,%s,%s\n", (unsigned long)bootCount, now / 1000.0,
           ts, trigger, (int)last.state, icedetect::stateName(last.state), last.thick, last.defrost ? 1 : 0,
           heaterOn ? 1 : 0, cap, counts, resl, temp, chip, capt);
  dataLog.append(line);
  if (strcmp(trigger, "change") != 0) dataLog.markPeriodic(now);
  logBootPending = false;
}

static void histPush(const Hist& h) {
  hist[(histHead + histN) % HISTORY_LEN] = h;
  if (histN < HISTORY_LEN) histN++; else histHead = (histHead + 1) % HISTORY_LEN;
}

// ============================================================================ messages (optional MQTT)
static void beginMessage(JsonDocument& doc, const char* type) {
  uint32_t s = seqCounter++;
  doc["schema_version"] = "1.0.0";
  doc["message_type"] = type;
  char id[64];
  snprintf(id, sizeof id, "%s-%lu-%lu", deviceId, (unsigned long)bootCount, (unsigned long)s);
  doc["message_id"] = String(id);
  doc["device_id"] = deviceId;
  doc["seq"] = s;
  doc["boot_count"] = bootCount;
  doc["ts"] = stampMs();
  doc["ts_source"] = !timeSynced() ? "uptime_only" : (clockSource == ClockSource::Manual ? "manual" : "ntp");
  doc["uptime_ms"] = (uint64_t)millis();
  doc["config_version"] = cfg.version;
  if (!mqttUp()) doc["buffered"] = true;
}
static void addFirmware(JsonDocument& doc) {
  JsonObject f = doc["firmware"].to<JsonObject>();
  f["version"] = FW_VERSION;
  f["chip"] = chipName();
  char sdk[32];
  snprintf(sdk, sizeof sdk, "%.31s", ESP.getSdkVersion());
  f["idf_version"] = String(sdk);
}
static void enqueue(const char* type, const JsonDocument& doc) {
#if MQTT_ENABLED
  OutMsg m;
  m.topic = topicFor(type);
  serializeJson(doc, m.payload);
  if (doc.overflowed() || m.payload.length() + m.topic.length() + 16 > MQTT_BUFFER_BYTES) { dropped++; return; }
  if (outq.size() >= OUTQ_MAX) { outq.pop_front(); dropped++; }
  outq.push_back(std::move(m));
#else
  (void)type; (void)doc;
#endif
}
static void flushQueue() {
#if MQTT_ENABLED
  int budget = 3;
  while (budget-- > 0 && mqtt.connected() && !outq.empty()) {
    OutMsg& m = outq.front();
    if (mqtt.publish(m.topic.c_str(), m.payload.c_str())) { txOk++; outq.pop_front(); } else { txFail++; break; }
  }
#endif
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

static void addResistiveChannel(JsonArray channels, const char* channelId, const RStats& voltage,
                                double resistanceOhm, double log10Resistance, bool openCircuit,
                                bool shortCircuit, uint32_t readFailures) {
  JsonObject channel = channels.add<JsonObject>();
  channel["channel_id"] = channelId;
  channel["kind"] = "resistive";
  JsonObject values = channel["resistive"].to<JsonObject>();
  if (voltage.n) values["voltage_v"] = rnd(voltage.mean, 4);
  if (isfinite(resistanceOhm)) values["resistance_ohm"] = rnd(resistanceOhm, 0);
  if (isfinite(log10Resistance)) values["log10_resistance"] = rnd(log10Resistance, 3);
  if (openCircuit) values["open_circuit"] = true;
  if (shortCircuit) values["short_circuit"] = true;

  const char* flags[3];
  int flagCount = 0;
  if (openCircuit) flags[flagCount++] = "open_circuit";
  if (shortCircuit) flags[flagCount++] = "short_circuit";
  if (readFailures) flags[flagCount++] = "sensor_disconnected";
  const char* quality = !voltage.n ? "bad" :
      ((shortCircuit || readFailures || !isfinite(resistanceOhm)) ? "uncertain" : "good");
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
  bool haveBase = !isnan(cfg.capBase) && cfg.capBase > 0;
  {
    JsonObject c = chs.add<JsonObject>();
    c["channel_id"] = "cap-1"; c["kind"] = "capacitive";
    JsonObject k = c["capacitive"].to<JsonObject>();
    if (w.cap.n) k["raw_counts"] = rnd(w.cap.mean, 1);
    if (haveBase && w.cap.n) k["delta_pct"] = rnd(capacitiveDeltaPct(cfg.capBase, w.cap.mean), 2);
    addStats(c, w.cap, 1);
    const char* fl[2]; int nf = 0;
    if (!haveBase) fl[nf++] = "baseline_invalid";
    if (!w.cap.n) fl[nf++] = "sensor_disconnected";
    addQuality(c, !w.cap.n ? "bad" : (haveBase ? "good" : "uncertain"), fl, nf);
  }
  addResistiveChannel(chs, "res-1", w.resFrontV, w.resFrontOhm, w.resFrontLog10,
                      w.resFrontOpen, w.resFrontShort, w.resFrontFailures);
  addResistiveChannel(chs, "res-2", w.resBackV, w.resBackOhm, w.resBackLog10,
                      w.resBackOpen, w.resBackShort, w.resBackFailures);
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
  st["health"] = (tempFaultActive || fdcFaultActive || resFrontFaultActive || resBackFaultActive) ? "degraded" : "ok";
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
  bool capBase = !isnan(cfg.capBase) && cfg.capBase > 0;
  JsonObject s1 = sensors.add<JsonObject>(); s1["channel_id"] = "cap-1"; s1["state"] = fdcFaultActive ? "fault" : "ok"; s1["baseline_valid"] = capBase;
  JsonObject s2 = sensors.add<JsonObject>(); s2["channel_id"] = "res-1"; s2["state"] = resFrontFaultActive ? "degraded" : "ok";
  JsonObject s3 = sensors.add<JsonObject>(); s3["channel_id"] = "res-2"; s3["state"] = resBackFaultActive ? "degraded" : "ok";
  JsonObject s4 = sensors.add<JsonObject>(); s4["channel_id"] = "temp-coil"; s4["state"] = tempFaultActive ? "fault" : "ok";
  enqueue("status", doc);
}

// ============================================================================ detection per window (main loop)
static void processWindow(RawWindow& w) {
  const resistive_model::Model model = resistanceModel();
  if (w.resFrontV.n) {
    resistive_model::Estimate estimate;
    if (resistive_model::resistanceFromVoltageDiff(w.resFrontV.mean, MCP3426_GAIN, model, estimate)) {
      w.resFrontOhm = estimate.resistanceOhm;
      w.resFrontLog10 = log10(estimate.resistanceOhm);
      w.resFrontOpen = estimate.openCircuit;
      w.resFrontShort = estimate.shortCircuit;
    } else w.resFrontFailures++;
  }
  if (w.resBackV.n) {
    resistive_model::Estimate estimate;
    if (resistive_model::resistanceFromVoltageDiff(w.resBackV.mean, MCP3426_GAIN, model, estimate)) {
      w.resBackOhm = estimate.resistanceOhm;
      w.resBackLog10 = log10(estimate.resistanceOhm);
      w.resBackOpen = estimate.openCircuit;
      w.resBackShort = estimate.shortCircuit;
    } else w.resBackFailures++;
  }

  bool haveBase = !isnan(cfg.capBase) && cfg.capBase > 0;
  icedetect::Input in;
  if (haveBase && w.cap.n) in.cap_delta_pct = capacitiveDeltaPct(cfg.capBase, w.cap.mean);
  in.res_log10 = combineResistance(w.resFrontOhm, w.resBackOhm);
  // Temperature is reported, but not used for detection: the sensors sit in heated cases, not on the coil.
  const float tempC = w.temp.n ? w.temp.mean : NAN;
#if FDC2214_DEBUG
  if (w.cap.n) {
    const uint16_t finSelect = (FDC2214_CLOCK_DIVIDERS_CH0 >> 12) & 0x03;
    const uint8_t inputDivider = finSelect == 1 ? 1 : (finSelect == 2 ? 2 : 0);
    const uint16_t referenceDivider = FDC2214_CLOCK_DIVIDERS_CH0 & 0x03FF;
    float frequencyHz = NAN, capacitancePf = NAN;
    const uint32_t code = (uint32_t)w.cap.mean;
    if (inputDivider && referenceDivider) {
      FDC2214::Error debugError;
      FDC2214::codeToFrequency(code, FDC2214_REFERENCE_CLOCK_HZ, referenceDivider,
                               inputDivider, frequencyHz, debugError);
      FDC2214::codeToCapacitancePf(code, FDC2214_REFERENCE_CLOCK_HZ, referenceDivider,
                                   inputDivider, FDC_TANK_L_UH, FDC_TANK_C_PF,
                                   capacitancePf, debugError);
    }
    Console.printf("FDC2214 code=%lu frequency_hz=%.3f capacitance_pf=%.3f\n",
                  (unsigned long)code, frequencyHz, capacitancePf);
  }
#endif

  const bool resFrontFault = w.resFrontShort || w.resFrontFailures > 0;
  const bool resBackFault = w.resBackShort || w.resBackFailures > 0;

  icedetect::Output out = det.step(in);
  State prev = last.state;
  bool prevDefrost = last.defrost;
  if (!last.valid || out.state != prev) last.sinceMs = millis();
  last.valid = true; last.state = out.state; last.thick = out.thickness_mm; last.defrost = out.defrost_request;
  last.cap = in.cap_delta_pct; last.resl = in.res_log10;
  last.resFrontLog10 = w.resFrontLog10; last.resBackLog10 = w.resBackLog10; last.temp = tempC;
  last.counts = w.cap.n ? w.cap.mean : NAN;
  relayApply();
  logWindow(out.state != prev || out.defrost_request != prevDefrost);

  Console.printf("%s thick=%.2f mm defrost=%d cap=%.2f%% R=%.2f temp=%.1f counts=%.0f\n", icedetect::stateName(last.state), last.thick, last.defrost, last.cap, last.resl, last.temp, last.counts);

  Hist h{millis(), (uint8_t)out.state, (uint8_t)out.defrost_request, (float)out.thickness_mm,
         (float)in.cap_delta_pct, (float)in.res_log10, tempC, w.cap.mean, chipTempC, capTempC};
  histPush(h);

  bool tempFault = w.temp.n == 0;
  if (tempFault != tempFaultActive) {
    tempFaultActive = tempFault;
    sendEvent("sensor_fault", tempFault ? "warning" : "info", tempFault ? "raised" : "cleared", "coil temperature sensor");
  }
  const bool fdcFault = w.fdcFault || w.cap.n == 0;
  if (fdcFault != fdcFaultActive) {
    fdcFaultActive = fdcFault;
    sendEvent("sensor_fault", fdcFault ? "warning" : "info", fdcFault ? "raised" : "cleared", "FDC2214 capacitive sensor");
  }
  if (resFrontFault != resFrontFaultActive || resBackFault != resBackFaultActive) {
    resFrontFaultActive = resFrontFault;
    resBackFaultActive = resBackFault;
    const bool resFault = resFrontFault || resBackFault;
    sendEvent("sensor_fault", resFault ? "warning" : "info", resFault ? "raised" : "cleared",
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

// ============================================================================ operations shared by web and MQTT
static bool applyParams(JsonObjectConst o, String& err) {
  P p = det.params();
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
  det.setParams(p);
  cfg.version++;
  saveSettings();
  return true;
}
static bool captureBaseline(String& err) {
  xSemaphoreTake(rollMux, portMAX_DELAY);
  int n = rollN, capN = 0, resN = 0;
  double a = 0, b = 0;
  for (int i = 0; i < n; i++) {
    if (isfinite(rollCap[i])) { a += rollCap[i]; capN++; }
    if (isfinite(rollResVFront[i])) { b += rollResVFront[i]; resN++; }
    if (isfinite(rollResVBack[i])) { b += rollResVBack[i]; resN++; }
  }
  xSemaphoreGive(rollMux);
  if (capN < BASELINE_MIN_SAMPLES) { err = "not enough capacitive samples yet, retry in a few seconds"; return false; }
  cfg.capBase = (float)(a / capN);
  cfg.resBase = resN ? (float)(b / resN) : NAN;
  cfg.baseTs = stampMs();
  cfg.version++;
  saveSettings();
  det.reset();
  last.state = State::Unknown; last.defrost = false; last.thick = 0;
  relayApply();
  sendEvent("baseline_updated", "notice", "instant", "baseline captured");
  return true;
}
static void setRelay(bool en) { cfg.relayEnabled = en; cfg.version++; saveSettings(); relayApply(); }

// ============================================================================ web server
static void stateJson(String& out) {
  JsonDocument d;
  d["device_id"] = deviceId; d["simulated"] = false; d["fw"] = FW_VERSION;
  d["algorithm"]["name"] = ICEDETECT_NAME; d["algorithm"]["version"] = ICEDETECT_VERSION;
  d["uptime_s"] = millis() / 1000; d["boot_count"] = bootCount; d["seq"] = seqCounter;
  d["state"] = (int)last.state; d["state_name"] = icedetect::stateName(last.state);
  d["thickness_mm"] = rnd(last.thick, 3); d["thickness_calibrated"] = false; d["defrost_request"] = last.defrost;
  JsonObject r = d["raw"].to<JsonObject>();
  setNum(r, "cap_delta_pct", last.cap, 3); setNum(r, "cap_counts", last.counts, 1);
  setNum(r, "res_log10", last.resl, 4);
  setNum(r, "res_front_log10", last.resFrontLog10, 4);
  setNum(r, "res_back_log10", last.resBackLog10, 4);
  setNum(r, "temp_c", last.temp, 3);
  d["baseline"]["captured"] = !isnan(cfg.capBase) && cfg.capBase > 0;
  d["baseline"]["cap_counts"] = isnan(cfg.capBase) ? 0.0 : (double)cfg.capBase;
  d["relay"]["enabled"] = cfg.relayEnabled; d["relay"]["on"] = last.relayOn;
  d["relay"]["fitted"] = PIN_RELAY >= 0;
  if (relayMan.mode) { d["relay"]["manual"] = relayMan.mode > 0 ? "on" : "off"; d["relay"]["manual_left_s"] = manualLeftS(relayMan); }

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

  JsonObject ht = d["heater"].to<JsonObject>();
  ht["on"] = heaterOn; ht["enabled"] = HEATER_ENABLED != 0;
  ht["on_below_c"] = HEATER_ON_BELOW_C; ht["off_above_c"] = HEATER_OFF_ABOVE_C; ht["hard_max_c"] = HEATER_HARD_MAX_C;
  if (gHeaterTempMs != 0) ht["temp_c"] = rnd(gHeaterTempC, 2);
  if (heaterMan.mode) { ht["manual"] = heaterMan.mode > 0 ? "on" : "off"; ht["manual_left_s"] = manualLeftS(heaterMan); }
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
  String c = web.header("Cookie");
  int i = c.indexOf("ice_sess=");
  if (i < 0) return nullptr;
  String t = c.substring(i + 9, i + 9 + 32);
  if (t.length() != 32) return nullptr;
  uint32_t now = millis();
  for (auto& s : sessions)
    if (s.tok[0] && now - s.ms < SESSION_MS && sameStr(s.tok, t.c_str())) return &s;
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
static void rawJson(String& out) {
  xSemaphoreTake(rollMux, portMAX_DELAY);
  const RawNow r = rawNow;
  xSemaphoreGive(rollMux);
  const uint32_t now = millis();
  JsonDocument d;
  d["uptime_ms"] = now; d["samples"] = r.samples; d["sample_rate_hz"] = SAMPLE_RATE_HZ;
  JsonArray a = d["sensors"].to<JsonArray>();
  char part[48];

  snprintf(part, sizeof part, "LM75A, Wire 0x%02X", LM75_MAIN_ADDRESS);
  JsonObject v = rawEntry(a, "temp_main", "Main PCB temperature", part, r.tOk[0], lm75ErrorName(r.tErr[0]), r.tMs[0], now);
  if (r.tMs[0]) v["temp_c"] = rnd(r.tC[0], 3); else v["temp_c"] = nullptr;
  snprintf(part, sizeof part, "LM75A, Wire1 0x%02X", LM75_SENSOR_ADDRESS);
  v = rawEntry(a, "temp_cap", "Capacitive temperature", part, r.tOk[1], lm75ErrorName(r.tErr[1]), r.tMs[1], now);
  if (r.tMs[1]) v["temp_c"] = rnd(r.tC[1], 3); else v["temp_c"] = nullptr;
  const float chipT = chipTempC;
  v = rawEntry(a, "temp_chip", "SoC temperature", "ESP32-S3 internal sensor", !isnan(chipT), "no reading", chipTempMs, now);
  if (chipTempMs) v["temp_c"] = rnd(chipT, 2); else v["temp_c"] = nullptr;

  snprintf(part, sizeof part, "FDC2214 CH0, Wire1 0x%02X", FDC2214_I2C_ADDRESS);
  v = rawEntry(a, "cap", "Capacitance", part, r.capOk, fdcErrorName(r.capErr), r.capMs, now);
  float freqHz = NAN, tankPf = NAN, sensorPf = NAN;
  if (r.capMs) {
    const uint16_t finSelect = (FDC2214_CLOCK_DIVIDERS_CH0 >> 12) & 0x03;
    const uint8_t inputDivider = finSelect == 1 ? 1 : (finSelect == 2 ? 2 : 0);
    const uint16_t referenceDivider = FDC2214_CLOCK_DIVIDERS_CH0 & 0x03FF;
    FDC2214::Error e;
    if (inputDivider != 0 && referenceDivider != 0) {
      if (!FDC2214::codeToFrequency(r.capCode, FDC2214_REFERENCE_CLOCK_HZ, referenceDivider, inputDivider, freqHz, e)) freqHz = NAN;
      if (!FDC2214::codeToCapacitancePf(r.capCode, FDC2214_REFERENCE_CLOCK_HZ, referenceDivider, inputDivider,
                                        FDC_TANK_L_UH, 0.0f, tankPf, e)) tankPf = NAN;
      if (!FDC2214::codeToCapacitancePf(r.capCode, FDC2214_REFERENCE_CLOCK_HZ, referenceDivider, inputDivider,
                                        FDC_TANK_L_UH, FDC_TANK_C_PF, sensorPf, e)) sensorPf = NAN;
    }
    v["code"] = r.capCode;
  } else v["code"] = nullptr;
  setNum(v, "freq_hz", freqHz, 1);
  setNum(v, "tank_pf", tankPf, 3);
  setNum(v, "sensor_pf", sensorPf, 3);
  char st[8];
  snprintf(st, sizeof st, "0x%04X", r.capStatus);
  v["status"] = st;

  const resistive_model::Model model = resistanceModel();
  for (int i = 0; i < 2; i++) {
    snprintf(part, sizeof part, "MCP3426 CH%d, Wire 0x%02X", (i == 0 ? MCP3426_CHANNEL_FRONT : MCP3426_CHANNEL_BACK) + 1,
             mcp3426.address());
    v = rawEntry(a, i ? "res_back" : "res_front", i ? "Resistance back" : "Resistance front", part, r.resOk[i],
                 mcpErrorName(r.resErr[i]), r.resMs[i], now);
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
  serializeJson(d, out);
}
static void sendState(int code = 200) { String s; stateJson(s); web.send(code, "application/json", s); }
static bool bodyJson(JsonDocument& d) {
  if (web.arg("plain").length() > 1024) { web.send(400, "text/plain", "body too large"); return false; }
  if (web.arg("plain").length() && deserializeJson(d, web.arg("plain"))) { web.send(400, "text/plain", "invalid JSON"); return false; }
  return true;
}
static void historyCsv() {
  web.setContentLength(CONTENT_LENGTH_UNKNOWN);
  web.send(200, "text/csv", "");
  web.sendContent("uptime_s,state,state_name,thickness_mm,defrost_request,cap_delta_pct,res_log10,temp_c,cap_counts,chip_temp_c,cap_temp_c\n");
  String chunk;
  char line[160];
  for (int i = 0; i < histN; i++) {
    const Hist& h = hist[(histHead + i) % HISTORY_LEN];
    auto f = [](char* b, size_t n, float v, const char* fmt) { if (isnan(v)) b[0] = 0; else snprintf(b, n, fmt, v); };
    char c1[16], c2[16], c3[16], c4[16], c5[16];
    f(c1, sizeof c1, h.cap, "%.3f"); f(c2, sizeof c2, h.resl, "%.4f"); f(c3, sizeof c3, h.temp, "%.3f");
    f(c4, sizeof c4, h.chipTemp, "%.1f"); f(c5, sizeof c5, h.capTemp, "%.2f");
    snprintf(line, sizeof line, "%.1f,%u,%s,%.3f,%u,%s,%s,%s,%.1f,%s,%s\n", h.ms / 1000.0, h.state,
             icedetect::stateName((State)h.state), h.thick, h.defrost, c1, c2, c3, h.counts, c4, c5);
    chunk += line;
    if (chunk.length() > 1200) { web.sendContent(chunk); chunk = ""; }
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
    String s; rawJson(s); web.send(200, "application/json", s);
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
    String err;
    if (!d.is<JsonObject>()) { web.send(400, "text/plain", "JSON object expected"); return; }
    if (applyParams(d.as<JsonObjectConst>(), err)) sendState(); else web.send(400, "text/plain", err);
  });
  web.on("/api/params/defaults", HTTP_POST, []() {
    if (!authed()) return;
    det.setParams(P());
    cfg.version++;
    saveSettings();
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
    rebootAt = millis() + 1500; if (!rebootAt) rebootAt = 1;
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
    cfg.version++;
    saveSettings();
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
    dataLog.stream([](const char* b, size_t n) { web.sendContent(b, n); });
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
    String s; serializeJson(d, s); web.send(200, "application/json", s);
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
    String s; serializeJson(r, s); web.send(200, "application/json", s);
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
    while ((n = f.read((uint8_t*)b, sizeof b)) > 0) web.sendContent(b, n);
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
    String s; serializeJson(r, s); web.send(200, "application/json", s);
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
    String out;
    serializeJson(d, out);
    web.send(200, "application/json", out);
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

// ============================================================================ MQTT commands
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
static void handleCommand(const String& raw) {
  JsonDocument d;
  if (deserializeJson(d, raw)) return;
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
    JsonVariantConst pv = c["algorithm"]["parameters"];
    if (!pv.isNull() && !applyParams(pv.as<JsonObjectConst>(), err)) { sendAck(cmdId, "rejected", "E_BAD_CONFIG", err.c_str()); return; }
    if (!wi.isNull()) { cfg.windowMs = (uint32_t)(win * 1000); gWindowMs = cfg.windowMs; cfg.version++; saveSettings(); }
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
    rebootAt = millis() + 1500; if (!rebootAt) rebootAt = 1;
  } else {
    sendAck(cmdId, "unsupported", "E_UNSUPPORTED");
  }
}
#if MQTT_ENABLED
static void onMqttMessage(char*, byte* payload, unsigned int len) {
  if (cmdInbox.length() == 0) cmdInbox.concat((const char*)payload, len);
}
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
    enqueue("event", doc);
    bootEventSent = true;
  }
  nextStatusMs = millis();
}
#endif
static void serviceNetwork(uint32_t now) {
  static uint32_t lastMqttTry = (uint32_t)-5000;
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
  if (staSsid[0] && !up) {
    const uint32_t every = staTries < STA_FAST_TRIES ? STA_RETRY_FAST_MS : STA_RETRY_SLOW_MS;
    if (now - staLastTry > every && WiFi.scanComplete() != WIFI_SCAN_RUNNING) {   // never abort a scan
      staLastTry = now;
      if (staTries < 255) staTries++;
      Console.printf("WiFi: not connected to \"%s\" (%s), retrying\n", staSsid, staStatusText());
      WiFi.disconnect(); WiFi.begin(staSsid, staPass);
    }
    return;
  }
#if MQTT_ENABLED
  if (WiFi.status() != WL_CONNECTED) return;
  if (!mqtt.connected()) { if (now - lastMqttTry > 5000) { lastMqttTry = now; connectMqtt(); } return; }
  mqtt.loop();
#else
  (void)lastMqttTry;
#endif
}

// ============================================================================ arduino entry points
void setup() {
  consoleBegin();
  Console.begin(115200);
  delay(200);

  if (PIN_RELAY >= 0) {
    pinMode(PIN_RELAY, OUTPUT);
    digitalWrite(PIN_RELAY, !RELAY_ACTIVE_LEVEL);
  }
  pinMode(PIN_HEATER, OUTPUT);
  digitalWrite(PIN_HEATER, !HEATER_ACTIVE_LEVEL);

  prefs.begin("ice", false);
  loadSettings();
  conSave = prefs.isKey("con_save") && prefs.getUInt("con_save", 0);
  bootCount = prefs.getUInt("boot", 0) + 1;
  prefs.putUInt("boot", bootCount);
  snprintf(deviceId, sizeof deviceId, "esp32-%012llx", (unsigned long long)ESP.getEfuseMac());
  readChipTemp(millis());
  Console.printf("\n%s fw %s boot #%lu, chip %.1f C\n", deviceId, FW_VERSION, (unsigned long)bootCount, chipTempC);
  if (!strcmp(UI_PASS, "change-me-now")) Console.println("WARNING: default UI password, change it in secrets.h");

  dropOversizedFs("spiffs");
  dropOversizedFs(LOG_PARTITION_LABEL);
  if (!LittleFS.begin(true)) Console.println("WARNING: web filesystem mount failed, no web page");
  logFsMounted = LogFS.begin(true, LOG_MOUNT_PATH, 5, LOG_PARTITION_LABEL);
  if (!logFsMounted)
    Console.println("WARNING: log filesystem mount failed (partition \"" LOG_PARTITION_LABEL "\" missing?), no data log");
  logReady = dataLog.begin(logConfig());
  Console.printf("Data log %s: %lu records, %lu bytes, %s every %lu s, keep %lu h; flash %lu/%lu bytes used\n",
                logReady ? "ready" : "FAILED", (unsigned long)dataLog.records(), (unsigned long)dataLog.bytes(),
                cfg.logEnabled ? "on" : "off", (unsigned long)cfg.logIntervalS, (unsigned long)cfg.logRetentionH,
                (unsigned long)LogFS.usedBytes(), (unsigned long)LogFS.totalBytes());

  loadNet();
  WiFi.persistent(false);              // credentials live in our NVS keys only, not in the WiFi driver's
  WiFi.setHostname(hostName);          // DHCP name on the factory network; must be set before WiFi.mode()
  WiFi.mode(WIFI_AP_STA);
  snprintf(apSsid, sizeof apSsid, "%s%s", AP_SSID_PREFIX, deviceId + strlen(deviceId) - 4);
  WiFi.softAP(apSsid, AP_PASS);
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) { staLastReason = info.wifi_sta_disconnected.reason; },
               ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  if (!dnsServer.start(53, "*", IPAddress(192, 168, 4, 1)))
    Console.println("WARNING: DNS responder failed to start");
  sntp_set_time_sync_notification_cb([](struct timeval*) { clockSource = ClockSource::Ntp; });
  configTime(0, 0, "pool.ntp.org", "time.google.com");   // syncs whenever a network with internet is joined
  WiFi.setAutoReconnect(true);
  if (staSsid[0]) WiFi.begin(staSsid, staPass);
  staLastTry = millis();
  startMdns();
  printNetSummary();
#if MQTT_ENABLED
  #ifdef MQTT_USE_TLS
  netClient.setCACert(MQTT_CA_CERT);
  #endif
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(MQTT_BUFFER_BYTES);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(5);
#endif
  setupWeb();

  rollMux = xSemaphoreCreateMutex();
  winQueue = xQueueCreate(WIN_QUEUE_LEN, sizeof(RawWindow));
  resetWindow();
#ifdef ICE_HOST_TEST
  initSensors();
#else
  xTaskCreatePinnedToCore(sensorTask, "sensor", 4096, nullptr, 3, nullptr, 1);
#endif
  nextStatusMs = millis() + STATUS_INTERVAL_S * 1000UL;
}

void loop() {
  uint32_t now = millis();
  heaterTick(now);
  if (manualEnded(relayMan, now)) { relayApply(); Console.println("[out] manual relay test ended: relay automatic"); }
  readChipTemp(now);
  consoleService(now);
  dnsServer.processNextRequest();
  web.handleClient();
  serviceNetwork(now);
  if (cmdInbox.length()) { String raw = cmdInbox; cmdInbox = ""; handleCommand(raw); }
  RawWindow w;
  while (xQueueReceive(winQueue, &w, 0) == pdTRUE) processWindow(w);
  if ((int32_t)(now - nextStatusMs) >= 0) { sendStatus(); nextStatusMs = now + STATUS_INTERVAL_S * 1000UL; }
  flushQueue();
  if (rebootAt && (int32_t)(millis() - rebootAt) >= 0) ESP.restart();
  delay(2);
}
