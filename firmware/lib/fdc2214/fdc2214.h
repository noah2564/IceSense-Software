#pragma once

#include <Wire.h>
#include <cstdint>

// FDC2214 capacitance-to-digital converter, channel 0 only. The bus timeout is set by the caller (Wire.setTimeOut).
class FDC2214 {
 public:
  enum class Error : uint8_t {
    None, I2c, Timeout, ManufacturerMismatch, DeviceMismatch, DeviceStatus, InvalidConfig,
    OutOfRange  // conversion result 0 (under range) or 0xFFFFFFF (over range)
  };
  static const char* errorName(Error e);

  // STATUS (0x18), datasheet SNOSCZ5 Table 7-36. DRDY is only set with ERROR_CONFIG.DRDY_2INT (Table 7-37), so the
  // driver waits for CH0_UNREADCONV, which every finished conversion sets and reading DATA_CH0 clears.
  // ERR_WD needs ERROR_CONFIG.WD_ERR2INT.
  static constexpr uint16_t STATUS_ERR_WD = 1u << 11;
  static constexpr uint16_t STATUS_CH0_UNREADCONV = 1u << 3;
  // DATA_CH0 MSB (0x00) flags, Table 7-12: only with ERROR_CONFIG.WD_ERR2OUT / AH_WARN2OUT / AL_WARN2OUT.
  static constexpr uint16_t DATA_ERR_WD = 1u << 13;
  static constexpr uint16_t DATA_ERR_AW = 1u << 12;

  struct Config {
    uint16_t rcount;
    uint16_t settleCount;
    uint16_t clockDividers;
    uint16_t driveCurrent;
    uint16_t config;
    uint16_t muxConfig;
    uint16_t errorConfig;
  };

  FDC2214(TwoWire& wire, uint8_t address, uint8_t shutdownPin)
      : wire_(wire), address_(address), shutdownPin_(shutdownPin) {}
  bool begin(const Config& config, Error& error);   // wakes, resets, checks the IDs and writes the registers
  bool readCode(uint32_t timeoutMs, uint32_t& code, Error& error);
  // Diagnostics of the last readCode(): STATUS (0x18) and DATA_CH0 MSB (0x00) as read; 0 when not reached.
  uint16_t lastStatus() const { return lastStatus_; }
  uint16_t lastDataMsb() const { return lastDataMsb_; }
  // The last good readCode() sample carried an amplitude warning (needs ERROR_CONFIG AH/AL_WARN2OUT).
  bool lastAmplitudeWarning() const { return lastAmplitudeWarning_; }

  // Sensor frequency of a code, with FIN_SEL and FREF_DIVIDER taken from the CLOCK_DIVIDERS register value.
  // NAN when the code or the dividers are invalid.
  static float codeToFrequency(uint32_t code, float referenceClockHz, uint16_t clockDividers);
  // L-C tank: 1 / ((2 pi f)^2 L) minus the fixed tank capacitor. NAN when invalid or negative.
  static float frequencyToCapacitancePf(float frequencyHz, float inductanceUh, float fixedCapacitancePf);

 private:
  bool writeRegister(uint8_t reg, uint16_t value, Error& error);
  bool readRegister(uint8_t reg, uint16_t& value, Error& error);

  TwoWire& wire_;
  uint8_t address_;
  uint8_t shutdownPin_;
  uint16_t lastStatus_ = 0;
  uint16_t lastDataMsb_ = 0;
  bool lastAmplitudeWarning_ = false;
};
