#pragma once
#include <cstring>
#include <map>
#include "Arduino.h"
class Preferences {
  std::map<std::string, double> m_;
  std::map<std::string, std::string> str_;
 public:
  bool begin(const char*, bool) { return true; }
  uint32_t getUInt(const char* k, uint32_t d) { return m_.count(k) ? (uint32_t)m_[k] : d; }
  float getFloat(const char* k, float d) { return m_.count(k) ? (float)m_[k] : d; }
  uint64_t getULong64(const char* k, uint64_t d) { return m_.count(k) ? (uint64_t)m_[k] : d; }
  String getString(const char* k, String d = String()) { return str_.count(k) ? String(str_[k]) : d; }
  size_t putString(const char* k, const char* v) { str_[k] = v; return strlen(v); }
  bool isKey(const char* k) { return m_.count(k) || str_.count(k); }
  bool remove(const char* k) { return (m_.erase(k) + str_.erase(k)) > 0; }
  void putUInt(const char* k, uint32_t v) { m_[k] = v; }
  void putFloat(const char* k, float v) { m_[k] = v; }
  void putULong64(const char* k, uint64_t v) { m_[k] = (double)v; }
};
