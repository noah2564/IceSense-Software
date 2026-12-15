// Minimal host-side stand-in for the Arduino-ESP32 core, only for compile/behaviour checks.
#pragma once
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <algorithm>
#include <vector>
#include <sys/time.h>
// Never touch the PC's clock: the firmware's settimeofday() lands here (sys/time.h is already included,
// so main.cpp's own #include <sys/time.h> does not undo the rename).
extern int64_t g_set_time_ms;   // last value set by the firmware, -1 = never
inline int host_settimeofday(const struct timeval* tv, const void*) {
  g_set_time_ms = (int64_t)tv->tv_sec * 1000 + tv->tv_usec / 1000;
  return 0;
}
#define settimeofday host_settimeofday
typedef uint8_t byte;
#define HIGH 1
#define LOW 0
#define OUTPUT 1
#define INPUT 0
#define WL_CONNECTED 3

class String {
 public:
  std::string s;
  String() {}
  String(const char* c) : s(c ? c : "") {}
  String(const std::string& x) : s(x) {}
  explicit String(int v) : s(std::to_string(v)) {}
  explicit String(unsigned v) : s(std::to_string(v)) {}
  explicit String(long v) : s(std::to_string(v)) {}
  explicit String(unsigned long v) : s(std::to_string(v)) {}
  explicit String(unsigned long long v) : s(std::to_string(v)) {}
  int indexOf(const char* p) const { size_t i = s.find(p); return i == std::string::npos ? -1 : (int)i; }
  String substring(unsigned from, unsigned to) const {
    if (from > s.size()) return String();
    if (to > s.size()) to = (unsigned)s.size();
    return to > from ? String(s.substr(from, to - from)) : String();
  }
  String substring(unsigned from) const { return substring(from, (unsigned)s.size()); }
  size_t length() const { return s.size(); }
  const char* c_str() const { return s.c_str(); }
  bool startsWith(const char* p) const { return s.rfind(p, 0) == 0; }
  bool concat(const char* p) { s += p; return true; }
  bool concat(const char* p, unsigned n) { s.append(p, n); return true; }
  String& operator=(const char* c) { s = c ? c : ""; return *this; }
  String operator+(const char* o) const { return String(s + o); }
  String operator+(const String& o) const { return String(s + o.s); }
  String& operator+=(const char* c) { s += c; return *this; }
  String& operator+=(const String& o) { s += o.s; return *this; }
  bool operator==(const char* o) const { return s == o; }
};

struct SerialStub {
  void begin(int) {}
  void println(const char* t) { fprintf(stderr, "[serial] %s\n", t); }
  void printf(const char* f, ...) { va_list a; va_start(a, f); fprintf(stderr, "[serial] "); vfprintf(stderr, f, a); va_end(a); }
  size_t write(const uint8_t* b, size_t n) { return fwrite(b, 1, n, stderr); }
};
extern SerialStub Serial;

// ---- fake clock, driven by the harness (sensors: Wire.h)
extern uint32_t g_millis;
inline uint32_t millis() { return g_millis; }
inline void delay(uint32_t ms) { g_millis += ms; }
// GPIOs: mode and level per pin, and how often each was written (heater / relay outputs, host check).
struct PinStub { int mode = -1, level = -1, levelAtOutput = -1; uint32_t writes = 0; };   // levelAtOutput: level when made an OUTPUT (-1 = never written = LOW on the chip)
extern PinStub g_pins[49];
// Last level written per GPIO (the resistive board's range pins) and a fake ADC the harness provides.
inline int g_pin_level[64] = {};
inline void pinMode(int pin, int mode) {
  if (pin >= 0 && pin < 49) { if (mode == OUTPUT && g_pins[pin].mode != OUTPUT) g_pins[pin].levelAtOutput = g_pins[pin].level; g_pins[pin].mode = mode; }
  else g_pins[48].writes += 1000;
}
inline void digitalWrite(int pin, int v) {
  if (pin >= 0 && pin < 64) g_pin_level[pin] = v;
  if (pin >= 0 && pin < 49) { g_pins[pin].level = v; g_pins[pin].writes++; } else g_pins[48].writes += 1000;   // bad pin
}
#define ADC_11db 3
inline void analogSetPinAttenuation(int, int) {}
inline uint32_t (*g_analog_mv)(int pin) = nullptr;
inline uint32_t analogReadMilliVolts(int pin) { return g_analog_mv ? g_analog_mv(pin) : 0; }
inline float temperatureRead() { return 41.25f; }   // ESP32 on-die sensor
// Status LED (core esp32-hal-rgb-led.h): every colour the firmware writes, with the time, for the host check.
struct LedWrite { uint32_t ms; uint8_t r, g, b; };
extern std::vector<LedWrite> g_led;
inline void neopixelWrite(uint8_t, uint8_t r, uint8_t g, uint8_t b) { g_led.push_back({g_millis, r, g, b}); }

struct EspStub {
  String getChipModel() { return String("ESP32-S3"); }
  const char* getSdkVersion() { return "v5.1.4-host-stub"; }
  uint32_t freeHeap = 180000;                   // the harness lowers it to test the low-heap restart
  uint32_t getFreeHeap() { return freeHeap; }
  uint32_t getMinFreeHeap() { return 150000; }
  uint32_t getMaxAllocHeap() { return freeHeap > 70000 ? freeHeap - 70000 : 0; }   // largest free block
  uint32_t getCpuFreqMHz() { return 240; }
  uint64_t getEfuseMac() { return 0xa4cf12345678ULL; }
  void restart() { fprintf(stderr, "[esp] restart requested\n"); }
};
extern EspStub ESP;
inline void configTime(long, int, const char*, const char* = nullptr) {}
