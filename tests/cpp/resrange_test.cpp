// Unit test of firmware/lib/resrange (multi-range resistance board). Run by tests/test_resrange.py.
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include "resrange.h"

using namespace resrange;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); } } while (0)

// The board: 10k / 100k / 1M from 3.3 V, limits as in config.h.
static const Config BOARD{3.3, 0.0, 10.0, {10e3, 100e3, 1e6}, 3, 3.05, 0.05};

// What the ADC reads for sensor rs on `range`: whole millivolts, saturating at 3.1 V (ESP32-S3, 12 dB).
static double adc(double rs, uint8_t range, const Config& c) {
  return std::round(std::fmin(voltsForOhm(rs, pullup(c, range), c.vccV), 3.1) * 1000) / 1000;
}
// What the firmware does per measurement: scan all ranges, pick the best, convert its reading.
static Reading measure(double rs, const Config& c, uint8_t& best, double scan[3]) {
  double v[3];
  for (uint8_t r = 0; r < 3; r++) { v[r] = adc(rs, r, c); scan[r] = rangeOhm(v[r], r, c); }
  best = bestRange(v, c);
  return convert(v[best], best, c);
}

int main() {
  CHECK(configOk(BOARD), "board config accepted");

  // Divider round trip.
  for (double rs : {150.0, 1e3, 3.3e4, 2e5, 1e6, 1e7}) {
    const double v = voltsForOhm(rs, 100e3, 3.3);
    CHECK(std::fabs(ohmForVolts(v, 100e3, 3.3) / rs - 1) < 1e-12, "round trip %g", rs);
  }
  CHECK(std::isnan(ohmForVolts(0, 1e4, 3.3)) && std::isnan(ohmForVolts(3.3, 1e4, 3.3)) &&
        std::isnan(ohmForVolts(NAN, 1e4, 3.3)), "ohmForVolts outside 0 < V < Vcc is NAN");

  const double lo = lowestOhm(BOARD), hi = highestOhm(BOARD);
  CHECK(lo > 100 && lo < 200 && hi > 11e6 && hi < 13e6, "limits %g .. %g", lo, hi);

  // Sweep the whole span: the chosen range is the one closest to Vcc/2 (boundaries at the geometric means,
  // 31.6 k and 316 k), its reading sits between ~0.79 V and ~2.51 V, and the value is within 0.5 % (1 mV ADC steps).
  for (int i = 0; i <= 600; i++) {
    const double rs = lo * 1.05 * std::pow(hi * 0.95 / (lo * 1.05), i / 600.0);
    uint8_t best; double scan[3];
    const Reading r = measure(rs, BOARD, best, scan);
    CHECK(r.valid && !r.open && !r.shortCircuit, "R=%g valid", rs);
    const uint8_t want = rs < 31.6e3 ? 0 : rs < 316e3 ? 1 : 2;
    if (std::fabs(std::log10(rs / 31.6e3)) > 0.01 && std::fabs(std::log10(rs / 316e3)) > 0.01)
      CHECK(best == want, "R=%g chose range %d, want %d", rs, best, want);
    const double v = adc(rs, best, BOARD);
    // (below 3.16 k there is no smaller pull-up, above 3.16 M no larger one)
    if (rs > 3.2e3 && rs < 3.1e6) CHECK(v > 0.78 && v < 2.52, "R=%g chosen reading %g V outside 0.79..2.51", rs, v);
    if (rs > 1.5e3 && rs < 1.5e6) CHECK(std::fabs(r.ohm / rs - 1) < 0.005, "R=%g got %g", rs, r.ohm);
    // every range that is off its rails gives a value; the chosen one is never worse than another usable one
    for (uint8_t k = 0; k < 3; k++) {
      if (std::isnan(scan[k])) continue;
      CHECK(std::fabs(std::log10(scan[k] / rs)) < 0.2, "R=%g range %d scan value %g far off", rs, k, scan[k]);
      CHECK(std::fabs(std::log10(r.ohm / rs)) <= std::fabs(std::log10(scan[k] / rs)) + 1e-3,
            "R=%g range %d (%g) closer than the chosen one (%g)", rs, k, scan[k], r.ohm);
    }
    CHECK(!std::isnan(scan[best]), "R=%g chosen range has a scan value", rs);
  }

  // Scan values: blank at a rail (1 MOhm on 10k reads ~3.27 V, saturated; 3 kOhm on 1M reads ~10 mV).
  {
    uint8_t best; double scan[3];
    measure(1e6, BOARD, best, scan);
    CHECK(best == 2 && std::isnan(scan[0]) && !std::isnan(scan[1]) && !std::isnan(scan[2]), "1 Mohm: 10k blank");
    measure(3e3, BOARD, best, scan);
    CHECK(best == 0 && !std::isnan(scan[0]) && !std::isnan(scan[1]) && std::isnan(scan[2]), "3 kohm: 1M blank");
    measure(10e6, BOARD, best, scan);
    CHECK(best == 2 && std::isnan(scan[0]) && std::isnan(scan[1]) && !std::isnan(scan[2]), "10 Mohm: only 1M");
  }

  // Open and short: reported at the limits, flagged.
  {
    uint8_t best; double scan[3];
    Reading r = measure(1e9, BOARD, best, scan);
    CHECK(best == 2 && r.valid && r.open && r.ohm == hi, "open circuit on 1M at the upper limit");
    r = measure(10, BOARD, best, scan);
    CHECK(best == 0 && r.valid && r.shortCircuit && r.ohm == lo, "short circuit on 10k at the lower limit");
  }
  CHECK(!convert(3.2, 1, BOARD).valid && !convert(0.01, 1, BOARD).valid, "middle range at a rail: no value");
  CHECK(!convert(NAN, 0, BOARD).valid && !convert(1.0, 3, BOARD).valid, "NAN / bad range rejected");
  {
    double none[3] = {NAN, NAN, NAN}, one[3] = {NAN, 3.2, NAN};
    CHECK(bestRange(none, BOARD) == 3 && bestRange(one, BOARD) == 1, "bestRange skips ranges not read");
  }

  // Offset is subtracted before every decision.
  {
    Config c = BOARD; c.offsetV = 0.02;
    const Reading r = convert(1.02, 1, c);
    CHECK(std::fabs(r.ohm - ohmForVolts(1.0, pullup(c, 1), 3.3)) < 1e-6, "offset subtracted");
    double v[3] = {2.50, 0.81, 0.09};   // raw: 0.81 is closer to 1.65; minus 0.02: 2.48 is
    CHECK(bestRange(v, BOARD) == 1 && bestRange(v, c) == 0, "offset used in the choice");
  }

  // Bad settings are refused.
  {
    Config c = BOARD; c.openV = 3.4;
    CHECK(!configOk(c), "open limit above Vcc refused");
    c = BOARD; c.shortV = 2.0;
    CHECK(!configOk(c), "short limit above Vcc/2 refused");
    c = BOARD; c.pullupOhm[1] = 5e3;
    CHECK(!configOk(c), "pull-ups not ascending refused");
  }

  std::printf("%d failures\n", failures);
  return failures ? 1 : 0;
}
