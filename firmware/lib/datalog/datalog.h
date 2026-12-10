#pragma once
// On-device data log: CSV lines appended to segment files in one LittleFS directory, kept across
// power cycles, trimmed to a retention period and to the free flash space.
//
//   <dir>/00000012.csv        open (newest) segment, lines are appended here
//   <dir>/00000011-0512.csv   closed segment holding 512 lines (count in the name, so boot needs
//                             to count lines only in the open segment)
//
// Retention is counted in records: retention_h * 3600 / interval_s. Without a battery-backed clock
// the device cannot know how long it was switched off, so power-off time does not count against
// retention. Only whole closed segments are deleted, so slightly more than the retention is kept
// (at most one segment, sized to about 1/8 of the retention).
// Not thread-safe: call everything from one task (the main loop).
#include <FS.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

class DataLog {
 public:
  struct Config {
    bool enabled;
    uint32_t intervalS;
    uint32_t retentionH;
  };
  using FreeBytesFn = std::function<size_t()>;
  using SinkFn = std::function<void(const char*, size_t)>;

  // reserveBytes: flash kept free for the web pages and LittleFS itself; when free space drops
  // below it, the oldest segments are deleted even before the retention period is reached.
  DataLog(fs::FS& fs, const char* dir, size_t reserveBytes, FreeBytesFn freeBytes)
      : fs_(fs), dir_(dir), reserve_(reserveBytes), freeBytes_(freeBytes) {}

  bool begin(const Config& cfg);          // scans existing segments; false if the directory fails
  void setConfig(const Config& cfg);      // applies the new retention immediately
  const Config& config() const { return cfg_; }

  bool periodicDue(uint32_t nowMs) const;  // true when a periodic record is due
  void markPeriodic(uint32_t nowMs) { lastPeriodicMs_ = nowMs; havePeriodic_ = true; }
  bool append(const char* line);         // one complete line incl. '\n'; trims afterwards
  void clear();
  void stream(const SinkFn& sink);        // all lines, oldest first

  uint32_t records() const { return records_; }
  uint32_t segments() const { return (uint32_t)segs_.size(); }
  uint64_t bytes() const { return bytes_; }
  uint32_t writeErrors() const { return writeErrors_; }
  uint32_t maxRecords() const;            // retention expressed in records
  uint32_t capacityRecords() const;       // estimate of what fits into the free flash on top of the log

  static constexpr uint32_t kMinIntervalS = 2, kMaxIntervalS = 3600;
  static constexpr uint32_t kMinRetentionH = 1, kMaxRetentionH = 24 * 366;
  static bool validConfig(const Config& c) {
    return c.intervalS >= kMinIntervalS && c.intervalS <= kMaxIntervalS &&
           c.retentionH >= kMinRetentionH && c.retentionH <= kMaxRetentionH;
  }

 private:
  struct Seg { uint32_t index; uint32_t lines; uint32_t bytes; bool closed; bool closedName; };
  void segPath(char* out, size_t n, const Seg& s) const;
  uint32_t targetSegLines() const;
  void openNewSegment();
  bool renameClosed(Seg& s);
  void rollOver();
  void trim();
  bool dropOldest();

  fs::FS& fs_;
  const char* dir_;
  size_t reserve_;
  FreeBytesFn freeBytes_;
  Config cfg_{true, 60, 168};
  std::vector<Seg> segs_;                 // oldest first; only the last one can be open
  uint32_t nextIndex_ = 1;
  uint32_t openTarget_ = 512;             // line limit of the open segment, fixed when it is opened
  uint32_t records_ = 0, writeErrors_ = 0;
  uint64_t bytes_ = 0;
  uint32_t lastPeriodicMs_ = 0;
  bool havePeriodic_ = false;
  bool needNewline_ = false;              // open segment ends in a fragment of a short write
};
