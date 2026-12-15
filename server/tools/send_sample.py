"""Send synthetic IceSense data to a data server, exactly as a board would.

Uses the repo's simulator curve (simulator/scenario.py) and the real detection algorithm
(algorithm/icedetect.py), so states and thickness look like a board's. Run from the repo root.

    # 6 h of 2 s windows, uploaded like the board does (api/ingest.php):
    python server/tools/send_sample.py --url https://example.com/icesense --token AT-...

    # ... then keep uploading a new batch every 30 s (watch the dashboard update):
    python server/tools/send_sample.py --url ... --token AT-... --hours 1 --live

    # rows without a board clock (server places them by uptime):
    python server/tools/send_sample.py --url ... --token AT-... --no-clock

    # phone relay: a signed file like the board's "Save file" (import it on import.php) ...
    python server/tools/send_sample.py --token AT-... --relay-file relay.txt --window 60 --hours 24
    # ... or post the signed lines straight to api/relay.php, like the board's page does:
    python server/tools/send_sample.py --url ... --token AT-... --relay-post --window 60

The relay signature is HMAC-SHA256 over the exact JSON bytes, keyed with SHA-256(token).
"""
from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import math
import os
import random
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime, timezone

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)
from algorithm.icedetect import Detector  # noqa: E402
from simulator import scenario  # noqa: E402

CAP_BASE_COUNTS = 1.0e6


def iso(ms: int) -> str:
    return datetime.fromtimestamp(ms / 1000, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


class Board:
    """A virtual board: boot counter, uptime, detector and the current window's values."""

    def __init__(self, device_id: str, boot: int, boot_ms: int, window_s: float, cycle_s: float, seed: int):
        self.device_id, self.boot, self.boot_ms = device_id, boot, boot_ms
        self.window_ms = int(window_s * 1000)
        self.cycle_s = cycle_s
        self.rng = random.Random(seed)
        self.det = Detector()
        self.prev_state = None
        self.on_ms = [0, 0]           # main / capacitive PCB heater on-time since boot (firmware HeaterNow.onMs)
        self.was_on = [False, False]
        self.prev_t = None

    @staticmethod
    def res_scan(log10_ohm: float) -> tuple:
        """Like the resistive board (fw 0.12.1): each pull-up's log10 ohm (None at a rail, like the board leaves it
        out) and the pull-up whose reading is closest to Vcc/2."""
        vdd, ohm = 3.3, 10 ** log10_ohm
        volts = [vdd * ohm / (ohm + p) for p in (10e3, 100e3, 1e6)]
        err = (0.04, 0.0, -0.05)          # the ranges disagree a little on the board too (pull-up tolerance, ADC)
        logs = [round(math.log10(p * v / (vdd - v)) + e, 3) if 0.05 < v < 3.05 else None
                for p, v, e in zip((10e3, 100e3, 1e6), volts, err)]
        best = min(range(3), key=lambda i: abs(volts[i] - vdd / 2))
        return logs, (10000, 100000, 1000000)[best]

    def row(self, t_ms: int, clock: bool) -> dict:
        v = scenario.at((t_ms - self.boot_ms) / 1000, self.cycle_s, self.rng)
        cap, res = v["cap_delta_pct"], v["log10_ohm"]
        out = self.det.step(cap, res)
        state = int(out.state)
        trigger = "boot" if self.prev_state is None else ("change" if state != self.prev_state else "periodic")
        self.prev_state = state
        coil = v["temp_c"]
        on = [coil < 5.0, coil + 3.0 < 5.0]      # each heater on its own PCB temperature
        if self.prev_t is not None:
            for i in (0, 1):
                self.on_ms[i] += (t_ms - self.prev_t) if self.was_on[i] else 0
        self.prev_t, self.was_on = t_ms, on
        return {
            "uptime_ms": t_ms - self.boot_ms,
            "time_utc": iso(t_ms) if clock else None,
            "trigger": trigger,
            "state": state,
            "thickness_mm": round(out.thickness_mm, 3),
            "defrost_request": int(out.defrost_request),
            "heater_on": int(on[0]),
            "cap_delta_pct": round(cap, 3),
            "cap_counts": round(CAP_BASE_COUNTS / math.sqrt(1 + cap / 100), 1),
            "res_log10": round(res, 4),
            **{k: v for k, v in zip(("res_10k_log10", "res_100k_log10", "res_1m_log10"), self.res_scan(res)[0])
               if v is not None},
            "res_pullup_ohm": self.res_scan(res)[1],
            "temp_c": round(22.0 + 0.4 * math.sin(t_ms / 9.0e5) + self.rng.gauss(0, 0.1), 2),
            "chip_temp_c": round(41.0 + self.rng.gauss(0, 0.4), 1),
            "cap_temp_c": round(coil + 3.0, 2),
            "cap_heater_on": int(on[1]),
            "relay_on": None,             # no relay fitted
            "heater_on_time_ms": self.on_ms[0],
            "cap_heater_on_time_ms": self.on_ms[1],
        }

    def batch(self, rows: list, now_ms: int, clock: bool, relay: bool) -> dict:
        b = {
            "schema": 1, "device_id": self.device_id, "fw": "sample-0.1", "boot": self.boot,
            "uptime_ms": now_ms - self.boot_ms, "time_utc": iso(now_ms) if (clock or relay) else None,
            "clock": "ntp" if clock else ("manual" if relay else "none"), "window_s": self.window_ms / 1000,
            "heater_power_w": 0.208, "cap_heater_power_w": 0.5,   # W while on (config.h HEATER_*_POWER_W)
            "rows": rows,
        }
        if relay:
            b["source"] = "relay"
        else:
            b["status"] = {"rssi_dbm": -60 + self.rng.randint(-5, 5), "free_heap": 140000 + self.rng.randint(0, 5000)}
        return b


def sign_line(token: str, batch: dict) -> str:
    body = json.dumps(batch, separators=(",", ":"))
    key = hashlib.sha256(token.encode()).digest()
    return hmac.new(key, body.encode(), hashlib.sha256).hexdigest() + " " + body


def post(url: str, data: bytes, headers: dict) -> tuple[int, dict]:
    req = urllib.request.Request(url, data=data, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"{}")
        except ValueError:
            return e.code, {"error": "non-JSON reply"}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--url", help="server base URL, e.g. https://example.com/icesense")
    ap.add_argument("--token", required=True, help="the board's API token (AT-...)")
    ap.add_argument("--device", default="esp32-sample000001")
    ap.add_argument("--hours", type=float, default=6.0, help="history to generate, ending now")
    ap.add_argument("--window", type=float, default=2.0, help="seconds per row (board window; 60 = data log)")
    ap.add_argument("--batch", type=int, default=150, help="rows per request / relay line")
    ap.add_argument("--cycle-min", type=float, default=90.0, help="frost/defrost cycle length")
    ap.add_argument("--boot", type=int, default=1)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--no-clock", action="store_true", help="rows without time_utc (board clock not set)")
    ap.add_argument("--live", action="store_true", help="after the history, keep sending every 30 s")
    ap.add_argument("--relay-file", help="write signed relay lines to this file instead of uploading")
    ap.add_argument("--relay-post", action="store_true", help="post signed relay lines to api/relay.php")
    a = ap.parse_args()
    if not a.relay_file and not a.url:
        ap.error("--url is needed unless --relay-file is given")

    now = int(time.time() * 1000)
    start = now - int(a.hours * 3600 * 1000)
    board = Board(a.device, a.boot, start - 60000, a.window, a.cycle_min * 60, a.seed)
    clock = not a.no_clock
    relay = bool(a.relay_file or a.relay_post)
    rows = [board.row(t, clock) for t in range(start, now, board.window_ms)]
    batches = [rows[i:i + a.batch] for i in range(0, len(rows), a.batch)]
    print(f"{len(rows)} rows in {len(batches)} batches for {a.device}", file=sys.stderr)

    if a.relay_file:
        with open(a.relay_file, "w", encoding="utf-8") as f:
            for chunk in batches:
                f.write(sign_line(a.token, board.batch(chunk, now, clock, True)) + "\n")
        print(f"wrote {a.relay_file}", file=sys.stderr)
        return 0

    base = a.url.rstrip("/")
    totals = {"stored": 0, "duplicates": 0, "rejected": 0}

    def send(chunk: list, at_ms: int) -> bool:
        if relay:
            code, res = post(base + "/api/relay.php", (sign_line(a.token, board.batch(chunk, at_ms, clock, True)) + "\n").encode(),
                             {"Content-Type": "text/plain"})
        else:
            code, res = post(base + "/api/ingest.php", json.dumps(board.batch(chunk, at_ms, clock, False)).encode(),
                             {"Content-Type": "application/json", "Authorization": "Bearer " + a.token,
                              "X-Api-Token": a.token})
        if code != 200:
            print(f"HTTP {code}: {res}", file=sys.stderr)
            return False
        for k in totals:
            totals[k] += res.get(k, 0)
        return True

    for chunk in batches:
        if not send(chunk, now):
            return 1
    print(f"sent: {totals}", file=sys.stderr)

    if a.live:
        t = now
        while True:
            time.sleep(30)
            now = int(time.time() * 1000)
            fresh = [board.row(x, clock) for x in range(t, now, board.window_ms)]
            t += len(fresh) * board.window_ms
            if fresh and send(fresh, now):
                print(f"{iso(now)} +{len(fresh)} rows, totals {totals}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
