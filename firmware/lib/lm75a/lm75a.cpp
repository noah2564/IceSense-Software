#include "lm75a.h"

bool LM75A::readTemperatureC(float& temperatureC) {
  wire_.beginTransmission(address_);
  wire_.write((uint8_t)0x00);
  if (wire_.endTransmission(false) != 0 || wire_.requestFrom(address_, (uint8_t)2) != 2) return false;
  const uint16_t raw = ((uint16_t)wire_.read() << 8) | (uint8_t)wire_.read();
  temperatureC = codeToC(raw);
  return true;
}

// 9-bit two's complement, 0.5 degC per step; the lower bits are undefined on the LM75A, so they are ignored.
// Also reads an LM75B correctly, just at 0.5 degC resolution.
float LM75A::codeToC(uint16_t rawRegister) {
  int16_t code = (int16_t)(rawRegister >> 7);
  if (code & 0x0100) code |= (int16_t)0xFE00;
  return code * 0.5f;
}
