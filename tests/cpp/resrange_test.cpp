// Unit test of firmware/lib/resrange (auto-ranging resistance board). Run by tests/test_resrange.py.
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include "resrange.h"

using namespace resrange;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); } } while (0)

// The board: 10k / 100k / 1M from 3.3 V, thresholds as in config.h.
static const Config BOARD{3.3, 0.0, 10.0, {10e3, 100e3, 1e6}, 3, 2.5, 0.5, 3.05, 0.05};

// Ideal front end: what the ADC reads for sensor rs on `range` (saturates at 3.1 V like the ESP32-S3 at 12 dB).
static double adc(double rs, uint8_t range, const Config& c) {
  return std::fmin(voltsForOhm(rs, pullup(c, range), c.vccV), 3.1);
}
// What the firmware does per sample: read, switch while the reading belongs elsewhere, convert.
static Reading sample(double rs, uint8_t& range, const Config& c, int& switches) {
  double v = adc(rs, range, c);
  for (uint8_t n = 0; n < c.count; n++) {
    const uint8_t next = nextRange(v, range, c);
    if (next == range) break;
    range = next; switches++;
    v = adc(rs, range, c);
  }
  return convert(v, range, c);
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

  // From every start range, every resistance in the measurable span settles on one range in at most two
  // switches and converts back exactly; the range chosen is the one whose band holds the value.
  const double lo = lowestOhm(BOARD), hi = highestOhm(BOARD);
  CHECK(lo > 100 && lo < 200 && hi > 11e6 && hi < 13e6, "limits %g .. %g", lo, hi);
  for (int start = 0; start < 3; start++) {
    for (int i = 0; i <= 400; i++) {
      const double rs = lo * 1.001 * std::pow(hi * 0.999 / (lo * 1.001), i / 400.0);
      uint8_t range = (uint8_t)start; int switches = 0;
      const Reading r = sample(rs, range, BOARD, switches);
      CHECK(switches <= 2, "R=%g start %d: %d switches", rs, start, switches);
      CHECK(r.valid && !r.open && !r.shortCircuit, "R=%g start %d: valid", rs, start);
      CHECK(std::fabs(r.ohm / rs - 1) < 1e-9, "R=%g start %d: got %g", rs, start, r.ohm);
      const double v = adc(rs, range, BOARD);
      CHECK((range == 2 || v <= BOARD.upV) && (range == 0 || v >= BOARD.downV), "R=%g ended outside its band", rs);
      if (rs < 17e3) CHECK(range == 0, "R=%g should be on 10k", rs);
      if (rs > 32e3 && rs < 178e3) CHECK(range == 1, "R=%g should be on 100k", rs);
      if (rs > 315e3) CHECK(range == 2, "R=%g should be on 1M", rs);
    }
  }

  // Open and short: reported at the limits, flagged.
  {
    uint8_t range = 0; int sw = 0;
    Reading r = sample(1e9, range, BOARD, sw);
    CHECK(range == 2 && r.valid && r.open && r.ohm == hi, "open circuit on 1M at the upper limit");
    range = 2; sw = 0;
    r = sample(10, range, BOARD, sw);
    CHECK(range == 0 && r.valid && r.shortCircuit && r.ohm == lo, "short circuit on 10k at the lower limit");
  }
  // A middle-range reading outside its band is not used (the firmware measures again on the new range).
  CHECK(!convert(2.9, 1, BOARD).valid && !convert(0.2, 1, BOARD).valid, "out-of-band reading on 100k rejected");
  CHECK(convert(3.0, 2, BOARD).valid && !convert(3.0, 2, BOARD).open, "1M below the open limit is a reading");
  CHECK(!convert(NAN, 0, BOARD).valid && !convert(1.0, 3, BOARD).valid, "NAN / bad range rejected");
  CHECK(nextRange(NAN, 1, BOARD) == 1 && nextRange(3.2, 2, BOARD) == 2 && nextRange(0.0, 0, BOARD) == 0,
        "no switch past the ends or on NAN");

  // Offset is subtracted before every decision.
  {
    Config c = BOARD; c.offsetV = 0.02;
    const Reading r = convert(1.02, 1, c);
    CHECK(std::fabs(r.ohm - ohmForVolts(1.0, pullup(c, 1), 3.3)) < 1e-6, "offset subtracted");
  }

  // Hysteresis: a resistance sweeping slowly up and down through the 10k/100k and 100k/1M boundaries, with
  // +-15 mV ADC noise, switches exactly once per boundary crossing (no back-and-forth).
  {
    uint8_t range = 2; int switches = 0;
    unsigned seed = 1;
    auto noise = [&seed]() { seed = seed * 1103515245u + 12345u; return ((seed >> 16) % 3001) / 1e5 - 0.015; };
    for (int pass = 0; pass < 2; pass++) {
      for (int i = 0; i <= 2000; i++) {
        const double t = pass ? 1.0 - i / 2000.0 : i / 2000.0;
        const double rs = 2e3 * std::pow(3e6 / 2e3, t);
        double v = adc(rs, range, BOARD) + noise();
        for (uint8_t n = 0; n < 3; n++) {
          const uint8_t next = nextRange(v, range, BOARD);
          if (next == range) break;
          range = next; switches++;
          v = adc(rs, range, BOARD) + noise();
        }
      }
    }
    // start on 1M at 2k: two switches down; then up through both boundaries and down again: 2 + 2 + 2
    CHECK(switches == 6, "sweep up and down: %d switches, expected 6", switches);
  }

  // Thresholds without a usable band are refused (the curves' 2.51 V / 0.79 V pair is ~1 %).
  {
    Config c = BOARD; c.upV = 2.51; c.downV = 0.79;
    CHECK(!configOk(c), "2.51 V / 0.79 V: no hysteresis band, refused");
    c = BOARD; c.downV = 2.6;
    CHECK(!configOk(c), "down above up refused");
    c = BOARD; c.pullupOhm[1] = 5e3;
    CHECK(!configOk(c), "pull-ups not ascending refused");
    c = BOARD; c.openV = 3.4;
    CHECK(!configOk(c), "open limit above Vcc refused");
  }

  std::printf("%d failures\n", failures);
  return failures ? 1 : 0;
}
