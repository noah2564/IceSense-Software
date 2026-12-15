// Runs the REAL firmware main.cpp on the PC against fake hardware. A synthetic frost/defrost cycle is
// replayed through simulated I2C sensors; HTTP requests are issued like a browser would; every MQTT message the
// firmware would publish goes to stdout (TOPIC<TAB>PAYLOAD), HTTP exchanges to http.tsv.
#define ICE_HOST_TEST 1
#include <cstdlib>
#include <fstream>
#include <string>
#include <set>
#include <vector>
#include "main.cpp"

SerialStub Serial; EspStub ESP; WiFiStub WiFi; MDNSStub MDNS; LittleFSStub LittleFS;
#if SERVER_UPLOAD_ENABLED
const uint8_t srvCaBundle[2] asm("_binary_certs_x509_crt_bundle_bin_start") = {0, 0};   // board: embedded CA list
#endif
uint32_t g_millis = 0;
int64_t g_set_time_ms = -1;
sntp_sync_time_cb_t g_sntp_cb = nullptr;
double g_temperature_c = 0, g_cap_temperature_c = NAN, g_cap_delta_pct = 0, g_trace_log10r = 0;
PinStub g_pins[49];
bool g_broker_up = false;
TwoWire Wire(false), Wire1(true);
std::vector<LedWrite> g_led;

struct Row { double temp, cap, log10r; };
static std::vector<Row> trace;
static FILE* httpLog;
static uint32_t ip4(int a, int b, int c, int d) { return (uint32_t)IPAddress(a, b, c, d); }
static bool delegateIs(const char* name, uint32_t ip) { auto& m = g_mdns_delegates(); return m.size() == 1 && m.count(name) && m[name] == ip; }
static bool outHas(const char* t) { return web.out.find(t) != std::string::npos; }
static bool ledIs(const LedWrite& w, int r, int g, int b) { return w.r == r && w.g == g && w.b == b; }
static const LedWrite* ledAt(uint32_t ms) {   // the colour showing at `ms`
  const LedWrite* p = nullptr;
  for (auto& w : g_led) { if (w.ms > ms) break; p = &w; }
  return p;
}
static std::string sessionCookie;   // browser cookie jar: set by POST /login, sent with every "auth" request

// ---- raw capture: decode a file / upload body / download with lib/rawcapture
struct RawDec {
  bool ok = false;                     // every record readable, first one the session record, all blocks of it
  int sessionRecords = 0;
  uint32_t session = 0;
  std::string json;
  std::vector<rawcapture::BlockHead> heads;
  std::vector<rawcapture::Sample> samples;
};
static RawDec rawDecode(const std::string& d) {
  RawDec r;
  size_t at = 0;
  bool good = true;
  while (at < d.size() && good) {
    uint8_t type, ver; const uint8_t* pl; uint16_t len;
    const size_t n = rawcapture::readRecord((const uint8_t*)d.data() + at, d.size() - at, type, ver, pl, len);
    if (!n) { good = false; break; }
    if (type == rawcapture::TYPE_SESSION) {
      if (at) good = false;            // only at the start
      r.sessionRecords++;
      r.json.assign((const char*)pl, len);
      JsonDocument j;
      good = good && !deserializeJson(j, r.json) && rawParseSes(j["session"] | "", r.session);
    } else if (type == rawcapture::TYPE_BLOCK) {
      rawcapture::BlockHead h; rawcapture::Sample sm[RAW_BLOCK_SAMPLES];
      good = good && r.sessionRecords == 1 && rawcapture::decodeBlock(pl, len, h, sm, RAW_BLOCK_SAMPLES) && h.session == r.session;
      if (good) { r.heads.push_back(h); r.samples.insert(r.samples.end(), sm, sm + h.n); }
    }
    at += n;
  }
  r.ok = good && r.sessionRecords == 1;
  return r;
}
static bool seqsFrom(const RawDec& r, uint32_t first) {   // blocks first, first+1, ... without gaps
  for (size_t i = 0; i < r.heads.size(); i++) if (r.heads[i].seq != first + i) return false;
  return true;
}
static std::string rawFile(uint32_t ses, int part) { char p[40]; rawPath(p, sizeof p, ses, (uint16_t)part); return LogFS.files.count(p) ? LogFS.files[p] : std::string(); }

#if SERVER_UPLOAD_ENABLED
// ---- scripted data server (stubs/HTTPClient.h): the harness switches the mode over the run
static const char* SRV_TOKEN = "AT-hostcheck0123456789abcdef0123456789abcd";
static const char* SRV_TIME = "2026-12-13T10:15:00Z";
enum SrvMode { M_OK, M_500, M_401, M_413_ONCE, M_400_ONCE, M_TIMEOUT, M_HTML };
static SrvMode srvMode = M_OK;
static std::set<uint32_t> srvStored;      // uptime_ms of rows the fake server keeps
enum RawMode { R_OK, R_413_ONCE, R_400_ONCE };
static RawMode rawMode = R_OK;
static std::set<std::pair<uint32_t, uint32_t>> rawStored;   // (session, seq) the fake server keeps
static HttpReply rawFake(const HttpReq& r) {      // <url>/api/raw.php
  const std::string J = "application/json";
  if (rawMode == R_413_ONCE) { rawMode = R_OK; return {413, R"({"ok":false,"error":"Body too large."})", J}; }
  if (rawMode == R_400_ONCE) { rawMode = R_OK; return {400, R"x({"ok":false,"error":"block 0: bad CRC (test)"})x", J}; }
  const RawDec d = rawDecode(r.body);
  if (!d.ok || d.heads.empty()) return {400, R"({"ok":false,"error":"malformed raw upload"})", J};
  int stored = 0, dup = 0;
  for (auto& h : d.heads) (rawStored.insert({h.session, h.seq}).second ? stored : dup)++;
  char b[200];
  snprintf(b, sizeof b, R"({"ok":true,"session":"%08x","stored":%d,"duplicates":%d,"server_time":"%s"})", d.session, stored, dup, SRV_TIME);
  return {200, b, J};
}
static std::vector<HttpReq> rawReqs() {
  std::vector<HttpReq> v;
  for (auto& q : g_http.log) if (q.url.find("/api/raw.php") != std::string::npos) v.push_back(q);
  return v;
}
static HttpReply fakeServer(const HttpReq& r) {
  const std::string J = "application/json";
  if (r.url.find("/api/raw.php") != std::string::npos) return rawFake(r);
  if (r.url.find("/api/ping.php") != std::string::npos)
    return {200, std::string(R"({"ok":true,"token":"Board 1","server_time":")") + SRV_TIME + "\"}", J};
  switch (srvMode) {
    case M_500: return {500, R"({"ok":false,"error":"Database busy or unavailable, try again later."})", J};
    case M_401: return {401, R"({"ok":false,"error":"Invalid, revoked or expired API token."})", J};
    case M_413_ONCE: srvMode = M_OK; return {413, R"({"ok":false,"error":"Too many rows."})", J};
    case M_400_ONCE: srvMode = M_OK; return {400, R"x({"ok":false,"error":"rows[0]: bad value (test)"})x", J};
    case M_TIMEOUT: return {HTTPC_ERROR_READ_TIMEOUT, "", ""};
    case M_HTML: return {200, "<!doctype html><title>Welcome</title>", "text/html; charset=utf-8"};
    default: break;
  }
  JsonDocument d;
  if (deserializeJson(d, r.body)) return {400, R"({"ok":false,"error":"Body is not valid JSON."})", J};
  int stored = 0, dup = 0;
  for (JsonObject row : d["rows"].as<JsonArray>()) (srvStored.insert(row["uptime_ms"].as<uint32_t>()).second ? stored : dup)++;
  char b[200];
  snprintf(b, sizeof b, R"({"ok":true,"stored":%d,"duplicates":%d,"rejected":0,"rejected_reasons":{},"server_time":"%s"})",
           stored, dup, SRV_TIME);
  return {200, b, J};
}
static size_t srvRequests() { return g_http.log.size(); }
#endif

static void http(const char* method, const char* path, const char* body = "", bool auth = true) {
  web.request(method, path, body, auth, auth ? sessionCookie : std::string());
  size_t c = web.headers.find("Set-Cookie: ice_sess=");
  if (c != std::string::npos) {
    size_t start = c + 12, end = web.headers.find(';', start);
    sessionCookie = web.headers.substr(start, end - start);
    if (sessionCookie == "ice_sess=") sessionCookie.clear();
  }
  std::string o = web.headers + web.out;
  for (auto& c : o) if (c == '\n' || c == '\t') c = ' ';
  fprintf(httpLog, "%u\t%s\t%s\t%s\t%d\t%s\n", g_millis / 1000, method, path, auth ? "auth" : "noauth", web.code, o.c_str());
}
// Like http(), for binary replies: http.tsv gets the size instead of the bytes.
static void httpBin(const char* path) {
  web.request("GET", path, "", true, sessionCookie);
  std::string h = web.headers;
  for (auto& c : h) if (c == '\n' || c == '\t') c = ' ';
  fprintf(httpLog, "%u\tGET\t%s\tauth\t%d\t%s<%zu bytes>\n", g_millis / 1000, path, web.code, h.c_str(), web.out.size());
}
static JsonDocument rawStatus() { http("GET", "/api/rawcap"); JsonDocument d; deserializeJson(d, web.out); return d; }
static bool consoleHas(const char* t);
// Reads /api/console from `from` to the end like the page does (follows "next" while "more").
static std::string consoleText(uint32_t from = 0, uint32_t* firstFrom = nullptr) {
  std::string all; bool first = true;
  for (int i = 0; i < 100; i++) {
    std::string q = "/api/console?from=" + std::to_string(from);
    http("GET", q.c_str());
    JsonDocument d; deserializeJson(d, web.out);
    if (first && firstFrom) *firstFrom = d["from"].as<uint32_t>();
    first = false;
    all += d["text"].as<const char*>();
    from = d["next"].as<uint32_t>();
    if (!d["more"].as<bool>()) break;
  }
  return all;
}
static bool consoleHas(const char* t) { return consoleText().find(t) != std::string::npos; }
// Resistive board: the Signal pins written LOW switch their pull-ups on; the sensor is the trace's resistance.
// The ADC saturates at 3.1 V like the ESP32-S3 at 12 dB.
static uint32_t resAdcCalls = 0, resMeasurements = 0, resLeftOn = 0, resTicks = 0, resHoldTicks = 0;
static uint32_t fakeResAdc(int pin) {
  if (pin != PIN_RES_ADC) return 0;
  resAdcCalls++;
  const double pullups[3] = RES_PULLUP_OHMS;
  const int pins[3] = {PIN_RES_SIGNAL_10K, PIN_RES_SIGNAL_100K, PIN_RES_SIGNAL_1M};
  double g = 0;
  for (int i = 0; i < 3; i++) if (g_pin_level[pins[i]] == LOW) g += 1.0 / (pullups[i] + RES_SERIES_OHM);
  if (!(g > 0)) return 0;
  const double rs = pow(10.0, g_trace_log10r), v = RES_VDD_V * rs / (rs + 1.0 / g);
  return (uint32_t)lround(fmin(v, 3.1) * 1000.0);
}
// One sensor tick, checking the excitation duty cycle: the sensor must be unpowered (every Signal pin HIGH)
// whenever the tick is over, and measured only every RES_MEASURE_INTERVAL_MS.
// Ticks of the Diagnostics hold test (a pull-up on on purpose) are counted apart.
static void tickSensors() {
  const uint32_t before = resAdcCalls;
  const bool hold = resTest.range >= 0;
  sensorTick();
  if (hold || resTest.range >= 0) { resHoldTicks++; return; }
  resTicks++;
  if (resAdcCalls != before) resMeasurements++;
  if (g_pin_level[PIN_RES_SIGNAL_10K] == LOW || g_pin_level[PIN_RES_SIGNAL_100K] == LOW || g_pin_level[PIN_RES_SIGNAL_1M] == LOW)
    resLeftOn++;
}
static void feed(double sec) {
  size_t i = (size_t)(sec * 10); if (i >= trace.size()) i = trace.size() - 1;
  const Row& r = trace[i];
  g_temperature_c = r.temp;
  g_cap_temperature_c = sec < 60 ? 20.0 : NAN;   // sensor board warm at first: its heater must stay off meanwhile
  g_cap_delta_pct = r.cap;
  g_trace_log10r = r.log10r;
}

int main() {
  std::ifstream in("trace.csv"); std::string line;
  while (std::getline(in, line)) { Row r; sscanf(line.c_str(), "%lf,%lf,%lf", &r.temp, &r.cap, &r.log10r); trace.push_back(r); }
  httpLog = fopen("http.tsv", "w");
  g_analog_mv = fakeResAdc;
  g_broker_up = true;
  prefs.putFloat("capbase", 0);  // simulate the persisted "no baseline" sentinel
  LittleFS.files["/index.html.gz"] = "<gz-page>";   // what `pio run -t uploadfs` puts on the device
  LittleFS.files["/login.html.gz"] = "<gz-login>";
  LogFS.dirs.insert(CONSOLE_DIR);                                                   // console files of earlier boots
  for (int b = 2; b <= 5; b++) LogFS.files[std::string(CONSOLE_DIR "/") + std::to_string(b) + ".txt"] = "old boot\n";
#ifdef HC_SRV_DEFAULTS
  prefs.putUInt("winms", 2000);   // old key: every board that saved settings holds the former 2 s default there
#endif
  setup();
  if (!dnsServer.started || dnsServer.port != 53 || dnsServer.domain != "*" ||
      dnsServer.address.bytes[0] != 192 || dnsServer.address.bytes[1] != 168 ||
      dnsServer.address.bytes[2] != 4 || dnsServer.address.bytes[3] != 1) {
    fprintf(stderr, "DNS responder did not start with the captive-portal address\n");
    return 1;
  }
  if (g_wdt.timeoutS != WDT_TIMEOUT_S || !g_wdt.panic || g_wdt.added != 1) {
    fprintf(stderr, "task watchdog not armed with WDT_TIMEOUT_S and reset, or loop() not watched\n"); return 1;
  }
  http("GET", "/generate_204", "", false);
  http("GET", "/hotspot-detect.html", "", false);
  http("GET", "/connecttest.txt", "", false);
  http("GET", "/redirect", "", false);
  http("GET", "/", "", false);                                                      // no session -> login page
  std::string wrong = std::string("user=") + UI_USER + "&pass=wrong-password";
  http("POST", "/login", wrong.c_str(), false);
  std::string good = std::string("user=") + UI_USER + "&pass=" + UI_PASS;
  http("POST", "/login", good.c_str(), false);                                      // sets the session cookie
  sendStatus();
  uint32_t nextSensor = 0, nextSrv = 0; bool did[96] = {};
  uint32_t rawSesA = 0, rawSesB = 0, rawBLost = 0;                // raw capture scenario
#if SERVER_UPLOAD_ENABLED
  g_http.reply = fakeServer;
#endif
#ifdef HC_SRV_DEFAULTS   // run.sh .harness2: secrets.h data-server defaults (-DSERVER_URL/-DSERVER_TOKEN/-DSERVER_UPLOAD_ON=1)
  {
    bool ok = srvCfg.enabled && !strcmp(srvCfg.url, "https://data.example.com/icesense") && !strcmp(srvCfg.token, SERVER_TOKEN);
    if (!ok) fprintf(stderr, "defaults: not loaded from secrets.h (url %s)\n", srvCfg.url);
    while (g_millis < 40000) {
      feed(g_millis / 1000.0);
      if (g_millis >= nextSensor) { tickSensors(); nextSensor += 1000 / SAMPLE_RATE_HZ; }
      if (g_millis >= nextSrv) { srvStep(g_millis); nextSrv += 200; }
      g_millis += 10;
      loop();
    }
    // 5 s default window (DEFAULT_WINDOW_S not overridden in this build), old "winms" ignored: 40 s = 8 windows
    const bool win5 = cfg.windowMs == 5000 && gWindowMs == 5000 && histSeq >= 7 && histSeq <= 8;
    if (!win5) fprintf(stderr, "defaults: window %lu ms, %lu windows in 40 s (want 5000 ms, 8)\n",
                       (unsigned long)cfg.windowMs, (unsigned long)histSeq);
    ok = ok && win5;
#if HEATER_FORCE_OFF && PIN_HEATER_MAIN >= 0 && PIN_HEATER_CAP >= 0   // shipped config: heaters held off
    // main PCB below 5 C from ~10 s: the thermostat would have it on; the output test may not switch it on either
    http("POST", "/api/manual", R"({"output":"heater","mode":"on"})");
    const bool heldOff = g_pins[PIN_HEATER_MAIN].mode == OUTPUT && g_pins[PIN_HEATER_CAP].mode == OUTPUT &&
                         g_pins[PIN_HEATER_MAIN].level == !HEATER_MAIN_ACTIVE_LEVEL &&
                         g_pins[PIN_HEATER_CAP].level == !HEATER_CAP_ACTIVE_LEVEL &&
                         g_pins[PIN_HEATER_MAIN].levelAtOutput == !HEATER_MAIN_ACTIVE_LEVEL && web.code == 409 &&
                         consoleText().find("HEATER_FORCE_OFF=1") != std::string::npos;
    if (!heldOff) fprintf(stderr, "HEATER_FORCE_OFF: heater pins not held off (main %d, cap %d), manual on %d, or no boot line\n",
                          g_pins[PIN_HEATER_MAIN].level, g_pins[PIN_HEATER_CAP].level, web.code);
    ok = ok && heldOff;
#endif
    const bool sent = !g_http.log.empty() && g_http.log[0].ms >= SERVER_INTERVAL_DEFAULT_S * 1000UL &&
                      g_http.log[0].url == "https://data.example.com/icesense/api/ingest.php" &&
                      g_http.log[0].headers["Authorization"] == std::string("Bearer ") + SERVER_TOKEN;
    if (!sent) fprintf(stderr, "defaults: no upload one interval after boot with the secrets.h token\n");
    http("GET", "/api/server");
    const bool shown = web.out.find("\"enabled\":true") != std::string::npos && web.out.find("\"token_set\":true") != std::string::npos &&
                       web.out.find(SERVER_TOKEN) == std::string::npos;
    if (!shown) fprintf(stderr, "defaults: /api/server does not show them (or shows the token): %s\n", web.out.c_str());
    http("POST", "/api/server", R"({"enabled":false})");               // saved on the page: wins from now on
    srvLoad();                                                          // as after a restart
    const bool pageWins = !srvCfg.enabled && prefs.isKey("srv_url") && !strcmp(srvCfg.token, SERVER_TOKEN) && !srvCfg.fromFw;
    if (!pageWins) fprintf(stderr, "defaults: the page's saved settings do not win over secrets.h\n");
    http("POST", "/api/server", R"({"url":"https://other.example.com","interval_s":60,"insecure":true})");
    http("POST", "/api/server/defaults");                              // "Use firmware defaults" button
    bool back = web.code == 200 && web.out.find("\"firmware_defaults\":true") != std::string::npos && srvCfg.enabled &&
                !strcmp(srvCfg.url, "https://data.example.com/icesense") && srvCfg.intervalS == SERVER_INTERVAL_DEFAULT_S &&
                !srvCfg.insecure && srvCfg.fromFw;
    for (const char* k : SRV_NVS_KEYS) back = back && !prefs.isKey(k);
    srvLoad();                                                          // and after a restart
    back = back && srvCfg.enabled && srvCfg.fromFw && !strcmp(srvCfg.token, SERVER_TOKEN);
    if (!back) fprintf(stderr, "defaults: \"Use firmware defaults\" does not bring the secrets.h values back\n");
    fclose(httpLog);
    return ok && sent && shown && pageWins && back ? 0 : 1;
  }
#endif
  auto at = [&](int s, int k) { if (g_millis / 1000 >= (uint32_t)s && !did[k]) { did[k] = true; return true; } return false; };
  while (g_millis < 640000) {
    feed(g_millis / 1000.0);
    if (g_millis >= nextSensor) { tickSensors(); nextSensor += 1000 / SAMPLE_RATE_HZ; }
    // Diagnostics "hold one pull-up on" test (run.sh: RES_TEST_MS 3 s, so normal readings pause < RES_HOLD_MS)
    auto resPins = [](int a, int b, int c) {
      return g_pin_level[PIN_RES_SIGNAL_10K] == a && g_pin_level[PIN_RES_SIGNAL_100K] == b && g_pin_level[PIN_RES_SIGNAL_1M] == c;
    };
    if (at(150, 81)) {
      http("POST", "/api/res/hold", R"({"range":"2k"})");
      if (web.code != 400) { fprintf(stderr, "res hold: bad range not refused (%d)\n", web.code); return 1; }
      http("POST", "/api/res/hold", R"({"range":"10k"})");
      if (web.code != 200 || !consoleHas("[res] pull-up hold test: 10k on")) { fprintf(stderr, "res hold: 10k refused\n"); return 1; }
    }
    if (at(151, 82)) {
      http("GET", "/api/raw");
      if (!resPins(LOW, HIGH, HIGH) || web.out.find(R"("hold":{"range":"10k","pullup_ohm":10000,"volts":)") == std::string::npos) {
        fprintf(stderr, "res hold: 10k not held on or not in /api/raw: %s\n", web.out.c_str()); return 1;
      }
      http("POST", "/api/res/hold", R"({"range":"1m"})");               // another range: restarts the timer
    }
    if (at(152, 83) && !resPins(HIGH, HIGH, LOW)) { fprintf(stderr, "res hold: 1M not the only pull-up on\n"); return 1; }
    if (at(157, 84)) {                                                  // ended by itself (154 s)
      http("GET", "/api/raw");
      if (!resPins(HIGH, HIGH, HIGH) || !consoleHas("[res] pull-up hold test ended") ||
          web.out.find(R"("hold")") != std::string::npos) { fprintf(stderr, "res hold: did not end by itself\n"); return 1; }
      http("POST", "/api/res/hold", R"({"range":"100k"})");
    }
    if (at(158, 85)) http("POST", "/api/res/hold", R"({"range":"off"})");
    if (at(159, 86) && !resPins(HIGH, HIGH, HIGH)) { fprintf(stderr, "res hold: off did not switch it off\n"); return 1; }
#if SERVER_UPLOAD_ENABLED
    if (g_millis >= nextSrv) { srvStep(g_millis); nextSrv += 200; }   // the upload task: every 200 ms
    if (at(3, 50)) {                                                    // Settings > Data server
      http("POST", "/api/server", R"({"enabled":true})");             // no URL / token yet
      http("POST", "/api/server", R"({"url":"ftp://data.example.com"})");
      http("POST", "/api/server", R"({"interval_s":5})");
      http("POST", "/api/server", R"({"token":"has space in it"})");
      if (srvRequests()) { fprintf(stderr, "upload before it was switched on\n"); return 1; }
      std::string ok = std::string(R"({"enabled":true,"url":"https://data.example.com/icesense/","token":")") + SRV_TOKEN +
                       R"(","interval_s":10})";
      http("POST", "/api/server", ok.c_str());
      srvStep(g_millis);                                                 // the kick: a round right away
      if (srvRequests() != 1 || g_set_time_ms != 1797156900000LL || g_http.tlsBundle != srvCaBundle || g_http.tlsInsecure ||
          g_http.tlsHandshakeS != SERVER_TLS_TIMEOUT_S) {
        fprintf(stderr, "first upload: %zu requests, clock %lld, TLS bundle %d insecure %d\n", srvRequests(),
                (long long)g_set_time_ms, g_http.tlsBundle == srvCaBundle, g_http.tlsInsecure);
        return 1;
      }
      http("GET", "/api/state");                                         // clock source "server"
      http("POST", "/api/server", R"({"url":"https://data.example.com/icesense"})");   // token kept when left out
      http("GET", "/api/server");
    }
    if (at(17, 51)) http("GET", "/api/server");                         // WiFi down since 16 s
    if (at(30, 52)) {                                                    // "Test" button: ping in the upload task
      http("POST", "/api/server/test");
      srvStep(g_millis);
      http("GET", "/api/state");
    }
    if (at(40, 53)) {                                                    // insecure switch: no certificate check
      http("POST", "/api/server", R"({"insecure":true})");
      srvStep(g_millis);
      const bool insecure = g_http.tlsInsecure;
      http("POST", "/api/server", R"({"insecure":false})");
      srvStep(g_millis);
      if (!insecure || g_http.tlsInsecure || g_http.tlsBundle != srvCaBundle) { fprintf(stderr, "insecure TLS switch not applied\n"); return 1; }
    }
    if (at(100, 54)) srvMode = M_500;
    if (at(175, 55)) srvMode = M_OK;
    if (at(220, 56)) srvMode = M_TIMEOUT;
    if (at(235, 57)) srvMode = M_OK;
    if (at(258, 58)) srvMode = M_401;
    if (at(500, 59)) srvMode = M_413_ONCE;                               // token fixed on the server; first batch too big
    if (at(600, 60)) srvMode = M_400_ONCE;
    if (at(612, 61)) srvMode = M_HTML;                                   // URL now points at a web page
    if (at(614, 62)) http("GET", "/api/state");
#endif
    // ---- raw data capture (Diagnostics > Raw data capture; lib/rawcapture, schema/rawcapture-format.md)
    if (at(41, 66)) {                                                    // session A: 1 Hz, until stopped
      http("POST", "/api/rawcap", R"({"action":"start","rate_hz":3})");
      http("POST", "/api/rawcap", R"({"action":"start","duration_s":-1})");
      http("POST", "/api/rawcap", R"({"action":"stop"})");                // idle: nothing to do, 200
      http("POST", "/api/rawcap", R"({"action":"start","rate_hz":1})");
      http("POST", "/api/rawcap", R"({"action":"start","rate_hz":1})");   // already running: 409
      http("GET", "/api/rawcap", "", false);
      if (!rawCap.active || prefs.getUInt("raw_on", 0) != 1 || prefs.getUInt("raw_rate", 0) != 1 || prefs.getUInt("raw_end", 9) != 0)
        { fprintf(stderr, "raw: capture not started or not saved for resuming (NVS raw_on/raw_rate/raw_end)\n"); return 1; }
      rawSesA = rawCap.session;
    }
    if (at(43, 67)) {
      JsonDocument d = rawStatus();
      char hex[9]; rawHex(hex, rawSesA);
      if (!d["active"].as<bool>() || d["session"] != hex || d["rate_hz"] != 1 || d["samples"].as<int>() < 2 ||
          !d["ends_in_s"].isNull() || d["bytes_max"] != RAW_MAX_BYTES || !consoleHas("[raw] capture started: session"))
        { fprintf(stderr, "raw: status while recording wrong: %s\n", web.out.c_str()); return 1; }
    }
#if SERVER_UPLOAD_ENABLED
    if (at(185, 68)) rawMode = R_413_ONCE;
#endif
    if (at(191, 69)) {                                                   // stop: the partial block is written too
      http("POST", "/api/rawcap", R"({"action":"stop"})");
      const RawDec f = rawDecode(rawFile(rawSesA, 0));
      const bool rowsOk = f.ok && f.heads.size() == 3 && seqsFrom(f, 0) && f.heads[0].n == 60 && f.heads[1].n == 60 &&
                          f.heads[2].n >= 28 && f.heads[2].n <= 32 && f.heads[1].uptimeMs - f.heads[0].uptimeMs == 60000 &&
                          f.heads[0].periodMs == 1000 && f.heads[0].boot == 1 && f.heads[0].utcMs > 1700000000000ULL &&
                          rawFile(rawSesA, 1).empty();
      bool vals = rowsOk;
      for (auto& x : f.samples)
        vals = vals && (x.flags & 0x3D) == 0x3D && x.cap > 1000000 && x.t0 > -20 * 256 && x.t0 < 30 * 256 &&
               x.res1 >= 0 && x.res1 <= 2 && x.res0 > 0 && x.res0 < 3300;   // all read fine; resistance: chosen range, its mV
      JsonDocument j; deserializeJson(j, f.json);
      const bool meta = j["format"] == 1 && j["fw"] == FW_VERSION && j["rate_hz"] == 1 && j["period_ms"] == 1000 &&
                        j["block_samples"] == RAW_BLOCK_SAMPLES && j["boot"] == 1 && j["cap"]["rcount"] == FDC2214_RCOUNT_CH0 &&
                        j["cap"]["baseline_counts"].as<double>() == (double)cfg.capBase && j["res"]["board"] == "autorange" && j["res"]["pullup_ohm"].size() == 3 &&
                        j["params"].size() == (size_t)NPARAMS && j["start_utc"].is<const char*>() &&
                        j["device_id"] == deviceId && j["temp"]["lsb_c"] == 1.0 / 256;
      JsonDocument d; deserializeJson(d, web.out);
      if (!meta) fprintf(stderr, "session record: %s\n", f.json.c_str());
      if (!rowsOk || !vals || !meta || d["active"].as<bool>() || !d["session"].isNull() || d["samples"] != 0 ||
          d["rate_hz"] != 1 || prefs.getUInt("raw_on", 1) != 0 || !consoleHas("[raw] capture stopped (stopped from the web page)")) {
        fprintf(stderr, "raw: session A file/stop wrong: ok %d blocks %zu rows %d vals %d meta %d: %s\n", f.ok, f.heads.size(),
                rowsOk, vals, meta, web.out.c_str());
        return 1;
      }
    }
#if SERVER_UPLOAD_ENABLED
    if (at(215, 70)) {                                                   // ended session uploaded: 413 -> smaller, at once
      const std::vector<HttpReq> q = rawReqs();
      char boot[12]; snprintf(boot, sizeof boot, "%lu", (unsigned long)bootCount);
      bool hdr = q.size() == 2;
      for (auto& r : q)
        hdr = hdr && r.method == "POST" && r.url == "https://data.example.com/icesense/api/raw.php" &&
              r.headers.at("Authorization") == std::string("Bearer ") + SRV_TOKEN && r.headers.at("X-Api-Token") == SRV_TOKEN &&
              r.headers.at("Content-Type") == "application/octet-stream" && r.headers.at("X-Ice-Boot") == boot &&
              r.headers.at("X-Ice-Uptime-Ms") == std::to_string(r.ms);
      const bool shrink = hdr && q[0].code == 413 && q[1].code == 200 && q[1].ms == q[0].ms && rawUpBytes == RAW_UPLOAD_MAX_BYTES / 2 &&
                          q[1].body.size() <= rawUpBytes && q[1].body == rawFile(rawSesA, 0);
      JsonDocument d = rawStatus();
      if (!shrink || d["upload"]["sent_blocks"] != 3 || d["upload"]["pending_blocks"] != 0 || d["upload"]["lost_blocks"] != 0 ||
          !d["upload"]["enabled"].as<bool>() || !strstr(d["upload"]["last_ok_utc"] | "", "Z") || prefs.getUInt("rawup_ses", 0) != RAW_CAUGHT_UP) {
        fprintf(stderr, "raw: upload of session A: %zu requests, headers %d, 413 shrink %d: %s\n", q.size(), hdr, shrink, web.out.c_str());
        return 1;
      }
    }
#endif
    if (at(216, 78)) {                                                   // download of A = its part file
      httpBin("/api/rawcap/download?session=ffffff01");
      const int unknown = web.code;
      httpBin("/api/rawcap/download");
      const int missing = web.code;
      char path[64]; snprintf(path, sizeof path, "/api/rawcap/download?session=%08lx", (unsigned long)rawSesA);
      httpBin(path);
      const bool a = web.code == 200 && web.out == rawFile(rawSesA, 0) && web.ctype == "application/octet-stream" &&
                     web.headers.find("-raw-") != std::string::npos;
      if (unknown != 404 || missing != 400 || !a) { fprintf(stderr, "raw: download: unknown %d, missing %d, A %d\n", unknown, missing, a); return 1; }
      http("GET", "/api/rawcap/download?session=00000001", "", false);   // login needed
    }
    if (at(236, 71)) {                                                   // session B: 10 Hz, small parts and budget
      rawPartMax = 1400; rawBudget = 8000;
      http("POST", "/api/rawcap", R"({"action":"start","rate_hz":10,"duration_s":0})");
      rawSesB = rawCap.session;
#if SERVER_UPLOAD_ENABLED
      rawMode = R_400_ONCE;
#endif
    }
#if SERVER_UPLOAD_ENABLED
    if (at(256, 72) && rawReqs().size() != 2) { fprintf(stderr, "raw: uploaded while recording with < %d blocks\n", RAW_UPLOAD_MIN_BLOCKS); return 1; }
#endif
    if (at(300, 73)) {                                                   // over the budget: oldest parts deleted
      http("POST", "/api/rawcap", R"({"action":"stop"})");
      JsonDocument d; deserializeJson(d, web.out);
      int parts = 0; uint32_t blocks = 0, first = 0;
      for (int i = 0; i < rawNParts; i++) if (rawParts[i].session == rawSesB) { if (!parts++) first = rawParts[i].firstSeq; blocks += rawParts[i].blocks; }
      const bool trimmed = parts >= 3 && first > 0 && first + blocks == 11 && d["bytes_used"].as<uint32_t>() <= 8000 &&
                           d["sessions"].size() == 1 && d["sessions"][0]["blocks"] == blocks && consoleHas("[raw] storage full: oldest part") &&
                           rawFile(rawSesB, 0).empty() && rawFile(rawSesA, 0).empty();   // A (oldest, already sent) went first
#if SERVER_UPLOAD_ENABLED
      const bool lost = d["upload"]["lost_blocks"] == first && d["upload"]["pending_blocks"] == blocks;   // 401 hold: nothing sent
#else
      const bool lost = d["upload"]["lost_blocks"] == 0 && !d["upload"]["enabled"].as<bool>();
#endif
      if (!trimmed || !lost) { fprintf(stderr, "raw: budget trim: %d parts from seq %u: %s\n", parts, (unsigned)first, web.out.c_str()); return 1; }
      rawBLost = first;
    }
#if SERVER_UPLOAD_ENABLED
    if (at(595, 74)) {                                                   // after the 401 hold: B uploaded, one 400 dropped
      const std::vector<HttpReq> q = rawReqs();
      int c400 = 0; bool bodies = true;
      for (size_t i = 2; i < q.size(); i++) {
        c400 += q[i].code == 400;
        const RawDec b = rawDecode(q[i].body);
        bodies = bodies && b.ok && b.session == rawSesB && !b.heads.empty();
      }
      JsonDocument d = rawStatus();
      const uint32_t sentB = 11 - rawBLost - 1;
      if (c400 != 1 || !bodies || q.size() < 4 || d["upload"]["lost_blocks"] != rawBLost + 1 || d["upload"]["sent_blocks"] != 3 + sentB ||
          d["upload"]["pending_blocks"] != 0 || rawStored.size() != 3 + sentB || !consoleHas("[raw] 1 blocks dropped: HTTP 400")) {
        fprintf(stderr, "raw: upload of session B: %zu requests, %d x 400, bodies %d: %s\n", q.size(), c400, bodies, web.out.c_str());
        return 1;
      }
    }
#endif
    if (at(596, 75)) {                                                   // download of B: parts joined, one session record
      char path[64]; snprintf(path, sizeof path, "/api/rawcap/download?session=%08lx", (unsigned long)rawSesB);
      httpBin(path);
      const RawDec b = rawDecode(web.out);
      if (!b.ok || b.heads.size() != 11 - rawBLost || !seqsFrom(b, rawBLost) || b.heads.back().n != 40) {
        fprintf(stderr, "raw: download of B: ok %d with %zu blocks\n", b.ok, b.heads.size());
        return 1;
      }
    }
    if (at(597, 76)) {                                                   // delete
      http("POST", "/api/rawcap", R"({"action":"start"})");             // session C, defaults (1 Hz, until stopped)
      const uint32_t sesC = rawCap.session;
      char b[80];
      snprintf(b, sizeof b, R"({"action":"delete","session":"%08lx"})", (unsigned long)sesC);
      http("POST", "/api/rawcap", b);                                     // recording: 409
      const int active = web.code;
      http("POST", "/api/rawcap", R"({"action":"delete","session":"ffffff02"})");
      const int unknown = web.code;
      snprintf(b, sizeof b, R"({"action":"delete","session":"%08lx"})", (unsigned long)rawSesB);
      http("POST", "/api/rawcap", b);
      bool aGone = web.code == 200 && rawFind(rawSesB) < 0;
      for (auto& kv : LogFS.files) aGone = aGone && kv.first.find(RAW_DIR "/") != 0;   // C has no part yet
      http("POST", "/api/rawcap", R"({"action":"delete","session":"all"})");   // skips the active session
      JsonDocument d; deserializeJson(d, web.out);
      char hc[9]; rawHex(hc, sesC);
      if (active != 409 || unknown != 404 || !aGone || d["sessions"].size() != 1 || d["sessions"][0]["session"] != hc ||
          !d["sessions"][0]["active"].as<bool>() || d["sessions"][0]["blocks"] != 0 || !rawCap.active) {
        fprintf(stderr, "raw: delete: active %d unknown %d A gone %d: %s\n", active, unknown, aGone, web.out.c_str());
        return 1;
      }
    }
    if (at(599, 77)) {                                                   // restart while recording: new session after boot
      auto restart = [&]() {
        rawStop("restart", true);                                         // as loop() does before ESP.restart()
        rawCap = {}; rawNParts = 0; rawRun = {}; rawEnc.reset(); rawUp = {};
        bootCount++;
        rawBegin();
        bootCount--;                                                      // the rest of the run stays boot 1 (upload checks)
      };
      const uint32_t sesC = rawCap.session;
      restart();
      const int c = rawFind(sesC);
      const bool resumed = rawCap.active && rawCap.session != sesC && c >= 0 && rawParts[c].blocks == 1 &&
                           consoleHas("[raw] capture resumed after the restart");
      http("POST", "/api/rawcap", R"({"action":"stop"})");
      http("POST", "/api/rawcap", R"({"action":"start","rate_hz":2,"duration_s":3600})");
      const uint32_t end = prefs.getUInt("raw_end", 0), now = (uint32_t)time(nullptr);
      g_millis += 5000;                                                   // 5 s later the device restarts
      restart();
      const bool waits = !rawCap.active && rawResumeEnd == end;           // a timed capture waits for the clock
      rawService(g_millis);                                               // (set here): resumes with the time left
      JsonDocument d = rawStatus();
      const bool timed = waits && end >= now + 3599 && end <= now + 3601 && rawCap.active && rawCap.rate == 2 &&
                         d["ends_in_s"].as<int>() >= 3590 && d["ends_in_s"].as<int>() <= 3601;
      http("POST", "/api/rawcap", R"({"action":"stop"})");
      prefs.putUInt("raw_on", 1); prefs.putUInt("raw_end", now - 10);   // a timed capture whose end has passed
      restart();
      rawService(g_millis);
      const bool expired = !rawCap.active && prefs.getUInt("raw_on", 1) == 0 && consoleHas("[raw] capture not resumed");
      if (!resumed || !timed || !expired) { fprintf(stderr, "raw: resume: %d timed %d (end %u now %u) expired %d\n", resumed, timed, (unsigned)end, (unsigned)now, expired); return 1; }
      g_millis -= 5000;
    }
    if (at(1, 0))  { http("GET", "/api/state"); http("POST", "/api/baseline"); }   // LED still "no baseline"; then captured
    if (at(2, 18)) http("POST", "/api/log", R"({"interval_s":10,"retention_h":1})");
    if (at(3, 19)) { http("POST", "/api/log", R"({"interval_s":1})"); http("POST", "/api/log", R"({"enabled":"yes"})");
                     http("POST", "/api/log", R"({"retention_h":0.5})"); }
    if (at(4, 20)) { http("POST", "/api/time", R"({"epoch_ms":12})"); http("POST", "/api/time", R"({"epoch_ms":1800000000000})"); }
    if (at(13, 21)) {                                                               // NTP syncs: browser time no longer applied
      if (g_sntp_cb) g_sntp_cb(nullptr);
      g_set_time_ms = -1;
      http("POST", "/api/time", R"({"epoch_ms":1800000000000})");
      if (g_set_time_ms != -1) { fprintf(stderr, "browser time overrode NTP time\n"); return 1; }
    }
    if (at(320, 24)) {                                                              // `pio run -t uploadfs`: web partition rewritten
      for (auto& kv : LittleFS.files)
        if (kv.first.rfind(LOG_DIR "/", 0) == 0) { fprintf(stderr, "log written to the web partition\n"); return 1; }
      if (LogFS.files.empty()) { fprintf(stderr, "log partition empty\n"); return 1; }
      LittleFS.files.clear();
      LittleFS.files["/index.html.gz"] = "<gz-page-v2>";
      LittleFS.files["/login.html.gz"] = "<gz-login-v2>";
    }
    if (at(14, 25)) {                                                              // network setup from the page
      if (WiFi.hostname != MDNS_DEFAULT_HOSTNAME || MDNS.host != MDNS_DEFAULT_HOSTNAME || MDNS.services != 1 || WiFi.begins != 0) {
        fprintf(stderr, "boot: hostname/mDNS not set up, or a station started without credentials\n"); return 1;
      }
      if (!delegateIs("icesense-5678", ip4(192, 168, 4, 1))) { fprintf(stderr, "icesense-xxxx.local not announced with the AP address\n"); return 1; }
      http("GET", "/api/wifi/scan"); http("GET", "/api/wifi/scan"); http("GET", "/api/wifi/scan");
      http("POST", "/api/wifi", R"({"ssid":"FactoryNet"})");                        // new network without password
      http("POST", "/api/wifi", R"({"ssid":"FactoryNet","pass":"short"})");
      http("POST", "/api/wifi", R"({"hostname":"-bad-"})");
      http("POST", "/api/wifi", R"({"pass":"secret123"})");
      http("POST", "/api/wifi", R"({"ssid":"FactoryNet","pass":"factory-secret-9","hostname":"Line3-Evap"})");
      if (WiFi.begins != 0) { fprintf(stderr, "station switched before the HTTP reply was sent\n"); return 1; }
    }
    if (at(16, 26)) {
      if (WiFi.begins != 1 || WiFi.staSsid != "FactoryNet" || WiFi.staPass != "factory-secret-9" ||
          MDNS.host != "line3-evap" || WiFi.hostname != "line3-evap") {
        fprintf(stderr, "new WiFi credentials / name not applied\n"); return 1;
      }
      serviceNetwork(g_millis);
      if (!delegateIs("icesense-5678", ip4(192, 168, 1, 50))) { fprintf(stderr, "icesense-xxxx.local does not follow the station IP\n"); return 1; }
      http("POST", "/api/wifi", R"({"hostname":"icesense-5678"})");                 // same as the device name: one name only
      if (!g_mdns_delegates().empty() || MDNS.host != "icesense-5678") { fprintf(stderr, "duplicate device name announced\n"); return 1; }
      http("POST", "/api/wifi", R"({"hostname":"line3-evap"})");
      serviceNetwork(g_millis);
      if (!delegateIs("icesense-5678", ip4(192, 168, 1, 50))) { fprintf(stderr, "device name lost after renaming\n"); return 1; }
      WiFi.st = WL_DISCONNECTED;                                                    // wrong password reported by the driver
      WiFiEventInfo_t info{}; info.wifi_sta_disconnected.reason = 202;
      WiFi.onDisconnect(ARDUINO_EVENT_WIFI_STA_DISCONNECTED, info);
      http("GET", "/api/state");
    }
    if (at(17, 27)) { WiFi.st = WL_CONNECTED; http("POST", "/api/wifi", R"({"hostname":"line3-evap"})"); }
    if (at(18, 28)) {
      if (WiFi.begins != 1) { fprintf(stderr, "saving only the name restarted the station\n"); return 1; }
      http("POST", "/api/wifi", R"({"ssid":""})");                                  // forget
    }
    if (at(20, 29)) {
      if (WiFi.begins != 1 || !WiFi.disconnects) { fprintf(stderr, "forgetting the network did not disconnect\n"); return 1; }
      WiFi.st = WL_CONNECTED;                                                       // keep MQTT up for the rest of the run
    }
    if (at(22, 30)) {                                                               // serial console on the page
      std::string con = consoleText();
      if (con.find("fw " FW_VERSION " boot #1") == std::string::npos || con.find("WiFi setup:") == std::string::npos) { fprintf(stderr, "console misses the boot output\n"); return 1; }
      stub_ets_print("[E][Wire.cpp:499] requestFrom(): stub core error\n");         // Arduino log_e
      stub_esp_log("E (%d) wifi: stub idf %s\n", 22000, "error");                  // ESP-IDF ESP_LOGE
      con = consoleText();
      http("GET", "/api/console?from=999999&files=1");
      if (con.find("stub core error") == std::string::npos || con.find("stub idf error") == std::string::npos ||
          !outHas("\"files\":[{\"boot\":2"))
        { fprintf(stderr, "console misses core/IDF log lines or the saved-file list\n"); return 1; }
      http("GET", "/api/console?from=4000000000");                                 // after a power cycle: back to the end
      if (!outHas("\"text\":\"\"") || !outHas("\"more\":false")) { fprintf(stderr, "console position past the end not clamped\n"); return 1; }
      http("POST", "/api/console", R"({"save":"yes"})");
      http("POST", "/api/console", R"({"save":true})");
    }
    if (at(25, 31)) {
      std::string con;
      const std::string& f = LogFS.files[CONSOLE_DIR "/1.txt"];
      if (f.find("boot #1") == std::string::npos || f.find("stub core error") == std::string::npos)
        { fprintf(stderr, "saved console file misses the output since boot\n"); return 1; }
      if (LogFS.files.count(CONSOLE_DIR "/2.txt") || !LogFS.files.count(CONSOLE_DIR "/3.txt"))
        { fprintf(stderr, "console files not rotated (keep %d)\n", CONSOLE_KEEP_FILES); return 1; }
      if (!prefs.isKey("con_save")) { fprintf(stderr, "console saving not persisted\n"); return 1; }
      std::string big(40000, 'x'); big += "\n";
      stub_ets_print(big.c_str());                                                  // more than the RAM ring holds
      uint32_t firstFrom = 0;
      con = consoleText(0, &firstFrom);
      if (firstFrom == 0 || con.find(std::string(1000, 'x')) == std::string::npos) { fprintf(stderr, "overwritten console output not skipped\n"); return 1; }
    }
    if (at(28, 32)) {
      if (LogFS.files[CONSOLE_DIR "/1.txt"].find("bytes overwritten before saving") == std::string::npos)
        { fprintf(stderr, "lost console bytes not marked in the file\n"); return 1; }
      http("GET", "/api/console/file?boot=1");
      if (web.code != 200 || web.headers.find("console-boot1.txt") == std::string::npos) { fprintf(stderr, "console file download\n"); return 1; }
      http("GET", "/api/console/file?boot=7");
      http("POST", "/api/console/clear");
      if (LogFS.files.count(CONSOLE_DIR "/1.txt") || LogFS.files.count(CONSOLE_DIR "/3.txt")) { fprintf(stderr, "console files not deleted\n"); return 1; }
      http("POST", "/api/console", R"({"save":false})");
    }
    if (at(35, 34)) {                                                               // output test on the Diagnostics tab
      http("POST", "/api/manual", R"({"output":"heater","mode":"off"})");          // thermostat has it on (< 5 C)
      http("POST", "/api/manual", R"({"output":"cap_heater","mode":"on"})");       // its thermostat: off (board at 20 C)
      http("POST", "/api/manual", R"({"output":"relay","mode":"on"})");            // PIN_RELAY -1: no relay -> 409
      http("POST", "/api/manual", R"({"output":"heater","mode":"maybe"})");
      http("POST", "/api/manual", R"({"output":"fan","mode":"on"})");
    }
    if (at(20, 79)) {                                                               // each heater on its own LM75A
#if PIN_HEATER_MAIN >= 0 && PIN_HEATER_CAP >= 0
      const PinStub &m = g_pins[PIN_HEATER_MAIN], &c = g_pins[PIN_HEATER_CAP];
      if (m.mode != OUTPUT || c.mode != OUTPUT || m.level != HEATER_MAIN_ACTIVE_LEVEL || c.level == HEATER_CAP_ACTIVE_LEVEL)
        { fprintf(stderr, "heater pins at 20 s: main %d/%d (want on: main PCB < 5 C), cap %d/%d (want off: board 20 C)\n",
                  m.mode, m.level, c.mode, c.level); return 1; }
      if (m.levelAtOutput != !HEATER_MAIN_ACTIVE_LEVEL || c.levelAtOutput != !HEATER_CAP_ACTIVE_LEVEL)   // no on-glitch at boot
        { fprintf(stderr, "heater pin made an output before its off level was written (main %d, cap %d)\n",
                  m.levelAtOutput, c.levelAtOutput); return 1; }
#else                                                                               // shipped config: no heater, no relay
      for (int i = 0; i < 49; i++)                            // only the FDC2214 shutdown pin and the resistive board
        if (i != PIN_FDC2214_SD && i != PIN_RES_ADC && i != PIN_RES_SIGNAL_10K && i != PIN_RES_SIGNAL_100K &&
            i != PIN_RES_SIGNAL_1M && (g_pins[i].mode != -1 || g_pins[i].writes))
          { fprintf(stderr, "GPIO%d set up or written although no heater or relay is fitted\n", i); return 1; }
      if (consoleText().find("Output: main PCB heater not fitted (PIN_HEATER_MAIN -1)") == std::string::npos ||
          consoleText().find("Output: capacitive PCB heater not fitted (PIN_HEATER_CAP -1)") == std::string::npos)
        { fprintf(stderr, "boot lines do not say the heaters are not fitted\n"); return 1; }
#endif
    }
    if (at(37, 80)) {
#if PIN_HEATER_MAIN >= 0 && PIN_HEATER_CAP >= 0
      const PinStub &m = g_pins[PIN_HEATER_MAIN], &c = g_pins[PIN_HEATER_CAP];
      if (m.level == HEATER_MAIN_ACTIVE_LEVEL || c.level != HEATER_CAP_ACTIVE_LEVEL)
        { fprintf(stderr, "output test: main heater pin not forced off or cap heater pin not forced on\n"); return 1; }
#else
      bool refused = true;
      for (const char* out : {"heater", "cap_heater"}) {
        std::string b = std::string(R"({"output":")") + out + R"(","mode":"on"})";
        http("POST", "/api/manual", b.c_str());
        refused = refused && web.code == 409 && web.out.find("heater on this board") != std::string::npos;
      }
      http("GET", "/api/state");
      JsonDocument d; deserializeJson(d, web.out);
      for (const char* k : {"heater", "cap_heater"})
        refused = refused && d[k]["fitted"] == false && d[k]["on"] == false && !d[k]["on_time_ms"].is<uint32_t>() &&
                  !d[k]["power_w"].is<double>() && !d[k]["energy_wh"].is<double>();
      http("GET", "/api/log.csv");
      // last record ends ...,<cap_temp_c>,<cap_heater_on>,<relay_on>,<heater_on_time_ms>,<cap_heater_on_time_ms>: all empty
      const std::string row = web.out.substr(web.out.rfind('\n', web.out.size() - 2) + 1);
      refused = refused && row.size() > 6 && row.compare(row.size() - 5, 5, ",,,,\n") == 0 && isdigit((unsigned char)row[row.size() - 6]);
      if (!refused) { fprintf(stderr, "not-fitted heaters: output test not 409, state or log columns wrong (%s)\n", row.c_str()); return 1; }
#endif
    }
    if (at(36, 35)) http("GET", "/api/state");
    if (at(2, 38)) {                                                                // status LED after boot
      const int L = LED_LEVEL_LOW;
      const bool boot = g_led.size() > 5 && g_led[0].r == g_led[0].g && g_led[0].g == g_led[0].b && g_led[0].r > 0 &&
                        g_led[0].r < L && ledIs(g_led[1], L, 0, 0) && ledIs(g_led[2], 0, L, 0) && ledIs(g_led[3], 0, 0, L);
      bool yellow = false;                                                          // before the baseline at 1 s
      for (auto& w : g_led) if (w.ms < 1000) yellow |= w.r == L && w.g > 0 && w.g < L && !w.b;
      if (!boot || !yellow) {
        for (size_t i = 0; i < g_led.size() && i < 8; i++) fprintf(stderr, "  led %u ms: %d,%d,%d\n", g_led[i].ms, g_led[i].r, g_led[i].g, g_led[i].b);
        fprintf(stderr, "status LED: boot white, lamp test (red, green, blue) or no-baseline yellow missing\n"); return 1;
      }
    }
    if (at(37, 39)) {                                                               // Settings > Device: LED off, high
      http("POST", "/api/led", R"({"mode":"off","brightness":"high"})");
      http("POST", "/api/led", R"({"mode":"dim"})");
      http("POST", "/api/led", R"({"brightness":2})");
    }
    if (at(38, 40)) {
      const LedWrite* w = ledAt(g_millis);
      if (!w || w->r || w->g || w->b || prefs.getUInt("led_mode", 0) != 2 || prefs.getUInt("led_bri", 0) != 1)
        { fprintf(stderr, "status LED: mode Off not dark or not saved\n"); return 1; }
      http("GET", "/api/state");
    }
    if (at(39, 41)) http("POST", "/api/led/identify");
    if (at(40, 42)) {
      bool rainbow = false;
      for (auto& w : g_led)
        if (w.ms >= 39000 && w.ms < 40000) rainbow |= std::max({w.r, w.g, w.b}) == LED_LEVEL_HIGH && !(w.r == w.g && w.g == w.b);
      if (!rainbow) { fprintf(stderr, "status LED: Identify shows no rainbow at high brightness\n"); return 1; }
      http("GET", "/api/state");
    }
    if (at(52, 43)) http("GET", "/api/state");                                      // identify over: status, also in Off
    if (at(53, 44)) http("POST", "/api/led", R"({"mode":"on","brightness":"low"})");
    if (at(45, 45)) {                                                               // boot report after a reset
      auto replay = [](esp_reset_reason_t r, uint32_t loopMs, uint32_t sensorMs, LoopStep step, const char* note) {
        wdtTrace.magic = WDT_TRACE_MAGIC; wdtTrace.loopMs = loopMs; wdtTrace.sensorMs = sensorMs;
        wdtTrace.loopStep = step; snprintf(wdtTrace.note, sizeof wdtTrace.note, "%s", note);
        g_reset_reason = r;
        restartReport();
        return std::string(lastRestart);
      };
      const uint32_t T = WDT_TIMEOUT_S * 1000;
      const std::string swNote = replay(ESP_RST_SW, 0, 0, STEP_PASS, "restart from the web page");
      const std::string sensorHung = replay(ESP_RST_TASK_WDT, 5000 + T, 5000, STEP_DNS, "");
      const std::string bothHung = replay(ESP_RST_TASK_WDT, 5000, 5100, STEP_MQTT, "");
      const std::string panicNote = replay(ESP_RST_PANIC, 0, 0, STEP_PASS, "stale note");
      const std::string loopHung = replay(ESP_RST_TASK_WDT, 5000, 5000 + T - 100, STEP_WEB, "stale note");
      if (swNote != "restart from the web page" || sensorHung != "sensor task hung" ||
          bothHung != "loop() (in: MQTT) and sensor task hung" || !panicNote.empty() || loopHung != "loop() hung in: web request" ||
          wdtTrace.magic != WDT_TRACE_MAGIC || wdtTrace.note[0]) {
        fprintf(stderr, "restart report wrong: '%s' '%s' '%s' '%s' '%s'\n", swNote.c_str(), sensorHung.c_str(),
                bothHung.c_str(), panicNote.c_str(), loopHung.c_str());
        return 1;
      }
      http("GET", "/api/state");                                                    // shows the watchdog reset
      if (consoleText().find("[wdt] previous run ended: task_watchdog, loop() hung in: web request") == std::string::npos)
        { fprintf(stderr, "watchdog reset not reported on the console\n"); return 1; }
      g_reset_reason = ESP_RST_POWERON; restartReport();
    }
    if (at(500, 46)) ESP.freeHeap = WDT_MIN_FREE_HEAP - 5000;                      // short dip: no restart
    if (at(520, 47)) {
      if (rebootAt || consoleText().find("[wdt] free heap low") == std::string::npos)
        { fprintf(stderr, "short low-heap dip: no warning, or a restart\n"); return 1; }
      ESP.freeHeap = 180000;
    }
    if (at(540, 48)) ESP.freeHeap = WDT_MIN_FREE_HEAP - 5000;                      // stays low: restart
    if (at(601, 49)) {
      if (!rebootAt || strcmp(wdtTrace.note, "free heap low") || consoleText().find("restarting") == std::string::npos)
        { fprintf(stderr, "lasting low heap did not schedule a restart\n"); return 1; }
      rebootAt = 0; ESP.freeHeap = 180000;                                          // carry on with the run
    }
    if (at(637, 36)) {                                                              // forced heaters ran out after 10 min
      http("GET", "/api/state");
#if PIN_HEATER_MAIN >= 0 && PIN_HEATER_CAP >= 0
      if (consoleText().find("manual heater test ended: heater automatic") == std::string::npos ||
          consoleText().find("manual cap_heater test ended: cap_heater automatic") == std::string::npos)
        { fprintf(stderr, "manual heater tests did not end\n"); return 1; }
#endif
    }
    if (at(639, 37)) http("POST", "/api/restart");                                  // restarts 1.5 s later = after the run
    if (at(631, 22)) http("GET", "/api/log.csv");
#if SERVER_UPLOAD_ENABLED
    if (at(631, 63)) {                                                   // phone relay, right after the log download
      http("GET", "/api/phone-relay?since=all");
      FILE* f = fopen("relay.txt", "w");
      fwrite(web.out.data(), 1, web.out.size(), f); fclose(f);
      FILE* h = fopen("relay_headers.txt", "w");
      fwrite(web.headers.data(), 1, web.headers.size(), h); fclose(h);
      http("GET", "/api/phone-relay");                                   // since=last without an ack: everything
      size_t p = web.headers.find("X-Relay-Last: ");
      if (p == std::string::npos) { fprintf(stderr, "relay: no X-Relay-Last header\n"); return 1; }
      uint32_t b = 0, u = 0;
      sscanf(web.headers.c_str() + p + 14, "%u:%u", &b, &u);
      char ack[80];
      snprintf(ack, sizeof ack, R"({"boot":%u,"uptime_ms":%u})", b, u);
      http("POST", "/api/phone-relay/ack", ack);
      http("POST", "/api/phone-relay/ack", R"({"boot":"x"})");
      http("GET", "/api/phone-relay?since=last");                        // nothing new since the ack
      http("GET", "/api/phone-relay", "", false);                        // login needed
    }
    if (at(632, 64)) http("GET", "/api/server");
    if (at(633, 65)) http("POST", "/api/server/defaults");            // "Use firmware defaults" (secrets.h has none here)
#endif
    if (at(634, 23)) { http("POST", "/api/log/clear"); http("GET", "/api/log.csv"); }
    if (at(5, 1))  http("POST", "/api/baseline");
    if (at(6, 2))  http("GET", "/api/state", "", false);                           // no credentials -> 401
    if (at(7, 3))  http("GET", "/");
    if (at(8, 4))  http("POST", "/api/params", R"({"ice_pct":25})");
    if (at(9, 5))  http("POST", "/api/params", R"({"ice_pct":"x"})");
    if (at(9, 6))  http("POST", "/api/params", R"({"nope":1})");
    if (at(9, 7))  http("POST", "/api/params", R"({"defrost_off_mm":5,"defrost_on_mm":2})");
    if (at(10, 8)) http("POST", "/api/params", R"({"ice_pct":20})");
    if (at(11, 9)) http("POST", "/api/relay", R"({"enabled":"yes"})");
    if (at(12, 10)) http("GET", "/api/state");
    if (at(12, 33)) {   // raw-readings tab, and the Overview's 4 Hz live view
      http("GET", "/api/raw"); http("GET", "/api/raw", "", false);
      http("GET", "/api/live"); http("GET", "/api/live", "", false);
    }
    if (at(100, 11)) http("POST", "/api/relay", R"({"enabled":true})");           // cycle 1 ran with the relay disabled
    if (at(60, 16))  http("GET", "/api/state");                                     // clear period, relay disabled
    if (at(450, 15)) http("GET", "/api/state");                                    // ice, relay enabled
    if (at(300, 12)) http("GET", "/api/state");                                    // ice period
    if (at(630, 13)) { http("GET", "/api/state"); http("GET", "/api/history.csv"); http("GET", "/api/history.csv?since=600"); }
    if (at(631, 14)) {
#if MQTT_ENABLED
      char buf[300];
      snprintf(buf, sizeof buf, R"({"device_id":"%s","command":{"command_id":"c1","command_type":"set_config","config":{"algorithm":{"parameters":{"ice_pct":22,"confirm_windows":3}}}}})", deviceId); mqtt.inject(buf);
#endif
    }
    if (at(633, 17)) {
#if MQTT_ENABLED
      char buf[300];
      snprintf(buf, sizeof buf, R"({"device_id":"%s","command":{"command_id":"c2","command_type":"set_output","params":{"output":"relay","enabled":false}}})", deviceId); mqtt.inject(buf);
#endif
    }
    g_millis += 10;
    loop();
  }
  bool restartBlink = false;                                                        // POST /api/restart at 639 s
  for (auto& w : g_led) restartBlink |= w.ms >= 639000 && ledIs(w, LED_LEVEL_LOW, LED_LEVEL_LOW, LED_LEVEL_LOW);
  if (!restartBlink) { fprintf(stderr, "status LED: no white blink before the restart\n"); return 1; }
  if (g_wdt.resets < 30000 || g_wdt.maxGap > 100) {
    fprintf(stderr, "loop() did not check in with the watchdog every pass (%u check-ins, longest gap %u ms)\n",
            g_wdt.resets, g_wdt.maxGap);
    return 1;
  }
  if (strcmp(wdtTrace.note, "restart from the web page")) { fprintf(stderr, "restart cause not kept for the next boot\n"); return 1; }
  if (!dnsServer.processCalls) {
    fprintf(stderr, "DNS responder was not serviced by the main loop\n");
    return 1;
  }
  fclose(httpLog);
  fprintf(stderr, "[hc] resistance duty: ticks=%u measurements=%u left_on=%u hold_ticks=%u switches=%u\n", resTicks, resMeasurements, resLeftOn, resHoldTicks, (unsigned)resSwitches);
  // range switches = changes of the chosen range between measurements (it once counted every reading not on 1M)
  if (!resHoldTicks || resSwitches * 4 > resMeasurements) {
    fprintf(stderr, "resistance: %u hold-test ticks, %u range switches in %u measurements\n", resHoldTicks,
            (unsigned)resSwitches, resMeasurements);
    return 1;
  }
#if SERVER_UPLOAD_ENABLED
  FILE* up = fopen("upload.jsonl", "w");                               // every request to the fake server
  for (const HttpReq& r : g_http.log) {
    JsonDocument d;
    d["t"] = r.ms; d["method"] = r.method; d["url"] = r.url; d["code"] = r.code; d["new_conn"] = r.newConn; d["reply"] = r.reply;
    for (auto& kv : r.headers) d["headers"][kv.first] = kv.second;
    if (r.body.empty()) d["body"] = nullptr;
    else if (r.url.find("/api/raw.php") != std::string::npos) { d["body"] = nullptr; d["body_bytes"] = r.body.size(); }
    else d["body"] = serialized(r.body);
    std::string line; serializeJson(d, line);
    fprintf(up, "%s\n", line.c_str());
  }
  fclose(up);
#endif
  return 0;
}
