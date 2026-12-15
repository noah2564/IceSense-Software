// Unit test of firmware/lib/rawcapture (built and run by tests/test_rawcapture.py).
// Usage: test_rawcapture <out.bin> [<golden.bin> <golden-out.csv>]
//   writes a sample file (session record + blocks) to out.bin for the Python side to check with zlib/struct;
//   with a golden file (tests/data/rawcapture_golden.bin, written by lab/rawcapture.py) also decodes it to CSV.
// Prints "<n> failures" last.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "rawcapture.h"

using namespace rawcapture;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::string hex(const uint8_t* d, size_t n) {
  static const char x[] = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) { if (i) s += ' '; s += x[d[i] >> 4]; s += x[d[i] & 15]; }
  return s;
}
static Sample S(uint8_t f, uint32_t cap, int r0, int r1, int t0, int t1) {
  Sample s; s.flags = f; s.cap = cap; s.res0 = (int16_t)r0; s.res1 = (int16_t)r1; s.t0 = (int16_t)t0; s.t1 = (int16_t)t1;
  return s;
}
static BlockHead H(uint32_t session, uint32_t seq, uint32_t boot, uint32_t up, uint64_t utc, uint16_t period) {
  BlockHead h; h.session = session; h.seq = seq; h.boot = boot; h.uptimeMs = up; h.utcMs = utc; h.periodMs = period; h.n = 0;
  return h;
}
static bool same(const Sample& a, const Sample& b) {
  return a.flags == b.flags && a.cap == b.cap && a.res0 == b.res0 && a.res1 == b.res1 && a.t0 == b.t0 && a.t1 == b.t1;
}

static void testCrc() {
  CHECK(crc32("123456789", 9) == 0xCBF43926u);                    // the standard check value
  CHECK(crc32("", 0) == 0);
  CHECK(crc32("6789", 4, crc32("12345", 5)) == 0xCBF43926u);     // continued
}

// The worked example of schema/rawcapture-format.md, byte for byte.
static void testWorkedExample() {
  static const char* WANT =
      "42 01 37 00 4d 3c 2b 1a 00 00 00 00 11 00 00 00 78 e0 01 00 00 ba e1 21 9b 01 00 00 e8 03 03 00 "
      "7d 4e 61 bc 00 50 fb 80 0d 00 15 80 15 7d 99 01 04 00 00 00 7c 00 00 08 ff 01 00 48 35 e3 86";
  uint8_t buf[blockRecordMax(60)];
  BlockEncoder e(buf, sizeof buf, 60);
  e.begin(H(0x1a2b3c4d, 0, 17, 123000, 1765800000000ULL, 1000));
  CHECK(e.add(S(0x7d, 12345678, -1200, 3456, 5376, 5504)));
  CHECK(e.add(S(0x7d, 12345601, -1198, 3456, 5376, 5504)));
  CHECK(e.add(S(0x7c, 99999999, -1198, 3460, 5248, 5504)));      // cap failed: its value is not stored
  const size_t n = e.finish();
  CHECK(n == 63);
  CHECK(hex(buf, n) == WANT);
  if (hex(buf, n) != WANT) printf("  got  %s\n", hex(buf, n).c_str());
  uint8_t type, ver; const uint8_t* pl; uint16_t len;
  CHECK(readRecord(buf, n, type, ver, pl, len) == 63 && type == TYPE_BLOCK && ver == 1 && len == 55);
  BlockHead h; Sample out[60];
  CHECK(decodeBlock(pl, len, h, out, 60));
  CHECK(h.session == 0x1a2b3c4d && h.seq == 0 && h.boot == 17 && h.uptimeMs == 123000 && h.utcMs == 1765800000000ULL &&
        h.periodMs == 1000 && h.n == 3);
  CHECK(same(out[2], S(0x7c, 12345601, -1198, 3460, 5248, 5504)));
}

static void testInvalidAndExtremes() {
  uint8_t buf[blockRecordMax(8)];
  BlockEncoder e(buf, sizeof buf, 8);
  e.begin(H(1, 5, 2, 0, 0, 100));
  const uint8_t ALL = F_CAP_OK | F_RES0_OK | F_RES1_OK | F_T0_OK | F_T1_OK;
  CHECK(e.add(S(0, 77, 5, 6, 7, 8)));                             // keyframe, nothing valid: all stored as 0
  CHECK(e.add(S(ALL, 0xFFFFFFFFu, 32767, -32768, 32767, -32768)));   // widest differences
  CHECK(e.add(S(ALL, 0, -32768, 32767, -32768, 32767)));
  CHECK(e.add(S(F_HEATER | F_RES_SAT, 1, 1, 1, 1, 1)));          // invalid: previous values repeat
  for (int i = 0; i < 4; i++) CHECK(e.add(S(ALL, 1000u + i, i, -i, 256 * i, -256 * i)));
  CHECK(e.full() && !e.add(S(ALL, 1, 1, 1, 1, 1)));
  const size_t n = e.finish();
  CHECK(n > 0 && n <= blockRecordMax(8));
  uint8_t type, ver; const uint8_t* pl; uint16_t len;
  CHECK(readRecord(buf, n, type, ver, pl, len) == n);
  BlockHead h; Sample o[8];
  CHECK(decodeBlock(pl, len, h, o, 8) && h.n == 8 && h.seq == 5 && h.periodMs == 100);
  CHECK(same(o[0], S(0, 0, 0, 0, 0, 0)));
  CHECK(same(o[1], S(ALL, 0xFFFFFFFFu, 32767, -32768, 32767, -32768)));
  CHECK(same(o[2], S(ALL, 0, -32768, 32767, -32768, 32767)));
  CHECK(same(o[3], S(F_HEATER | F_RES_SAT, 0, -32768, 32767, -32768, 32767)));
  CHECK(same(o[7], S(ALL, 1003, 3, -3, 768, -768)));
  CHECK(!decodeBlock(pl, len, h, o, 7));                          // more samples than room
  CHECK(!decodeBlock(pl, len - 1, h, o, 8));                      // cut short
  // Worst case fills blockRecordMax() exactly.
  uint8_t big[blockRecordMax(60)];
  BlockEncoder w(big, sizeof big, 60);
  w.begin(H(1, 0, 1, 0, 0, 1000));
  for (int i = 0; i < 60; i++) w.add(i % 2 ? S(ALL, 0xFFFFFFFFu, 32767, 32767, 32767, 32767) : S(ALL, 0, -32768, -32768, -32768, -32768));
  CHECK(w.finish() == blockRecordMax(60));
  BlockEncoder tiny(big, 10, 60);                                 // buffer too small: refuses
  tiny.begin(H(1, 0, 1, 0, 0, 1000));
  CHECK(!tiny.add(S(ALL, 1, 1, 1, 1, 1)) && tiny.finish() == 0);
  CHECK(tempQ8(21.0) == 5376 && tempQ8(-0.5) == -128 && tempQ8(20.002) == 5121 && tempQ8(500) == 32767 && tempQ8(NAN) == 0);
}

static void testReaders() {
  const char* json = "{\"format\":1,\"session\":\"0000002a\"}";
  uint8_t rec[128];
  const size_t n = sessionRecord(json, strlen(json), rec, sizeof rec);
  CHECK(n == strlen(json) + 8 && rec[0] == 'S' && rec[1] == 1);
  uint8_t type, ver; const uint8_t* pl; uint16_t len;
  CHECK(readRecord(rec, n, type, ver, pl, len) == n && type == TYPE_SESSION && len == strlen(json) && !memcmp(pl, json, len));
  CHECK(readRecord(rec, n - 1, type, ver, pl, len) == 0);         // truncated
  CHECK(readRecord(rec, 3, type, ver, pl, len) == 0);
  rec[10] ^= 1;
  CHECK(readRecord(rec, n, type, ver, pl, len) == 0);             // bad CRC
  CHECK(sessionRecord(json, strlen(json), rec, 20) == 0);         // does not fit
  CHECK(recordSize(rec) == n);
}

// Writes a file like the board's: one session record, then blocks of 60 samples (the last one short).
static void writeSample(const char* path) {
  FILE* f = fopen(path, "wb");
  if (!f) { fails++; return; }
  const char* json = "{\"format\":1,\"device_id\":\"esp32-test\",\"session\":\"0badcafe\",\"rate_hz\":1,\"period_ms\":1000,\"block_samples\":60}";
  uint8_t rec[blockRecordMax(60)];
  size_t n = sessionRecord(json, strlen(json), rec, sizeof rec);
  fwrite(rec, 1, n, f);
  BlockEncoder e(rec, sizeof rec, 60);
  uint32_t i = 0;
  for (uint32_t seq = 0; seq < 3; seq++) {
    e.begin(H(0x0badcafe, seq, 9, 5000 + seq * 60000, seq == 0 ? 0 : 1765800000000ULL + seq * 60000, 1000));
    for (int k = 0; k < (seq == 2 ? 25 : 60); k++, i++) {
      uint8_t fl = F_CAP_OK | F_RES0_OK | F_RES1_OK | F_T0_OK | F_T1_OK | (i % 7 == 0 ? F_HEATER : 0);
      if (i % 13 == 5) fl &= (uint8_t)~F_CAP_OK;
      if (i % 17 == 3) fl &= (uint8_t)~F_T1_OK;
      e.add(S(fl, 12000000 + i * 3 - (i % 5) * 7, -1200 + (int)(i % 11), 3400 - (int)i, 5376 + (int)(i % 3), 1280 - (int)i));
    }
    n = e.finish();
    fwrite(rec, 1, n, f);
  }
  fclose(f);
}

static std::vector<uint8_t> readFile(const char* path) {
  std::vector<uint8_t> d;
  FILE* f = fopen(path, "rb");
  if (!f) return d;
  uint8_t b[4096]; size_t n;
  while ((n = fread(b, 1, sizeof b, f)) > 0) d.insert(d.end(), b, b + n);
  fclose(f);
  return d;
}

// "%.4f" of stored / 256 without trailing zeros (and "."), like lab/rawcapture.py's fmt_temp().
static std::string tempText(int16_t q) {
  char b[24];
  snprintf(b, sizeof b, "%.4f", q / 256.0);
  std::string s(b);
  while (s.back() == '0') s.pop_back();
  if (s.back() == '.') s.pop_back();
  return s;
}
static std::string isoMs(uint64_t ms) {
  const time_t t = (time_t)(ms / 1000);
  struct tm tm;
  gmtime_r(&t, &tm);
  char b[40];
  snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
           tm.tm_min, tm.tm_sec, (unsigned)(ms % 1000));
  return b;
}

// Decodes a whole file to CSV with the columns and number formats of lab/rawcapture.py's to_csv() (invalid
// values empty). Returns false at the first bad record or block (everything before it is written).
static bool toCsv(const std::vector<uint8_t>& d, const char* path) {
  FILE* f = fopen(path, "w");
  if (!f) return false;
  fprintf(f, "session,seq,i,boot,uptime_ms,utc_ms,time_utc,flags,cap_ok,cap_amplitude_warning,cap_code,res0_ok,res0_code,"
             "res1_ok,res1_code,t0_ok,t0_c,t1_ok,t1_c,heater_on,res_saturated\n");
  static std::vector<Sample> buf(0xFFFF);
  size_t at = 0;
  bool ok = true;
  while (at < d.size()) {
    uint8_t type, ver; const uint8_t* pl; uint16_t len;
    const size_t n = readRecord(d.data() + at, d.size() - at, type, ver, pl, len);
    if (!n) { ok = false; break; }
    at += n;
    if (type != TYPE_BLOCK || ver != REC_VERSION) continue;
    BlockHead h;
    if (!decodeBlock(pl, len, h, buf.data(), buf.size())) { ok = false; break; }
    for (uint16_t i = 0; i < h.n; i++) {
      const Sample& x = buf[i];
      auto bit = [&](uint8_t m) { return (x.flags & m) ? 1 : 0; };
      auto num = [&](uint8_t m, long long v) { return (x.flags & m) ? std::to_string(v) : std::string(); };
      auto tmp = [&](uint8_t m, int16_t v) { return (x.flags & m) ? tempText(v) : std::string(); };
      const uint64_t utc = h.utcMs ? h.utcMs + (uint64_t)i * h.periodMs : 0;
      fprintf(f, "%08x,%u,%u,%u,%llu,%s,%s,%u,%d,%d,%s,%d,%s,%d,%s,%d,%s,%d,%s,%d,%d\n", h.session, h.seq, i, h.boot,
              (unsigned long long)h.uptimeMs + (unsigned long long)i * h.periodMs,
              utc ? std::to_string(utc).c_str() : "", utc ? isoMs(utc).c_str() : "", x.flags,
              bit(F_CAP_OK), bit(F_CAP_AMP), num(F_CAP_OK, x.cap).c_str(), bit(F_RES0_OK), num(F_RES0_OK, x.res0).c_str(),
              bit(F_RES1_OK), num(F_RES1_OK, x.res1).c_str(), bit(F_T0_OK), tmp(F_T0_OK, x.t0).c_str(),
              bit(F_T1_OK), tmp(F_T1_OK, x.t1).c_str(), bit(F_HEATER), bit(F_RES_SAT));
    }
  }
  fclose(f);
  return ok;
}

// Re-encodes every record of d with the C++ writers (session framing + BlockEncoder): must give the same bytes,
// so the C++ encoder and lab/rawcapture.py write identical files.
static bool reencodeEquals(const std::vector<uint8_t>& d) {
  std::vector<uint8_t> out;
  static std::vector<Sample> buf(0xFFFF);
  static uint8_t rec[70000];
  size_t at = 0;
  while (at < d.size()) {
    uint8_t type, ver; const uint8_t* pl; uint16_t len;
    const size_t n = readRecord(d.data() + at, d.size() - at, type, ver, pl, len);
    if (!n) return false;
    at += n;
    size_t k = 0;
    if (type == TYPE_SESSION) k = sessionRecord((const char*)pl, len, rec, sizeof rec);
    else if (type == TYPE_BLOCK) {
      BlockHead h;
      if (!decodeBlock(pl, len, h, buf.data(), buf.size())) return false;
      BlockEncoder e(rec, sizeof rec, h.n);
      e.begin(h);
      for (uint16_t i = 0; i < h.n; i++) if (!e.add(buf[i])) return false;
      k = e.finish();
    }
    out.insert(out.end(), rec, rec + k);
  }
  return out == d;
}

int main(int argc, char** argv) {
  testCrc();
  testWorkedExample();
  testInvalidAndExtremes();
  testReaders();
  if (argc > 1) {
    writeSample(argv[1]);
    std::vector<uint8_t> d = readFile(argv[1]);
    CHECK(d.size() > 100);
    std::string csv = std::string(argv[1]) + ".csv";
    CHECK(toCsv(d, csv.c_str()));
  }
  if (argc > 3) {
    std::vector<uint8_t> g = readFile(argv[2]);
    CHECK(!g.empty());
    CHECK(toCsv(g, argv[3]));
    CHECK(reencodeEquals(g));
  }
  printf("%d failures\n", fails);
  return fails ? 1 : 0;
}
