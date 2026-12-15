"""Replay raw captures (schema/rawcapture-format.md) through the reference detector, with any window length,
aggregation, sample rate and detection parameters.

    python lab/replay_raw.py capture.bin                              # as the board would have decided
    python lab/replay_raw.py capture.bin --window 10 --agg median --set confirm_windows=3 -o timeline.csv
    python lab/replay_raw.py a.bin b.bin --decimate 5 --baseline auto --baseline-s 120
    python lab/replay_raw.py export.csv --baseline 63450000           # the data server's raw CSV export
    python lab/replay_raw.py capture.bin --sweep window=1,2,5 --sweep confirm_windows=1,3,5

Inputs: capture .bin files (board download, part files, upload bodies) and/or CSVs written by
lab/rawcapture.py or the data server (same columns). Blocks seen twice are used once. Each session is replayed
on its own, with a fresh detector (the board's detector keeps running between captures; the data in between is
not there).

Per session and window (like the firmware's sensorTick()/processWindow()):
  * samples are grouped into windows of --window seconds from the session's first sample (default: the
    session's window_s, else 2); --window must be a multiple of the capture period (times --decimate);
  * --decimate N keeps every Nth sample (as if captured at rate / N);
  * --agg mean (firmware: running mean, stored as float), median, or trimmed (mean without the lowest and
    highest --trim fraction, default 0.1 each side) of the valid cap codes and of each ADC channel's volts;
  * cap_delta_pct = ((baseline / cap) ^ 2 - 1) * 100 (capacitiveDeltaPct()), baseline = the session's
    cap.baseline_counts, or --baseline auto (mean of the valid cap codes of the first --baseline-s seconds of
    each session), or a number;
  * res_log10 = log10 of the lower of the two channel resistances (resistive model, lab/sensor_model.py);
  * detection parameters: the session's params (the board's at capture start) or the defaults with
    --defaults, then --set NAME=VALUE overrides.
Windows without any sample (lost blocks, gaps) are skipped.

Output: a summary on stdout (state changes, first defrost request, changes per hour; changes out of the
start-up "unknown" state are not counted) and with -o FILE (or -o - for stdout) a CSV timeline:
    session,boot,uptime_s,time_utc,samples,cap_n,cap_code,cap_delta_pct,res_log10,temp_c,heater_on,
    state,state_name,thickness_mm,defrost_request
uptime_s / time_utc = END of the window (when the board would have decided).
--sweep NAME=V1,V2 (repeatable; NAME = window, agg, decimate, trim, baseline_s or a detection parameter)
runs every combination and prints one summary line each.
"""
from __future__ import annotations

import argparse
import csv
import itertools
import math
import os
import statistics
import sys
from dataclasses import dataclass, field

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from algorithm.icedetect import PARAM_LIMITS, Detector, State  # noqa: E402
from lab import rawcapture as rc  # noqa: E402
from lab import sensor_model as sm  # noqa: E402
from lab.replay import make_params, parse_sets  # noqa: E402

TIMELINE_COLUMNS = ["session", "boot", "uptime_s", "time_utc", "samples", "cap_n", "cap_code", "cap_delta_pct",
                    "res_log10", "temp_c", "heater_on", "state", "state_name", "thickness_mm", "defrost_request"]
SWEEP_KEYS = {"window": float, "agg": str, "decimate": int, "trim": float, "baseline_s": float}
AGGS = ("mean", "median", "trimmed")


@dataclass
class Session:
    session: int
    meta: dict = field(default_factory=dict)
    samples: list = field(default_factory=list)     # rawcapture.iter_samples() dicts, sorted by uptime

    @property
    def boot(self) -> int:
        return self.samples[0]["boot"] if self.samples else self.meta.get("boot", 0)

    def period_ms(self) -> int:
        p = self.meta.get("period_ms") or next((s["period_ms"] for s in self.samples if s.get("period_ms")), None)
        if p:
            return int(p)
        gaps = [b["uptime_ms"] - a["uptime_ms"] for a, b in zip(self.samples, self.samples[1:])
                if b["uptime_ms"] > a["uptime_ms"]]
        return min(gaps) if gaps else 1000


@dataclass
class Options:
    window: float | None = None      # seconds; None = session window_s or 2
    agg: str = "mean"
    trim: float = 0.1
    decimate: int = 1
    baseline: str = "session"        # "session", "auto" or a number
    baseline_s: float = 60.0
    defaults: bool = False           # ignore the session's params
    overrides: dict = field(default_factory=dict)


# ---------------------------------------------------------------- input
def load(paths) -> list:
    """Sessions from .bin and .csv files, each sample once, sorted by (boot, first uptime)."""
    sessions, seen = {}, set()
    for path in paths:
        if path.lower().endswith(".csv"):
            samples, metas = rc.read_csv_samples(path), {}
        else:
            cap = rc.read(path)
            if cap.error:
                print(f"{path}: read up to byte {cap.used_bytes}: {cap.error}", file=sys.stderr)
            samples, metas = list(rc.iter_samples(cap.blocks)), cap.sessions
        for num, meta in metas.items():
            sess = sessions.setdefault(num, Session(num))
            sess.meta = sess.meta or meta
        for s in samples:
            key = (s["session"], s["seq"], s["i"])
            if key not in seen:
                seen.add(key)
                sessions.setdefault(s["session"], Session(s["session"])).samples.append(s)
    out = [s for s in sessions.values() if s.samples]
    for s in out:
        s.samples.sort(key=lambda d: d["uptime_ms"])
    return sorted(out, key=lambda s: (s.boot, s.samples[0]["uptime_ms"]))


# ---------------------------------------------------------------- aggregation
def welford_mean(xs) -> float:
    """firmware Stats::add() running mean (double)."""
    m = 0.0
    for n, x in enumerate(xs, 1):
        m += (x - m) / n
    return m


def aggregate(xs: list, agg: str, trim: float) -> float | None:
    if not xs:
        return None
    if agg == "mean":
        return sm.f32(welford_mean(xs))          # RStats keeps the window mean as float
    if agg == "median":
        return sm.f32(statistics.median(xs))
    k = int(len(xs) * trim)
    xs = sorted(xs)[k:len(xs) - k] or sorted(xs)
    return sm.f32(sum(xs) / len(xs))


def session_baseline(sess: Session, opt: Options) -> float | None:
    if opt.baseline == "session":
        b = (sess.meta.get("cap") or {}).get("baseline_counts")
        if b is None:
            raise SystemExit(f"session {rc.session_hex(sess.session)} has no baseline_counts "
                             "(no session record, e.g. CSV input, or none captured): use --baseline auto or a number")
        return float(b)
    if opt.baseline == "auto":
        t0 = sess.samples[0]["uptime_ms"]
        caps = [s["cap"] for s in sess.samples if s["cap"] is not None and s["uptime_ms"] - t0 < opt.baseline_s * 1000]
        if not caps:
            raise SystemExit(f"session {rc.session_hex(sess.session)}: no capacitance sample in the first "
                             f"{opt.baseline_s:g} s for --baseline auto")
        return sum(caps) / len(caps)
    return float(opt.baseline)


# ---------------------------------------------------------------- replay
def windows(sess: Session, opt: Options):
    """Yield (end_uptime_ms, window_ms, samples) per non-empty window."""
    period = sess.period_ms()
    step = period * opt.decimate
    window_ms = round((opt.window or sess.meta.get("window_s") or 2) * 1000)
    if window_ms <= 0 or window_ms % step:
        raise SystemExit(f"--window {window_ms / 1000:g} s is not a multiple of the capture period "
                         f"{period} ms x decimate {opt.decimate}")
    t0 = sess.samples[0]["uptime_ms"]
    keep = [s for s in sess.samples if round((s["uptime_ms"] - t0) / period) % opt.decimate == 0]
    for k, group in itertools.groupby(keep, key=lambda s: (s["uptime_ms"] - t0) // window_ms):
        yield t0 + (k + 1) * window_ms, window_ms, list(group)


def replay_session(sess: Session, opt: Options) -> list:
    meta_res = sess.meta.get("res") or {}
    bits, gain, vref = meta_res.get("bits", sm.ADC_BITS), meta_res.get("gain", sm.ADC_GAIN), \
        meta_res.get("vref_v", sm.ADC_VREF_V)
    params = make_params(opt.overrides, None if opt.defaults else sess.meta.get("params"))
    det = Detector(params)
    base = session_baseline(sess, opt)
    rows = []
    for end_ms, window_ms, ss in windows(sess, opt):
        caps = [s["cap"] for s in ss if s["cap"] is not None]
        cap = aggregate(caps, opt.agg, opt.trim)
        cap_pct = sm.capacitive_delta_pct(base, cap) if cap is not None else math.nan
        ohms = []
        for ch in ("res0", "res1"):
            v = aggregate([sm.code_to_volts(s[ch], bits, gain, vref) for s in ss if s[ch] is not None],
                          opt.agg, opt.trim)
            est = sm.resistance_from_volts(v, gain) if v is not None else None
            ohms.append(est[0] if est else None)
        res = sm.combine_resistance(*ohms)
        temps = [s["t0"] / 256.0 for s in ss if s["t0"] is not None]
        out = det.step(cap_pct, res)
        last = ss[-1]
        utc = last["utc_ms"] + (end_ms - last["uptime_ms"]) if last["utc_ms"] else None
        rows.append({"session": rc.session_hex(sess.session), "boot": sess.boot, "uptime_s": end_ms / 1000.0,
                     "window_s": window_ms / 1000.0,
                     "utc_ms": utc, "samples": len(ss), "cap_n": len(caps), "cap_code": cap,
                     "cap_delta_pct": cap_pct, "res_log10": res,
                     "temp_c": sum(temps) / len(temps) if temps else math.nan,
                     "heater_on": any(s["heater_on"] for s in ss), "state": int(out.state),
                     "state_name": out.state.label, "thickness_mm": out.thickness_mm,
                     "defrost_request": out.defrost_request})
    return rows


def replay(sessions: list, opt: Options) -> list:
    return [r for s in sessions for r in replay_session(s, opt)]


# ---------------------------------------------------------------- output
def _fmt(v, nd):
    if v is None or (isinstance(v, float) and not math.isfinite(v)):
        return ""
    t = f"{v:.{nd}f}"
    return t[1:] if t.startswith("-") and float(t) == 0 else t


def write_timeline(rows: list, fh) -> None:
    w = csv.writer(fh, lineterminator="\n")
    w.writerow(TIMELINE_COLUMNS)
    for r in rows:
        w.writerow([r["session"], r["boot"], _fmt(r["uptime_s"], 1),
                    rc.iso_ms(r["utc_ms"]) if r["utc_ms"] else "", r["samples"], r["cap_n"], _fmt(r["cap_code"], 1),
                    _fmt(r["cap_delta_pct"], 3), _fmt(r["res_log10"], 4), _fmt(r["temp_c"], 2),
                    int(r["heater_on"]), r["state"], r["state_name"], _fmt(r["thickness_mm"], 3),
                    int(r["defrost_request"])])


def summarize(rows: list) -> dict:
    """State changes (not counting the start-up out of "unknown" in each session), first defrost request,
    changes per hour over the replayed time (windows with data only)."""
    changes, first_defrost = [], None
    hours = sum(r["window_s"] for r in rows) / 3600.0
    for _, group in itertools.groupby(rows, key=lambda r: r["session"]):
        prev, known = State.UNKNOWN, False
        for r in group:
            st = State(r["state"])
            if st != prev:
                if known:
                    changes.append((r, prev, st))
                known = known or st != State.UNKNOWN
                prev = st
            if r["defrost_request"] and first_defrost is None:
                first_defrost = r
    return {"windows": len(rows), "hours": hours, "changes": changes, "first_defrost": first_defrost,
            "per_hour": len(changes) / hours if hours > 0 else 0.0}


def when(r: dict) -> str:
    t = f"{r['uptime_s']:.1f} s"
    return t + (f" ({rc.iso_ms(r['utc_ms'])})" if r["utc_ms"] else "")


def print_summary(s: dict) -> None:
    print(f"{s['windows']} windows, {s['hours'] * 60:.1f} min replayed; {len(s['changes'])} state changes "
          f"({s['per_hour']:.2f} per hour)")
    for r, a, b in s["changes"]:
        print(f"  {when(r)}  session {r['session']}: {a.label} -> {b.label}")
    fd = s["first_defrost"]
    print("first defrost request: " + (f"{when(fd)} (session {fd['session']}, thickness {fd['thickness_mm']:.2f} mm)"
                                       if fd else "none"))


def sweep_line(combo: dict, s: dict) -> str:
    head = " ".join(f"{k}={v}" for k, v in combo.items())
    fd = s["first_defrost"]
    first = {}
    for r, _, b in s["changes"]:
        first.setdefault(b.label, r["uptime_s"])
    firsts = " ".join(f"{k}@{v:.0f}s" for k, v in first.items())
    return (f"{head}: {s['windows']} windows, {len(s['changes'])} changes ({s['per_hour']:.2f}/h), "
            f"first defrost {'@%.0fs' % fd['uptime_s'] if fd else 'none'}; first: {firsts or '-'}")


def parse_sweeps(items) -> list:
    axes = []
    for it in items:
        if "=" not in it:
            raise SystemExit(f"--sweep {it}: use NAME=V1,V2,...")
        k, vs = it.split("=", 1)
        k = k.strip()
        if k not in SWEEP_KEYS and k not in PARAM_LIMITS:
            raise SystemExit(f"--sweep {k}: not one of {sorted(SWEEP_KEYS) + sorted(PARAM_LIMITS)}")
        conv = SWEEP_KEYS.get(k, float)
        try:
            vals = [conv(v.strip()) for v in vs.split(",") if v.strip()]
        except ValueError:
            raise SystemExit(f"--sweep {it}: bad value") from None
        if k == "agg" and any(v not in AGGS for v in vals):
            raise SystemExit(f"--sweep agg: one of {', '.join(AGGS)}")
        axes.append((k, vals))
    return axes


def run_sweep(sessions: list, base: Options, axes: list) -> list:
    lines = []
    for values in itertools.product(*(v for _, v in axes)):
        combo = dict(zip((k for k, _ in axes), values))
        opt = Options(**{**base.__dict__, "overrides": dict(base.overrides)})
        for k, v in combo.items():
            if k in SWEEP_KEYS:
                setattr(opt, k, v)
            else:
                opt.overrides[k] = v
        opt.overrides = parse_sets([f"{k}={v}" for k, v in opt.overrides.items()])   # range check
        lines.append(sweep_line({k: (f"{v:g}" if isinstance(v, float) else v) for k, v in combo.items()},
                                summarize(replay(sessions, opt))))
    return lines


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="+", help="capture .bin files and/or raw CSV exports")
    ap.add_argument("--window", type=float, help="window length in s (default: the session's window_s, else 2)")
    ap.add_argument("--agg", choices=AGGS, default="mean")
    ap.add_argument("--trim", type=float, default=0.1, help="--agg trimmed: fraction cut at each end (default 0.1)")
    ap.add_argument("--decimate", type=int, default=1, help="use every Nth sample only")
    ap.add_argument("--baseline", default="session", help="session (default), auto, or a cap code")
    ap.add_argument("--baseline-s", type=float, default=60.0, help="--baseline auto: seconds averaged (default 60)")
    ap.add_argument("--defaults", action="store_true", help="start from the default parameters, not the session's")
    ap.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help=f"one of {sorted(PARAM_LIMITS)}")
    ap.add_argument("--sweep", action="append", default=[], metavar="NAME=V1,V2")
    ap.add_argument("-o", "--output", help="timeline CSV (- = stdout)")
    a = ap.parse_args(argv)
    if a.decimate < 1:
        ap.error("--decimate must be at least 1")
    if not 0 <= a.trim < 0.5:
        ap.error("--trim must be 0 .. < 0.5")
    if a.baseline not in ("session", "auto"):
        try:
            if not float(a.baseline) > 0:
                raise ValueError
        except ValueError:
            ap.error("--baseline: session, auto or a positive number")
    opt = Options(a.window, a.agg, a.trim, a.decimate, a.baseline, a.baseline_s, a.defaults, parse_sets(a.set))
    sessions = load(a.inputs)
    if not sessions:
        raise SystemExit("no samples in the input")
    if a.sweep:
        for line in run_sweep(sessions, opt, parse_sweeps(a.sweep)):
            print(line)
        return 0
    rows = replay(sessions, opt)
    if a.output == "-":
        write_timeline(rows, sys.stdout)
    else:
        if a.output:
            with open(a.output, "w", encoding="utf-8", newline="") as fh:
                write_timeline(rows, fh)
        print_summary(summarize(rows))
    return 0


if __name__ == "__main__":
    sys.exit(main())
