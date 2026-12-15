// Unit test of firmware/lib/serverlink (built and run by tests/test_serverlink.py).
// Usage: serverlink_test <relay-out.txt>   writes the relay lines of SAMPLE_LOG there for the Python side to verify
// (HMAC with Python's hmac, schema, values). Prints "<n> failures" last.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "serverlink.h"

using namespace serverlink;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::string hex(const uint8_t* d, size_t n) {
  static const char x[] = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) { s += x[d[i] >> 4]; s += x[d[i] & 15]; }
  return s;
}
static std::string sha(const std::string& m) { uint8_t o[32]; Sha256 s; s.update(m.data(), m.size()); s.finish(o); return hex(o, 32); }

static const char* TOKEN = "AT-0123456789abcdef0123456789abcdef01234567";
// Two boots; boot 4 is from an older firmware (13 columns: no chip_temp_c / cap_temp_c) and has no clock;
// a broken line; Windows line ends on one line; a line without '\n' at the very end.
static const char* SAMPLE_LOG =
    "4,0.5,,boot,0,unknown,0.000,0,0,,,6.5000,21.50\n"
    "4,60.4,,periodic,1,clear,0.000,0,1,0.500,1000000.0,6.5000,21.25\n"
    "garbage,line\n"
    "5,1.0,2026-12-13T10:00:01Z,boot,0,unknown,0.000,0,0,,12345677.5,6.4999,21.00,41.0,5.25\r\n"
    "5,62.1,2026-12-13T10:01:02Z,periodic,1,clear,0.000,0,0,0.512,12345680.0,6.4000,20.75,41.5,5.00\n"
    "5,80.0,2026-12-13T10:01:20Z,change,3,frost,1.250,0,0,12.300,11000000.0,7.1000,20.50,41.5,-1.50\n"
    "5,140.0,2026-12-13T10:02:20Z,periodic,4,ice,3.100,1,0,25.000,10000000.0,7.2000,20.25,41.0,-2.00,1,0,52000,61000\n"
    "5,200.0,2026-12-13T10:03:20Z,periodic,4,ice,3.200,1,1,25.500,9990000.0,7.2500,20.00,41.0,-2.25,1,,112000,121000";

static void testSha() {
  CHECK(sha("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(sha("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  std::string a(1000, 'a');
  uint8_t o[32]; Sha256 s;
  for (size_t i = 0; i < a.size(); i += 7) s.update(a.data() + i, a.size() - i < 7 ? a.size() - i : 7);   // odd chunks
  s.finish(o);
  CHECK(hex(o, 32) == "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");
  const char* m = "what do ya want for nothing?";
  hmacSha256((const uint8_t*)"Jefe", 4, m, strlen(m), o);                  // RFC 4231 test case 2
  CHECK(hex(o, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  uint8_t big[131]; memset(big, 0xaa, sizeof big);
  const char* m6 = "Test Using Larger Than Block-Size Key - Hash Key First";   // test case 6: key > block
  hmacSha256(big, sizeof big, m6, strlen(m6), o);
  CHECK(hex(o, 32) == "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

static void testParse() {
  Row r;
  const char* l = "5,62.1,2026-12-13T10:01:02Z,periodic,1,clear,0.000,0,1,0.512,12345680.0,6.4000,20.75,41.5,5.00\n";
  CHECK(parseLogLine(l, strlen(l), r));
  CHECK(r.boot == 5 && r.uptimeMs == 62100 && !strcmp(r.timeUtc, "2026-12-13T10:01:02Z") && !strcmp(r.trigger, "periodic"));
  CHECK(r.state == 1 && r.defrost == 0 && r.heater == 1 && r.counts == 12345680.0 && r.capTemp == 5.0 && r.chipTemp == 41.5);
  CHECK(r.capHeater == -1 && r.relay == -1 && r.heaterOnMs == -1 && r.capHeaterOnMs == -1);   // fw < 0.11: no columns
  // fw 0.11: capacitive PCB heater, relay, on-time of both heaters since boot (ms); empty = not fitted
  const char* outs = "5,62.1,2026-12-13T10:01:02Z,periodic,1,clear,0.000,0,,0.512,12345680.0,6.4000,20.75,41.5,5.00,1,,"
                     ",4294967295\n";
  CHECK(parseLogLine(outs, strlen(outs), r));
  CHECK(r.heater == -1 && r.capHeater == 1 && r.relay == -1 && r.heaterOnMs == -1 && r.capHeaterOnMs == 4294967295LL);
  const char* outs2 = "5,62.1,,periodic,1,clear,0.000,0,1,,,6.4,20.75,41.5,5.00,0,1,1234";   // 18 columns
  CHECK(parseLogLine(outs2, strlen(outs2), r) && r.heater == 1 && r.capHeater == 0 && r.relay == 1 &&
        r.heaterOnMs == 1234 && r.capHeaterOnMs == -1);
  const char* old = "4,0.5,,boot,0,unknown,0.000,0,0,,,6.5000,21.50";
  CHECK(parseLogLine(old, strlen(old), r));
  CHECK(r.boot == 4 && r.uptimeMs == 500 && !r.timeUtc[0] && std::isnan(r.cap) && std::isnan(r.counts) &&
        std::isnan(r.chipTemp) && std::isnan(r.capTemp) && r.temp == 21.5 && r.heaterOnMs == -1);
  const char* bad[] = {("boot,uptime_s,time_utc,trigger,state,state_name,thickness_mm,defrost_request,heater_on,"
                        "cap_delta_pct,cap_counts,res_log10,temp_c,chip_temp_c,cap_temp_c"),
                       "5,1.0,x,boot,0,unknown,0.000,0,0", "5,abc,,boot,0,u,0,0,0,,,6.5,21",
                       "5,1.0,,boot,0,u,0,0,0,1.5x,,6.5,21", "", "5,1.2345,,boot,0,u,0,0,0,,,6.5,21",
                       "5,1.0,,boot,0,u,0,0,0,,,6.5,21,1,2,1,0,5,6,7",          // 20 columns
                       "5,1.0,,boot,0,u,0,0,0,,,6.5,21,1,2,1,0,12x,6",          // on-time not a whole number
                       "5,1.0,,boot,0,u,0,0,0,,,6.5,21,1,2,1,0,5,4294967296"};  // on-time over uint32
  for (const char* b : bad) CHECK(!parseLogLine(b, strlen(b), r));
  const char* weird = "5,1.0,not-a-time,BAD TRIGGER,9,u,nan,2,x,,,6.5,21";   // odd fields become null
  CHECK(!parseLogLine(weird, strlen(weird), r));                                  // nan is not a log number
  const char* odd = "5,1.0,not-a-time,BAD,9,u,0,2,x,,,6.5,21";
  CHECK(parseLogLine(odd, strlen(odd), r) && !r.timeUtc[0] && !r.trigger[0] && r.state == -1 && r.defrost == -1 && r.heater == -1);
}

static const char* livePath = nullptr;   // argv[2]: the live batch below, for the server end-to-end test

static void testWriter() {
  Batch b;
  b.deviceId = "esp32-a4cf12345678"; b.fw = "0.10.0"; b.boot = 7; b.uptimeMs = 123456; b.timeUtc = "";
  b.clock = "none"; b.windowS = 2; b.status = true; b.rssi = -61; b.freeHeap = 150000;
  b.heaterPowerW = 0.208;   // capacitive PCB heater not fitted: null
  char buf[2048];
  BatchWriter w(buf, sizeof buf);
  w.begin(b);
  Row r; r.boot = 7; r.uptimeMs = 2000; strcpy(r.trigger, "boot"); r.state = 0; r.thick = 0; r.defrost = 0; r.heater = 0;
  r.cap = NAN; r.counts = 1000000.04; r.resl = 6.5; r.temp = 21.5; r.chipTemp = INFINITY; r.capTemp = 1e15;
  r.capHeater = 1; r.relay = -1; r.heaterOnMs = 4294967295LL; r.capHeaterOnMs = -1;
  r.resScan[0] = 4.123; r.resScan[2] = 3.5; r.resPullupOhm = 100000;   // live scan: 100k at a rail = left out
  CHECK(w.add(r));
  const size_t n = w.finish();
  const std::string s(buf, n);
  CHECK(n == strlen(buf));
  if (livePath) {
    FILE* f = fopen(livePath, "w");
    CHECK(f && fwrite(buf, 1, n, f) == n);
    if (f) fclose(f);
  }
  CHECK(s.find("{\"schema\":1,\"device_id\":\"esp32-a4cf12345678\",\"fw\":\"0.10.0\",\"boot\":7,\"uptime_ms\":123456,"
               "\"time_utc\":null,\"clock\":\"none\",\"window_s\":2,\"heater_power_w\":0.208,\"cap_heater_power_w\":null,"
               "\"status\":{\"rssi_dbm\":-61,\"free_heap\":150000},"
               "\"rows\":[{\"uptime_ms\":2000,\"time_utc\":null,\"trigger\":\"boot\",\"state\":0,") == 0);
  CHECK(s.find("\"cap_delta_pct\":null,\"cap_counts\":1000000.0,\"res_log10\":6.5000,\"res_10k_log10\":4.123,"
               "\"res_1m_log10\":3.500,\"res_pullup_ohm\":100000,\"temp_c\":21.50,"
               "\"chip_temp_c\":null,\"cap_temp_c\":null,\"cap_heater_on\":1,\"relay_on\":null,"
               "\"heater_on_time_ms\":4294967295,\"cap_heater_on_time_ms\":null}]}") != std::string::npos);
  CHECK(s.find("\"defrost_request\":0,\"heater_on\":0,") != std::string::npos);
  // the longest row stays under ROW_BYTES_MAX
  Row big; big.boot = 4294967295u; big.uptimeMs = 4294967295u; strcpy(big.timeUtc, "2026-12-13T10:15:00Z");
  strcpy(big.trigger, "abcdefghijklmnop"); big.state = 5; big.defrost = big.heater = big.capHeater = big.relay = 1;
  big.thick = big.cap = big.counts = big.resl = big.temp = big.chipTemp = big.capTemp = -999999999999.0;
  big.heaterOnMs = big.capHeaterOnMs = 4294967295LL;
  for (double& v : big.resScan) v = -999999999999.0;
  big.resPullupOhm = 2147483647;
  char one[2048];
  BatchWriter wb(one, sizeof one);
  Batch bb = b; bb.boot = 1; wb.begin(bb);
  const size_t head = wb.length();
  CHECK(wb.add(big) && wb.length() - head <= ROW_BYTES_MAX);
  // the longest head stays under HEAD_BYTES_MAX
  Batch hb;
  hb.deviceId = "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijkl";   // 64, the server's limit
  hb.fw = "0.11.0-abcdefghijklmnopqrstuvwxyz"; hb.boot = hb.uptimeMs = 4294967295u; hb.timeUtc = "2026-12-13T10:15:00Z";
  hb.clock = "server_sync"; hb.windowS = 3600.5; hb.relay = hb.status = true; hb.rssi = -127; hb.freeHeap = 4294967295u;
  hb.heaterPowerW = hb.capHeaterPowerW = 123456.789;
  BatchWriter wh(one, sizeof one); wh.begin(hb);
  CHECK(wh.length() <= HEAD_BYTES_MAX);
  CHECK(s.find("\"boot\":7,\"uptime_ms\":123456") != std::string::npos && s.find("\"uptime_ms\":2000,\"boot\"") == std::string::npos);
  // a row that does not fit is left out; the batch still closes
  char small[700];
  BatchWriter w2(small, sizeof small);
  w2.begin(b);
  int added = 0;
  for (int i = 0; i < 10; i++) { r.uptimeMs = 2000 * (i + 1); added += w2.add(r); }
  CHECK(added >= 1 && added < 10 && w2.rows() == (size_t)added);
  const size_t n2 = w2.finish();
  CHECK(n2 > 0 && n2 < sizeof small && small[n2 - 1] == '}' && small[n2 - 2] == ']');
  char tiny[40];
  BatchWriter w3(tiny, sizeof tiny);
  w3.begin(b);
  CHECK(!w3.add(r) && w3.finish() == 0);
  // escaping
  b.deviceId = "a\"b\\c\n"; b.status = false;
  BatchWriter w4(buf, sizeof buf); w4.begin(b); w4.add(r);
  CHECK(std::string(buf, w4.finish()).find("\"device_id\":\"a\\\"b\\\\c\"") != std::string::npos);
}

static void testRelay(const char* outPath) {
  Batch m;
  m.deviceId = "esp32-a4cf12345678"; m.fw = "0.10.0"; m.boot = 5; m.uptimeMs = 260000;
  m.timeUtc = "2026-12-13T10:04:20Z"; m.clock = "manual"; m.windowS = 60;
  m.heaterPowerW = 0.208; m.capHeaterPowerW = 0.5;   // tests/test_server.py checks they reach the readings
  // counting pass and writing pass must agree; feed in odd chunk sizes so lines span chunks
  RelayWriter count;
  CHECK(count.begin(m, TOKEN, 3, true, nullptr));
  const size_t L = strlen(SAMPLE_LOG);
  for (size_t i = 0; i < L; i += 7) count.feed(SAMPLE_LOG + i, L - i < 7 ? L - i : 7);
  count.finish();
  std::string out;
  RelayWriter w;
  CHECK(w.begin(m, TOKEN, 3, false, [&](const char* d, size_t n) { out.append(d, n); }));
  for (size_t i = 0; i < L; i += 5) w.feed(SAMPLE_LOG + i, L - i < 5 ? L - i : 5);
  w.finish();
  CHECK(w.rows == 7 && w.badLines == 1 && w.lastBoot == 5 && w.lastUptimeMs == 200000);
  CHECK(count.rows == w.rows && count.lines == w.lines && count.lastUptimeMs == w.lastUptimeMs);
  CHECK(w.lines == 3);                         // boot 4: 2 rows | boot 5: 3 + 2 rows
  size_t nl = 0; for (char c : out) nl += c == '\n';
  CHECK(nl == w.lines && out.size() > 0 && out.back() == '\n');
  FILE* f = fopen(outPath, "w");
  if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
  // since=last: only rows after (5, 80000)
  RelayWriter since;
  std::string out2;
  since.begin(m, TOKEN, 60, false, [&](const char* d, size_t n) { out2.append(d, n); });
  since.skipUpTo(5, 80000);
  since.feed(SAMPLE_LOG, L);
  since.finish();
  CHECK(since.rows == 2 && since.lines == 1 && out2.find("\"uptime_ms\":140000") != std::string::npos &&
        out2.find("\"uptime_ms\":80000") == std::string::npos);
  RelayWriter none;
  std::string out3;
  none.begin(m, TOKEN, 60, false, [&](const char* d, size_t n) { out3.append(d, n); });
  none.skipUpTo(5, 200000);
  none.feed(SAMPLE_LOG, L); none.finish();
  CHECK(none.rows == 0 && none.lines == 0 && out3.empty());
}

static void testRetry() {
  Retry r;
  CHECK(classify(200) == Kind::Ok && classify(-1) == Kind::Network && classify(-11) == Kind::Network &&
        classify(0) == Kind::Network && classify(500) == Kind::Server && classify(503) == Kind::Server &&
        classify(401) == Kind::Auth && classify(403) == Kind::Auth && classify(400) == Kind::BadRequest &&
        classify(413) == Kind::TooLarge && classify(429) == Kind::RateLimited && classify(404) == Kind::Config &&
        classify(301) == Kind::Config);
  uint32_t waits[6];
  for (int i = 0; i < 6; i++) waits[i] = next(r, Kind::Server).waitMs;
  CHECK(waits[0] == 30000 && waits[1] == 60000 && waits[2] == 120000 && waits[3] == 240000 && waits[4] == 300000 &&
        waits[5] == 300000);
  Next n = next(r, Kind::Ok);
  CHECK(n.waitMs == 0 && n.more && !n.drop && r.backoffMs == 0);
  CHECK(next(r, Kind::Network).waitMs == 30000);
  n = next(r, Kind::Auth);
  CHECK(n.waitMs == HOLD_MS && !n.more && !n.drop);
  CHECK(next(r, Kind::RateLimited).waitMs == HOLD_MS && next(r, Kind::Config).waitMs == HOLD_MS);
  n = next(r, Kind::BadRequest);
  CHECK(n.drop && n.more && n.waitMs == 0);
  r.rows = 100;
  n = next(r, Kind::TooLarge);
  CHECK(r.rows == 50 && n.more && !n.drop);
  next(r, Kind::TooLarge); next(r, Kind::TooLarge);
  CHECK(r.rows == 12);
  next(r, Kind::TooLarge);
  CHECK(r.rows == MIN_ROWS);
  n = next(r, Kind::TooLarge);
  CHECK(r.rows == MIN_ROWS && n.drop && n.more);
}

static void testTimeAndUrl() {
  int64_t t = 0;
  CHECK(parseIsoUtc("2026-12-13T10:15:00Z", t) && t == 1797156900);
  CHECK(parseIsoUtc("2024-02-29T23:59:59.123456Z", t) && t == 1709251199);
  CHECK(parseIsoUtc("1970-01-01T00:00:00Z", t) && t == 0);
  CHECK(!parseIsoUtc("2026-12-13 10:15:00Z", t) && !parseIsoUtc("2026-12-13T10:15:00", t) &&
        !parseIsoUtc("2026-13-01T00:00:00Z", t) && !parseIsoUtc("2026-12-13T10:15:00+01:00", t) && !parseIsoUtc(nullptr, t));
  char o[21];
  formatIsoUtc(1797156900, o); CHECK(!strcmp(o, "2026-12-13T10:15:00Z"));
  formatIsoUtc(1709251199, o); CHECK(!strcmp(o, "2024-02-29T23:59:59Z"));
  formatIsoUtc(0, o); CHECK(!strcmp(o, "1970-01-01T00:00:00Z"));
  for (int64_t x = 1700000000; x < 1900000000; x += 86400 * 37 + 3601) {   // round trip over many dates
    formatIsoUtc(x, o);
    int64_t back = -1;
    CHECK(parseIsoUtc(o, back) && back == x);
  }
  char u1[] = "https://example.com/icesense/";
  CHECK(!checkUrl(u1) && !strcmp(u1, "https://example.com/icesense"));
  char u2[] = "http://192.168.1.20:8080"; CHECK(!checkUrl(u2));
  char u3[] = ""; CHECK(!checkUrl(u3));
  char u4[] = "ftp://x"; CHECK(checkUrl(u4));
  char u5[] = "https://"; CHECK(checkUrl(u5));
  char u6[] = "https://a b.com"; CHECK(checkUrl(u6));
  char u7[] = "https://x.com/?a=1"; CHECK(checkUrl(u7));
}

int main(int argc, char** argv) {
  if (argc > 2) livePath = argv[2];
  testSha();
  testParse();
  testWriter();
  testRelay(argc > 1 ? argv[1] : "relay-out.txt");
  testRetry();
  testTimeAndUrl();
  printf("%d failures\n", fails);
  return fails ? 1 : 0;
}
