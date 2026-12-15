// Host stand-in for the Arduino-ESP32 FS layer: an in-memory filesystem with the subset of the
// fs::FS / fs::File API the firmware uses (files keep their content for the life of the process, so a
// "reboot" in a test is simply a new begin() on the same FS object).
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "Arduino.h"

#define FILE_READ "r"
#define FILE_WRITE "w"
#define FILE_APPEND "a"

namespace fs {
class FS;

class File {
 public:
  File() {}
  File(FS* fs, const std::string& path, bool dir, const std::string& mode, std::vector<std::string> children = {})
      : fs_(fs), path_(path), dir_(dir), mode_(mode), children_(std::move(children)) {
    size_t s = path_.rfind('/');
    name_ = s == std::string::npos ? path_ : path_.substr(s + 1);
  }
  explicit operator bool() const { return fs_ != nullptr; }
  bool isDirectory() const { return dir_; }
  const char* name() const { return name_.c_str(); }   // basename, like arduino-esp32 2.x
  const char* path() const { return path_.c_str(); }
  size_t size() const;
  size_t write(const uint8_t* b, size_t n);
  size_t write(uint8_t c) { return write(&c, 1); }
  size_t print(const char* s) { return write((const uint8_t*)s, strlen(s)); }
  size_t read(uint8_t* b, size_t n);
  int read() { uint8_t c; return read(&c, 1) == 1 ? c : -1; }
  int available() { return (int)(size() - pos_); }
  bool seek(uint32_t pos) { if (!fs_ || dir_ || pos > size()) return false; pos_ = pos; return true; }
  size_t position() const { return pos_; }
  File openNextFile(const char* = FILE_READ);
  void close() { fs_ = nullptr; }
  std::string stubReadAll();   // host helper (WebServer::streamFile)

 private:
  FS* fs_ = nullptr;
  std::string path_, name_;
  bool dir_ = false;
  std::string mode_;
  size_t pos_ = 0;
  std::vector<std::string> children_;
  size_t next_ = 0;
};

class FS {
 public:
  std::map<std::string, std::string> files;
  std::set<std::string> dirs{"/"};
  size_t capacity = 4u << 20;       // reported by totalBytes()
  bool failWrites = false;           // tests: simulate a full or broken flash

  File open(const char* path, const char* mode = FILE_READ, bool = false) {
    std::string p(path);
    if (dirs.count(p)) {
      std::vector<std::string> kids;
      std::string prefix = p == "/" ? "/" : p + "/";
      for (auto& kv : files)
        if (kv.first.rfind(prefix, 0) == 0 && kv.first.find('/', prefix.size()) == std::string::npos) kids.push_back(kv.first);
      return File(this, p, true, mode, kids);
    }
    std::string m(mode);
    if (m == "r" && !files.count(p)) return File();
    if (!parentExists(p)) return File();
    if (m == "w") files[p] = "";
    else if (m == "a" && !files.count(p)) files[p] = "";
    return File(this, p, false, m);
  }
  File open(const String& path, const char* mode = FILE_READ) { return open(path.c_str(), mode); }
  bool exists(const char* path) { return files.count(path) || dirs.count(path); }
  bool exists(const String& path) { return exists(path.c_str()); }
  bool remove(const char* path) { return files.erase(path) == 1; }
  bool rename(const char* from, const char* to) {
    auto it = files.find(from);
    if (it == files.end() || files.count(to)) return false;
    files[to] = it->second;
    files.erase(it);
    return true;
  }
  bool mkdir(const char* path) { if (exists(path) || !parentExists(path)) return false; dirs.insert(path); return true; }
  size_t usedBytes() const {
    size_t u = 0;
    for (auto& kv : files) u += kv.second.size() + 64;   // rough per-file metadata overhead
    return u;
  }
  size_t totalBytes() const { return capacity; }

 private:
  bool parentExists(const std::string& p) const {
    size_t s = p.rfind('/');
    return s != std::string::npos && dirs.count(s == 0 ? "/" : p.substr(0, s));
  }
};

inline size_t File::size() const {
  if (!fs_ || dir_) return 0;
  auto it = fs_->files.find(path_);
  return it == fs_->files.end() ? 0 : it->second.size();
}
inline size_t File::write(const uint8_t* b, size_t n) {
  if (!fs_ || dir_ || mode_ == "r" || fs_->failWrites) return 0;
  if (fs_->usedBytes() + n > fs_->capacity) n = fs_->capacity > fs_->usedBytes() ? fs_->capacity - fs_->usedBytes() : 0;
  fs_->files[path_].append((const char*)b, n);
  return n;
}
inline size_t File::read(uint8_t* b, size_t n) {
  if (!fs_ || dir_) return 0;
  const std::string& d = fs_->files[path_];
  if (pos_ >= d.size()) return 0;
  n = std::min(n, d.size() - pos_);
  memcpy(b, d.data() + pos_, n);
  pos_ += n;
  return n;
}
inline File File::openNextFile(const char* mode) {
  if (!fs_ || !dir_) return File();
  while (next_ < children_.size()) {
    const std::string& p = children_[next_++];
    if (fs_->files.count(p)) return File(fs_, p, false, mode);
  }
  return File();
}
inline std::string File::stubReadAll() {
  std::string out;
  uint8_t buf[256];
  size_t n;
  while ((n = read(buf, sizeof buf)) > 0) out.append((const char*)buf, n);
  return out;
}
}  // namespace fs

using fs::File;
using fs::FS;
