#include "fdc2214.h"

#include <Arduino.h>
#include <math.h>

namespace {
constexpr uint8_t REG_DATA_CH0_MSB = 0x00;
constexpr uint8_t REG_DATA_CH0_LSB = 0x01;
constexpr uint8_t REG_RCOUNT_CH0 = 0x08;
constexpr uint8_t REG_SETTLECOUNT_CH0 = 0x10;
constexpr uint8_t REG_CLOCK_DIVIDERS_CH0 = 0x14;
constexpr uint8_t REG_STATUS = 0x18;
constexpr uint8_t REG_ERROR_CONFIG = 0x19;
constexpr uint8_t REG_CONFIG = 0x1A;
constexpr uint8_t REG_MUX_CONFIG = 0x1B;
constexpr uint8_t REG_RESET_DEV = 0x1C;
constexpr uint8_t REG_DRIVE_CURRENT_CH0 = 0x1E;
constexpr uint8_t REG_MANUFACTURER_ID = 0x7E;
constexpr uint8_t REG_DEVICE_ID = 0x7F;
constexpr uint16_t DATA_MSB_MASK = 0x0FFF;
constexpr uint32_t CODE_MASK = 0x0FFFFFFF;  // 0x0000000 = under range, 0xFFFFFFF = over range (Table 7-4)
constexpr uint32_t WAKE_DELAY_MS = 2;       // after SD goes LOW and after RESET_DEV (datasheet: >= 2 ms)
constexpr double PI_VALUE = 3.14159265358979323846;

// CLOCK_DIVIDERS: FIN_SEL (bits 13:12) 01 = divide by 1, 10 = divide by 2; FREF_DIVIDER (bits 9:0) >= 1.
uint8_t inputDivider(uint16_t clockDividers) {
  const uint16_t finSel = (clockDividers >> 12) & 0x03;
  return finSel == 1 ? 1 : finSel == 2 ? 2 : 0;
}
uint16_t referenceDivider(uint16_t clockDividers) { return clockDividers & 0x03FF; }
}  // namespace

const char* FDC2214::errorName(Error e) {
  static const char* const n[] = {"ok", "I2C error", "no conversion ready (timeout)", "wrong manufacturer ID",
                                  "wrong device ID", "sensor not oscillating / error flag", "invalid config",
                                  "result out of range"};
  return (size_t)e < sizeof n / sizeof *n ? n[(size_t)e] : "error";
}

bool FDC2214::begin(const Config& config, Error& error) {
  pinMode(shutdownPin_, OUTPUT);
  digitalWrite(shutdownPin_, HIGH);
  delay(1);
  digitalWrite(shutdownPin_, LOW);
  delay(WAKE_DELAY_MS);

  if (!writeRegister(REG_RESET_DEV, 0x8000, error)) return false;
  delay(WAKE_DELAY_MS);

  uint16_t id = 0;
  if (!readRegister(REG_MANUFACTURER_ID, id, error)) return false;
  if (id != 0x5449) {
    error = Error::ManufacturerMismatch;
    return false;
  }
  if (!readRegister(REG_DEVICE_ID, id, error)) return false;
  if (id != 0x3055) {
    error = Error::DeviceMismatch;
    return false;
  }

  if (config.rcount < 0x0100 || !inputDivider(config.clockDividers) || !referenceDivider(config.clockDividers)) {
    error = Error::InvalidConfig;
    return false;
  }

  if (!writeRegister(REG_ERROR_CONFIG, config.errorConfig, error) ||
      !writeRegister(REG_MUX_CONFIG, config.muxConfig, error) ||
      !writeRegister(REG_RCOUNT_CH0, config.rcount, error) ||
      !writeRegister(REG_SETTLECOUNT_CH0, config.settleCount, error) ||
      !writeRegister(REG_CLOCK_DIVIDERS_CH0, config.clockDividers, error) ||
      !writeRegister(REG_DRIVE_CURRENT_CH0, config.driveCurrent, error) ||
      !writeRegister(REG_CONFIG, config.config, error)) return false;

  error = Error::None;
  return true;
}

bool FDC2214::readCode(uint32_t timeoutMs, uint32_t& code, Error& error) {
  const uint32_t started = millis();
  uint16_t status = 0;
  lastStatus_ = lastDataMsb_ = 0;
  lastAmplitudeWarning_ = false;
  for (;;) {
    if (!readRegister(REG_STATUS, status, error)) return false;  // also clears the STATUS error bits
    lastStatus_ = status;
    if (status & STATUS_ERR_WD) {
      error = Error::DeviceStatus;
      return false;
    }
    if (status & STATUS_CH0_UNREADCONV) break;
    if ((uint32_t)(millis() - started) >= timeoutMs) {
      error = Error::Timeout;
      return false;
    }
    delay(1);
  }

  uint16_t msb = 0, lsb = 0;
  if (!readRegister(REG_DATA_CH0_MSB, msb, error) || !readRegister(REG_DATA_CH0_LSB, lsb, error)) return false;
  lastDataMsb_ = msb;
  if (msb & DATA_ERR_WD) {
    error = Error::DeviceStatus;
    return false;
  }
  // Amplitude outside 1.2-1.8 Vpk only lowers SNR (datasheet 6.5 note 7): keep the sample, flag it.
  lastAmplitudeWarning_ = (msb & DATA_ERR_AW) != 0;
  const uint32_t value = ((((uint32_t)msb & DATA_MSB_MASK) << 16) | lsb) & CODE_MASK;
  if (value == 0 || value == CODE_MASK) {
    error = Error::OutOfRange;
    return false;
  }
  code = value;
  error = Error::None;
  return true;
}

float FDC2214::codeToFrequency(uint32_t code, float referenceClockHz, uint16_t clockDividers) {
  const uint8_t in = inputDivider(clockDividers);
  const uint16_t ref = referenceDivider(clockDividers);
  if (code > CODE_MASK || !(referenceClockHz > 0.0f) || !in || !ref) return NAN;
  return (float)(((double)code * referenceClockHz * in) / (268435456.0 * ref));
}

float FDC2214::frequencyToCapacitancePf(float frequencyHz, float inductanceUh, float fixedCapacitancePf) {
  if (!(frequencyHz > 0.0f) || !(inductanceUh > 0.0f)) return NAN;
  const double c = 1.0e12 / (4.0 * PI_VALUE * PI_VALUE * inductanceUh * 1.0e-6 * frequencyHz * frequencyHz) -
                   fixedCapacitancePf;
  return isfinite(c) && c >= 0 ? (float)c : NAN;
}

bool FDC2214::writeRegister(uint8_t reg, uint16_t value, Error& error) {
  wire_.beginTransmission(address_);
  wire_.write(reg);
  wire_.write((uint8_t)(value >> 8));
  wire_.write((uint8_t)value);
  error = wire_.endTransmission() == 0 ? Error::None : Error::I2c;
  return error == Error::None;
}

bool FDC2214::readRegister(uint8_t reg, uint16_t& value, Error& error) {
  wire_.beginTransmission(address_);
  wire_.write(reg);
  if (wire_.endTransmission(false) != 0 || wire_.requestFrom(address_, (uint8_t)2) != 2) {
    error = Error::I2c;
    return false;
  }
  value = ((uint16_t)wire_.read() << 8) | (uint8_t)wire_.read();
  error = Error::None;
  return true;
}
