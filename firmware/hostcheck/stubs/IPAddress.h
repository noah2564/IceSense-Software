#pragma once
#include <cstdint>
#include <cstdio>
#include "Arduino.h"

struct IPAddress {
  uint8_t bytes[4];
  IPAddress(uint8_t a = 0, uint8_t b = 0, uint8_t c = 0, uint8_t d = 0) : bytes{a, b, c, d} {}
  String toString() const {
    char t[16];
    snprintf(t, sizeof t, "%u.%u.%u.%u", bytes[0], bytes[1], bytes[2], bytes[3]);
    return String(t);
  }
};
