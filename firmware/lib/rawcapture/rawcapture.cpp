#include "rawcapture.h"

#include <cmath>
#include <cstring>

namespace rawcapture {

int16_t tempQ8(double c) {
  if (!(c == c)) return 0;   // NAN
  const double v = std::floor(c * 256.0 + 0.5);
  return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

uint32_t crc32(const void* data, size_t n, uint32_t crc) {
  // Nibble table: 64 bytes of constants instead of 1 kB, fast enough for ~1 kB records.
  static const uint32_t T[16] = {0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4,
                                 0x4db26158, 0x5005713c, 0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
                                 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};
  const uint8_t* p = (const uint8_t*)data;
  crc = ~crc;
  for (size_t i = 0; i < n; i++) {
    crc ^= p[i];
    crc = (crc >> 4) ^ T[crc & 15];
    crc = (crc >> 4) ^ T[crc & 15];
  }
  return ~crc;
}

static void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t* p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint32_t get16(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t get32(const uint8_t* p) { return get16(p) | (get16(p + 2) << 16); }
static uint64_t get64(const uint8_t* p) { return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32); }

static void finishRecord(uint8_t* out, uint8_t type, size_t len) {   // payload already at out + 4
  out[0] = type; out[1] = REC_VERSION; put16(out + 2, (uint32_t)len);
  put32(out + REC_HEAD_BYTES + len, crc32(out, REC_HEAD_BYTES + len));
}

size_t frame(uint8_t type, const void* payload, size_t len, uint8_t* out, size_t cap) {
  if (len > 0xFFFF || cap < len + REC_OVERHEAD) return 0;
  memmove(out + REC_HEAD_BYTES, payload, len);
  finishRecord(out, type, len);
  return len + REC_OVERHEAD;
}

// ---- encoder
static size_t putVarint(uint8_t* p, int64_t d) {
  uint64_t u = d >= 0 ? (uint64_t)d << 1 : (((uint64_t)(-(d + 1))) << 1) | 1;   // zigzag without overflow
  size_t k = 0;
  do {
    uint8_t b = (uint8_t)(u & 0x7F);
    u >>= 7;
    p[k++] = u ? (uint8_t)(b | 0x80) : b;
  } while (u);
  return k;
}

void BlockEncoder::begin(const BlockHead& h) {
  h_ = h; h_.n = 0;
  n_ = 0;
  len_ = REC_HEAD_BYTES + BLOCK_HEAD_BYTES;
  open_ = cap_ >= blockRecordMax(max_) && max_ > 0;
}

bool BlockEncoder::add(const Sample& in) {
  if (!open_ || full()) return false;
  // Invalid values repeat the previous stored value (0 in the keyframe).
  Sample s = in;
  const Sample base = n_ ? prev_ : Sample();
  if (!(s.flags & F_CAP_OK)) s.cap = base.cap;
  if (!(s.flags & F_RES0_OK)) s.res0 = base.res0;
  if (!(s.flags & F_RES1_OK)) s.res1 = base.res1;
  if (!(s.flags & F_T0_OK)) s.t0 = base.t0;
  if (!(s.flags & F_T1_OK)) s.t1 = base.t1;
  uint8_t* p = buf_ + len_;
  *p++ = s.flags;
  if (!n_) {
    put32(p, s.cap); put16(p + 4, (uint16_t)s.res0); put16(p + 6, (uint16_t)s.res1);
    put16(p + 8, (uint16_t)s.t0); put16(p + 10, (uint16_t)s.t1);
    p += 12;
  } else {
    p += putVarint(p, (int64_t)s.cap - (int64_t)prev_.cap);
    p += putVarint(p, (int64_t)s.res0 - prev_.res0);
    p += putVarint(p, (int64_t)s.res1 - prev_.res1);
    p += putVarint(p, (int64_t)s.t0 - prev_.t0);
    p += putVarint(p, (int64_t)s.t1 - prev_.t1);
  }
  len_ = (size_t)(p - buf_);
  prev_ = s;
  n_++;
  return true;
}

size_t BlockEncoder::finish() {
  if (!open_) return 0;
  open_ = false;
  if (!n_) return 0;
  h_.n = n_;
  uint8_t* q = buf_ + REC_HEAD_BYTES;
  put32(q, h_.session); put32(q + 4, h_.seq); put32(q + 8, h_.boot); put32(q + 12, h_.uptimeMs);
  put64(q + 16, h_.utcMs); put16(q + 24, h_.periodMs); put16(q + 26, h_.n);
  const size_t payload = len_ - REC_HEAD_BYTES;
  finishRecord(buf_, TYPE_BLOCK, payload);
  return len_ + 4;
}

// ---- readers
size_t readRecord(const uint8_t* p, size_t n, uint8_t& type, uint8_t& version, const uint8_t*& payload, uint16_t& len) {
  if (n < REC_OVERHEAD) return 0;
  const size_t total = recordSize(p);
  if (n < total) return 0;
  const uint16_t l = (uint16_t)get16(p + 2);
  if (crc32(p, REC_HEAD_BYTES + l) != get32(p + REC_HEAD_BYTES + l)) return 0;
  type = p[0]; version = p[1]; payload = p + REC_HEAD_BYTES; len = l;
  return total;
}

bool parseBlockHead(const uint8_t* q, size_t len, BlockHead& h) {
  if (len < BLOCK_HEAD_BYTES) return false;
  h.session = get32(q); h.seq = get32(q + 4); h.boot = get32(q + 8); h.uptimeMs = get32(q + 12);
  h.utcMs = get64(q + 16); h.periodMs = (uint16_t)get16(q + 24); h.n = (uint16_t)get16(q + 26);
  return true;
}

static bool getVarint(const uint8_t*& p, const uint8_t* end, int64_t& d) {
  uint64_t u = 0;
  for (int shift = 0; shift < 64; shift += 7) {
    if (p >= end) return false;
    const uint8_t b = *p++;
    u |= (uint64_t)(b & 0x7F) << shift;
    if (!(b & 0x80)) {
      d = (u & 1) ? -(int64_t)(u >> 1) - 1 : (int64_t)(u >> 1);
      return true;
    }
  }
  return false;
}
static bool add16(int16_t& v, int64_t d) {
  const int64_t r = (int64_t)v + d;
  if (r < -32768 || r > 32767) return false;
  v = (int16_t)r;
  return true;
}

bool decodeBlock(const uint8_t* q, size_t len, BlockHead& h, Sample* out, size_t maxOut) {
  if (!parseBlockHead(q, len, h) || h.n == 0 || h.n > maxOut) return false;
  const uint8_t* p = q + BLOCK_HEAD_BYTES;
  const uint8_t* end = q + len;
  if ((size_t)(end - p) < KEYFRAME_BYTES) return false;
  Sample s;
  s.flags = p[0]; s.cap = get32(p + 1);
  s.res0 = (int16_t)get16(p + 5); s.res1 = (int16_t)get16(p + 7);
  s.t0 = (int16_t)get16(p + 9); s.t1 = (int16_t)get16(p + 11);
  p += KEYFRAME_BYTES;
  out[0] = s;
  for (uint16_t i = 1; i < h.n; i++) {
    if (p >= end) return false;
    s.flags = *p++;
    int64_t d;
    if (!getVarint(p, end, d)) return false;
    const int64_t cap = (int64_t)s.cap + d;
    if (cap < 0 || cap > 0xFFFFFFFFLL) return false;
    s.cap = (uint32_t)cap;
    if (!getVarint(p, end, d) || !add16(s.res0, d)) return false;
    if (!getVarint(p, end, d) || !add16(s.res1, d)) return false;
    if (!getVarint(p, end, d) || !add16(s.t0, d)) return false;
    if (!getVarint(p, end, d) || !add16(s.t1, d)) return false;
    out[i] = s;
  }
  return p == end;
}

}  // namespace rawcapture
