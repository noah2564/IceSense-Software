#pragma once
// Raw capture, format 1 (schema/rawcapture-format.md): the single, un-averaged sensor samples in blocks of
// difference-coded records. Plain C++11 without Arduino headers: the board, the host check and the PC unit test
// (tests/cpp/test_rawcapture.cpp) build the same code.
//   - record framing: type, version, length, payload, CRC-32 (IEEE, as zlib.crc32 / PHP crc32());
//   - BlockEncoder: one block record per RAW_BLOCK_SAMPLES samples, sample 0 full (keyframe), the rest as zigzag
//     LEB128 differences to the previous sample;
//   - readers for files and upload bodies (readRecord, parseBlockHead, decodeBlock).
// The session record's JSON is written by the caller (main.cpp); sessionRecord() only frames it.
#include <cstddef>
#include <cstdint>

namespace rawcapture {

static const uint8_t FORMAT = 1;
static const uint8_t REC_VERSION = 1;
static const uint8_t TYPE_SESSION = 0x53;   // 'S'
static const uint8_t TYPE_BLOCK = 0x42;     // 'B'
static const size_t REC_HEAD_BYTES = 4;     // type, version, u16 length
static const size_t REC_OVERHEAD = 8;       // head + CRC-32
static const size_t BLOCK_HEAD_BYTES = 28;  // session, seq, boot, uptime_ms, utc_ms, period_ms, n
static const size_t KEYFRAME_BYTES = 13;    // flags, u32 cap, 4 x i16
static const size_t DELTA_MAX_BYTES = 18;   // flags + cap (5 bytes) + 4 x 3 bytes
static const size_t SESSION_JSON_MAX = 4096;

// Biggest block record of `samples` samples (all differences at their widest).
constexpr size_t blockRecordMax(size_t samples) {
  return REC_OVERHEAD + BLOCK_HEAD_BYTES + KEYFRAME_BYTES + (samples ? samples - 1 : 0) * DELTA_MAX_BYTES;
}

// Sample flags. A value whose *_OK bit is clear is not valid (decoders print it empty).
enum : uint8_t {
  F_CAP_OK = 0x01, F_CAP_AMP = 0x02, F_RES0_OK = 0x04, F_RES1_OK = 0x08,
  F_T0_OK = 0x10, F_T1_OK = 0x20, F_HEATER = 0x40, F_RES_SAT = 0x80,
};

// One sample: FDC2214 code, MCP3426 codes (front, back), LM75A temperatures in 1/256 C (main PCB, sensor board).
struct Sample {
  uint8_t flags;
  uint32_t cap;
  int16_t res0, res1, t0, t1;
};

struct BlockHead {
  uint32_t session, seq, boot, uptimeMs;
  uint64_t utcMs;      // 0 = board clock not set
  uint16_t periodMs, n;
};

// Temperature in C -> 1/256 C, rounded, clamped to int16.
int16_t tempQ8(double c);

// CRC-32 (IEEE 802.3, reflected, as zlib.crc32). Pass the previous result to continue over more data.
uint32_t crc32(const void* data, size_t n, uint32_t crc = 0);

// Writes one record (header, payload, CRC) to out. Returns its length, 0 if it does not fit or len > 65535.
size_t frame(uint8_t type, const void* payload, size_t len, uint8_t* out, size_t cap);
inline size_t sessionRecord(const char* json, size_t len, uint8_t* out, size_t cap) {
  return len <= SESSION_JSON_MAX ? frame(TYPE_SESSION, json, len, out, cap) : 0;
}

// Builds one block record in a caller's buffer (blockRecordMax(maxSamples) bytes):
// begin(head), add() per sample until full(), finish(). Invalid values (ok flag clear) are stored as the previous
// sample's value (0 in the keyframe), so they cost one byte.
class BlockEncoder {
 public:
  BlockEncoder(uint8_t* buf, size_t cap, uint16_t maxSamples) : buf_(buf), cap_(cap), max_(maxSamples) {}
  void begin(const BlockHead& h);   // h.n is ignored
  bool add(const Sample& s);        // false when the block is full (sample not added)
  size_t finish();                  // record length (0 if no sample); the record is at data(). Closes the block
  void reset() { open_ = false; n_ = 0; }   // drop the block being filled
  uint16_t count() const { return n_; }
  bool full() const { return n_ >= max_; }
  bool open() const { return open_; }
  const BlockHead& head() const { return h_; }
  const uint8_t* data() const { return buf_; }

 private:
  uint8_t* buf_;
  size_t cap_, len_ = 0;
  uint16_t max_, n_ = 0;
  bool open_ = false;
  BlockHead h_ = BlockHead();
  Sample prev_ = Sample();
};

// ---- readers
// Total size of the record whose 4 header bytes are at `head` (no CRC check): for walking a file.
inline size_t recordSize(const uint8_t* head) { return REC_OVERHEAD + (size_t)(head[2] | (head[3] << 8)); }
// Checks the record at p (n bytes available). Returns its total size and sets type / version / payload / len, or 0
// when it is truncated or its CRC is wrong (a reader stops there).
size_t readRecord(const uint8_t* p, size_t n, uint8_t& type, uint8_t& version, const uint8_t*& payload, uint16_t& len);
bool parseBlockHead(const uint8_t* payload, size_t len, BlockHead& h);
// All samples of a block payload. False if it is malformed (n is 0 or above maxOut, a varint runs past the end,
// a value leaves its type's range, or bytes are left over).
bool decodeBlock(const uint8_t* payload, size_t len, BlockHead& h, Sample* out, size_t maxOut);

}  // namespace rawcapture
