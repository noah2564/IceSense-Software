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

#if SERVER_UPLOAD_ENABLED
// ---- scripted data server (stubs/HTTPClient.h): the harness switches the mode over the run
static const char* SRV_TOKEN = "AT-hostcheck0123456789abcdef0123456789abcd";
static const char* SRV_TIME = "2026-12-13T10:15:00Z";
enum SrvMode { M_OK, M_500, M_401, M_413_ONCE, M_400_ONCE, M_TIMEOUT, M_HTML };
static SrvMode srvMode = M_OK;
static std::set<uint32_t> srvStored;      // uptime_ms of rows the fake server keeps
static HttpReply fakeServer(const HttpReq& r) {
  const std::string J = "application/json";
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
  uint32_t nextSensor = 0, nextSrv = 0; bool did[80] = {};
#if SERVER_UPLOAD_ENABLED
  g_http.reply = fakeServer;
#endif
#ifdef HC_SRV_DEFAULTS   // run.sh .harness2: secrets.h data-server defaults (-DSERVER_URL/-DSERVER_TOKEN/-DSERVER_UPLOAD_ON=1)
  {
    bool ok = srvCfg.enabled && !strcmp(srvCfg.url, "https://data.example.com/icesense") && !strcmp(srvCfg.token, SERVER_TOKEN);
    if (!ok) fprintf(stderr, "defaults: not loaded from secrets.h (url %s)\n", srvCfg.url);
    while (g_millis < 40000) {
      feed(g_millis / 1000.0);
      if (g_millis >= nextSensor) { sensorTick(); nextSensor += 1000 / SAMPLE_RATE_HZ; }
      if (g_millis >= nextSrv) { srvStep(g_millis); nextSrv += 200; }
      g_millis += 10;
      loop();
    }
    // 5 s default window (DEFAULT_WINDOW_S not overridden in this build), old "winms" ignored: 40 s = 8 windows
    const bool win5 = cfg.windowMs == 5000 && gWindowMs == 5000 && histSeq >= 7 && histSeq <= 8;
    if (!win5) fprintf(stderr, "defaults: window %lu ms, %lu windows in 40 s (want 5000 ms, 8)\n",
                       (unsigned long)cfg.windowMs, (unsigned long)histSeq);
    ok = ok && win5;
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
    if (g_millis >= nextSensor) { sensorTick(); nextSensor += 1000 / SAMPLE_RATE_HZ; }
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
    if (at(20, 66)) {                                                               // each heater on its own LM75A
#if PIN_HEATER_MAIN >= 0 && PIN_HEATER_CAP >= 0
      const PinStub &m = g_pins[PIN_HEATER_MAIN], &c = g_pins[PIN_HEATER_CAP];
      if (m.mode != OUTPUT || c.mode != OUTPUT || m.level != HEATER_MAIN_ACTIVE_LEVEL || c.level == HEATER_CAP_ACTIVE_LEVEL)
        { fprintf(stderr, "heater pins at 20 s: main %d/%d (want on: main PCB < 5 C), cap %d/%d (want off: board 20 C)\n",
                  m.mode, m.level, c.mode, c.level); return 1; }
#else                                                                               // shipped config: no heater, no relay
      for (int i = 0; i < 49; i++)                                                  // only the FDC2214 shutdown pin
        if (i != PIN_FDC2214_SD && (g_pins[i].mode != -1 || g_pins[i].writes))
          { fprintf(stderr, "GPIO%d set up or written although no heater or relay is fitted\n", i); return 1; }
      if (consoleText().find("Output: main PCB heater not fitted (PIN_HEATER_MAIN -1)") == std::string::npos ||
          consoleText().find("Output: capacitive PCB heater not fitted (PIN_HEATER_CAP -1)") == std::string::npos)
        { fprintf(stderr, "boot lines do not say the heaters are not fitted\n"); return 1; }
#endif
    }
    if (at(37, 67)) {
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
    if (at(12, 33)) { http("GET", "/api/raw"); http("GET", "/api/raw", "", false); }   // raw-readings tab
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
#if SERVER_UPLOAD_ENABLED
  FILE* up = fopen("upload.jsonl", "w");                               // every request to the fake server
  for (const HttpReq& r : g_http.log) {
    JsonDocument d;
    d["t"] = r.ms; d["method"] = r.method; d["url"] = r.url; d["code"] = r.code; d["new_conn"] = r.newConn; d["reply"] = r.reply;
    for (auto& kv : r.headers) d["headers"][kv.first] = kv.second;
    if (r.body.empty()) d["body"] = nullptr; else d["body"] = serialized(r.body);
    std::string line; serializeJson(d, line);
    fprintf(up, "%s\n", line.c_str());
  }
  fclose(up);
#endif
  return 0;
}
