"""Closed-form resistanceFromVoltageDiff() must invert voltageDiffForResistance() and match the old bisection."""
import os
import shutil
import subprocess

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "firmware", "lib", "mcp3426")

PROGRAM = r"""
#include <cmath>
#include <cstdio>
#include "resistive_model.h"

using namespace resistive_model;

// Old implementation (64-step bisection on log10 R), kept as the reference.
static bool oldResistance(double measured, double gain, const Model& model, Estimate& estimate) {
  estimate = {};
  if (!std::isfinite(measured) || !(model.minimumOhm > 0) ||
      !(model.maximumOhm > model.minimumOhm)) return false;
  double minimumVoltage = 0, maximumVoltage = 0;
  if (!voltageDiffForResistance(model.minimumOhm, gain, model, minimumVoltage) ||
      !voltageDiffForResistance(model.maximumOhm, gain, model, maximumVoltage) ||
      !(maximumVoltage > minimumVoltage)) return false;
  if (measured <= minimumVoltage) { estimate.resistanceOhm = model.minimumOhm; estimate.shortCircuit = true; return true; }
  if (measured >= maximumVoltage) { estimate.resistanceOhm = model.maximumOhm; estimate.openCircuit = true; return true; }
  double low = std::log10(model.minimumOhm);
  double high = std::log10(model.maximumOhm);
  for (int iteration = 0; iteration < 64; iteration++) {
    const double midpoint = (low + high) * 0.5;
    double predictedVoltage = 0;
    if (!voltageDiffForResistance(std::pow(10.0, midpoint), gain, model, predictedVoltage)) return false;
    if (predictedVoltage < measured) low = midpoint;
    else high = midpoint;
  }
  estimate.resistanceOhm = std::pow(10.0, (low + high) * 0.5);
  return std::isfinite(estimate.resistanceOhm);
}

static int failures = 0;
static double worstRoundTrip = 0, worstVsOld = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); } } while (0)

static void sweep(double gain, double offset) {
  Model m{3.3, 1e6, 40e3, 40e3, 2.25e6, 25e6, offset, 1e3, 1e9};
  for (int i = 1; i < 600; i++) {
    const double r = std::pow(10.0, 3.0 + 6.0 * i / 600.0);
    double v = 0;
    CHECK(voltageDiffForResistance(r, gain, m, v), "forward R=%g", r);
    Estimate e, o;
    CHECK(resistanceFromVoltageDiff(v, gain, m, e), "inverse R=%g", r);
    CHECK(!e.openCircuit && !e.shortCircuit, "flags R=%g", r);
    const double rt = std::fabs(e.resistanceOhm - r) / r;
    if (rt > worstRoundTrip) worstRoundTrip = rt;
    CHECK(rt < 1e-9, "round trip R=%g got %.12g (rel %g) gain=%g offset=%g", r, e.resistanceOhm, rt, gain, offset);
    CHECK(oldResistance(v, gain, m, o), "old R=%g", r);
    const double vo = std::fabs(e.resistanceOhm - o.resistanceOhm) / o.resistanceOhm;
    if (vo > worstVsOld) worstVsOld = vo;
    CHECK(vo < 1e-6, "vs old R=%g new %.12g old %.12g", r, e.resistanceOhm, o.resistanceOhm);
  }
  double vmin = 0, vmax = 0;
  voltageDiffForResistance(m.minimumOhm, gain, m, vmin);
  voltageDiffForResistance(m.maximumOhm, gain, m, vmax);
  Estimate e;
  CHECK(resistanceFromVoltageDiff(vmin - 1e-6, gain, m, e) && e.shortCircuit && !e.openCircuit &&
        e.resistanceOhm == m.minimumOhm, "short clamp");
  CHECK(resistanceFromVoltageDiff(vmin, gain, m, e) && e.shortCircuit, "short clamp at limit");
  CHECK(resistanceFromVoltageDiff(vmax + 1e-6, gain, m, e) && e.openCircuit && !e.shortCircuit &&
        e.resistanceOhm == m.maximumOhm, "open clamp");
  CHECK(resistanceFromVoltageDiff(vmax, gain, m, e) && e.openCircuit, "open clamp at limit");
  CHECK(!resistanceFromVoltageDiff(NAN, gain, m, e), "NaN accepted");
  CHECK(!resistanceFromVoltageDiff(INFINITY, gain, m, e), "inf accepted");
  CHECK(!resistanceFromVoltageDiff(0.1, -1.0, m, e), "bad gain accepted");
  Model bad = m; bad.maximumOhm = bad.minimumOhm;
  CHECK(!resistanceFromVoltageDiff(0.1, gain, bad, e), "bad model accepted");
}

int main() {
  sweep(1.0, 0.0);
  sweep(2.0, 0.0);
  sweep(1.0, 0.01);
  sweep(2.0, 0.01);
  std::printf("worst round trip %g, worst vs old %g\n%d failures\n", worstRoundTrip, worstVsOld, failures);
  return failures ? 1 : 0;
}
"""


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ not installed")
def test_closed_form_inverse_matches_forward_model_and_old_bisection(tmp_path):
    src = tmp_path / "resistive_model_test.cpp"
    src.write_text(PROGRAM)
    exe = str(tmp_path / "resistive_model_test")
    subprocess.run(["g++", "-std=c++17", "-O1", "-Wall", "-Wextra", f"-I{LIB}", str(src), "-o", exe],
                   check=True)
    res = subprocess.run([exe], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    assert "0 failures" in res.stdout
