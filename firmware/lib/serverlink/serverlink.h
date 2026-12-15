#pragma once
// Data-server link, the parts without hardware or network (plain C++11, also built on the PC by the host check
// and tests/cpp/serverlink_test.cpp):
//   - upload batches as JSON (schema/upload.schema.json), written by hand into one buffer: less heap than a
//     JsonDocument, and the exact bytes are what the relay signature covers;
//   - data-log lines (LOG_CSV_HEADER) parsed back into rows, and RelayWriter, which turns a streamed log into signed
//     relay lines (schema/relay-format.md);
//   - SHA-256 / HMAC-SHA256 (portable, so the board and the PC sign the same way);
//   - the retry policy of the live upload;
//   - ISO 8601 UTC parse / format.
#include <cstddef>
#include <cstdint>
#include <functional>

namespace serverlink {

// One detection window (live) or data-log record (relay). NAN / -1 / "" = null.
struct Row {
  uint32_t boot = 0;           // written only when it differs from the batch's boot (relay rows of earlier boots)
  uint32_t uptimeMs = 0;
  char timeUtc[21] = "";       // "2026-12-13T10:15:00Z"
  char trigger[17] = "";       // boot | change | periodic
  int8_t state = -1, defrost = -1, heater = -1, capHeater = -1, relay = -1;   // heater = main PCB heater
  int64_t heaterOnMs = -1, capHeaterOnMs = -1;   // total on-time since boot
  double thick, cap, counts, resl, temp, chipTemp, capTemp;   // set to NAN by the constructor
  // Live rows only (the data log has no scan): each pull-up range's log10 ohm (10k, 100k, 1M; NAN = at a rail) and
  // the pull-up behind resl (ohm, -1 = none). Written only when set, so relay rows stay as they were.
  double resScan[3];
  int32_t resPullupOhm = -1;
  Row();
};

// The batch fields around the rows.
struct Batch {
  const char* deviceId = "";
  const char* fw = "";
  uint32_t boot = 0, uptimeMs = 0;
  const char* timeUtc = "";    // "" = null (clock not set)
  const char* clock = "none";
  double windowS = 2;
  bool relay = false;          // adds "source":"relay"
  bool status = false;         // adds "status":{"rssi_dbm","free_heap"} (live)
  int rssi = -127;
  uint32_t freeHeap = 0;
  // Heater power while on (W), for energy = on-time x power on the server; < 0 = null (heater not fitted). The
  // firmware's current values: a relay line of an earlier boot gets them too.
  double heaterPowerW = -1, capHeaterPowerW = -1;
};

// Upper bounds of the JSON text, for sizing buffers.
static const size_t HEAD_BYTES_MAX = 448, ROW_BYTES_MAX = 640;
inline size_t batchBytesMax(size_t rows) { return HEAD_BYTES_MAX + rows * ROW_BYTES_MAX; }

// Writes one batch into a caller's buffer: begin(), add() per row, finish().
class BatchWriter {
 public:
  BatchWriter(char* buf, size_t cap) : buf_(buf), cap_(cap) {}
  void begin(const Batch& b);
  bool add(const Row& r);      // false (row left out) when it does not fit
  size_t finish();             // closes the JSON; length, or 0 if the head did not fit
  size_t rows() const { return rows_; }
  size_t length() const { return len_; }
  const char* data() const { return buf_; }

 private:
  void put(const char* s);
  void putf(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
  void putStr(const char* s);  // JSON string, or null for ""
  void putNum(const char* key, double v, const char* fmt);
  void putFlag(const char* key, int8_t v);   // 0 / 1, or null for -1
  void putMs(const char* key, int64_t v);     // integer, or null for < 0
  char* buf_;
  size_t cap_, len_ = 0, rows_ = 0;
  uint32_t boot_ = 0;
  bool over_ = false;
};

// One data-log line (boot,uptime_s,time_utc,trigger,state,state_name,thickness_mm,defrost_request,heater_on,
// cap_delta_pct,cap_counts,res_log10,temp_c[,chip_temp_c[,cap_temp_c[,cap_heater_on,relay_on,heater_on_time_ms,
// cap_heater_on_time_ms]]]). Lines written
// before the later columns existed have fewer columns: those values stay null. false for the header and broken lines.
bool parseLogLine(const char* s, size_t n, Row& r);

const char* triggerName(uint8_t t);   // 0 periodic, 1 change, 2 boot
enum : uint8_t { TRIG_PERIODIC = 0, TRIG_CHANGE = 1, TRIG_BOOT = 2 };

// ---- SHA-256 / HMAC-SHA256
class Sha256 {
 public:
  Sha256();
  void update(const void* data, size_t n);
  void finish(uint8_t out[32]);

 private:
  void block(const uint8_t* p);
  uint32_t h_[8];
  uint8_t buf_[64];
  uint64_t bits_ = 0;
  size_t used_ = 0;
};
void hmacSha256(const uint8_t* key, size_t keyLen, const void* msg, size_t n, uint8_t out[32]);
// Relay signature: hex HMAC-SHA256(key = SHA-256(token) raw, msg). hex gets 64 characters + '\0'.
void relaySignature(const char* token, const char* msg, size_t n, char hex[65]);

// Turns streamed data-log bytes into relay lines "<hex HMAC> <batch-json>\n", oldest first. At most rowsPerLine
// rows per line, never two boots in one line. Rows up to and including `after` are skipped (since=last).
// countOnly: only counts (rows, lines, last), no JSON and no signing (used to send the counts as headers first).
class RelayWriter {
 public:
  using Sink = std::function<void(const char*, size_t)>;
  RelayWriter() {}
  RelayWriter(const RelayWriter&) = delete;
  RelayWriter& operator=(const RelayWriter&) = delete;
  ~RelayWriter();
  bool begin(const Batch& meta, const char* token, size_t rowsPerLine, bool countOnly, Sink sink);   // false: no memory
  void skipUpTo(uint32_t boot, uint32_t uptimeMs) { skip_ = true; skipBoot_ = boot; skipUptime_ = uptimeMs; }
  void feed(const char* data, size_t n);
  void finish();
  uint32_t rows = 0, lines = 0, badLines = 0, lastBoot = 0, lastUptimeMs = 0;

 private:
  void row(const char* s, size_t n);
  void flush();
  Batch meta_;
  const char* token_ = "";
  size_t perLine_ = 60, inLine_ = 0, partLen_ = 0;
  bool countOnly_ = false, skip_ = false, open_ = false;
  uint32_t skipBoot_ = 0, skipUptime_ = 0, lineBoot_ = 0;
  char part_[320];             // a log line split across two chunks
  char* buf_ = nullptr;
  BatchWriter* w_ = nullptr;
  Sink sink_;
};

// ---- retry policy of the live upload
enum class Kind : uint8_t { Ok, Network, Server, Auth, BadRequest, TooLarge, RateLimited, Config };
Kind classify(int httpCode);   // <= 0 network/timeout; 2xx; 400/422; 401/403; 413; 429; 5xx; anything else = Config
const char* kindName(Kind k);
static const uint32_t BACKOFF_MIN_MS = 30000, BACKOFF_MAX_MS = 300000, HOLD_MS = 300000;
static const uint16_t MIN_ROWS = 10;
struct Retry {
  uint32_t backoffMs = 0;      // network / 5xx back-off, doubles up to BACKOFF_MAX_MS; 0 after a success
  uint16_t rows = 100;         // rows per POST; halved on 413, down to MIN_ROWS
};
struct Next {
  uint32_t waitMs = 0;         // wait before the next request (the caller also waits at least the interval)
  bool drop = false;           // drop the batch that was just sent (400, or 413 at MIN_ROWS)
  bool more = false;           // go on with the next batch right away (if rows are waiting)
};
Next next(Retry& r, Kind k);

// ---- time
bool parseIsoUtc(const char* s, int64_t& epochS);    // "2026-12-13T10:15:00Z" (fraction allowed) -> s since 1970
void formatIsoUtc(int64_t epochS, char out[21]);     // -> "2026-12-13T10:15:00Z"

// Base URL check for the settings: http(s)://host[/path], no spaces/quotes, at most 120 characters. A trailing
// slash is removed in place. Returns an error text or nullptr.
const char* checkUrl(char* url);

}  // namespace serverlink
