"""Python mirror of the firmware's sensor conversions, for replaying raw captures (lab/replay_raw.py) and for the
simulator's raw capture. Keep in step with:

    firmware/lib/resrange/resrange.h   resrange::convert() / rangeOhm() / bestRange()   -> convert() / best_range()
                                       (the divider: V = Vcc * Rs / (Rs + Rpullup + Rseries))
    firmware/include/config.h          RES_VDD_V, RES_OFFSET_V, RES_SERIES_OHM, RES_PULLUP_OHMS, RES_OPEN_V,
                                       RES_SHORT_V                                       -> BOARD
    firmware/src/main.cpp              capacitiveDeltaPct()                              -> capacitive_delta_pct()

Raw captures store the resistance as res0 = ADC mV of the chosen range, res1 = that range's index (the session
record's "res" object carries the board constants, board_from_meta()). tests/test_lab_rawcapture.py checks BOARD
against config.h and convert() against the C++ header.
"""
from __future__ import annotations

import math
import struct
from dataclasses import dataclass


def f32(x: float) -> float:
    """Round to IEEE single precision, like a C++ float."""
    return struct.unpack("<f", struct.pack("<f", x))[0]


@dataclass(frozen=True)
class ResBoard:
    vdd_v: float
    offset_v: float
    series_ohm: float
    pullup_ohm: tuple
    open_v: float
    short_v: float


# config.h RES_VDD_V, RES_OFFSET_V, RES_SERIES_OHM, RES_PULLUP_OHMS, RES_OPEN_V, RES_SHORT_V
BOARD = ResBoard(3.3, 0.0, 10.0, (10.0e3, 100.0e3, 1.0e6), 3.05, 0.05)


def board_from_meta(res: dict | None) -> ResBoard:
    """The board constants of a raw-capture session record ("res"), BOARD where one is missing."""
    res = res or {}
    return ResBoard(res.get("vdd_v", BOARD.vdd_v), res.get("offset_v", BOARD.offset_v),
                    res.get("series_ohm", BOARD.series_ohm), tuple(res.get("pullup_ohm", BOARD.pullup_ohm)),
                    res.get("open_v", BOARD.open_v), res.get("short_v", BOARD.short_v))


def _pullup(rng: int, b: ResBoard) -> float:
    return b.pullup_ohm[rng] + b.series_ohm


def _ohm_for_volts(v: float, pullup: float, vcc: float) -> float:
    if not (v > 0) or not (v < vcc) or not (pullup > 0):
        return math.nan
    return pullup * v / (vcc - v)


def volts_for_ohm(sensor_ohm: float, rng: int, b: ResBoard = BOARD) -> float:
    """The reading (offset included) on range rng for a sensor resistance; for synthetic data."""
    p = _pullup(rng, b)
    return b.vdd_v * sensor_ohm / (sensor_ohm + p) + b.offset_v


def range_ohm(measured_v: float, rng: int, b: ResBoard = BOARD) -> float:
    """resrange::rangeOhm(): NaN at a rail."""
    if not math.isfinite(measured_v) or not 0 <= rng < len(b.pullup_ohm):
        return math.nan
    v = measured_v - b.offset_v
    if not (v > b.short_v) or not (v < b.open_v):
        return math.nan
    return _ohm_for_volts(v, _pullup(rng, b), b.vdd_v)


def best_range(volts, b: ResBoard = BOARD) -> int:
    """resrange::bestRange(): the reading closest to Vcc/2; len(pullups) when nothing was read."""
    n = len(b.pullup_ohm)
    best, best_dist = n, 0.0
    for r in range(n):
        if r >= len(volts) or volts[r] is None or not math.isfinite(volts[r]):
            continue
        v = volts[r] - b.offset_v
        dist = abs(v - b.vdd_v / 2)
        if best == n or dist < best_dist or (dist == best_dist and v > b.vdd_v / 2):
            best, best_dist = r, dist
    return best


def convert(measured_v: float, rng: int, b: ResBoard = BOARD) -> tuple | None:
    """resrange::convert() -> (ohm, open, short), None when not valid. Open/short report the measurable limits."""
    n = len(b.pullup_ohm)
    if not math.isfinite(measured_v) or not 0 <= rng < n:
        return None
    v = measured_v - b.offset_v
    if rng + 1 == n and v >= b.open_v:
        return _ohm_for_volts(b.open_v, _pullup(n - 1, b), b.vdd_v), True, False
    if rng == 0 and v <= b.short_v:
        return _ohm_for_volts(b.short_v, _pullup(0, b), b.vdd_v), False, True
    ohm = range_ohm(measured_v, rng, b)
    return (ohm, False, False) if math.isfinite(ohm) and ohm > 0 else None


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
