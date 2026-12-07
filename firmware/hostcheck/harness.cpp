// Runs the REAL firmware main.cpp on the PC against fake hardware. A synthetic frost/defrost cycle is
// replayed through simulated I2C sensors; HTTP requests are issued like a browser would; every MQTT message the
// firmware would publish goes to stdout (TOPIC<TAB>PAYLOAD), HTTP exchanges to http.tsv.
#define ICE_HOST_TEST 1
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>
#include "main.cpp"

SerialStub Serial; EspStub ESP; WiFiStub WiFi; MDNSStub MDNS; LittleFSStub LittleFS;
uint32_t g_millis = 0;
int64_t g_set_time_ms = -1;
sntp_sync_time_cb_t g_sntp_cb = nullptr;
double g_temperature_c = 0, g_cap_delta_pct = 0, g_trace_log10r = 0;
bool g_fdc_high_address = false, g_broker_up = false;
TwoWire Wire(false), Wire1(true);

struct Row { double temp, cap, log10r; };
static std::vector<Row> trace;
static FILE* httpLog;
static uint32_t ip4(int a, int b, int c, int d) { return (uint32_t)IPAddress(a, b, c, d); }
static bool delegateIs(const char* name, uint32_t ip) { auto& m = g_mdns_delegates(); return m.size() == 1 && m.count(name) && m[name] == ip; }
static std::string sessionCookie;   // browser cookie jar: set by POST /login, sent with every "auth" request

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
static void feed(double sec) {
  size_t i = (size_t)(sec * 10); if (i >= trace.size()) i = trace.size() - 1;
  const Row& r = trace[i];
  g_temperature_c = r.temp;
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
  setup();
  if (!dnsServer.started || dnsServer.port != 53 || dnsServer.domain != "*" ||
      dnsServer.address.bytes[0] != 192 || dnsServer.address.bytes[1] != 168 ||
      dnsServer.address.bytes[2] != 4 || dnsServer.address.bytes[3] != 1) {
    fprintf(stderr, "DNS responder did not start with the captive-portal address\n");
    return 1;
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
  uint32_t nextSensor = 0; bool did[30] = {};
  auto at = [&](int s, int k) { if (g_millis / 1000 >= (uint32_t)s && !did[k]) { did[k] = true; return true; } return false; };
  while (g_millis < 640000) {
    feed(g_millis / 1000.0);
    if (g_millis >= nextSensor) { sensorTick(); nextSensor += 1000 / SAMPLE_RATE_HZ; }
    if (at(1, 0))  http("POST", "/api/baseline");                                  // too early: not enough samples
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
    if (at(631, 22)) http("GET", "/api/log.csv");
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
    if (at(100, 11)) http("POST", "/api/relay", R"({"enabled":true})");           // cycle 1 ran with the relay disabled
    if (at(60, 16))  http("GET", "/api/state");                                     // clear period, relay disabled
    if (at(450, 15)) http("GET", "/api/state");                                    // ice, relay enabled
    if (at(300, 12)) http("GET", "/api/state");                                    // ice period
    if (at(630, 13)) { http("GET", "/api/state"); http("GET", "/api/history.csv"); }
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
  if (!dnsServer.processCalls) {
    fprintf(stderr, "DNS responder was not serviced by the main loop\n");
    return 1;
  }
  fclose(httpLog);
  return 0;
}
