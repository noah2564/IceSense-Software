#include "mcp3426.h"

#include <Arduino.h>

const char* MCP3426::errorName(Error e) {
  static const char* const n[] = {"ok", "I2C error (no answer)", "no conversion ready (timeout)", "invalid config"};
  return (size_t)e < sizeof n / sizeof *n ? n[(size_t)e] : "error";
}

bool MCP3426::reset(Error& error) {
  wire_.beginTransmission(0x00);
  wire_.write((uint8_t)0x06);
  error = wire_.endTransmission() == 0 ? Error::None : Error::I2c;
  return error == Error::None;
}

bool MCP3426::readVoltage(uint8_t channel, int32_t& code, float& volts, bool& saturated, Error& error) {
  const int rate = bits_ == 12 ? 0 : bits_ == 14 ? 1 : bits_ == 16 ? 2 : -1;
  const int pga = gain_ == 1 ? 0 : gain_ == 2 ? 1 : gain_ == 4 ? 2 : gain_ == 8 ? 3 : -1;
  if (channel > 1 || rate < 0 || pga < 0) {
    error = Error::InvalidConfig;
    return false;
  }
  wire_.beginTransmission(address_);
  wire_.write((uint8_t)(0x80 | (channel << 5) | (rate << 2) | pga));   // start a one-shot conversion
  if (wire_.endTransmission() != 0) {
    error = Error::I2c;
    return false;
  }

  // Datasheet data rates (min-typ-max SPS): 12 bit 176-240-328, 14 bit 44-60-82, 16 bit 11-15-20. Sleep for the
  // fastest possible conversion before the first poll, give up after the slowest one plus a margin.
  static const uint16_t kFirstPollMs[] = {3, 12, 50}, kTimeoutMs[] = {8, 25, 95};
  const uint32_t started = millis();
  delay(kFirstPollMs[rate]);
  uint8_t high = 0, low = 0;
  for (;;) {
    if (wire_.requestFrom(address_, (uint8_t)3) != 3) {
      error = Error::I2c;
      return false;
    }
    high = (uint8_t)wire_.read();
    low = (uint8_t)wire_.read();
    if ((wire_.read() & 0x80) == 0) break;   // RDY bit cleared: the result is new
    if ((uint32_t)(millis() - started) >= kTimeoutMs[rate]) {
      error = Error::Timeout;
      return false;
    }
    delay(1);
  }

  code = decodeCode(((uint16_t)high << 8) | low, bits_);
  const int32_t full = 1L << (bits_ - 1);
  saturated = code == full - 1 || code == -full;
  volts = codeToVolts(code, bits_, gain_, referenceV_);
  error = Error::None;
  return true;
}

int32_t MCP3426::decodeCode(uint16_t raw, uint8_t resolutionBits) {
  const uint32_t mask = (1UL << resolutionBits) - 1;
  uint32_t value = raw & mask;
  if (value & (1UL << (resolutionBits - 1))) value |= ~mask;
  return (int32_t)value;
}

float MCP3426::codeToVolts(int32_t code, uint8_t resolutionBits, uint8_t gain, float referenceV) {
  return ((float)code * referenceV) / ((float)(1UL << (resolutionBits - 1)) * gain);
}
