#pragma once

#include <Wire.h>
#include <cstdint>

class FDC2214 {
 public:
  enum class Error : uint8_t {
    None, I2c, Timeout, ManufacturerMismatch, DeviceMismatch, DeviceStatus, InvalidConfig, NotConfigured,
    OutOfRange  // conversion result 0 (under range) or 0xFFFFFFF (over range)
  };
  struct Config {
    uint16_t rcount;
    uint16_t settleCount;
    uint16_t clockDividers;
    uint16_t driveCurrent;
    uint16_t config;
    uint16_t muxConfig;
    uint16_t errorConfig;
    bool tankSettingsValid;
  };

  FDC2214(TwoWire& wire, uint8_t address, uint8_t shutdownPin)
      : wire_(wire), address_(address), shutdownPin_(shutdownPin) {}
  void setAddress(uint8_t address) { address_ = address; }
  bool begin(const Config& config, uint16_t i2cTimeoutMs, uint16_t powerupDelayMs,
             uint16_t resetDelayMs, Error& error);
  bool readCode(uint32_t timeoutMs, uint32_t& code, Error& error);
  // Diagnostic: reads MANUFACTURER_ID (0x7E, expect 0x5449) and DEVICE_ID (0x7F, expect 0x3055) at `address`,
  // without changing the address the driver uses. lastI2cStatus() is the address probe's endTransmission() result (0 ok, 2 NACK, 5 timeout, 4 other).
  bool readIds(uint8_t address, uint16_t& manufacturer, uint16_t& device, Error& error);
  uint8_t lastI2cStatus() const { return lastI2cStatus_; }
  // Diagnostics of the last readCode(): STATUS (0x18) and DATA_CH0 MSB (0x00) as read; 0 when not reached.
  uint16_t lastStatus() const { return lastStatus_; }
  uint16_t lastDataMsb() const { return lastDataMsb_; }
  // The last good readCode() sample carried an amplitude warning (needs ERROR_CONFIG AH/AL_WARN2OUT).
  bool lastAmplitudeWarning() const { return lastAmplitudeWarning_; }
  static bool codeToFrequency(uint32_t code, float referenceClockHz, uint16_t referenceDivider,
                              uint8_t inputDivider, float& frequencyHz, Error& error);
  static bool codeToCapacitancePf(uint32_t code, float referenceClockHz, uint16_t referenceDivider,
                                  uint8_t inputDivider, float inductanceUh, float tankCapacitancePf,
                                  float& capacitancePf, Error& error);

 private:
  bool writeRegister(uint8_t reg, uint16_t value, Error& error);
  bool readRegister(uint8_t reg, uint16_t& value, Error& error);

  TwoWire& wire_;
  uint8_t address_;
  uint8_t shutdownPin_;
  uint8_t lastI2cStatus_ = 0;
  uint16_t lastStatus_ = 0;
  uint16_t lastDataMsb_ = 0;
  bool lastAmplitudeWarning_ = false;
};