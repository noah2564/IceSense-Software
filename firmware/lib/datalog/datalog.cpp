#include "datalog.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
// Parses "00000012.csv" (open) or "00000011-0512.csv" (closed). Accepts a leading path.
bool parseName(const char* name, uint32_t& index, uint32_t& lines, bool& closed) {
  const char* base = strrchr(name, '/');
  base = base ? base + 1 : name;
  unsigned long idx = 0, cnt = 0;
  int used = 0;
  if (sscanf(base, "%8lu-%6lu.csv%n", &idx, &cnt, &used) == 2 && used > 0 && base[used] == '\0') {
    index = (uint32_t)idx; lines = (uint32_t)cnt; closed = true;
    return index > 0;
  }
  used = 0;
  if (sscanf(base, "%8lu.csv%n", &idx, &used) == 1 && used > 0 && base[used] == '\0') {
    index = (uint32_t)idx; lines = 0; closed = false;
    return index > 0;
  }
  return false;
}
}  // namespace

void DataLog::segPath(char* out, size_t n, const Seg& s) const {
  if (s.closedName) snprintf(out, n, "%s/%08lu-%04lu.csv", dir_, (unsigned long)s.index, (unsigned long)s.lines);
  else snprintf(out, n, "%s/%08lu.csv", dir_, (unsigned long)s.index);
}

bool DataLog::begin(const Config& cfg) {
  cfg_ = cfg;
  segs_.clear();
  records_ = 0;
  bytes_ = 0;
  needNewline_ = false;                  // the scan below repairs a missing trailing '\n'
  if (!fs_.exists(dir_) && !fs_.mkdir(dir_)) return false;
  File d = fs_.open(dir_);
  if (!d || !d.isDirectory()) return false;
  for (File f = d.openNextFile(); f; f = d.openNextFile()) {
    Seg s{};
    if (f.isDirectory() || !parseName(f.name(), s.index, s.lines, s.closed)) { f.close(); continue; }
    s.closedName = s.closed;
    s.bytes = (uint32_t)f.size();
    f.close();
    segs_.push_back(s);
  }
  d.close();
  std::sort(segs_.begin(), segs_.end(), [](const Seg& a, const Seg& b) { return a.index < b.index; });

  // Count lines of segments that were never closed (normally only the newest). A line cut off by a
  // power loss is terminated so the next record starts on a line of its own.
  char p[48];
  for (size_t i = 0; i < segs_.size(); i++) {
    Seg& s = segs_[i];
    if (s.closed) continue;
    segPath(p, sizeof p, s);
    File f = fs_.open(p, "r");
    uint8_t buf[256];
    uint8_t lastByte = '\n';
    size_t n;
    while (f && (n = f.read(buf, sizeof buf)) > 0) {
      for (size_t k = 0; k < n; k++) if (buf[k] == '\n') s.lines++;
      lastByte = buf[n - 1];
    }
    if (f) f.close();
    if (lastByte != '\n') {
      File a = fs_.open(p, "a");
      if (a && a.write((const uint8_t*)"\n", 1) == 1) { s.lines++; s.bytes++; }
      if (a) a.close();
    }
    if (i + 1 < segs_.size()) {          // an older open segment: close it now
      renameClosed(s);
      s.closed = true;
    }
  }
  for (const Seg& s : segs_) { records_ += s.lines; bytes_ += s.bytes; }
  nextIndex_ = segs_.empty() ? 1 : segs_.back().index + 1;
  openTarget_ = targetSegLines();
  trim();
  return true;
}

void DataLog::setConfig(const Config& cfg) {
  cfg_ = cfg;
  trim();
}

uint32_t DataLog::maxRecords() const {
  const uint64_t r = (uint64_t)cfg_.retentionH * 3600ULL / (cfg_.intervalS ? cfg_.intervalS : 1);
  return r < 1 ? 1 : (r > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)r);
}

uint32_t DataLog::targetSegLines() const {
  const uint32_t t = maxRecords() / 8;
  return t < 16 ? 16 : (t > 512 ? 512 : t);
}

uint32_t DataLog::capacityRecords() const {
  const size_t avg = records_ ? (size_t)(bytes_ / records_) + 1 : 96;
  const size_t freeB = freeBytes_ ? freeBytes_() : 0;
  const size_t usable = freeB > reserve_ ? freeB - reserve_ : 0;
  return records_ + (uint32_t)(usable / avg);
}

bool DataLog::periodicDue(uint32_t nowMs) const {
  return cfg_.enabled && (!havePeriodic_ || (uint32_t)(nowMs - lastPeriodicMs_) >= cfg_.intervalS * 1000UL);
}

void DataLog::openNewSegment() {
  segs_.push_back(Seg{nextIndex_++, 0, 0, false, false});
  openTarget_ = targetSegLines();
}

// Renames an open-named segment to its closed name (line count in the name); false if that failed.
bool DataLog::renameClosed(Seg& s) {
  char from[48], to[48];
  segPath(from, sizeof from, s);
  Seg closedSeg = s;
  closedSeg.closedName = true;
  segPath(to, sizeof to, closedSeg);
  if (!fs_.rename(from, to)) return false;
  s.closedName = true;
  return true;
}

void DataLog::rollOver() {
  Seg& s = segs_.back();
  if (!renameClosed(s)) writeErrors_++;   // begin() repairs it later
  s.closed = true;
}

bool DataLog::append(const char* line) {
  const size_t len = strlen(line);
  if (!len) return false;
  // A short write (flash full) leaves a fragment without '\n' at the end of the open segment. The
  // next append terminates it first (before a roll-over could close the segment), so a later record
  // never joins it. Like begin()'s power-loss repair, the terminated fragment then counts as one
  // line; until then it is in bytes_ but not in records_, matching the '\n' count of stream().
  if (needNewline_ && !segs_.empty() && !segs_.back().closed) {
    Seg& s = segs_.back();
    char p[48];
    segPath(p, sizeof p, s);
    File f = fs_.open(p, "a");
    const bool ok = f && f.write((const uint8_t*)"\n", 1) == 1;
    if (f) f.close();
    if (!ok) { writeErrors_++; return false; }
    s.lines++; s.bytes++; records_++; bytes_++;
    needNewline_ = false;
  }
  if (segs_.empty() || segs_.back().closed) openNewSegment();
  else if (segs_.back().lines >= openTarget_) { rollOver(); openNewSegment(); }
  Seg& s = segs_.back();
  char p[48];
  segPath(p, sizeof p, s);
  File f = fs_.open(p, "a");
  if (!f) { writeErrors_++; return false; }
  const size_t n = f.write((const uint8_t*)line, len);
  f.close();
  s.bytes += (uint32_t)n;
  bytes_ += n;
  if (n != len) {
    if (n) needNewline_ = true;
    writeErrors_++;
    trim();
    return false;
  }
  s.lines++;
  records_++;
  trim();
  return true;
}

bool DataLog::dropOldest() {
  if (segs_.empty()) return false;
  const Seg s = segs_.front();
  char p[48];
  segPath(p, sizeof p, s);
  if (fs_.exists(p) && !fs_.remove(p)) { writeErrors_++; return false; }
  records_ -= s.lines;
  bytes_ -= s.bytes;
  segs_.erase(segs_.begin());
  return true;
}

void DataLog::trim() {
  const uint32_t maxRec = maxRecords();
  while (segs_.size() > 1 && records_ - segs_.front().lines >= maxRec)
    if (!dropOldest()) return;
  while (segs_.size() > 1 && freeBytes_ && freeBytes_() < reserve_)
    if (!dropOldest()) return;
}

void DataLog::clear() {
  while (!segs_.empty())
    if (!dropOldest()) { segs_.clear(); break; }
  records_ = 0;
  bytes_ = 0;
  havePeriodic_ = false;
  needNewline_ = false;
}

void DataLog::stream(const SinkFn& sink) {
  char p[48];
  char buf[1024];
  for (const Seg& s : segs_) {
    segPath(p, sizeof p, s);
    File f = fs_.open(p, "r");
    if (!f) continue;
    size_t n;
    while ((n = f.read((uint8_t*)buf, sizeof buf)) > 0) sink(buf, n);
    f.close();
  }
}
