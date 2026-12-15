#pragma once
// Auto-ranging resistance front end (resistive board, 2026-12-14): the sensor sits between the sensor node and
// GND; one of several pull-ups (10k / 100k / 1M, each switched by a BS250 P-MOSFET) ties the node to Vcc, and
// an op-amp follower drives the node voltage into an ADC:  V = Vcc * Rs / (Rs + Rpullup).
// Pure logic, no Arduino: C++11 (ESP32 toolchain) and PC-tested by tests/test_resrange.py.
#include <cmath>
#include <cstdint>

namespace resrange {

const uint8_t MAX_RANGES = 4;

struct Config {
  double vccV;                    // pull-up supply at the MOSFET sources
  double offsetV;                 // ADC + buffer offset, subtracted from every reading
  double seriesOhm;               // added to every pull-up (MOSFET Rds(on))
  double pullupOhm[MAX_RANGES];   // ascending; index = range
  uint8_t count;                  // ranges in use (1..MAX_RANGES)
  double upV;                     // above this: switch to the next larger pull-up
  double downV;                   // below this: switch to the next smaller pull-up
  double openV;                   // largest pull-up at or above this: open circuit (dry / no sensor)
  double shortV;                  // smallest pull-up at or below this: short circuit
};

struct Reading {
  double ohm;          // NAN when the sample is not usable on this range
  bool valid;          // ohm can be used (also true for open / short: ohm is then the limit)
  bool open, shortCircuit;
};

inline double pullup(const Config& c, uint8_t range) { return c.pullupOhm[range] + c.seriesOhm; }

// Divider and its inverse. NAN outside 0 < V < Vcc.
inline double voltsForOhm(double sensorOhm, double pullupOhm, double vccV) {
  return vccV * sensorOhm / (sensorOhm + pullupOhm);
}
inline double ohmForVolts(double v, double pullupOhm, double vccV) {
  if (!(v > 0) || !(v < vccV) || !(pullupOhm > 0)) return NAN;
  return pullupOhm * v / (vccV - v);
}

// The measurable limits: below lowestOhm is a short, above highestOhm is open.
inline double lowestOhm(const Config& c) { return ohmForVolts(c.shortV, pullup(c, 0), c.vccV); }
inline double highestOhm(const Config& c) { return ohmForVolts(c.openV, pullup(c, c.count - 1), c.vccV); }

// One ADC reading taken with pull-up `range` on. A reading outside [downV, upV] on a range that has a
// neighbour in that direction is not used: nextRange() moves there and the caller measures again.
inline Reading convert(double measuredV, uint8_t range, const Config& c) {
  Reading x{NAN, false, false, false};
  if (!std::isfinite(measuredV) || range >= c.count) return x;
  const double v = measuredV - c.offsetV;
  const bool top = range + 1 == c.count, bottom = range == 0;
  if (top && v >= c.openV) { x.open = x.valid = true; x.ohm = highestOhm(c); return x; }
  if (bottom && v <= c.shortV) { x.shortCircuit = x.valid = true; x.ohm = lowestOhm(c); return x; }
  if ((!top && v > c.upV) || (!bottom && v < c.downV)) return x;
  x.ohm = ohmForVolts(v, pullup(c, range), c.vccV);
  x.valid = std::isfinite(x.ohm) && x.ohm > 0;
  if (!x.valid) x.ohm = NAN;
  return x;
}

// The range to use after a reading of measuredV on `range` (the same one when it fits).
inline uint8_t nextRange(double measuredV, uint8_t range, const Config& c) {
  if (!std::isfinite(measuredV) || range >= c.count) return range;
  const double v = measuredV - c.offsetV;
  if (v > c.upV && range + 1 < c.count) return range + 1;
  if (v < c.downV && range > 0) return range - 1;
  return range;
}

// Sanity check of the thresholds (static data, checked once at boot and by the PC test): after a switch the new
// range must read well inside its own band, or ADC noise would switch it back and forth at the boundary. The
// resistance where range r is left upwards must be at least MIN_BAND_RATIO x the one where r+1 is left downwards.
const double MIN_BAND_RATIO = 1.25;
inline bool configOk(const Config& c) {
  if (c.count < 1 || c.count > MAX_RANGES || !(c.vccV > 0)) return false;
  if (!(c.shortV > 0 && c.shortV < c.downV && c.downV < c.upV && c.upV < c.openV && c.openV < c.vccV)) return false;
  for (uint8_t r = 0; r < c.count; r++) {
    if (!(c.pullupOhm[r] > 0) || (r && !(c.pullupOhm[r] > c.pullupOhm[r - 1]))) return false;
  }
  for (uint8_t r = 0; r + 1 < c.count; r++) {
    const double atUp = ohmForVolts(c.upV, pullup(c, r), c.vccV);          // leaves range r upwards here
    const double atDown = ohmForVolts(c.downV, pullup(c, r + 1), c.vccV);  // leaves range r+1 downwards here
    if (!(atUp >= atDown * MIN_BAND_RATIO)) return false;                   // hysteresis band too narrow
    if (!(voltsForOhm(atUp, pullup(c, r + 1), c.vccV) > c.downV)) return false;
    if (!(voltsForOhm(atDown, pullup(c, r), c.vccV) < c.upV)) return false;
  }
  return true;
}

}  // namespace resrange
