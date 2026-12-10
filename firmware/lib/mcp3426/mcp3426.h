#pragma once

#include <Wire.h>
#include <cstdint>

// MCP3426 2-channel delta-sigma ADC, one-shot conversions. Resolution (12/14/16 bit), PGA gain (1/2/4/8) and
// reference voltage are fixed at construction. The bus timeout is set by the caller (Wire.setTimeOut).
class MCP3426 {
 public:
  enum class Error : uint8_t { None, I2c, Timeout, InvalidConfig };
  static const char* errorName(Error e);

  MCP3426(TwoWire& wire, uint8_t address, uint8_t resolutionBits, uint8_t gain, float referenceV)
      : wire_(wire), address_(address), bits_(resolutionBits), gain_(gain), referenceV_(referenceV) {}
  bool reset(Error& error);   // I2C general-call reset
  // One conversion on channel 0 or 1. saturated = the code sits at either end of the range.
  bool readVoltage(uint8_t channel, int32_t& code, float& volts, bool& saturated, Error& error);
  static int32_t decodeCode(uint16_t raw, uint8_t resolutionBits);
  static float codeToVolts(int32_t code, uint8_t resolutionBits, uint8_t gain, float referenceV);

 private:
  TwoWire& wire_;
  uint8_t address_, bits_, gain_;
  float referenceV_;
};
