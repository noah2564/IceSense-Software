#pragma once

#include <Wire.h>
#include <cstdint>

// LM75A temperature sensor: 9-bit reading, 0.5 degC steps. The bus timeout is set by the caller (Wire.setTimeOut).
class LM75A {
 public:
  LM75A(TwoWire& wire, uint8_t address) : wire_(wire), address_(address) {}
  bool readTemperatureC(float& temperatureC);   // false = I2C error (no answer)
  static float codeToC(uint16_t rawRegister);

 private:
  TwoWire& wire_;
  uint8_t address_;
};
