#include "serverlink.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace serverlink {

Row::Row() : thick(NAN), cap(NAN), counts(NAN), resl(NAN), temp(NAN), chipTemp(NAN), capTemp(NAN) {
  for (double& v : resScan) v = NAN;
}

// ============================================================================ batch JSON
void BatchWriter::put(const char* s) {
  const size_t n = strlen(s);
  if (over_ || len_ + n + 1 > cap_) { over_ = true; return; }
  memcpy(buf_ + len_, s, n + 1);
  len_ += n;
}
void BatchWriter::putf(const char* fmt, ...) {
  if (over_ || len_ + 1 >= cap_) { over_ = true; return; }
  va_list a;
  va_start(a, fmt);
  const int n = vsnprintf(buf_ + len_, cap_ - len_, fmt, a);
  va_end(a);
  if (n < 0 || len_ + (size_t)n + 1 > cap_) { over_ = true; buf_[len_] = 0; return; }
  len_ += (size_t)n;
}
void BatchWriter::putStr(const char* s) {
  if (!s || !*s) { put("null"); return; }
  put("\"");
  char e[8];
  for (const char* p = s; *p && !over_; p++) {
    const unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') { e[0] = '\\'; e[1] = (char)c; e[2] = 0; put(e); }
    else if (c < 0x20) continue;              // control characters never belong in these fields
    else { e[0] = (char)c; e[1] = 0; put(e); }
  }
  put("\"");
}
// Values the log or a sensor could hold but JSON cannot (NaN, inf) or that are clearly garbage become null.
void BatchWriter::putNum(const char* key, double v, const char* fmt) {
  putf(",\"%s\":", key);
  if (!std::isfinite(v) || std::fabs(v) >= 1e12) put("null");
  else putf(fmt, v);
}

void BatchWriter::putFlag(const char* key, int8_t v) {
  putf(",\"%s\":", key);
  if (v >= 0) put(v ? "1" : "0"); else put("null");
}

void BatchWriter::putMs(const char* key, int64_t v) {
  putf(",\"%s\":", key);
  if (v >= 0 && v <= 0xFFFFFFFFLL) putf("%lu", (unsigned long)v); else put("null");
}

void BatchWriter::begin(const Batch& b) {
  len_ = rows_ = 0; over_ = false; boot_ = b.boot;
  if (cap_) buf_[0] = 0;
  put("{\"schema\":1");
  if (b.relay) put(",\"source\":\"relay\"");
  put(",\"device_id\":"); putStr(b.deviceId);
  put(",\"fw\":"); putStr(b.fw);
  putf(",\"boot\":%lu,\"uptime_ms\":%lu,\"time_utc\":", (unsigned long)b.boot, (unsigned long)b.uptimeMs);
  putStr(b.timeUtc);
  put(",\"clock\":"); putStr(b.clock);
  putf(",\"window_s\":%g", b.windowS > 0 ? b.windowS : 2.0);
  putNum("heater_power_w", b.heaterPowerW >= 0 ? b.heaterPowerW : NAN, "%.6g");
  putNum("cap_heater_power_w", b.capHeaterPowerW >= 0 ? b.capHeaterPowerW : NAN, "%.6g");
  if (b.status)
    putf(",\"status\":{\"rssi_dbm\":%d,\"free_heap\":%lu}", b.rssi < 0 && b.rssi >= -127 ? b.rssi : -127,
         (unsigned long)b.freeHeap);
  put(",\"rows\":[");
}

bool BatchWriter::add(const Row& r) {
  if (over_) return false;
  const size_t mark = len_;
  put(rows_ ? ",{" : "{");
  putf("\"uptime_ms\":%lu", (unsigned long)r.uptimeMs);
  if (r.boot != boot_) putf(",\"boot\":%lu", (unsigned long)r.boot);
  put(",\"time_utc\":"); putStr(r.timeUtc);
  put(",\"trigger\":"); putStr(r.trigger);
  if (r.state >= 0 && r.state <= 5) putf(",\"state\":%d", r.state); else put(",\"state\":null");
  putNum("thickness_mm", r.thick, "%.3f");
  putFlag("defrost_request", r.defrost);
  putFlag("heater_on", r.heater);
  putNum("cap_delta_pct", r.cap, "%.3f");
  putNum("cap_counts", r.counts, "%.1f");
  putNum("res_log10", r.resl, "%.4f");
  static const char* const SCAN_KEY[3] = {"res_10k_log10", "res_100k_log10", "res_1m_log10"};
  for (int i = 0; i < 3; i++) if (std::isfinite(r.resScan[i])) putNum(SCAN_KEY[i], r.resScan[i], "%.3f");
  if (r.resPullupOhm > 0) putf(",\"res_pullup_ohm\":%ld", (long)r.resPullupOhm);
  putNum("temp_c", r.temp, "%.2f");
  putNum("chip_temp_c", r.chipTemp, "%.1f");
  putNum("cap_temp_c", r.capTemp, "%.2f");
  putFlag("cap_heater_on", r.capHeater);
  putFlag("relay_on", r.relay);
  putMs("heater_on_time_ms", r.heaterOnMs);
  putMs("cap_heater_on_time_ms", r.capHeaterOnMs);
  put("}");
  if (over_ || len_ + 3 > cap_) {             // keep room for "]}" and the '\0'
    over_ = false; len_ = mark; buf_[len_] = 0;
    return false;
  }
  rows_++;
  return true;
}

size_t BatchWriter::finish() {
  if (over_ || len_ + 3 > cap_) return 0;
  memcpy(buf_ + len_, "]}", 3);
  len_ += 2;
  return len_;
}

const char* triggerName(uint8_t t) { return t == TRIG_BOOT ? "boot" : t == TRIG_CHANGE ? "change" : "periodic"; }

// ============================================================================ data-log lines
static bool digitsOnly(const char* s, size_t n) {
  if (!n) return false;
  for (size_t i = 0; i < n; i++) if (s[i] < '0' || s[i] > '9') return false;
  return true;
}
static bool parseU32(const char* s, size_t n, uint32_t& v) {
  if (!digitsOnly(s, n) || n > 10) return false;
  uint64_t x = 0;
  for (size_t i = 0; i < n; i++) x = x * 10 + (uint64_t)(s[i] - '0');
  if (x > 0xFFFFFFFFull) return false;
  v = (uint32_t)x;
  return true;
}
// "123.4" (s, one decimal in the log; up to three accepted) -> 123400 ms, exactly.
static bool parseUptimeMs(const char* s, size_t n, uint32_t& ms) {
  size_t dot = n;
  for (size_t i = 0; i < n; i++) if (s[i] == '.') { dot = i; break; }
  uint32_t whole;
  if (!parseU32(s, dot, whole) || whole > 4294967u) return false;
  uint32_t frac = 0, scale = 100;
  if (dot < n) {
    if (n - dot - 1 > 3 || !digitsOnly(s + dot + 1, n - dot - 1)) return false;
    for (size_t i = dot + 1; i < n; i++, scale /= 10) frac += (uint32_t)(s[i] - '0') * scale;
  }
  const uint64_t v = (uint64_t)whole * 1000 + frac;
  if (v > 0xFFFFFFFFull) return false;
  ms = (uint32_t)v;
  return true;
}
// Empty field -> NAN (true); a number that fills the whole field -> value (true); anything else -> false.
static bool parseNum(const char* s, size_t n, double& v) {
  v = NAN;
  if (!n) return true;
  if (n > 31) return false;
  char t[32];
  memcpy(t, s, n); t[n] = 0;
  char* end;
  const double x = strtod(t, &end);
  if (end != t + n || !std::isfinite(x)) return false;
  v = x;
  return true;
}
static int8_t parseFlag(const char* s, size_t n) { return n == 1 && (s[0] == '0' || s[0] == '1') ? (int8_t)(s[0] - '0') : -1; }
static bool validIso(const char* s, size_t n) {   // YYYY-MM-DDTHH:MM:SSZ
  static const char shape[] = "dddd-dd-ddTdd:dd:ddZ";
  if (n != 20) return false;
  for (size_t i = 0; i < 20; i++)
    if (shape[i] == 'd' ? (s[i] < '0' || s[i] > '9') : s[i] != shape[i]) return false;
  return true;
}
static bool validTrigger(const char* s, size_t n) {
  if (n < 1 || n > 16) return false;
  for (size_t i = 0; i < n; i++) if (!((s[i] >= 'a' && s[i] <= 'z') || s[i] == '_')) return false;
  return true;
}

bool parseLogLine(const char* s, size_t n, Row& r) {
  while (n && (s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
  const char* f[19];
  size_t len[19], k = 0;
  size_t start = 0;
  for (size_t i = 0; i <= n; i++) {
    if (i < n && s[i] != ',') continue;
    if (k == 19) return false;
    f[k] = s + start; len[k] = i - start; k++;
    start = i + 1;
  }
  if (k < 13) return false;   // up to temp_c is required; chip_temp_c .. relay_on are newer (optional)
  Row x;
  if (!parseU32(f[0], len[0], x.boot) || !parseUptimeMs(f[1], len[1], x.uptimeMs)) return false;
  if (validIso(f[2], len[2])) { memcpy(x.timeUtc, f[2], 20); x.timeUtc[20] = 0; }
  if (validTrigger(f[3], len[3])) { memcpy(x.trigger, f[3], len[3]); x.trigger[len[3]] = 0; }
  uint32_t st;
  if (parseU32(f[4], len[4], st) && st <= 5) x.state = (int8_t)st;
  // f[5] = state_name: dropped (the number is the value)
  x.defrost = parseFlag(f[7], len[7]);
  x.heater = parseFlag(f[8], len[8]);
  if (k > 15) x.capHeater = parseFlag(f[15], len[15]);
  if (k > 16) x.relay = parseFlag(f[16], len[16]);
  uint32_t ms;
  if (k > 17 && len[17] && !parseU32(f[17], len[17], ms)) return false;
  if (k > 17 && len[17]) x.heaterOnMs = ms;
  if (k > 18 && len[18] && !parseU32(f[18], len[18], ms)) return false;
  if (k > 18 && len[18]) x.capHeaterOnMs = ms;
  double* num[] = {&x.thick, &x.cap, &x.counts, &x.resl, &x.temp, &x.chipTemp, &x.capTemp};
  const int col[] = {6, 9, 10, 11, 12, 13, 14};
  for (int i = 0; i < 7; i++)
    if (col[i] < (int)k && !parseNum(f[col[i]], len[col[i]], *num[i])) return false;
  r = x;
  return true;
}

// ============================================================================ SHA-256 (FIPS 180-4)
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};
static inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

Sha256::Sha256() {
  static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memcpy(h_, init, sizeof h_);
}
void Sha256::block(const uint8_t* p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
  for (int i = 0; i < 64; i++) {
    const uint32_t t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
    const uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}
void Sha256::update(const void* data, size_t n) {
  const uint8_t* p = (const uint8_t*)data;
  bits_ += (uint64_t)n * 8;
  while (n) {
    const size_t take = n < 64 - used_ ? n : 64 - used_;
    memcpy(buf_ + used_, p, take);
    used_ += take; p += take; n -= take;
    if (used_ == 64) { block(buf_); used_ = 0; }
  }
}
void Sha256::finish(uint8_t out[32]) {
  const uint64_t bits = bits_;
  const uint8_t one = 0x80, zero = 0;
  update(&one, 1);
  while (used_ != 56) update(&zero, 1);
  uint8_t len[8];
  for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
  update(len, 8);
  for (int i = 0; i < 8; i++) {
    out[4 * i] = (uint8_t)(h_[i] >> 24); out[4 * i + 1] = (uint8_t)(h_[i] >> 16);
    out[4 * i + 2] = (uint8_t)(h_[i] >> 8); out[4 * i + 3] = (uint8_t)h_[i];
  }
}

void hmacSha256(const uint8_t* key, size_t keyLen, const void* msg, size_t n, uint8_t out[32]) {
  uint8_t k[64] = {0}, pad[64], inner[32];
  if (keyLen > 64) { Sha256 s; s.update(key, keyLen); s.finish(k); }
  else memcpy(k, key, keyLen);
  for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
  Sha256 in; in.update(pad, 64); in.update(msg, n); in.finish(inner);
  for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
  Sha256 o; o.update(pad, 64); o.update(inner, 32); o.finish(out);
}

void relaySignature(const char* token, const char* msg, size_t n, char hex[65]) {
  uint8_t key[32], mac[32];
  Sha256 s; s.update(token, strlen(token)); s.finish(key);
  hmacSha256(key, 32, msg, n, mac);
  static const char d[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) { hex[2 * i] = d[mac[i] >> 4]; hex[2 * i + 1] = d[mac[i] & 15]; }
  hex[64] = 0;
}

// ============================================================================ relay lines
RelayWriter::~RelayWriter() {
  delete w_;
  free(buf_);
}

bool RelayWriter::begin(const Batch& meta, const char* token, size_t rowsPerLine, bool countOnly, Sink sink) {
  meta_ = meta; meta_.relay = true; meta_.status = false;
  token_ = token; perLine_ = rowsPerLine ? rowsPerLine : 1; countOnly_ = countOnly; sink_ = sink;
  rows = lines = badLines = lastBoot = lastUptimeMs = 0;
  inLine_ = partLen_ = 0; open_ = false;
  if (countOnly_) return true;
  const size_t cap = batchBytesMax(perLine_);
  buf_ = (char*)malloc(65 + cap + 2);          // "<64 hex> " + JSON + "\n"
  if (!buf_) return false;
  w_ = new (std::nothrow) BatchWriter(buf_ + 65, cap);
  return w_ != nullptr;
}

void RelayWriter::feed(const char* data, size_t n) {
  while (n) {
    const char* nl = (const char*)memchr(data, '\n', n);
    const size_t take = nl ? (size_t)(nl - data) : n;
    if (partLen_ || !nl) {                     // collect a line that spans chunks
      if (partLen_ + take < sizeof part_) memcpy(part_ + partLen_, data, take);
      partLen_ += take;
      if (nl) {
        if (partLen_ < sizeof part_) row(part_, partLen_); else badLines++;
        partLen_ = 0;
      }
    } else {
      row(data, take);
    }
    if (!nl) break;
    data = nl + 1; n -= take + 1;
  }
}

void RelayWriter::row(const char* s, size_t n) {
  Row r;
  if (!n || (n >= 4 && !memcmp(s, "boot", 4))) return;   // empty, or the CSV header
  if (!parseLogLine(s, n, r)) { badLines++; return; }
  if (skip_ && (r.boot < skipBoot_ || (r.boot == skipBoot_ && r.uptimeMs <= skipUptime_))) return;
  if (open_ && (r.boot != lineBoot_ || inLine_ >= perLine_)) flush();
  if (!open_) {
    open_ = true; inLine_ = 0; lineBoot_ = r.boot;
    if (!countOnly_) w_->begin(meta_);
  }
  if (!countOnly_ && !w_->add(r)) { flush(); open_ = true; inLine_ = 0; lineBoot_ = r.boot; w_->begin(meta_); w_->add(r); }
  inLine_++; rows++;
  lastBoot = r.boot; lastUptimeMs = r.uptimeMs;
}

void RelayWriter::flush() {
  if (!open_) return;
  open_ = false;
  if (!inLine_) return;
  lines++;
  if (countOnly_) return;
  const size_t n = w_->finish();
  if (!n) return;
  relaySignature(token_, buf_ + 65, n, buf_);
  buf_[64] = ' ';
  buf_[65 + n] = '\n';
  if (sink_) sink_(buf_, 65 + n + 1);
}

void RelayWriter::finish() {
  if (partLen_) {                              // last line without '\n' (a short write before a power cut)
    if (partLen_ < sizeof part_) row(part_, partLen_); else badLines++;
    partLen_ = 0;
  }
  flush();
}

// ============================================================================ retry policy
Kind classify(int c) {
  if (c <= 0) return Kind::Network;
  if (c >= 200 && c < 300) return Kind::Ok;
  if (c == 400 || c == 422) return Kind::BadRequest;
  if (c == 401 || c == 403) return Kind::Auth;
  if (c == 413) return Kind::TooLarge;
  if (c == 429) return Kind::RateLimited;
  if (c >= 500) return Kind::Server;
  return Kind::Config;                         // redirects, 404 wrong URL, 405, ...
}
const char* kindName(Kind k) {
  switch (k) {
    case Kind::Ok: return "ok";
    case Kind::Network: return "network";
    case Kind::Server: return "server error";
    case Kind::Auth: return "token refused";
    case Kind::BadRequest: return "batch refused";
    case Kind::TooLarge: return "batch too large";
    case Kind::RateLimited: return "rate limited";
    default: return "wrong URL or server";
  }
}
Next next(Retry& r, Kind k) {
  Next n;
  switch (k) {
    case Kind::Ok:
      r.backoffMs = 0; n.more = true; break;
    case Kind::Network:
    case Kind::Server:
      r.backoffMs = r.backoffMs ? (r.backoffMs >= BACKOFF_MAX_MS / 2 ? BACKOFF_MAX_MS : r.backoffMs * 2) : BACKOFF_MIN_MS;
      n.waitMs = r.backoffMs; break;
    case Kind::BadRequest:
      n.drop = true; n.more = true; break;
    case Kind::TooLarge:
      if (r.rows > MIN_ROWS) { r.rows = r.rows / 2 > MIN_ROWS ? r.rows / 2 : MIN_ROWS; n.more = true; }
      else { n.drop = true; n.more = true; }
      break;
    default:                                   // Auth, RateLimited, Config: hold, the cause is not on this side
      n.waitMs = HOLD_MS; break;
  }
  return n;
}

// ============================================================================ time
static int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {   // H. Hinnant's algorithm
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}
bool parseIsoUtc(const char* s, int64_t& epochS) {
  if (!s) return false;
  int y, mo, d, h, mi, se, n = 0;
  if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%n", &y, &mo, &d, &h, &mi, &se, &n) != 6 || n != 19) return false;
  const char* p = s + 19;
  if (*p == '.') { p++; while (*p >= '0' && *p <= '9') p++; }
  if (*p != 'Z' || p[1]) return false;
  if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) return false;
  epochS = daysFromCivil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + se;
  return true;
}
void formatIsoUtc(int64_t t, char out[21]) {
  int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400;
  int64_t sec = t - days * 86400;
  days += 719468;                              // civil from days (inverse of the above)
  const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const unsigned doe = (unsigned)(days - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  const int64_t y = (int64_t)yoe + era * 400 + (m <= 2);
  snprintf(out, 21, "%04d-%02u-%02uT%02d:%02d:%02dZ", (int)y, m, d, (int)(sec / 3600), (int)(sec / 60 % 60),
           (int)(sec % 60));
}

const char* checkUrl(char* url) {
  size_t n = strlen(url);
  while (n && url[n - 1] == '/') url[--n] = 0;
  if (!n) return nullptr;                      // empty = not set
  if (n > 120) return "URL longer than 120 characters";
  const bool https = !strncmp(url, "https://", 8), http = !strncmp(url, "http://", 7);
  if (!https && !http) return "URL must start with https:// (or http:// for a test server)";
  const char* host = url + (https ? 8 : 7);
  if (!*host || *host == '/' || *host == ':') return "URL has no host name";
  for (const char* p = url; *p; p++)
    if ((unsigned char)*p <= ' ' || *p == '"' || *p == '\\' || *p == '<' || *p == '>' || *p == '?' || *p == '#')
      return "URL must not contain spaces, quotes, ? or #";
  return nullptr;
}

}  // namespace serverlink
