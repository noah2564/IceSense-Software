"""Python mirror of the firmware's sensor conversions, for replaying raw captures (lab/replay_raw.py) and for the
simulator's raw capture. Keep in step with:

    firmware/lib/mcp3426/mcp3426.cpp         MCP3426::codeToVolts()            -> code_to_volts()
    firmware/lib/mcp3426/resistive_model.h   voltageDiffForResistance()        -> volts_for_resistance()
                                             resistanceFromVoltageDiff()       -> resistance_from_volts()
    firmware/src/main.cpp                    resistanceModel()                 -> MODEL (values from config.h)
                                             combineResistance()               -> combine_resistance()
                                             capacitiveDeltaPct()              -> capacitive_delta_pct()

tests/test_lab_rawcapture.py checks MODEL against config.h and the model against the C++ header.
"""
from __future__ import annotations

import math
import struct
from dataclasses import dataclass


def f32(x: float) -> float:
    """Round to IEEE single precision, like a C++ float."""
    return struct.unpack("<f", struct.pack("<f", x))[0]


@dataclass(frozen=True)
class Model:
    supply_v: float
    fixed_ohm: float
    reference_top_ohm: float
    reference_bottom_ohm: float
    differential_input_ohm_at_gain1: float
    common_mode_input_ohm: float
    voltage_offset_v: float
    minimum_ohm: float
    maximum_ohm: float


# firmware resistanceModel(): RES_VDD_V, RES_R_FIXED_OHM, RES_R_REF_TOP_OHM, RES_R_REF_BOTTOM_OHM (config.h),
# MCP3426_ZIN_DIFF_OHM_X1, MCP3426_ZIN_CM_OHM (config_advanced.h), RES_VDIFF_OFFSET_V, RES_MIN_OHM, RES_MAX_OHM
MODEL = Model(3.3, 1.0e6, 40.0e3, 40.0e3, 2.25e6, 25.0e6, 0.0, 1.0e3, 1.0e9)
ADC_BITS, ADC_GAIN, ADC_VREF_V = 14, 1, 2.048      # config.h MCP3426_RESOLUTION_BITS / _GAIN, MCP3426_REFERENCE_V


def code_to_volts(code: int, bits: int = ADC_BITS, gain: int = ADC_GAIN, vref_v: float = ADC_VREF_V) -> float:
    """MCP3426::codeToVolts(), in float like the firmware: (float)code * vref / ((float)2^(bits-1) * gain)."""
    return f32(f32(float(code) * f32(vref_v)) / f32(float(1 << (bits - 1)) * gain))


def volts_to_code(volts: float, bits: int = ADC_BITS, gain: int = ADC_GAIN, vref_v: float = ADC_VREF_V) -> tuple:
    """Inverse for synthetic data: (code clamped to the ADC range, saturated)."""
    full = 1 << (bits - 1)
    code = round(volts * full * gain / vref_v)
    code = max(-full, min(full - 1, code))
    return code, code in (full - 1, -full)


def volts_for_resistance(sensor_ohm: float, gain: float, m: Model = MODEL) -> float | None:
    if not (math.isfinite(sensor_ohm) and sensor_ohm > 0 and math.isfinite(gain) and gain > 0):
        return None
    sensor_g = 1.0 / m.fixed_ohm + 1.0 / sensor_ohm
    sensor_i = m.supply_v / m.fixed_ohm
    ref_g = 1.0 / m.reference_top_ohm + 1.0 / m.reference_bottom_ohm
    ref_i = m.supply_v / m.reference_top_ohm
    diff_g = gain / m.differential_input_ohm_at_gain1
    cm_g = 1.0 / m.common_mode_input_ohm
    p_diag = sensor_g + diff_g + cm_g
    n_diag = ref_g + diff_g + cm_g
    det = p_diag * n_diag - diff_g * diff_g
    if not (det > 0) or not math.isfinite(det):
        return None
    p_v = (sensor_i * n_diag + diff_g * ref_i) / det
    n_v = (p_diag * ref_i + diff_g * sensor_i) / det
    v = p_v - n_v + m.voltage_offset_v
    return v if math.isfinite(v) else None


def resistance_from_volts(volts: float, gain: float, m: Model = MODEL) -> tuple | None:
    """-> (ohm, open_circuit, short_circuit) or None (firmware: resistanceFromVoltageDiff() returned false)."""
    if not math.isfinite(volts) or not (m.minimum_ohm > 0) or not (m.maximum_ohm > m.minimum_ohm):
        return None
    vmin = volts_for_resistance(m.minimum_ohm, gain, m)
    vmax = volts_for_resistance(m.maximum_ohm, gain, m)
    if vmin is None or vmax is None or not vmax > vmin:
        return None
    if volts <= vmin:
        return m.minimum_ohm, False, True
    if volts >= vmax:
        return m.maximum_ohm, True, False
    diff_g = gain / m.differential_input_ohm_at_gain1
    cm_g = 1.0 / m.common_mode_input_ohm
    p_fixed = 1.0 / m.fixed_ohm + diff_g + cm_g
    n_diag = 1.0 / m.reference_top_ohm + 1.0 / m.reference_bottom_ohm + diff_g + cm_g
    sensor_i = m.supply_v / m.fixed_ohm
    ref_i = m.supply_v / m.reference_top_ohm
    num0 = sensor_i * (n_diag - diff_g) + ref_i * (diff_g - p_fixed)
    det0 = p_fixed * n_diag - diff_g * diff_g
    y = volts - m.voltage_offset_v
    den = y * n_diag + ref_i
    if not (den > 0) or not math.isfinite(den):
        return None
    g = (num0 - y * det0) / den
    if not (g > 0) or not math.isfinite(g):
        return None
    ohm = 1.0 / g
    return (ohm, False, False) if math.isfinite(ohm) else None


def combine_resistance(front_ohm: float | None, back_ohm: float | None) -> float:
    """firmware combineResistance(): log10 of the lower valid resistance, NaN without any."""
    ok = [r for r in (front_ohm, back_ohm) if r is not None and math.isfinite(r) and r > 0]
    return math.log10(min(ok)) if ok else math.nan


def capacitive_delta_pct(baseline_code: float | None, window_code: float | None) -> float:
    """firmware capacitiveDeltaPct(): ((baseline / window)^2 - 1) * 100 (capacitance ~ 1/f^2, code ~ f)."""
    if baseline_code is None or window_code is None:
        return math.nan
    if not (baseline_code > 0) or not (window_code > 0) or not math.isfinite(baseline_code) \
            or not math.isfinite(window_code):
        return math.nan
    r = baseline_code / window_code
    return (r * r - 1.0) * 100.0


def code_for_delta_pct(baseline_code: float, delta_pct: float) -> float:
    """Inverse of capacitive_delta_pct() for synthetic data."""
    return baseline_code / math.sqrt(1.0 + delta_pct / 100.0)
