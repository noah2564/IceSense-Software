"""lab/rawcapture.py (reference encoder/decoder of schema/rawcapture-format.md), lab/sensor_model.py and
lab/replay_raw.py."""
import math
import os
import re
import shutil
import struct
import subprocess
import sys

import pytest

from lab import rawcapture as rc
from lab import replay_raw as rr
from lab import sensor_model as sm

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GOLDEN_BIN = os.path.join(ROOT, "tests", "data", "rawcapture_golden.bin")
GOLDEN_CSV = os.path.join(ROOT, "tests", "data", "rawcapture_golden.csv")


def golden_bytes():
    with open(GOLDEN_BIN, "rb") as fh:
        return fh.read()


def offsets(data):
    return [pos for pos, *_ in rc.records(data)]


# ---------------------------------------------------------------- format
def test_worked_example_from_the_spec_byte_for_byte():
    blk, raw = rc.worked_example()
    assert len(raw) == 63 and rc.encode_block(blk) == raw
    spec = open(os.path.join(ROOT, "schema", "rawcapture-format.md"), encoding="utf-8").read()
    hexdump = re.search(r"Record \(63 bytes\):\s*```\s*(.*?)```", spec, re.S).group(1)
    assert bytes.fromhex(hexdump) == raw                       # the spec's text, not a copy
    c = rc.decode(raw)
    assert c.error is None and c.used_bytes == 63 and len(c.blocks) == 1
    b = c.blocks[0]
    assert (b.session, b.seq, b.boot, b.uptime_ms, b.utc_ms, b.period_ms) == (0x1a2b3c4d, 0, 17, 123000,
                                                                               1765800000000, 1000)
    rows = list(rc.iter_samples(c.blocks))
    assert [r["cap"] for r in rows] == [12345678, 12345601, None]
    assert [r["res1"] for r in rows] == [3456, 3456, 3460] and rows[2]["t0"] == 5248
    assert b.samples[2].cap == 12345601                         # stored: the previous value
    csv = rc.to_csv(c).splitlines()
    assert csv[0] == ",".join(rc.CSV_COLUMNS)
    assert csv[3] == "1a2b3c4d,0,2,17,125000,1765800002000,2025-12-15T12:00:02.000Z,124,0,0,,1,-1198,1,3460,1,20.5,1,21.5,1,0"


def test_encoder_stores_invalid_fields_as_the_previous_value():
    s = [rc.Sample(rc.FLAGS_ALL_OK & ~rc.FLAG_CAP_OK, cap=999, res0=5, res1=6, t0=7, t1=8),   # keyframe: cap -> 0
         rc.Sample(rc.FLAGS_ALL_OK, 100, 5, 6, 7, 8),
         rc.Sample(rc.FLAGS_ALL_OK & ~rc.FLAG_T1_OK & ~rc.FLAG_RES0_OK, 4242, -1, 6, 7, -300)]
    b = rc.decode(rc.encode_block(rc.Block(1, 0, 1, 0, 0, 1000, s))).blocks[0]
    assert [x.values() for x in b.samples] == [(0, 5, 6, 7, 8), (100, 5, 6, 7, 8), (4242, 5, 6, 7, 8)]


def test_varints_cover_the_extremes():
    for v in (0, 1, -1, 63, -64, 64, (1 << 21) + 1, -(1 << 28), (1 << 32) - 1, -((1 << 32) - 1), 1 << 62):
        out = bytearray()
        rc.put_varint(out, v)
        assert rc.get_varint(bytes(out), 0) == (v, len(out))
    s = [rc.Sample(rc.FLAG_CAP_OK, 0), rc.Sample(rc.FLAG_CAP_OK, 0xFFFFFFFF), rc.Sample(rc.FLAG_CAP_OK, 0)]
    assert [x.cap for x in rc.decode(rc.encode_block(rc.Block(1, 0, 1, 0, 0, 1, s))).blocks[0].samples] == \
        [0, 0xFFFFFFFF, 0]
    with pytest.raises(rc.FormatError):
        rc.encode_block(rc.Block(1, 0, 1, 0, 0, 1000, [rc.Sample(rc.FLAG_T0_OK, t0=40000)]))
    with pytest.raises(rc.FormatError):
        rc.encode_block(rc.Block(1, 0, 1, 0, 0, 1000, []))


def test_golden_files_are_reproducible_and_round_trip(tmp_path):
    rc.make_golden(str(tmp_path / "g.bin"), str(tmp_path / "g.csv"))
    assert (tmp_path / "g.bin").read_bytes() == golden_bytes(), "run: python -m lab.rawcapture --make-golden"
    assert (tmp_path / "g.csv").read_text() == open(GOLDEN_CSV, encoding="utf-8").read()
    c = rc.decode(golden_bytes())
    assert c.error is None and c.skipped == 0 and list(c.sessions) == [0x1a2b3c4d]
    assert c.sessions[0x1a2b3c4d] == rc.golden_meta()
    assert [(b.seq, len(b.samples)) for b in c.blocks] == [(0, 60), (1, 60), (2, 7)]
    assert rc.encode(c.sessions[0x1a2b3c4d], c.blocks) == golden_bytes()
    caps = [s.cap for s in c.blocks[1].samples]
    assert 0x0FFFFFFF in caps and min(b - a for a, b in zip(caps, caps[1:])) < -(1 << 21)
    flags = [s.flags for b in c.blocks for s in b.samples]
    for bit in (rc.FLAG_CAP_AMPLITUDE_WARNING, rc.FLAG_RES_SATURATED, rc.FLAG_HEATER_ON):
        assert any(f & bit for f in flags)
    for bit in rc.FIELD_OK:
        assert any(not f & bit for f in flags)
    assert not c.blocks[1].samples[0].flags & rc.FLAG_CAP_OK and c.blocks[1].samples[0].cap == 0   # keyframe
    # CSV back to samples (also how the server's CSV export is read)
    assert rc.read_csv_samples(GOLDEN_CSV) == [{**d, "period_ms": None} for d in rc.iter_samples(c.blocks)]


def test_reader_stops_at_a_truncated_or_corrupt_record_and_skips_unknown_ones():
    data = golden_bytes()
    starts = offsets(data)                          # session, block 0, block 1, block 2
    assert len(starts) == 4
    for cut in range(starts[3] + 1, len(data)):     # every cut inside the last record
        c = rc.decode(data[:cut])
        assert [b.seq for b in c.blocks] == [0, 1] and c.error.startswith("truncated") and c.used_bytes == starts[3]
    bad = bytearray(data)
    bad[starts[2] + 40] ^= 0x01                     # a bit flip in block 1
    c = rc.decode(bytes(bad))
    assert [b.seq for b in c.blocks] == [0] and c.error.startswith("bad CRC")
    unknown = rc.record(0x58, b"future") + rc.record(rc.TYPE_BLOCK, b"\x00" * 50, version=2)
    c = rc.decode(data[:starts[2]] + unknown + data[starts[2]:])
    assert [b.seq for b in c.blocks] == [0, 1, 2] and c.skipped == 2 and c.error is None
    payload = data[starts[1] + 4:starts[2] - 4] + b"\x00"   # good CRC, but a byte after the last sample
    c = rc.decode(data[:starts[1]] + rc.record(rc.TYPE_BLOCK, payload) + data[starts[2]:])
    assert c.blocks == [] and "after the last sample" in c.error
    c = rc.decode(rc.record(rc.TYPE_SESSION, b"{not json") + data[starts[1]:])
    assert c.blocks == [] and "JSON" in c.error
    assert rc.decode(b"").error is None and rc.decode(b"\x42\x01").error.startswith("truncated")


def test_csv_dedupes_blocks_of_overlapping_files():
    data = golden_bytes()
    starts = offsets(data)
    part1, part2 = data[:starts[2]], data[:starts[1]] + data[starts[1]:]    # part 2 repeats block 0
    text = rc.to_csv([rc.decode(part1), rc.decode(part2)])
    assert text == open(GOLDEN_CSV, encoding="utf-8").read()


def test_temperature_format():
    assert [rc.fmt_temp(v) for v in (0, 5376, 5248, -1296, -128, 1, 16)] == \
        ["0", "21", "20.5", "-5.0625", "-0.5", "0.0039", "0.0625"]
    assert rc.iso_ms(1765800000123) == "2025-12-15T12:00:00.123Z"


def test_cli_writes_csv_and_reports_a_cut_file(tmp_path):
    cut = tmp_path / "cut.bin"
    cut.write_bytes(golden_bytes()[:-5])
    out = tmp_path / "o.csv"
    r = subprocess.run([sys.executable, os.path.join(ROOT, "lab", "rawcapture.py"), GOLDEN_BIN, str(cut), "-o", str(out)],
                       capture_output=True, text=True, check=True)
    assert out.read_text() == open(GOLDEN_CSV, encoding="utf-8").read()
    assert "cut.bin: stopped after" in r.stderr and "truncated" in r.stderr
    r = subprocess.run([sys.executable, os.path.join(ROOT, "lab", "rawcapture.py"), GOLDEN_BIN, "--info"],
                       capture_output=True, text=True, check=True)
    assert "3 blocks, 127 samples" in r.stdout


# ---------------------------------------------------------------- sensor model
def _define(text, name):
    return float(re.search(rf"#define\s+{name}\s+([-\d.eE+x]+)", text).group(1))


def test_sensor_model_constants_match_the_firmware_config():
    cfg = open(os.path.join(ROOT, "firmware", "include", "config.h"), encoding="utf-8").read()
    adv = open(os.path.join(ROOT, "firmware", "include", "config_advanced.h"), encoding="utf-8").read()
    m = sm.MODEL
    assert (m.supply_v, m.fixed_ohm, m.reference_top_ohm, m.reference_bottom_ohm, m.voltage_offset_v, m.minimum_ohm,
            m.maximum_ohm) == tuple(_define(cfg, n) for n in (
                "RES_VDD_V", "RES_R_FIXED_OHM", "RES_R_REF_TOP_OHM", "RES_R_REF_BOTTOM_OHM", "RES_VDIFF_OFFSET_V",
                "RES_MIN_OHM", "RES_MAX_OHM"))
    assert (m.differential_input_ohm_at_gain1, m.common_mode_input_ohm, sm.ADC_VREF_V) == tuple(
        _define(adv, n) for n in ("MCP3426_ZIN_DIFF_OHM_X1", "MCP3426_ZIN_CM_OHM", "MCP3426_REFERENCE_V"))
    assert (sm.ADC_BITS, sm.ADC_GAIN) == (_define(cfg, "MCP3426_RESOLUTION_BITS"), _define(cfg, "MCP3426_GAIN"))
    main = open(os.path.join(ROOT, "firmware", "src", "main.cpp"), encoding="utf-8").read()
    assert "(ratio * ratio - 1.0) * 100.0" in main          # capacitiveDeltaPct(), mirrored by capacitive_delta_pct()
    assert math.isclose(sm.capacitive_delta_pct(100.0, sm.code_for_delta_pct(100.0, 25.0)), 25.0)


CPP = r"""
#include <cstdio>
#include "resistive_model.h"
int main() {
  resistive_model::Model m{3.3, 1e6, 40e3, 40e3, 2.25e6, 25e6, 0.0, 1e3, 1e9};
  for (int code = -8192; code < 8192; code += 97) {
    const float v = ((float)code * 2.048f) / ((float)(1UL << 13) * 1);
    resistive_model::Estimate e;
    const bool ok = resistive_model::resistanceFromVoltageDiff(v, 1, m, e);
    std::printf("%d %d %.17g %d %d\n", code, ok, ok ? e.resistanceOhm : 0.0, e.openCircuit, e.shortCircuit);
  }
}
"""


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ not installed")
def test_python_resistive_model_matches_the_cpp_header(tmp_path):
    (tmp_path / "m.cpp").write_text(CPP)
    exe = str(tmp_path / "m")
    subprocess.run(["g++", "-std=c++17", "-O0", f"-I{os.path.join(ROOT, 'firmware', 'lib', 'mcp3426')}",
                    str(tmp_path / "m.cpp"), "-o", exe], check=True)
    n = 0
    for line in subprocess.run([exe], capture_output=True, text=True, check=True).stdout.split("\n")[:-1]:
        code, ok, ohm, op, sh = line.split()
        est = sm.resistance_from_volts(sm.code_to_volts(int(code)), 1)
        assert (est is not None) == (ok == "1"), code
        if est:
            assert math.isclose(est[0], float(ohm), rel_tol=1e-12) and (int(est[1]), int(est[2])) == (int(op), int(sh))
            n += 1
    assert n > 100


# ---------------------------------------------------------------- replay
BASE = 63_450_000.0
DRY = sm.volts_to_code(sm.volts_for_resistance(10 ** 6.9, 1))[0]


def synthetic(step_at_s=100, total_s=200, pct=30.0, start_ms=50_000, spike_at=(), baseline=BASE, rate=1):
    """1 capture of `rate` Hz: clean, then from step_at_s a deposit of `pct` % (dry: solid -> ice)."""
    period = 1000 // rate
    meta = {**rc.golden_meta(), "session": "0000abcd", "rate_hz": rate, "period_ms": period,
            "start_uptime_ms": start_ms, "params": {}}
    meta["cap"] = {**meta["cap"], "baseline_counts": baseline}
    samples = []
    for k in range(total_s * rate):
        t = k / rate
        code = round(sm.code_for_delta_pct(BASE, pct)) if t >= step_at_s else round(BASE)
        if t in spike_at:
            code = round(sm.code_for_delta_pct(BASE, 500.0))
        samples.append(rc.Sample(rc.FLAGS_ALL_OK, code, DRY, DRY, 21 * 256, 22 * 256))
    blocks = [rc.Block(0xabcd, i // 60, 3, start_ms + i * period, 0, period, samples[i:i + 60])
              for i in range(0, len(samples), 60)]
    return rc.encode(meta, blocks)


def run_replay(tmp_path, data, *args, name="s.bin"):
    p = tmp_path / name
    p.write_bytes(data)
    return subprocess.run([sys.executable, os.path.join(ROOT, "lab", "replay_raw.py"), str(p), *args],
                          capture_output=True, text=True)


def test_replay_finds_the_step_at_the_expected_window(tmp_path):
    p = tmp_path / "s.bin"
    p.write_bytes(synthetic())
    rows = rr.replay(rr.load([str(p)]), rr.Options())               # session window_s 2, defaults (params {})
    first_ice = next(r for r in rows if r["state_name"] == "ice")
    # step at 100 s: the window 100-102 s is the first ice one, confirm_windows 2 -> reported at 104 s
    assert first_ice["uptime_s"] == 50 + 104 and abs(first_ice["cap_delta_pct"] - 30.0) < 1e-3
    assert next(r for r in rows if r["defrost_request"])["uptime_s"] == 50 + 108    # 3 mm for 3 windows
    s = rr.summarize(rows)
    assert [(a.label, b.label) for _, a, b in s["changes"]] == [("clear", "ice")]  # start-up not counted
    assert s["windows"] == 100 and math.isclose(s["hours"], 200 / 3600)
    rows5 = rr.replay(rr.load([str(p)]), rr.Options(window=5, overrides={"confirm_windows": 1}))
    assert next(r for r in rows5 if r["state_name"] == "ice")["uptime_s"] == 50 + 105
    out = run_replay(tmp_path, synthetic(), "-o", str(tmp_path / "t.csv"))
    assert out.returncode == 0 and "154.0 s  session 0000abcd: clear -> ice" in out.stdout
    assert "first defrost request: 158.0 s" in out.stdout
    lines = (tmp_path / "t.csv").read_text().splitlines()
    assert lines[0] == ",".join(rr.TIMELINE_COLUMNS) and len(lines) == 101


def test_replay_aggregation_baseline_decimation_and_csv_input(tmp_path):
    spiky = synthetic(spike_at=tuple(range(10, 90, 5)))            # one outlier in every 5 s window
    out = run_replay(tmp_path, spiky, "--window", "5", "--set", "confirm_windows=1")
    assert "clear -> ice" in out.stdout
    first = lambda o: re.search(r"(\d+\.\d) s  session \w+: clear -> ice", o.stdout).group(1)
    assert float(first(out)) < 150                                   # mean: the spike looks like ice at once
    for agg in ("median", "trimmed"):
        o = run_replay(tmp_path, spiky, "--window", "5", "--set", "confirm_windows=1", "--agg", agg,
                       "--trim", "0.2")
        assert float(first(o)) == 155.0, agg                         # robust: only the real step
    # baseline auto (first 60 s are clean) == the session's baseline
    no_base = synthetic(baseline=None)
    assert "baseline_counts" in run_replay(tmp_path, no_base).stderr
    assert first(run_replay(tmp_path, no_base, "--baseline", "auto")) == first(run_replay(tmp_path, synthetic()))
    assert first(run_replay(tmp_path, no_base, "--baseline", str(BASE))) == "154.0"
    # decimate: 2 Hz capture, every 2nd sample = the 1 Hz result
    assert first(run_replay(tmp_path, synthetic(rate=2), "--decimate", "2")) == "154.0"
    bad = run_replay(tmp_path, synthetic(), "--decimate", "2", "--window", "1")
    assert bad.returncode != 0 and "not a multiple" in bad.stderr
    # the CSV export replays like the .bin (no session record: baseline given)
    csvp = tmp_path / "s.csv"
    csvp.write_text(rc.to_csv(rc.decode(synthetic())))
    o = subprocess.run([sys.executable, os.path.join(ROOT, "lab", "replay_raw.py"), str(csvp), "--baseline", str(BASE)],
                       capture_output=True, text=True, check=True)
    assert first(o) == "154.0"


def test_sweep_prints_one_line_per_combination(tmp_path):
    out = run_replay(tmp_path, synthetic(), "--sweep", "window=2,5", "--sweep", "confirm_windows=1,3")
    lines = out.stdout.splitlines()
    assert out.returncode == 0 and len(lines) == 4
    assert lines[0].startswith("window=2 confirm_windows=1: 100 windows, 1 changes")
    assert "first defrost @156s" in lines[0] and "ice@152s" in lines[0]
    assert lines[3].startswith("window=5 confirm_windows=3: 40 windows") and "ice@165s" in lines[3]
    assert run_replay(tmp_path, synthetic(), "--sweep", "colour=1").returncode != 0
    assert run_replay(tmp_path, synthetic(), "--sweep", "confirm_windows=0").returncode != 0


def test_replay_of_the_golden_file_runs(tmp_path):
    out = subprocess.run([sys.executable, os.path.join(ROOT, "lab", "replay_raw.py"), GOLDEN_BIN, "-o", "-"],
                         capture_output=True, text=True, check=True)
    assert out.stdout.splitlines()[0] == ",".join(rr.TIMELINE_COLUMNS) and len(out.stdout.splitlines()) == 65


def test_f32_matches_cpp_float():
    assert sm.f32(63450001.0) == 63450000.0 and sm.code_to_volts(8191) == struct.unpack("<f", struct.pack(
        "<f", 8191 * struct.unpack("<f", struct.pack("<f", 2.048))[0] / 8192))[0]
