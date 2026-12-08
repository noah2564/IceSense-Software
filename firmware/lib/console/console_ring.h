// Byte ring that keeps the most recent serial-console output for the web page.
//
// Positions are absolute byte counts since the ring was last cleared, so a reader asks for "everything from
// position N" and learns from start() whether the writer has already overwritten part of it. The struct has no
// constructor on purpose: the firmware places it in .noinit RAM so a software reset, watchdog or panic keeps the
// previous run's last lines; valid() tells a surviving ring from power-on garbage.
// Not thread-safe by itself: the firmware wraps every call in a spinlock.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace con {

template <size_t N>
struct Ring {
  static_assert(N && (N & (N - 1)) == 0, "size must be a power of two");
  static constexpr uint32_t kMagic = 0x1CE5C0DEu;

  uint32_t magic, check;
  uint32_t total;   // bytes ever written since clear()
  uint32_t saved;   // bytes already copied to flash (console saving), <= total
  char buf[N];

  bool valid() const { return magic == kMagic && check == seal() && saved <= total; }
  void clear() { total = saved = 0; magic = kMagic; check = seal(); }
  void put(char c) { buf[total & (N - 1)] = c; total++; check = seal(); }
  void write(const char* s, size_t n) { for (size_t i = 0; i < n; i++) put(s[i]); }
  void markSaved(uint32_t pos) { saved = pos; check = seal(); }
  uint32_t start() const { return total > N ? total - (uint32_t)N : 0; }   // oldest byte still held

  // Copies up to max bytes from position `from` (moved up to start() if already overwritten) into out.
  // Returns the number copied; `from` is updated to where the copy began.
  size_t read(uint32_t& from, char* out, size_t max) const {
    if (from < start()) from = start();
    if (from > total) from = total;
    size_t n = total - from;
    if (n > max) n = max;
    for (size_t i = 0; i < n; i++) out[i] = buf[(from + i) & (N - 1)];
    return n;
  }

 private:
  uint32_t seal() const { return (total * 2654435761u) ^ (saved * 40503u) ^ kMagic; }
};

}  // namespace con
