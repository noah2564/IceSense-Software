"""Virtual ICE-SENSE device.

Runs the real reference detector on a synthetic frost/defrost cycle and serves the SAME HTTP API
and the SAME web page as the ESP32 firmware (firmware/web/index.html), so the technician UI and the
lab tools can be developed without hardware.

    python -m simulator.device                 # http://localhost:8080, one cycle per 10 min
    python -m simulator.device --speed 20      # 20x faster
    python -m simulator.device --password pw   # HTTP basic auth, user "service"

HTTP API (identical on the firmware):
    GET  /api/state             current values, state, parameters
    GET  /api/history.csv       ring buffer of recent windows (?since=<uptime_s>: only newer rows), columns
                                uptime_s,state,state_name,thickness_mm,defrost_request,heater_on,cap_delta_pct,
                                cap_counts,res_log10,temp_c,chip_temp_c,cap_temp_c,cap_heater_on,relay_on,
                                heater_on_time_ms,cap_heater_on_time_ms (missing value = empty field)
    GET  /api/raw               latest single sample of every sensor ("Raw readings" tab; firmware may add
                                "amplitude_warning": true to the cap values, the simulator never does)
    POST /api/baseline          capture the clean-sensor baseline
    POST /api/params            set (partial) detection parameters
    POST /api/params/defaults   restore defaults
    POST /api/relay {"enabled"} enable / disable the defrost-request relay output
    POST /api/res/hold {"range"}       resistive board test: hold 10k|100k|1m pull-up on (2 min), or off
    POST /api/manual {"output", "mode"}  output test: relay|heater|cap_heater forced on|off, or auto (ends after 10 min)
    POST /api/restart           restart the device (simulator: only logged)
    GET  /api/log.csv           on-device data log (firmware: LittleFS, survives power cycles)
    POST /api/log               {"enabled", "interval_s", "retention_h"} (partial)
    POST /api/log/clear         delete the data log
    POST /api/time {"epoch_ms"} set the wall clock from the browser (ignored once NTP has synced)
    POST /api/wifi              {"ssid", "pass", "hostname"} (partial) join another WiFi / rename <name>.local
    GET  /api/wifi/scan         WiFi networks in range (firmware: asynchronous, poll while "running")
    GET  /api/console?from=N    serial console output from position N (&files=1 lists saved boots)
    POST /api/console {"save"}  opt-in: also keep each boot's console output in flash
    GET  /api/console/file?boot=N   one saved boot as text;  POST /api/console/clear  delete saved boots
    POST /api/led {"mode", "brightness"}  status LED: "on"|"auto"|"off", "low"|"high" (partial; firmware: NVS)
    POST /api/led/identify      status LED rainbow for 10 s (simulator: only reported in /api/state "led")
    GET  /api/server            data-server upload settings + status (the token only as "token_set")
    POST /api/server            {"enabled", "url", "token", "interval_s", "insecure"} (partial; "" token = keep)
    POST /api/server/test       connection test (GET <url>/api/ping.php); result in /api/state "server.test"
    POST /api/server/defaults   "Use firmware defaults": forget the saved settings (simulator: the --server-url /
                                --token presets are its firmware defaults, like secrets.h SERVER_URL / SERVER_TOKEN)
    GET  /api/phone-relay?since=last|all   data log as signed relay lines (schema/relay-format.md), 409 without
                                clock or token; headers X-Relay-Rows, X-Relay-Lines, X-Relay-Last ("boot:uptime_ms")
    POST /api/phone-relay/ack {"boot", "uptime_ms"}   the page has stored the lines up to there ("since=last")
    GET  /api/rawcap            raw capture status, sessions, upload (schema/rawcapture-format.md)
    POST /api/rawcap            {"action": "start", "rate_hz": 1|2|5|10, "duration_s": 0..2592000} (400; 409 if
                                running), {"action": "stop"}, {"action": "delete", "session": "<hex>"|"all"}
                                (409 for the running session, 404 unknown)
    GET  /api/rawcap/download?session=<hex>   the capture file (session record + blocks, lab/rawcapture.py)

The simulator pretends to join any network from its fixed scan list (any password); other SSIDs are
"network not found". The simulator keeps the data log in memory and counts uptime in simulated seconds.
The data-server upload only pretends to succeed unless started with --upload (then it really POSTs the windows
to <url>/api/ingest.php, e.g. a local `php -S` copy of server/); --server-url/--token preset the settings.
Raw capture: samples come from the same scenario (own random stream) turned into plausible chip codes
(FDC2214 code ~ 1/sqrt(capacitance), so the firmware's capacitiveDeltaPct() gives the scenario's change; resistance
as the board stores it, mV of the chosen pull-up range + its index; LM75A in 0.5 C steps). Its upload also pretends unless --upload (then
<url>/api/raw.php gets the binary blocks).
"""
from __future__ import annotations

import argparse
import base64
import collections
import hashlib
import hmac
import json
import math
import os
import random
import re
import ssl
import threading
import time
import urllib.error
import urllib.request
from dataclasses import asdict
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

from algorithm.icedetect import ALGORITHM_NAME, ALGORITHM_VERSION, Detector, Params, validate_params
from lab import rawcapture as rc
from lab import sensor_model as sm
from simulator import scenario

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB_INDEX = os.path.join(ROOT, "firmware", "web", "index.html")
CLEAN_COUNTS = 60000.0          # raw touch counts of the clean sensor (illustrative)
HISTORY_LEN = 900
CONSOLE_RING_BYTES = 32768      # firmware config_advanced.h CONSOLE_*
CONSOLE_CHUNK = 3072
CONSOLE_FILE_MAX = 256 * 1024
CONSOLE_KEEP_FILES = 4
LOG_COLUMNS = ["boot", "uptime_s", "time_utc", "trigger", "state", "state_name", "thickness_mm", "defrost_request",
               "heater_on", "cap_delta_pct", "cap_counts", "res_log10", "temp_c", "chip_temp_c", "cap_temp_c",
               "cap_heater_on", "relay_on", "heater_on_time_ms", "cap_heater_on_time_ms"]
LOG_LIMITS = {"interval_s": (2, 3600), "retention_h": (1, 24 * 366)}   # firmware: DataLog::kMin*/kMax*
LOG_FS_BYTES = 0x4A0000 - 64 * 1024                                    # firmware "logfs" partition minus reserve
LOG_BYTES_PER_RECORD = 115
SIM_NETWORKS = [{"ssid": "FactoryNet", "rssi_dbm": -52, "open": False},     # what /api/wifi/scan finds
                {"ssid": "Office", "rssi_dbm": -67, "open": False},
                {"ssid": "Guest", "rssi_dbm": -80, "open": True}]
SAMPLE_RATE_HZ = 10                                                         # firmware config.h
SIM_CHIP_TEMP_C = 41.3                                                      # no real chip: fixed value
MANUAL_OUTPUT_S = 600                                                       # firmware config.h MANUAL_OUTPUT_MS
LED_MODES = ("on", "auto", "off")                                          # status LED: firmware statusled::Mode
LED_AWAKE_S, LED_BOOT_SHOW_S, LED_IDENTIFY_S = 600, 15, 10                  # firmware config_advanced.h LED_*_MS
# The two heaters (firmware config.h HEATER_MAIN_* / HEATER_CAP_*; /api/state keys). The simulator reports both as
# fitted, like the relay, so the page can be tried (the firmware has PIN_HEATER_* -1 until they are wired).
HEATERS = ("heater", "cap_heater")
HEATER = {"enabled": True, "on_below_c": 5.0, "off_above_c": 8.0, "hard_max_c": 35.0}
# Power while on (config.h HEATER_*_POWER_W; the firmware's cap value is still unknown, 0.5 W stands in for it here).
HEATER_POWER_W = {"heater": 0.208, "cap_heater": 0.5}
# Sensor-board LM75A (cap_temp_c): the board sits on the coil, so the simulator reports the scenario's
# coil temperature for it, as the firmware host check does (both LM75s read the same stub value).
SERVER_INTERVAL = (10, 300)                                                 # firmware SERVER_INTERVAL_MIN/MAX_S
SERVER_BATCH_ROWS, RELAY_ROWS_PER_LINE = 100, 60                            # firmware config_advanced.h
TOKEN_RE = re.compile(r'^[!#-\[\]-~]{8,64}$')                                # firmware validToken(): printable, no " \\ space
# raw capture (firmware config_advanced.h RAW_*; schema/rawcapture-format.md)
RAW_RATES = (1, 2, 5, 10)
RAW_BLOCK_SAMPLES = 60
RAW_MAX_BYTES = 1572864
RAW_MAX_DURATION_S = 30 * 86400
RAW_UPLOAD_MIN_BLOCKS = 10
RAW_UPLOAD_MAX_BYTES = 32 * 1024
RAW_CLEAN_CODE = round(2 ** 28 * 10.26e6 / 43.4e6)     # FDC2214 code of the clean sensor (10.26 MHz, fREF 43.4 MHz)
RAW_CODE_K = RAW_CLEAN_CODE * math.sqrt(CLEAN_COUNTS)  # code = K / sqrt(counts): capacitiveDeltaPct() = counts change


class ApiError(Exception):
    """An API error with its HTTP status (ValueError is 400)."""
    def __init__(self, code: int, message: str):
        super().__init__(message)
        self.code = code


HOSTNAME_RE = re.compile(r"^[a-z0-9](?:[a-z0-9-]{0,30}[a-z0-9])?$")          # firmware validHostname()
# /api/history.csv columns and number formats (firmware historyCsv()); None = empty field
CSV_COLUMNS = ["uptime_s", "state", "state_name", "thickness_mm", "defrost_request", "heater_on",
               "cap_delta_pct", "cap_counts", "res_log10", "temp_c", "chip_temp_c", "cap_temp_c", "cap_heater_on",
               "relay_on", "heater_on_time_ms", "cap_heater_on_time_ms",
               "res_10k_log10", "res_100k_log10", "res_1m_log10"]   # the scan columns: chart history only
CSV_FORMATS = {"uptime_s": "{:.1f}", "thickness_mm": "{:.3f}", "cap_delta_pct": "{:.3f}", "cap_counts": "{:.1f}",
               "res_log10": "{:.4f}", "temp_c": "{:.2f}", "chip_temp_c": "{:.1f}", "cap_temp_c": "{:.2f}",
               "res_10k_log10": "{:.3f}", "res_100k_log10": "{:.3f}", "res_1m_log10": "{:.3f}"}



# Resistance board (firmware lib/resrange, config.h RES_*): each measurement reads every pull-up (the scan), then
# uses the one whose reading is closest to Vcc/2. The ADC reads whole millivolts, so a range far from its best
# span resolves the value coarsely, as on the board.
RES_PULLUPS = (10e3, 100e3, 1e6)
RES_RANGE_KEYS = ("10k", "100k", "1m")
RES_TEST_S = 120   # config.h RES_TEST_MS: the hold test ends by itself
RES_VDD_V, RES_OPEN_V, RES_SHORT_V = 3.3, 3.05, 0.05
RES_MEASURE_INTERVAL_MS = 2000   # sensor powered only while measured
RES_SCAN_KEYS = ("res_10k_log10", "res_100k_log10", "res_1m_log10")


def res_scan(ohm: float) -> tuple:
    """(volts per range, log10 ohm per range or None at a rail, index of the chosen range)."""
    volts = [round(RES_VDD_V * ohm / (ohm + p), 3) for p in RES_PULLUPS]
    logs = [round(math.log10(p * v / (RES_VDD_V - v)), 4) if RES_SHORT_V < v < RES_OPEN_V else None
            for p, v in zip(RES_PULLUPS, volts)]
    best = min(range(len(volts)), key=lambda r: abs(volts[r] - RES_VDD_V / 2))
    return volts, logs, best


class VirtualDevice:
    def __init__(self, device_id="sim-001", cycle_s=600.0, window_s=5.0, speed=1.0, seed=1,
                 auto_baseline=True, state_file=None):
        self.device_id = device_id
        self.cycle_s = cycle_s
        self.window_s = window_s
        self.speed = speed
        self.rng = random.Random(seed)
        self.lock = threading.RLock()
        self.state_file = state_file
        self.params = Params()
        self.det = Detector(self.params)
        self.t = 0.0                           # simulated uptime in seconds
        self.seq = 0
        self.boot_count = 1
        self.baseline_counts = None
        self.relay_enabled = False
        self.manual = {"relay": None, "heater": None, "cap_heater": None}   # (mode, until uptime_s); RAM only
        self.res_hold = None   # Diagnostics hold test: (range key, until t) or None
        self.heater_on_ms = dict.fromkeys(HEATERS, 0)   # total on-time since boot (firmware HeaterNow.onMs)
        self._heater_was_on = dict.fromkeys(HEATERS, False)
        self._heater_t = 0.0
        self.history = collections.deque(maxlen=HISTORY_LEN)
        self.last = None
        self.log_enabled, self.log_interval_s, self.log_retention_h = True, 60, 168
        self.log = collections.deque()
        self._log_boot_pending = True
        self._log_last_periodic = None
        self.clock_source = "none"             # "manual" (browser) or "ntp"
        self.clock_offset_s = 0.0
        self.sta_ssid, self.sta_pass, self.hostname = "", "", "icesense"   # firmware: NVS sta_ssid/sta_pass/mdns_host
        self.listeners = []                    # called with every new window dict (MQTT bridge, tests)
        self.console_save = False              # firmware: NVS con_save
        self._con = bytearray()                # last CONSOLE_RING_BYTES of output
        self._con_total = 0                    # bytes ever printed (positions in /api/console)
        self.console_files = {}                # boot -> saved text (firmware: /console/<boot>.txt on logfs)
        self.led_mode, self.led_brightness = "on", "low"   # firmware: NVS led_mode, led_bri
        self._led_identify_until = self._led_wake_until = -1.0   # simulated uptime s
        # data server (firmware: NVS srv_*, status in RAM); upload=True really sends (--upload)
        self.srv_defaults = {"enabled": False, "url": "", "token": "", "interval_s": 30, "insecure": False}
        self.srv = dict(self.srv_defaults)
        self.srv_saved = False                 # firmware: NVS srv_url exists (saved on the page)
        self.srv_status = {"state": "off", "last_ok_utc": None, "last_error": None, "last_http": None,
                           "sent_rows": 0, "lost_rows": 0, "retry_at": 0.0, "test": {"state": "none", "message": None}}
        self.upload = False
        self._srv_next_seq = 0                 # first window not yet sent
        self._srv_due = 0.0                    # time.monotonic() of the next upload round
        self.relay_pos = None                  # (boot, uptime_ms) of the last row a page stored (NVS rly_boot/rly_up)
        # raw capture (firmware: /raw/*.bin on logfs, NVS raw_*/rawup_*); in memory here
        self.raw_sessions = collections.OrderedDict()   # session hex -> dict, oldest first
        self.raw_active = None                 # session hex of the running capture
        self.raw_rate = 1
        self._raw_rng = random.Random(seed + 1000)   # own stream: the windows stay as without a capture
        self._live_rng = random.Random(seed + 2000)  # /api/live: own stream too
        self._tick_wall = time.monotonic()          # when the last window was made (live time in between)
        self._live_res = None                       # (2 s step, value): resistance is measured every 2 s
        self.raw_up = {"sent_blocks": 0, "lost_blocks": 0, "last_ok_utc": "", "last_error": "", "retry_at": 0.0,
                       "max_blocks": 1000}
        self._load_state()
        self._con_boot_start = 0
        self.con_print(f"\n{device_id} fw sim boot #{self.boot_count} (simulator: no sensors, no WiFi)\n")
        if auto_baseline and self.baseline_counts is None:
            self.baseline_counts = CLEAN_COUNTS

    # ---- persistence (the firmware keeps the same items in NVS) ----
    def _load_state(self):
        if not self.state_file or not os.path.exists(self.state_file):
            return
        with open(self.state_file, encoding="utf-8") as fh:
            d = json.load(fh)
        self.baseline_counts = d.get("baseline_counts")
        self.relay_enabled = bool(d.get("relay_enabled", False))
        self.params = Params(**{k: v for k, v in d.get("params", {}).items() if k in asdict(Params())})
        self.det.p = self.params
        self.boot_count = int(d.get("boot_count", 0)) + 1
        lg = d.get("log", {})
        self.log_enabled = bool(lg.get("enabled", True))
        self.log_interval_s = int(lg.get("interval_s", 60))
        self.log_retention_h = int(lg.get("retention_h", 168))
        net = d.get("net", {})
        self.sta_ssid, self.sta_pass = net.get("ssid", ""), net.get("pass", "")
        self.hostname = net.get("hostname", "icesense")
        self.console_save = bool(d.get("console_save", False))
        if d.get("server"):
            self.srv.update({k: v for k, v in d["server"].items() if k in self.srv})
            self.srv_saved = True
        rp = d.get("relay_pos")
        self.relay_pos = tuple(rp) if rp and rp[0] <= self.boot_count else None
        led = d.get("led", {})
        self.led_mode = led.get("mode", "on") if led.get("mode") in LED_MODES else "on"
        self.led_brightness = led.get("brightness", "low") if led.get("brightness") in ("low", "high") else "low"

    def _save_state(self):
        if not self.state_file:
            return
        with open(self.state_file, "w", encoding="utf-8") as fh:
            json.dump({"baseline_counts": self.baseline_counts, "relay_enabled": self.relay_enabled,
                       "params": asdict(self.params), "boot_count": self.boot_count,
                       "log": {"enabled": self.log_enabled, "interval_s": self.log_interval_s,
                               "retention_h": self.log_retention_h},
                       "net": {"ssid": self.sta_ssid, "pass": self.sta_pass, "hostname": self.hostname},
                       "console_save": self.console_save,
                       "led": {"mode": self.led_mode, "brightness": self.led_brightness},
                       "server": self.srv if self.srv_saved else None, "relay_pos": self.relay_pos}, fh)

    # ---- data log (same records and triggers as firmware logWindow()) ----
    def _utc(self) -> str:
        if self.clock_source == "none":
            return ""
        return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() + self.clock_offset_s))

    def _log_max_records(self) -> int:
        return max(1, self.log_retention_h * 3600 // self.log_interval_s)

    def _log_window(self, w: dict, changed: bool) -> None:
        if not self.log_enabled:
            return
        if self._log_boot_pending:
            trigger = "boot"
        elif changed:
            trigger = "change"
        elif self._log_last_periodic is None or w["uptime_s"] - self._log_last_periodic >= self.log_interval_s:
            trigger = "periodic"
        else:
            return
        self.log.append({"boot": self.boot_count, "uptime_s": w["uptime_s"], "time_utc": self._utc(),
                         "trigger": trigger, "state": w["state"], "state_name": w["state_name"],
                         "thickness_mm": w["thickness_mm"], "defrost_request": w["defrost_request"],
                         "heater_on": w["heater_on"], "cap_delta_pct": w["cap_delta_pct"], "cap_counts": w["cap_counts"],
                         "res_log10": w["res_log10"], "temp_c": w["temp_c"],
                         "chip_temp_c": SIM_CHIP_TEMP_C, "cap_temp_c": w["temp_c"],
                         "cap_heater_on": w["cap_heater_on"], "relay_on": w["relay_on"],
                         "heater_on_time_ms": w["heater_on_time_ms"],
                         "cap_heater_on_time_ms": w["cap_heater_on_time_ms"]})
        while len(self.log) > self._log_max_records():
            self.log.popleft()
        if trigger != "change":
            self._log_last_periodic = w["uptime_s"]
        self._log_boot_pending = False

    # ---- one measurement window ----
    def tick(self) -> dict:
        with self.lock:
            v = scenario.at(self.t, self.cycle_s, self.rng)
            counts = CLEAN_COUNTS * (1.0 + v["cap_delta_pct"] / 100.0)
            if self.baseline_counts:
                cap_pct = (counts - self.baseline_counts) / self.baseline_counts * 100.0
            else:
                cap_pct = float("nan")
            out = self.det.step(cap_pct, v["log10_ohm"])
            relay_on = self._relay_on(out.defrost_request)
            self._heater_account()
            w = {"uptime_s": round(self.t, 3), "seq": self.seq, "state": int(out.state),
                 "state_name": out.state.label, "thickness_mm": round(out.thickness_mm, 3),
                 "defrost_request": out.defrost_request, "relay_on": relay_on, "heater_on": self._heater_on("heater"),
                 "cap_heater_on": self._heater_on("cap_heater"), "heater_on_time_ms": self.heater_on_ms["heater"],
                 "cap_heater_on_time_ms": self.heater_on_ms["cap_heater"],
                 "cap_delta_pct": None if math.isnan(cap_pct) else round(cap_pct, 3),
                 "res_log10": round(v["log10_ohm"], 4), "temp_c": round(v["temp_c"], 3),
                 "cap_counts": round(counts, 1)}
            w.update(zip(RES_SCAN_KEYS, res_scan(10 ** v["log10_ohm"])[1]))
            prev = self.last
            changed = prev is not None and (prev["state"] != w["state"] or
                                            prev["defrost_request"] != w["defrost_request"])
            w["trigger"] = "boot" if prev is None else "change" if changed else "periodic"
            w["time_utc"] = self._utc() or None
            self.history.append(w)
            self.last = w
            self._raw_tick()
            self._log_window(w, changed)
            cap = "nan" if w["cap_delta_pct"] is None else f"{w['cap_delta_pct']:.2f}"
            self.con_print(f"{w['state_name']} thick={w['thickness_mm']:.2f} mm defrost={int(w['defrost_request'])} "
                           f"cap={cap}% R={w['res_log10']:.2f} temp={w['temp_c']:.1f} counts={counts:.0f}\n")
            self.t += self.window_s
            self.seq += 1
            self._tick_wall = time.monotonic()
        for fn in list(self.listeners):
            fn(w)
        return w

    # ---- API operations ----
    def state_json(self) -> dict:
        with self.lock:
            w = self.last or {"state": 0, "state_name": "unknown", "thickness_mm": 0.0,
                              "defrost_request": False, "relay_on": False, "cap_delta_pct": None,
                              "res_log10": None, "temp_c": None, "cap_counts": None}
            return {
                "device_id": self.device_id, "simulated": True, "fw": "sim",
                "algorithm": {"name": ALGORITHM_NAME, "version": ALGORITHM_VERSION},
                "uptime_s": int(self.t), "boot_count": self.boot_count,
                "last_restart": {"reason": "power_on"},
                "internal_temp_c": SIM_CHIP_TEMP_C,
                **({"cap_temp_c": w["temp_c"]} if w["temp_c"] is not None else {}),
                "state": w["state"], "state_name": w["state_name"],
                "thickness_mm": w["thickness_mm"], "thickness_calibrated": False,
                "defrost_request": w["defrost_request"],
                "raw": {"cap_delta_pct": w["cap_delta_pct"], "cap_counts": w["cap_counts"],
                        "res_log10": w["res_log10"], "temp_c": w["temp_c"],
                        # firmware: pull-up range behind res_log10 (the one closest to Vcc/2)
                        "res_pullup_ohm": (int(RES_PULLUPS[res_scan(10 ** w["res_log10"])[2]])
                                           if w["res_log10"] is not None else None)},
                "baseline": {"captured": self.baseline_counts is not None,
                             "cap_counts": self.baseline_counts or 0},
                "relay": {"enabled": self.relay_enabled, "on": self._relay_on(w["defrost_request"]), "fitted": True,
                          **self._manual_json("relay")},
                **{k: {"fitted": True, "on": self._heater_on(k), **HEATER, "on_time_ms": self.heater_on_ms[k],
                       "power_w": HEATER_POWER_W[k],
                       "energy_wh": round(self.heater_on_ms[k] * HEATER_POWER_W[k] / 3.6e6, 6),
                       **self._manual_json(k)} for k in HEATERS},
                "params": asdict(self.params),
                "net": self.net_status(),
                "clock": {"set": self.clock_source != "none", "source": self.clock_source,
                          "utc": self._utc() or None},
                "log": self.log_status(),
                "led": self._led_json(w),
                "server": self.server_json(),
            }

    # ---- status LED (firmware: lib/statusled + ledJson()); the simulator only reports what it would show ----
    def _led_json(self, w: dict) -> dict:
        if self.baseline_counts is None:
            main = "no_baseline"
        elif not w["state"]:
            main = "starting"
        elif w["defrost_request"]:
            main = "defrost"
        else:
            main = w["state_name"]
        health = ["attention"] if any(self._manual_mode(k) for k in ("relay",) + HEATERS) else []
        identify = self.t < self._led_identify_until
        woken = self.t < self._led_wake_until
        lit = (self.led_mode == "on" or identify or woken or
               (self.led_mode == "off" and self.t < LED_BOOT_SHOW_S) or
               (self.led_mode == "auto" and (self.t < LED_AWAKE_S or main == "no_baseline")))
        return {"fitted": True, "mode": self.led_mode, "brightness": self.led_brightness, "lit": lit,
                "main": main, "health": health, "special": "identify" if identify else None}

    def set_led(self, d: dict) -> dict:
        mode, bri = d.get("mode", self.led_mode), d.get("brightness", self.led_brightness)
        if mode not in LED_MODES:
            raise ValueError("'mode' must be on, auto or off")
        if bri not in ("low", "high"):
            raise ValueError("'brightness' must be low or high")
        with self.lock:
            self.led_mode, self.led_brightness = mode, bri
            self._save_state()
        return self.state_json()

    def led_identify(self) -> dict:
        with self.lock:
            self._led_identify_until = self.t + LED_IDENTIFY_S
            self._led_wake_until = self.t + LED_IDENTIFY_S + LED_AWAKE_S
            self.con_print("[web] identify: status LED shows a rainbow\n")
        return self.state_json()

    def raw_json(self) -> dict:
        """Firmware rawJson(): the latest single sample per sensor. The simulator has no sample stream and no
        physical sensor model, so it reports the last window's values; FDC frequency/pF need the real front
        end and stay null. Resistance: the auto-range board's pull-up and ADC voltage for the window's value."""
        with self.lock:
            w = self.last
            seen = w is not None
            age = 0 if seen else None

            def entry(id_, name, part, values, ok=seen):
                return {"id": id_, "name": name, "part": part, "ok": ok,
                        "error": None if ok else "no reading", "age_ms": age, "values": values}
            temp = w["temp_c"] if seen else None
            res = {"volts": None, "pullup_ohm": None, "ohm": None, "switches": 0, "on_ms": 0,
                   "interval_ms": RES_MEASURE_INTERVAL_MS}
            if seen:
                ohm = 10 ** w["res_log10"]
                volts, logs, best = res_scan(ohm)
                res = {"volts": volts[best], "pullup_ohm": int(RES_PULLUPS[best]), "ohm": round(ohm, 1),
                       **{k: None if l is None else round(10 ** l, 1)
                          for k, l in zip(("ohm_10k", "ohm_100k", "ohm_1m"), logs)},
                       "open": False, "short": False, "switches": 0, "on_ms": 40,
                       "interval_ms": RES_MEASURE_INTERVAL_MS}
            if self.res_hold and self.t >= self.res_hold[1]:
                self.res_hold = None
                self.con_print("[res] pull-up hold test ended: sensor unpowered, normal readings again\n")
            if self.res_hold:   # firmware: values.hold while one pull-up is held on
                i = RES_RANGE_KEYS.index(self.res_hold[0])
                ohm = 10 ** w["res_log10"] if seen else 1e5
                v = round(RES_VDD_V * ohm / (ohm + RES_PULLUPS[i]), 3)
                res["hold"] = {"range": self.res_hold[0], "pullup_ohm": int(RES_PULLUPS[i]), "volts": v,
                               "ohm": round(RES_PULLUPS[i] * v / (RES_VDD_V - v), 1) if RES_SHORT_V < v < RES_OPEN_V else None,
                               "left_ms": max(0, int((self.res_hold[1] - self.t) * 1000))}
            return {"uptime_ms": int(self.t * 1000), "samples": self.seq * int(self.window_s * SAMPLE_RATE_HZ),
                    "sample_rate_hz": SAMPLE_RATE_HZ, "sensors": [
                        entry("temp_main", "Main PCB temperature", "LM75A, Wire 0x48", {"temp_c": temp}),
                        entry("temp_cap", "Capacitive temperature", "LM75A, Wire1 0x48", {"temp_c": temp}),
                        {**entry("temp_chip", "SoC temperature", "ESP32-S3 internal sensor",
                                 {"temp_c": SIM_CHIP_TEMP_C}, ok=True), "age_ms": 0},
                        entry("cap", "Capacitance", "FDC2214 CH0, Wire1 0x2B",
                              {"code": round(w["cap_counts"]) if seen else None, "freq_hz": None,
                               "tank_pf": None, "sensor_pf": None, "status": "0x0008"}),
                        entry("res", "Resistance", "10k/100k/1M scan, ADC (simulated)", res)]}

    def live_json(self) -> dict:
        """Firmware liveJson() (GET /api/live, the page polls it at 4 Hz): capacitance and temperatures now,
        resistance from the latest 2 s measurement. Time = the last window + the real time since (x speed)."""
        with self.lock:
            t0 = self.t - self.window_s if self.last else self.t
            tl = t0 + min(self.window_s, (time.monotonic() - self._tick_wall) * self.speed)
            v = scenario.at(tl, self.cycle_s, self._live_rng)
            counts = CLEAN_COUNTS * (1.0 + v["cap_delta_pct"] / 100.0)
            step = int(tl * 1000 // RES_MEASURE_INTERVAL_MS)
            if not self._live_res or self._live_res[0] != step:
                rv = scenario.at(step * RES_MEASURE_INTERVAL_MS / 1000, self.cycle_s, self._live_rng)["log10_ohm"]
                self._live_res = (step, rv)
            rl = self._live_res[1]
            _, logs, best = res_scan(10 ** rl)
            base = self.baseline_counts
            return {"boot_count": self.boot_count, "uptime_ms": int(tl * 1000), "cap_counts": round(counts, 1),
                    "cap_delta_pct": round((counts - base) / base * 100.0, 3) if base else None,
                    "res_log10": round(rl, 3), "res_pullup_ohm": int(RES_PULLUPS[best]),
                    **{k: None if l is None else round(l, 3) for k, l in zip(RES_SCAN_KEYS, logs)},
                    "res_age_ms": int(tl * 1000) - step * RES_MEASURE_INTERVAL_MS,
                    "temp_c": round(v["temp_c"], 2), "cap_temp_c": round(v["temp_c"], 2), "chip_temp_c": SIM_CHIP_TEMP_C}

    # ---- serial console mirror (firmware: conRing + /api/console*) ----
    def con_print(self, text: str) -> None:
        b = text.encode()
        with self.lock:
            self._con += b
            del self._con[:-CONSOLE_RING_BYTES]
            self._con_total += len(b)
            if self.console_save:
                self._con_file_append(text)

    def _con_file_append(self, text: str) -> None:
        f = self.console_files.get(self.boot_count, "")
        if len(f) >= CONSOLE_FILE_MAX:
            return
        if not f:                                  # first write of this boot: keep only the newest boots
            for old in sorted(self.console_files)[:max(0, len(self.console_files) - CONSOLE_KEEP_FILES + 1)]:
                del self.console_files[old]
        if len(f) + len(text) > CONSOLE_FILE_MAX:
            text = "\n[... file full, the rest of this run is not saved ...]\n"
        self.console_files[self.boot_count] = f + text

    def console_json(self, start_at: int = 0, files: bool = False) -> dict:
        with self.lock:
            start = self._con_total - len(self._con)
            at = min(max(start_at, start), self._con_total)
            chunk = bytes(self._con[at - start:at - start + CONSOLE_CHUNK])
            d = {"start": start, "boot_start": self._con_boot_start, "from": at, "next": at + len(chunk),
                 "more": at + len(chunk) < self._con_total, "text": chunk.decode(errors="replace"),
                 "save": self.console_save, "boot": self.boot_count}
            if files:
                d["files"] = [{"boot": b, "bytes": len(t.encode())} for b, t in sorted(self.console_files.items())]
            return d

    def set_console(self, d: dict) -> dict:
        if not isinstance(d.get("save"), bool):
            raise ValueError("'save' must be true or false")
        with self.lock:
            if d["save"] and not self.console_save and self.boot_count not in self.console_files:
                self.console_save = True
                start = self._con_total - len(self._con)
                self._con_file_append(bytes(self._con[max(self._con_boot_start - start, 0):]).decode(errors="replace"))
            self.console_save = d["save"]
            self._save_state()
            out = self.console_json(self._con_total, files=True)
        return {k: out[k] for k in ("save", "boot", "files")}

    def console_file(self, boot: int) -> str | None:
        with self.lock:
            return self.console_files.get(boot)

    def clear_console_files(self) -> dict:
        with self.lock:
            self.console_files.clear()
        return {"save": self.console_save, "boot": self.boot_count, "files": []}

    # ---- WiFi station + mDNS name (firmware: /api/wifi, /api/wifi/scan) ----
    def net_status(self) -> dict:
        known = {n["ssid"]: n for n in SIM_NETWORKS}
        up = self.sta_ssid in known
        st = {"sta_ssid": self.sta_ssid, "sta_connected": up,
              "sta_status": "not configured" if not self.sta_ssid else "connected" if up else "network not found",
              "ap_ssid": "icesense-" + self.device_id[-4:], "ap_ip": "192.168.4.1", "hostname": self.hostname,
              "device_name": "icesense-" + self.device_id[-4:],
              "mqtt_connected": False}
        if up:
            st.update(sta_ip="192.168.1.77", rssi_dbm=known[self.sta_ssid]["rssi_dbm"])
        return st

    def wifi_scan(self) -> dict:
        return {"running": False, "networks": [dict(n) for n in SIM_NETWORKS]}

    def set_wifi(self, d: dict) -> dict:
        ssid, pw, host = d.get("ssid"), d.get("pass"), d.get("hostname")
        new_host = self.hostname
        if host is not None:
            if not isinstance(host, str) or len(host) > 32:
                raise ValueError("'hostname' must be text of at most 32 characters")
            new_host = host.lower()
            if not HOSTNAME_RE.match(new_host):
                raise ValueError("'hostname': letters, digits and '-' only, not starting or ending with '-'")
        new_ssid, new_pass = self.sta_ssid, self.sta_pass
        if pw is not None and ssid is None:
            raise ValueError("'pass' needs 'ssid'")
        if ssid is not None:
            if not isinstance(ssid, str) or len(ssid.encode()) > 32:
                raise ValueError("'ssid' must be text of at most 32 characters")
            same, new_ssid = ssid == self.sta_ssid, ssid
            if not ssid:
                new_pass = ""
            elif pw is not None:
                if not isinstance(pw, str) or (pw and not 8 <= len(pw.encode()) <= 64):
                    raise ValueError("'pass' must be empty (open network) or 8-64 characters")
                new_pass = pw
            elif not same:
                raise ValueError("'pass' is required for a new network (\"\" for an open one)")
        with self.lock:
            self.sta_ssid, self.sta_pass, self.hostname = new_ssid, new_pass, new_host
            self._save_state()
        return self.state_json()

    def log_status(self) -> dict:
        n = len(self.log)
        used = n * LOG_BYTES_PER_RECORD
        cap_records = n + max(0, LOG_FS_BYTES - used) // LOG_BYTES_PER_RECORD
        return {"ready": True, "enabled": self.log_enabled, "interval_s": self.log_interval_s,
                "retention_h": self.log_retention_h, "records": n, "bytes": used,
                "segments": (n + 511) // 512, "write_errors": 0,
                "capacity_h": round(cap_records * self.log_interval_s / 3600, 1),
                "fs_total_bytes": 0x4A0000, "fs_used_bytes": used + 24000}

    def log_csv(self) -> str:
        with self.lock:
            rows = list(self.log)
        lines = [",".join(LOG_COLUMNS)]
        for r in rows:
            lines.append(",".join(
                "" if r[c] is None else ("1" if r[c] is True else "0" if r[c] is False else str(r[c]))
                for c in LOG_COLUMNS))
        return "\n".join(lines) + "\n"

    def set_log(self, d: dict) -> dict:
        enabled = d.get("enabled", self.log_enabled)
        if not isinstance(enabled, bool):
            raise ValueError("'enabled' must be true or false")
        vals = {}
        for k, (lo, hi) in LOG_LIMITS.items():
            v = d.get(k, getattr(self, "log_" + k))
            if isinstance(v, bool) or not isinstance(v, int) or not lo <= v <= hi:
                raise ValueError(f"{k} must be a whole number {lo}..{hi}")
            vals[k] = v
        with self.lock:
            self.log_enabled = enabled
            self.log_interval_s, self.log_retention_h = vals["interval_s"], vals["retention_h"]
            while len(self.log) > self._log_max_records():
                self.log.popleft()
            self._save_state()
        return self.state_json()

    def clear_log(self) -> dict:
        with self.lock:
            self.log.clear()
            self._log_last_periodic = None
        return self.state_json()

    def set_time(self, d: dict) -> dict:
        ms = d.get("epoch_ms")
        if isinstance(ms, bool) or not isinstance(ms, (int, float)) or not 1.7e12 <= ms <= 4.1e12:
            raise ValueError("'epoch_ms' must be the current time in ms since 1970")
        with self.lock:
            if self.clock_source != "ntp":
                self.clock_offset_s = ms / 1000.0 - time.time()
                self.clock_source = "manual"
        return self.state_json()

    @staticmethod
    def _csv_field(col: str, v) -> str:
        if v is None or (isinstance(v, float) and math.isnan(v)):
            return ""
        if isinstance(v, bool):
            return "1" if v else "0"
        return CSV_FORMATS[col].format(v) if col in CSV_FORMATS else str(v)

    def history_csv(self, since: float | None = None) -> str:
        """Firmware historyCsv(): all rows, or with since only rows with uptime_s > since (compared in tenths)."""
        with self.lock:
            rows = list(self.history)
        since_ds = round(since * 10) if since is not None else None
        lines = [",".join(CSV_COLUMNS)]
        for w in rows:
            if since_ds is not None and round(w["uptime_s"] * 10) <= since_ds:
                continue
            w = {**w, "chip_temp_c": SIM_CHIP_TEMP_C, "cap_temp_c": w["temp_c"]}
            lines.append(",".join(self._csv_field(c, w.get(c)) for c in CSV_COLUMNS))
        return "\n".join(lines) + "\n"

    def capture_baseline(self) -> dict:
        with self.lock:
            if self.last is None:
                raise ValueError("no measurement yet")
            recent = [w["cap_counts"] for w in list(self.history)[-5:]]
            self.baseline_counts = sum(recent) / len(recent)
            self.det.reset()
            self._save_state()
        return self.state_json()

    def set_params(self, d: dict) -> dict:
        err = validate_params(d)
        if err:
            raise ValueError(err)
        with self.lock:
            merged = {**asdict(self.params), **d}
            for k in ("confirm_windows", "defrost_on_windows", "defrost_off_windows"):
                merged[k] = int(merged[k])
            if merged["defrost_off_mm"] >= merged["defrost_on_mm"]:
                raise ValueError("defrost_off_mm must be below defrost_on_mm (hysteresis)")
            self.params = Params(**merged)
            self.det.p = self.params
            self._save_state()
        return self.state_json()

    # ---- manual output test (firmware setManual(): RAM only, automatic again after MANUAL_OUTPUT_S) ----
    def _manual_mode(self, output: str):
        m = self.manual[output]
        if m and self.t >= m[1]:
            self.manual[output] = m = None
            self.con_print(f"[out] manual {output} test ended: {output} automatic\n")
        return m[0] if m else None

    def _manual_json(self, output: str) -> dict:
        mode = self._manual_mode(output)
        return {"manual": mode, "manual_left_s": int(self.manual[output][1] - self.t)} if mode else {}

    def _relay_on(self, defrost_request: bool) -> bool:
        mode = self._manual_mode("relay")
        return mode == "on" if mode else bool(self.relay_enabled and defrost_request)

    def _heater_on(self, k: str) -> bool:       # no thermostat model: off unless forced on
        return self._manual_mode(k) == "on"

    def _heater_account(self) -> None:
        """Firmware heaterApply(): the state held since the previous call adds its time to the on-time."""
        dt_ms = round(max(0.0, self.t - self._heater_t) * 1000)
        for k in HEATERS:
            if self._heater_was_on[k]:
                self.heater_on_ms[k] += dt_ms
            self._heater_was_on[k] = self._heater_on(k)
        self._heater_t = self.t

    def set_manual(self, body: dict) -> dict:
        output, mode = body.get("output"), body.get("mode")
        if not isinstance(mode, str) or mode not in ("auto", "on", "off"):
            raise ValueError("'mode' must be auto, on or off")
        if not isinstance(output, str) or output not in self.manual:
            raise ValueError("'output' must be relay, heater or cap_heater")
        with self.lock:
            self._heater_account()
            self.manual[output] = None if mode == "auto" else (mode, self.t + MANUAL_OUTPUT_S)
            self._heater_account()
            self.con_print(f"[out] manual {output} test: {mode}\n")
        return self.state_json()

    def set_res_hold(self, body: dict) -> dict:
        """Firmware POST /api/res/hold: {"range": "10k"|"100k"|"1m"|"off"} holds that pull-up on for RES_TEST_S."""
        r = body.get("range")
        if not isinstance(r, str) or r not in RES_RANGE_KEYS + ("off",):
            raise ValueError("'range' must be 10k, 100k, 1m or off")
        with self.lock:
            self.res_hold = None if r == "off" else (r, self.t + RES_TEST_S)
            if r != "off":
                self.con_print(f"[res] pull-up hold test: {r} on for {RES_TEST_S} s, normal readings paused\n")
        return {"hold": None} if r == "off" else {"hold": r, "for_ms": RES_TEST_S * 1000}

    def restart(self) -> dict:
        self.con_print("[web] restart requested from the web page (simulator: ignored)\n")
        return {"restarting": True}

    def set_relay(self, enabled: bool) -> dict:
        with self.lock:
            self.relay_enabled = bool(enabled)
            self._save_state()
        return self.state_json()

    # ---- data server upload (firmware: srvStep()/srvRound() in the upload task, lib/serverlink) ----
    def server_json(self, nested: bool = False) -> dict:
        with self.lock:
            c, s = self.srv, self.srv_status
            first = self.history[0]["seq"] if self.history else self.seq
            queued = self.seq - max(self._srv_next_seq, first) if c["enabled"] else 0
            if not self.upload and c["enabled"]:          # pretend: every window goes out at once
                ok = bool(c["url"] and c["token"])
                st = {"state": "ok" if ok else "error", "last_error": None if ok else "Enter the server URL and the API token.",
                      "last_ok_utc": (self._utc() or None) if ok else None, "sent_rows": self.seq if ok else 0}
                queued = 0
            else:
                st = {"state": s["state"] if c["enabled"] else "off", "last_error": s["last_error"],
                      "last_ok_utc": s["last_ok_utc"], "sent_rows": s["sent_rows"]}
            retry = max(0, math.ceil(s["retry_at"] - time.monotonic())) if self.upload and c["enabled"] else 0
            t = {"state": st["state"], "last_ok_utc": st["last_ok_utc"],
                 "last_error": st["last_error"] if st["state"] == "error" else None, "last_http": s["last_http"],
                 **({"retry_in_s": retry} if retry else {}),
                 "queued_rows": max(0, queued), "lost_rows": s["lost_rows"], "sent_rows": st["sent_rows"],
                 "test": dict(s["test"])}
            o = {"enabled": c["enabled"], "url": c["url"], "token_set": bool(c["token"]),
                 "interval_s": c["interval_s"], "insecure": c["insecure"], "firmware_defaults": not self.srv_saved}
            return {**o, "status": t} if nested else {**o, **t}

    @staticmethod
    def check_url(url: str) -> str | None:
        """firmware serverlink::checkUrl() (after the trailing slashes are removed)"""
        if not url:
            return None
        if len(url) > 120:
            return "URL longer than 120 characters"
        if not url.startswith(("https://", "http://")):
            return "URL must start with https:// (or http:// for a test server)"
        host = url.split("://", 1)[1]
        if not host or host[0] in "/:":
            return "URL has no host name"
        if any(ch <= " " or ch in '"\\<>?#' for ch in url):
            return "URL must not contain spaces, quotes, ? or #"
        return None

    def set_server(self, d: dict) -> dict:
        with self.lock:
            c = dict(self.srv)
        for k in ("enabled", "insecure"):
            if k in d:
                if not isinstance(d[k], bool):
                    raise ValueError(f"'{k}' must be true or false")
                c[k] = d[k]
        if "interval_s" in d:
            v = d["interval_s"]
            if isinstance(v, bool) or not isinstance(v, int) or not SERVER_INTERVAL[0] <= v <= SERVER_INTERVAL[1]:
                raise ValueError("'interval_s' must be a whole number %d..%d" % SERVER_INTERVAL)
            c["interval_s"] = v
        if "url" in d:
            if not isinstance(d["url"], str) or len(d["url"]) > 120:
                raise ValueError("'url' must be text of at most 120 characters")
            c["url"] = d["url"].rstrip("/")
            err = self.check_url(c["url"])
            if err:
                raise ValueError(err)
        if "token" in d:
            if not isinstance(d["token"], str):
                raise ValueError("'token' must be text")
            if d["token"]:
                if not TOKEN_RE.match(d["token"]):
                    raise ValueError("'token': the API token from the server (AT-..., 8-64 characters, no spaces)")
                c["token"] = d["token"]
        if c["enabled"] and not (c["url"] and c["token"]):
            raise ValueError("enter the server URL and the API token before switching the upload on")
        with self.lock:
            if c["enabled"] and not self.srv["enabled"]:
                self._srv_next_seq = self.history[0]["seq"] if self.history else self.seq
            self.srv = c
            self.srv_saved = True
            self.srv_status["retry_at"] = 0.0
            self._srv_due = 0.0                            # new settings: send now
            if c["enabled"] and self.srv_status["state"] == "off":
                self.srv_status["state"] = "starting"
            self._save_state()
        self.con_print(f"[server] settings saved: upload {'on' if c['enabled'] else 'off'}, {c['url'] or 'no URL'}, "
                       f"every {c['interval_s']} s{'' if c['token'] else ', no API token'}"
                       f"{', server certificate NOT checked' if c['insecure'] else ''}\n")
        return self.state_json()

    def server_defaults(self) -> dict:
        """firmware POST /api/server/defaults: forget the saved settings, the built-in ones apply again."""
        with self.lock:
            self.srv = dict(self.srv_defaults)
            self.srv_saved = False
            self.srv_status.update(retry_at=0.0, state="starting" if self.srv["enabled"] else "off")
            self._srv_due = 0.0
            self._save_state()
        c = self.srv
        self.con_print(f"[server] saved settings removed, firmware defaults (secrets.h) apply: upload "
                       f"{'on' if c['enabled'] else 'off'}, {c['url'] or 'no URL'}\n")
        return self.state_json()

    def _http(self, c: dict, path: str, body: bytes | None = None, ctype="application/json", headers=None):
        """-> (status, reply dict or None, error text); status <= 0 = network error (firmware srvRequest())."""
        req = urllib.request.Request(c["url"] + path, data=body, method="POST" if body is not None else "GET",
                                     headers={"Authorization": "Bearer " + c["token"], "X-Api-Token": c["token"],
                                              "User-Agent": "IceSense/sim", "Content-Type": ctype, **(headers or {})})
        ctx = ssl._create_unverified_context() if c["insecure"] else None
        try:
            with urllib.request.urlopen(req, timeout=5, context=ctx) as r:
                code, raw, ctype = r.status, r.read(4097), r.headers.get("Content-Type", "")
        except urllib.error.HTTPError as e:
            code, raw, ctype = e.code, e.read(4097), e.headers.get("Content-Type", "")
        except (OSError, ValueError) as e:
            return -1, None, str(getattr(e, "reason", e))
        reply = None
        if ctype.startswith("application/json"):
            try:
                reply = json.loads(raw)
            except ValueError:
                pass
        if 200 <= code < 300 and not isinstance(reply, dict):
            return 0, None, "HTTP %d: the reply is not from the IceSense data server: check the URL" % code
        if code >= 300:
            return code, reply, "HTTP %d: %s" % (code, (reply or {}).get("error") or "error")
        return code, reply, None

    def _upload_row(self, w: dict) -> dict:
        return {"uptime_ms": round(w["uptime_s"] * 1000), "time_utc": w.get("time_utc"), "trigger": w.get("trigger"),
                "state": w["state"], "thickness_mm": w["thickness_mm"], "defrost_request": int(w["defrost_request"]),
                "heater_on": int(w["heater_on"]), "cap_delta_pct": w["cap_delta_pct"], "cap_counts": w["cap_counts"],
                "res_log10": w["res_log10"], "temp_c": w["temp_c"], "chip_temp_c": SIM_CHIP_TEMP_C,
                "cap_temp_c": w["temp_c"], "cap_heater_on": int(w["cap_heater_on"]), "relay_on": int(w["relay_on"]),
                "heater_on_time_ms": w["heater_on_time_ms"], "cap_heater_on_time_ms": w["cap_heater_on_time_ms"]}

    def _batch_head(self, source: str | None = None, window_s: float | None = None) -> dict:
        return {"schema": 1, **({"source": source} if source else {}), "device_id": self.device_id, "fw": "sim",
                "boot": self.boot_count, "uptime_ms": int(self.t * 1000), "time_utc": self._utc() or None,
                "clock": self.clock_source, "window_s": window_s or self.window_s,
                "heater_power_w": HEATER_POWER_W["heater"], "cap_heater_power_w": HEATER_POWER_W["cap_heater"]}

    def upload_step(self) -> None:
        """One pass of the upload task (--upload): test request, then an upload round when due."""
        with self.lock:
            c, test = dict(self.srv), self.srv_status["test"]["state"] == "running"
        if test:
            if not (c["url"] and c["token"]):
                st, msg = "failed", "Enter the server URL and the API token first."
            else:
                code, r, err = self._http(c, "/api/ping.php")
                st = "ok" if code == 200 and r and r.get("ok") else "failed"
                msg = 'Server reached, token "%s" accepted.' % r.get("token", "?") if st == "ok" else err or \
                    "The server answered, but not like the IceSense data server: check the URL."
            with self.lock:
                self.srv_status["test"] = {"state": st, "message": msg}
            self.con_print(f"[server] test: {msg}\n")
        if c["enabled"] and c["url"] and c["token"]:
            self.raw_upload_step(c)
        if not (c["enabled"] and c["url"] and c["token"]) or time.monotonic() < self._srv_due:
            return
        with self.lock:
            first = self.history[0]["seq"] if self.history else self.seq
            if self._srv_next_seq < first:
                self.srv_status["lost_rows"] += first - self._srv_next_seq
                self._srv_next_seq = first
            rows = [w for w in self.history if w["seq"] >= self._srv_next_seq][:SERVER_BATCH_ROWS]
            body = {**self._batch_head(), "rows": [self._upload_row(w) for w in rows]}
        interval = c["interval_s"] / self.speed
        if not rows:
            self._srv_due = time.monotonic() + interval
            return
        code, r, err = self._http(c, "/api/ingest.php", json.dumps(body).encode())
        with self.lock:
            s = self.srv_status
            s["last_http"] = code if code > 0 else None
            if 200 <= code < 300 or code in (400, 422):
                self._srv_next_seq = rows[-1]["seq"] + 1
                if code < 300:
                    s.update(state="ok", last_ok_utc=(r or {}).get("server_time"), last_error=None)
                    s["sent_rows"] += len(rows)
                else:
                    s["lost_rows"] += len(rows)
                s["retry_at"] = 0.0
                self._srv_due = time.monotonic() + (0 if len(rows) == SERVER_BATCH_ROWS else interval)
            else:   # network, 5xx, 401/403, 429 ...: keep the rows, try again later (firmware: back-off up to 5 min)
                wait = 300 if code in (401, 403, 429) or code == 0 else 30
                s.update(state="error", last_error=err)
                s["retry_at"] = self._srv_due = time.monotonic() + wait
        if err:
            self.con_print(f"[server] upload failed: {err}\n")

    def upload_loop(self, stop: threading.Event) -> None:
        while not stop.wait(0.2):
            self.upload_step()

    def server_test(self) -> dict:
        with self.lock:
            if self.upload:
                self.srv_status["test"] = {"state": "running", "message": None}
            else:
                self.srv_status["test"] = {"state": "ok", "message": "Simulator: nothing sent (start it with --upload "
                                                                       "to use a real server)."}
        return self.state_json()

    # ---- phone relay (firmware relayStream(), lib/serverlink RelayWriter) ----
    def _relay_row(self, r: dict, batch_boot: int) -> dict:
        row = {"uptime_ms": round(r["uptime_s"] * 1000), "time_utc": r["time_utc"] or None, "trigger": r["trigger"],
               "state": r["state"], "thickness_mm": r["thickness_mm"], "defrost_request": int(r["defrost_request"]),
               "heater_on": int(r["heater_on"]), "cap_delta_pct": r["cap_delta_pct"], "cap_counts": r["cap_counts"],
               "res_log10": r["res_log10"], "temp_c": r["temp_c"], "chip_temp_c": r["chip_temp_c"],
               "cap_temp_c": r["cap_temp_c"], "cap_heater_on": int(r["cap_heater_on"]), "relay_on": int(r["relay_on"]),
               "heater_on_time_ms": r["heater_on_time_ms"], "cap_heater_on_time_ms": r["cap_heater_on_time_ms"]}
        return {**({"boot": r["boot"]} if r["boot"] != batch_boot else {}), **row}

    def phone_relay(self, since: str) -> tuple[str, dict]:
        """-> (text, headers); ValueError("409 ...") when the clock or the token is missing."""
        with self.lock:
            if self.clock_source == "none":
                raise ValueError("409 the device clock is not set: reload this page (it sends this phone's time) "
                                 "and try again")
            if not self.srv["token"]:
                raise ValueError("409 no API token set on the device (Settings > Data server)")
            key = hashlib.sha256(self.srv["token"].encode()).digest()
            pos = self.relay_pos if since != "all" else None
            rows = [r for r in self.log if pos is None or (r["boot"], round(r["uptime_s"] * 1000)) > tuple(pos)]
            head = self._batch_head("relay", self.log_interval_s)
        lines, part = [], []

        def flush():
            if part:
                js = json.dumps({**head, "rows": [self._relay_row(r, head["boot"]) for r in part]},
                                separators=(",", ":")).encode()
                lines.append(hmac.new(key, js, hashlib.sha256).hexdigest() + " " + js.decode() + "\n")
                part.clear()
        for r in rows:
            if part and (part[0]["boot"] != r["boot"] or len(part) >= RELAY_ROWS_PER_LINE):
                flush()
            part.append(r)
        flush()
        hdr = {"X-Relay-Rows": str(len(rows)), "X-Relay-Lines": str(len(lines))}
        if rows:
            hdr["X-Relay-Last"] = "%d:%d" % (rows[-1]["boot"], round(rows[-1]["uptime_s"] * 1000))
        self.con_print(f"[relay] {len(rows)} rows in {len(lines)} signed lines for the page "
                       f"({'everything' if since == 'all' else 'since the last download'})\n")
        return "".join(lines), hdr

    def phone_relay_ack(self, d: dict) -> dict:
        b, u = d.get("boot"), d.get("uptime_ms")
        if any(isinstance(x, bool) or not isinstance(x, int) or x < 0 for x in (b, u)):
            raise ValueError("'boot' and 'uptime_ms' must be whole numbers")
        with self.lock:
            self.relay_pos = (b, u)
            self._save_state()
        return {"boot": b, "uptime_ms": u}

    # ---- raw capture (firmware: lib/rawcapture, /api/rawcap*; schema/rawcapture-format.md) ----
    def _raw_wall_ms(self, ts_s: float) -> int:
        """Unix ms of simulated uptime ts_s, 0 while the clock is not set."""
        if self.clock_source == "none":
            return 0
        return int((time.time() + self.clock_offset_s - (self.t - ts_s)) * 1000)

    def _raw_meta(self, hexid: str, rate: int) -> dict:
        base = RAW_CODE_K / math.sqrt(self.baseline_counts) if self.baseline_counts else None
        return {"format": rc.FORMAT, "device_id": self.device_id, "session": hexid, "fw": "sim",
                "boot": self.boot_count, "start_uptime_ms": int(round(self.t * 1000)),
                "start_utc": self._utc() or None, "clock": self.clock_source, "rate_hz": rate,
                "period_ms": 1000 // rate, "block_samples": RAW_BLOCK_SAMPLES, "window_s": self.window_s,
                "cap": {"chip": "FDC2214", "rcount": 24748, "settlecount": 10, "clock_dividers": 4097,
                        "fref_hz": 43400000, "tank_l_uh": 18.5, "tank_c_pf": 39.0,
                        "baseline_counts": None if base is None else round(base, 1)},
                "res": {"board": "autorange", "res0": "mv", "res1": "range", "pullup_ohm": list(sm.BOARD.pullup_ohm),
                        "series_ohm": sm.BOARD.series_ohm, "vdd_v": sm.BOARD.vdd_v, "offset_v": sm.BOARD.offset_v,
                        "open_v": sm.BOARD.open_v, "short_v": sm.BOARD.short_v},
                "temp": {"chip": "LM75A", "lsb_c": 1 / 256},
                "params": asdict(self.params)}

    def _raw_sample(self, ts_s: float) -> rc.Sample:
        v = scenario.at(ts_s, self.cycle_s, self._raw_rng)
        counts = CLEAN_COUNTS * (1.0 + v["cap_delta_pct"] / 100.0)
        cap = max(1, min(0x0FFFFFFF, round(RAW_CODE_K / math.sqrt(counts))))
        volts, _, best = res_scan(10 ** v["log10_ohm"])       # firmware: res0 = mV of the chosen range, res1 = range
        mv = round(min(volts[best], 3.1) * 1000)              # the ADC saturates ~3.1 V
        est = sm.convert(mv / 1000.0, best)
        sat = bool(est and (est[1] or est[2]))
        t = round(v["temp_c"] * 2) * 128                    # LM75A 9 bit: 0.5 C steps, stored in 1/256 C
        flags = rc.FLAGS_ALL_OK | (rc.FLAG_HEATER_ON if self._heater_on("heater") or self._heater_on("cap_heater") else 0) | (rc.FLAG_RES_SATURATED if sat else 0)
        return rc.Sample(flags, cap, mv, best, t, t)

    def _raw_flush(self, ses: dict) -> None:
        """Write the pending samples as one block (firmware: when 60 are in, or at the end of the session)."""
        if not ses["pending"]:
            return
        blk = rc.Block(int(ses["session"], 16), ses["next_seq"], self.boot_count, ses["pend_uptime_ms"],
                       ses["pend_utc_ms"], ses["period_ms"], ses["pending"])
        ses["blocks"].append((ses["next_seq"], rc.encode_block(blk)))
        ses["next_seq"] += 1
        ses["pending"] = []
        self._raw_pretend()
        self._raw_budget()

    def _raw_pretend(self) -> None:
        """Without --upload an enabled upload "sends" every written block at once (like the window upload)."""
        if not (self.srv["enabled"] and not self.upload and self.srv["url"] and self.srv["token"]):
            return
        for ses in self.raw_sessions.values():
            n = sum(1 for q, _ in ses["blocks"] if q >= ses["sent_seq"])
            if n:
                ses["sent_seq"] = ses["next_seq"]
                self.raw_up["sent_blocks"] += n
                self.raw_up["last_ok_utc"] = self._utc()

    def _raw_bytes(self, ses: dict) -> int:
        return len(ses["record"]) + sum(len(b) for _, b in ses["blocks"])

    def _raw_budget(self) -> None:
        """Over RAW_MAX_BYTES: drop the oldest blocks (not uploaded = lost), like the firmware deletes old parts."""
        while sum(self._raw_bytes(x) for x in self.raw_sessions.values()) > RAW_MAX_BYTES:
            ses = next((x for x in self.raw_sessions.values() if x["blocks"]), None)
            if ses is None:
                return
            seq, _ = ses["blocks"].pop(0)
            if seq >= ses["sent_seq"]:
                self.raw_up["lost_blocks"] += 1
                ses["sent_seq"] = seq + 1
            if not ses["blocks"] and ses["session"] != self.raw_active:
                del self.raw_sessions[ses["session"]]

    def _raw_tick(self) -> None:
        """Called by tick() (lock held): the samples of this window, [t, t + window_s)."""
        ses = self.raw_sessions.get(self.raw_active) if self.raw_active else None
        if ses is None:
            return
        end_ms = round((self.t + self.window_s) * 1000)
        while ses["next_ms"] < end_ms:
            if ses["end_t"] is not None and ses["next_ms"] >= ses["end_t"] * 1000:
                self._raw_stop("duration reached")
                return
            ts = ses["next_ms"] / 1000.0
            if not ses["pending"]:
                ses["pend_uptime_ms"], ses["pend_utc_ms"] = ses["next_ms"], self._raw_wall_ms(ts)
            ses["pending"].append(self._raw_sample(ts))
            ses["samples"] += 1
            ses["next_ms"] += ses["period_ms"]
            if len(ses["pending"]) >= RAW_BLOCK_SAMPLES:
                self._raw_flush(ses)

    def _raw_stop(self, why: str) -> None:
        ses = self.raw_sessions[self.raw_active]
        self._raw_flush(ses)
        self.raw_active = None
        ses["active"] = False
        self.con_print(f"[raw] capture {ses['session']} stopped ({why}): {ses['samples']} samples, "
                       f"{len(ses['blocks'])} blocks\n")

    def rawcap_json(self) -> dict:
        with self.lock:
            self._raw_pretend()
            ses = self.raw_sessions.get(self.raw_active) if self.raw_active else None
            c = self.srv
            pending = sum(1 for x in self.raw_sessions.values() for q, _ in x["blocks"] if q >= x["sent_seq"])
            return {"active": ses is not None, "session": ses["session"] if ses else None,
                    "rate_hz": ses["rate_hz"] if ses else self.raw_rate,
                    "started_uptime_s": round(ses["started_t"], 1) if ses else None,
                    "ends_in_s": max(0, math.ceil(ses["end_t"] - self.t)) if ses and ses["end_t"] is not None else None,
                    "samples": ses["samples"] if ses else 0, "blocks": len(ses["blocks"]) if ses else 0,
                    "bytes_used": sum(self._raw_bytes(x) for x in self.raw_sessions.values()),
                    "bytes_max": RAW_MAX_BYTES,
                    "sessions": [{"session": x["session"], "boot": x["boot"], "start_utc": x["start_utc"],
                                  "rate_hz": x["rate_hz"], "blocks": len(x["blocks"]), "bytes": self._raw_bytes(x),
                                  "active": x["session"] == self.raw_active} for x in self.raw_sessions.values()],
                    "upload": {"enabled": bool(c["enabled"]), "pending_blocks": pending,
                               "sent_blocks": self.raw_up["sent_blocks"], "lost_blocks": self.raw_up["lost_blocks"],
                               "last_ok_utc": self.raw_up["last_ok_utc"] or "",
                               "last_error": self.raw_up["last_error"] or ""}}

    def rawcap_post(self, d: dict) -> dict:
        """POST /api/rawcap. ValueError = 400, ApiError for 404 / 409."""
        act = d.get("action")
        with self.lock:
            if act == "start":
                rate, dur = d.get("rate_hz", 1), d.get("duration_s", 0)
                if isinstance(rate, bool) or rate not in RAW_RATES:
                    raise ValueError("'rate_hz' must be 1, 2, 5 or 10")
                if isinstance(dur, bool) or not isinstance(dur, int) or not 0 <= dur <= RAW_MAX_DURATION_S:
                    raise ValueError("'duration_s' must be a whole number 0..%d (0 = until stopped)" % RAW_MAX_DURATION_S)
                if self.raw_active:
                    raise ApiError(409, "a raw capture is already running")
                while True:
                    num = self._raw_rng.getrandbits(32)
                    if num and "%08x" % num not in self.raw_sessions:
                        break
                hexid = "%08x" % num
                meta = self._raw_meta(hexid, rate)
                self.raw_sessions[hexid] = {
                    "session": hexid, "boot": self.boot_count, "start_utc": meta["start_utc"], "rate_hz": rate,
                    "period_ms": 1000 // rate, "record": rc.encode_session(meta), "blocks": [], "next_seq": 0,
                    "sent_seq": 0, "pending": [], "pend_uptime_ms": 0, "pend_utc_ms": 0, "started_t": self.t,
                    "end_t": self.t + dur if dur else None, "next_ms": round(self.t * 1000), "samples": 0,
                    "active": True}
                self.raw_active, self.raw_rate = hexid, rate
                self.con_print(f"[raw] capture {hexid} started: {rate} Hz, "
                               f"{'until stopped' if not dur else '%d s' % dur}\n")
            elif act == "stop":
                if self.raw_active:
                    self._raw_stop("stopped on the page")
            elif act == "delete":
                which = d.get("session")
                if not isinstance(which, str):
                    raise ValueError("'session' must be a session id or \"all\"")
                if which == "all":
                    for k in [k for k in self.raw_sessions if k != self.raw_active]:
                        del self.raw_sessions[k]
                elif which == self.raw_active:
                    raise ApiError(409, "the running capture cannot be deleted: stop it first")
                elif which not in self.raw_sessions:
                    raise ApiError(404, "no such session")
                else:
                    del self.raw_sessions[which]
            else:
                raise ValueError("'action' must be start, stop or delete")
        return self.rawcap_json()

    def rawcap_download(self, hexid: str) -> bytes | None:
        """All written blocks of a session after its session record (the running block is not in the file yet)."""
        with self.lock:
            ses = self.raw_sessions.get(hexid)
            return None if ses is None else ses["record"] + b"".join(b for _, b in ses["blocks"])

    def raw_upload_step(self, c: dict) -> None:
        """--upload: send waiting blocks to <url>/api/raw.php (>= RAW_UPLOAD_MIN_BLOCKS or the session ended)."""
        with self.lock:
            if time.monotonic() < self.raw_up["retry_at"]:
                return
            for ses in self.raw_sessions.values():
                todo = [(q, b) for q, b in ses["blocks"] if q >= ses["sent_seq"]]
                if todo and (len(todo) >= RAW_UPLOAD_MIN_BLOCKS or ses["session"] != self.raw_active):
                    break
            else:
                return
            body, sent = bytearray(ses["record"]), []
            for q, b in todo[:self.raw_up["max_blocks"]]:
                if sent and len(body) + len(b) > RAW_UPLOAD_MAX_BYTES:
                    break
                body += b
                sent.append(q)
            hdr = {"X-Ice-Boot": str(self.boot_count), "X-Ice-Uptime-Ms": str(int(self.t * 1000))}
        code, r, err = self._http(c, "/api/raw.php", bytes(body), "application/octet-stream", hdr)
        with self.lock:
            u = self.raw_up
            if 200 <= code < 300 or code == 400:
                ses["sent_seq"] = max(ses["sent_seq"], sent[-1] + 1)
                if code < 300:
                    u["sent_blocks"] += len(sent)
                    u.update(last_ok_utc=(r or {}).get("server_time") or self._utc(), last_error="")
                else:
                    u["lost_blocks"] += len(sent)
                    u["last_error"] = err or "HTTP 400"
                u["max_blocks"] = 1000
            elif code == 413:
                u["max_blocks"] = max(1, len(sent) // 2)
                u["last_error"] = err
            else:
                u["last_error"] = err
                u["retry_at"] = time.monotonic() + (300 if code in (401, 403, 429) or code == 0 else 30) / self.speed
        if err:
            self.con_print(f"[raw] upload failed: {err}\n")

    def run(self, stop: threading.Event) -> None:
        while not stop.is_set():
            self.tick()
            stop.wait(self.window_s / self.speed)


def make_handler(dev: VirtualDevice, password: str | None, user="service"):
    with open(WEB_INDEX, "rb") as fh:
        page = fh.read()

    class Handler(BaseHTTPRequestHandler):
        server_version = "ice-sense-sim"

        def log_message(self, *a):  # quiet
            pass

        def _send(self, code, body: bytes, ctype="application/json", headers=None):
            self.send_response(code)
            for k, v in (headers or {}).items():
                self.send_header(k, v)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def _json(self, obj, code=200):
            self._send(code, json.dumps(obj).encode())

        def _authed(self) -> bool:
            if not password:
                return True
            h = self.headers.get("Authorization", "")
            if h.startswith("Basic "):
                try:
                    got = base64.b64decode(h[6:]).decode()
                except Exception:
                    got = ""
                if hmac.compare_digest(got, f"{user}:{password}"):
                    return True
            self.send_response(401)
            self.send_header("WWW-Authenticate", 'Basic realm="ice-sense"')
            self.send_header("Content-Length", "0")
            self.end_headers()
            return False

        def _body(self):
            n = int(self.headers.get("Content-Length") or 0)
            if n > 2048:
                raise ValueError("body too large")
            raw = self.rfile.read(n) if n else b"{}"
            obj = json.loads(raw or b"{}")
            if not isinstance(obj, dict):
                raise ValueError("JSON object expected")
            return obj

        def do_GET(self):
            if not self._authed():
                return
            if self.path in ("/", "/index.html"):
                self._send(200, page, "text/html; charset=utf-8")
            elif self.path == "/api/state":
                self._json(dev.state_json())
            elif urlsplit(self.path).path == "/api/history.csv":
                q = parse_qs(urlsplit(self.path).query)
                since = None
                if "since" in q:
                    try:
                        since = float(q["since"][0])
                    except ValueError:
                        since = 0.0          # firmware strtod(): unparseable -> 0
                    if not math.isfinite(since):
                        since = 0.0
                self._send(200, dev.history_csv(since).encode(), "text/csv")
            elif self.path == "/api/raw":
                self._json(dev.raw_json())
            elif self.path == "/api/live":
                self._json(dev.live_json())
            elif self.path == "/api/log.csv":
                self._send(200, dev.log_csv().encode(), "text/csv")
            elif self.path == "/api/wifi/scan":
                self._json(dev.wifi_scan())
            elif self.path == "/api/server":
                self._json(dev.server_json(nested=True))
            elif self.path == "/api/rawcap":
                self._json(dev.rawcap_json())
            elif urlsplit(self.path).path == "/api/rawcap/download":
                hexid = parse_qs(urlsplit(self.path).query).get("session", [""])[0]
                data = dev.rawcap_download(hexid) if hexid else None
                if not hexid:
                    self._send(400, b"'session' missing", "text/plain")
                elif data is None:
                    self._send(404, b"no such session", "text/plain")
                else:
                    self._send(200, data, "application/octet-stream",
                               {"Content-Disposition": f'attachment; filename="rawcap-{hexid}.bin"'})
            elif urlsplit(self.path).path == "/api/phone-relay":
                since = parse_qs(urlsplit(self.path).query).get("since", ["last"])[0]
                try:
                    text, hdr = dev.phone_relay(since)
                except ValueError as e:
                    self._send(409, str(e)[4:].encode(), "text/plain")
                    return
                self._send(200, text.encode(), "text/plain; charset=utf-8", hdr)
            elif urlsplit(self.path).path == "/api/console":
                q = parse_qs(urlsplit(self.path).query)
                try:
                    at = int(q.get("from", ["0"])[0])
                except ValueError:
                    at = 0
                self._json(dev.console_json(at, q.get("files") == ["1"]))
            elif urlsplit(self.path).path == "/api/console/file":
                q = parse_qs(urlsplit(self.path).query)
                text = dev.console_file(int(q["boot"][0])) if q.get("boot", [""])[0].isdigit() else None
                if text is None:
                    self._send(404, b"no saved console for that boot", "text/plain")
                else:
                    self._send(200, text.encode(), "text/plain; charset=utf-8")
            else:
                self._send(404, b"not found", "text/plain")

        def do_POST(self):
            if not self._authed():
                return
            try:
                body = self._body()
                if self.path == "/api/baseline":
                    self._json(dev.capture_baseline())
                elif self.path == "/api/params":
                    self._json(dev.set_params(body))
                elif self.path == "/api/params/defaults":
                    self._json(dev.set_params(asdict(Params())))
                elif self.path == "/api/relay":
                    if not isinstance(body.get("enabled"), bool):
                        raise ValueError("'enabled' must be true or false")
                    self._json(dev.set_relay(body["enabled"]))
                elif self.path == "/api/manual":
                    self._json(dev.set_manual(body))
                elif self.path == "/api/res/hold":
                    self._json(dev.set_res_hold(body))
                elif self.path == "/api/restart":
                    self._json(dev.restart())
                elif self.path == "/api/log":
                    self._json(dev.set_log(body))
                elif self.path == "/api/log/clear":
                    self._json(dev.clear_log())
                elif self.path == "/api/time":
                    self._json(dev.set_time(body))
                elif self.path == "/api/wifi":
                    self._json(dev.set_wifi(body))
                elif self.path == "/api/console":
                    self._json(dev.set_console(body))
                elif self.path == "/api/console/clear":
                    self._json(dev.clear_console_files())
                elif self.path == "/api/led":
                    self._json(dev.set_led(body))
                elif self.path == "/api/led/identify":
                    self._json(dev.led_identify())
                elif self.path == "/api/server":
                    self._json(dev.set_server(body))
                elif self.path == "/api/server/defaults":
                    self._json(dev.server_defaults())
                elif self.path == "/api/server/test":
                    self._json(dev.server_test())
                elif self.path == "/api/phone-relay/ack":
                    self._json(dev.phone_relay_ack(body))
                elif self.path == "/api/rawcap":
                    self._json(dev.rawcap_post(body))
                else:
                    self._send(404, b"not found", "text/plain")
            except ApiError as e:
                self._send(e.code, str(e).encode(), "text/plain")
            except (ValueError, json.JSONDecodeError) as e:
                self._send(400, str(e).encode(), "text/plain")

    return Handler


def serve(dev: VirtualDevice, host="127.0.0.1", port=8080, password=None):
    srv = ThreadingHTTPServer((host, port), make_handler(dev, password))
    srv.daemon_threads = True
    return srv


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--device-id", default="sim-001")
    ap.add_argument("--speed", type=float, default=1.0, help="simulated seconds per real second")
    ap.add_argument("--cycle", type=float, default=600.0, help="length of one frost/defrost cycle, simulated s")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--password", default=None, help="enable HTTP basic auth (user: service)")
    ap.add_argument("--no-auto-baseline", action="store_true",
                    help="start without baseline, like a fresh device: capture it on the web page")
    ap.add_argument("--state-file", default=None, help="persist baseline/params/relay like NVS does")
    ap.add_argument("--upload", action="store_true",
                    help="really send to the data server set on the page (else the upload only pretends)")
    ap.add_argument("--server-url", default=None, help="built-in data server URL, like secrets.h SERVER_URL (with --token: upload on until the page saves)")
    ap.add_argument("--token", default=None, help="built-in data server API token (AT-...), like secrets.h SERVER_TOKEN")
    args = ap.parse_args()
    dev = VirtualDevice(args.device_id, args.cycle, 2.0, args.speed, args.seed,
                        not args.no_auto_baseline, args.state_file)
    dev.upload = args.upload
    if args.server_url or args.token:        # the simulator's "secrets.h": defaults until the page saves settings
        url, tok = (args.server_url or "").rstrip("/"), args.token or ""
        err = dev.check_url(url) or (None if not tok or TOKEN_RE.match(tok) else "not an API token (AT-...)")
        if err:
            ap.error(f"--server-url / --token: {err}")
        dev.srv_defaults = {**dev.srv_defaults, "url": url, "token": tok, "enabled": bool(url and tok)}
        if not dev.srv_saved:
            dev.server_defaults()
    stop = threading.Event()
    threading.Thread(target=dev.run, args=(stop,), daemon=True).start()
    if args.upload:
        threading.Thread(target=dev.upload_loop, args=(stop,), daemon=True).start()
    srv = serve(dev, args.host, args.port, args.password)
    print(f"virtual device on http://{args.host}:{args.port}  (speed x{args.speed:g}, cycle {args.cycle:g} s)")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()


if __name__ == "__main__":
    main()
