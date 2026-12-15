#pragma once
// Multi-range resistance front end (resistive board, 2026-12-14): the sensor sits between the sensor node and
// GND; one of several pull-ups (10k / 100k / 1M, each switched by a BS250 P-MOSFET) ties the node to Vcc, and
// an op-amp follower drives the node voltage into an ADC:  V = Vcc * Rs / (Rs + Rpullup).
// Each measurement reads every range once (a scan), picks the best one (bestRange) and averages several reads
// on it. Pure logic, no Arduino: C++11 (ESP32 toolchain) and PC-tested by tests/test_resrange.py.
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
  double openV;                   // at/above this a reading is at the top rail: no resistance from it
  double shortV;                  // at/below this a reading is at the bottom rail
};

struct Reading {
  double ohm;          // NAN when not usable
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

// Resistance from one range's reading, NAN when the reading sits at a rail (shortV / openV) and says nothing.
// Used for the per-range values of a scan (chart lines).
inline double rangeOhm(double measuredV, uint8_t range, const Config& c) {
  if (!std::isfinite(measuredV) || range >= c.count) return NAN;
  const double v = measuredV - c.offsetV;
  if (!(v > c.shortV) || !(v < c.openV)) return NAN;
  return ohmForVolts(v, pullup(c, range), c.vccV);
}

// The best range of a scan (volts[r] = reading on range r, NAN = not read): the one whose reading is closest to
// Vcc/2, where the divider resolves resistance best (dV/dlnR = V (Vcc - V) / Vcc is largest). For two neighbouring
// pull-ups the choice flips where the sensor equals their geometric mean (31.6 k for 10k/100k, 316 k for 100k/1M).
// count when nothing was read.
inline uint8_t bestRange(const double* volts, const Config& c) {
  uint8_t best = c.count;
  double bestDist = 0;
  for (uint8_t r = 0; r < c.count; r++) {
    if (!std::isfinite(volts[r])) continue;
    const double v = volts[r] - c.offsetV, dist = std::fabs(v - c.vccV / 2);
    // a tie (e.g. every range saturated by an open sensor) goes to the larger pull-up above Vcc/2, the smaller below
    if (best == c.count || dist < bestDist || (dist == bestDist && v > c.vccV / 2)) { best = r; bestDist = dist; }
  }
  return best;
}

// The final (averaged) reading on the chosen range. At a rail: open on the largest pull-up, short on the
// smallest (reported as the limits); at a rail of a middle range there is no value.
inline Reading convert(double measuredV, uint8_t range, const Config& c) {
  Reading x{NAN, false, false, false};
  if (!std::isfinite(measuredV) || range >= c.count) return x;
  const double v = measuredV - c.offsetV;
  if (range + 1 == c.count && v >= c.openV) { x.open = x.valid = true; x.ohm = highestOhm(c); return x; }
  if (range == 0 && v <= c.shortV) { x.shortCircuit = x.valid = true; x.ohm = lowestOhm(c); return x; }
  x.ohm = rangeOhm(measuredV, range, c);
  x.valid = std::isfinite(x.ohm) && x.ohm > 0;
  if (!x.valid) x.ohm = NAN;
  return x;
}

// Sanity check of the static settings (boot and the PC test).
inline bool configOk(const Config& c) {
  if (c.count < 1 || c.count > MAX_RANGES || !(c.vccV > 0)) return false;
  if (!(c.shortV > 0 && c.shortV < c.vccV / 2 && c.openV > c.vccV / 2 && c.openV < c.vccV)) return false;
  for (uint8_t r = 0; r < c.count; r++) {
    if (!(c.pullupOhm[r] > 0) || (r && !(c.pullupOhm[r] > c.pullupOhm[r - 1]))) return false;
  }
  return true;
}

}  // namespace resrange
