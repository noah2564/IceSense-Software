import random

import pytest

from algorithm.icedetect import Detector, Params, State
from simulator import scenario

NAN = float("nan")


def run(det, n, cap, res):
    out = None
    for _ in range(n):
        out = det.step(cap, res)
    return out


def test_unknown_without_baseline():
    assert run(Detector(), 5, NAN, 6.9).state == State.UNKNOWN


def test_temperature_is_not_an_input():
    # every temperature sensor sits in a heated case on a PCB, not on the coil
    assert "freeze_c" not in Params().as_dict()
    with pytest.raises(TypeError):
        Detector().step(30.0, 6.4, -5.0)


def test_clear_when_nothing_on_the_electrode():
    out = run(Detector(), 3, 0.5, 6.9)
    assert out.state == State.CLEAR and out.thickness_mm == 0 and not out.defrost_request


def test_liquid_film_is_condensation_not_ice():
    out = run(Detector(), 3, 8.0, 5.0)
    assert out.state == State.CONDENSATION and out.thickness_mm == 0


def test_non_conducting_deposit_frost_then_ice_with_thickness():
    d = Detector()
    assert run(d, 3, 9.0, 6.4).state == State.FROST
    out = run(d, 3, 30.0, 6.4)
    assert out.state == State.ICE
    assert out.thickness_mm == pytest.approx(3.0)


def test_capacitance_sign_is_ignored():
    assert run(Detector(), 3, -30.0, 6.4).state == State.ICE


def test_resistive_channel_is_optional():
    assert run(Detector(), 3, 30.0, NAN).state == State.ICE


def test_state_change_needs_confirmation():
    d = Detector()
    run(d, 3, 30.0, 6.4)
    assert d.step(0.0, 6.9).state == State.ICE      # single glitch window is ignored
    assert d.step(30.0, 6.4).state == State.ICE
    run(d, 2, 0.0, 6.9)
    assert d.state == State.CLEAR


def test_thickness_is_clamped():
    out = run(Detector(), 3, 500.0, 6.4)
    assert out.thickness_mm == pytest.approx(Params().max_mm)


def test_defrost_request_latches_and_releases_with_hysteresis():
    d = Detector()
    run(d, 3, 9.0, 6.4)                              # frost, 0.9 mm: no request
    assert not d.defrost
    d.step(30.0, 6.4); d.step(30.0, 6.4)
    assert not d.defrost                                   # needs 3 windows at >= 2 mm
    assert d.step(30.0, 6.4).defrost_request
    # thickness drops between the two thresholds (0.5 mm .. 2 mm): request stays on
    assert run(d, 5, 12.0, 6.4).defrost_request
    # deposit gone: released after 2 windows
    assert run(d, 4, 0.0, 6.9).defrost_request is False


def test_no_defrost_request_while_state_unknown():
    d = Detector()
    run(d, 5, 30.0, 6.4)
    assert d.defrost
    assert run(d, 3, NAN, 6.4).defrost_request is False   # capacitive fault: fail safe, no request


def test_melting_after_ice_when_film_turns_liquid():
    d = Detector()
    run(d, 5, 30.0, 6.4)
    out = run(d, 3, 25.0, 4.8)
    assert out.state == State.MELTING and out.thickness_mm > 0


def test_synthetic_cycle_walks_through_all_states_in_order():
    rng = random.Random(1)
    d = Detector()
    seen = []
    on_windows = 0
    for i in range(300):
        v = scenario.at(i * 2.0, 600, rng)
        out = d.step(v["cap_delta_pct"], v["log10_ohm"])
        if not seen or seen[-1] != out.state:
            seen.append(out.state)
        on_windows += out.defrost_request
    assert seen == [State.UNKNOWN, State.CLEAR, State.CONDENSATION, State.FROST, State.ICE,
                    State.MELTING, State.CONDENSATION, State.CLEAR]
    assert 100 < on_windows < 160            # defrost requested for the second half of the cycle only


def test_state_numbers_are_stable():
    # part of the output concept (docs/outputs.md); changing them breaks integrations
    assert [int(s) for s in State] == [0, 1, 2, 3, 4, 5]
    assert [s.label for s in State] == ["unknown", "clear", "condensation", "frost", "ice", "melting"]
