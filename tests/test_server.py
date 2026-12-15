"""Data server (server/): end-to-end over HTTP against `php -S` on a temp copy.

Covers first run (503 until configured, setup key), API tokens on api/ingest.php,
device claims, duplicates and row rejections, time placement, the phone relay
(signatures, CORS, claiming, same-boot times), series, export, the devices API,
raw capture uploads (api/raw.php) with their export and page, and the pages. Skipped when no `php` (8.1+, pdo_sqlite) is on PATH; set PHP=/path/to/php
to pick one. The steps share one server and run in file order.
"""
import csv
import hashlib
import hmac
import io
import json
import os
import re
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib
from datetime import datetime, timezone
from http.cookiejar import CookieJar
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]
PHP = os.environ.get("PHP") or shutil.which("php")
pytestmark = pytest.mark.skipif(PHP is None, reason="php not found (set PHP=/path/to/php)")

SETUP_KEY = "test-setup-key-0123456789"
ADMIN = ("boss", "Sup3r-Long-Pass!")
EXPORT_COLUMNS = ["boot", "uptime_s", "time_utc", "trigger", "state", "state_name", "thickness_mm",
                  "defrost_request", "heater_on", "cap_delta_pct", "cap_counts", "res_log10", "temp_c",
                  "chip_temp_c", "cap_temp_c", "cap_heater_on", "relay_on", "heater_on_time_ms",
                  "cap_heater_on_time_ms", "device_id", "time_source", "heater_power_w", "cap_heater_power_w"]


# ---------------------------------------------------------------- helpers

class Http:
    """Tiny client: cookies, no automatic redirects, errors returned not raised."""

    class _NoRedirect(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, *a, **k):
            return None

    def __init__(self, base):
        self.base = base
        self.jar = CookieJar()
        self.op = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(self.jar), self._NoRedirect)

    def req(self, method, path, body=None, headers=None, form=None):
        headers = dict(headers or {})
        if form is not None:
            body = urllib.parse.urlencode(form).encode()
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        elif isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
            headers.setdefault("Content-Type", "application/json")
        elif isinstance(body, str):
            body = body.encode()
        r = urllib.request.Request(self.base + "/" + path, data=body, method=method, headers=headers)
        try:
            with self.op.open(r, timeout=30) as res:
                return res.status, res.headers, res.read()
        except urllib.error.HTTPError as e:
            return e.code, e.headers, e.read()

    def json(self, method, path, body=None, headers=None, form=None):
        st, h, b = self.req(method, path, body, headers, form)
        return st, h, json.loads(b)

    def csrf(self, page):
        st, _, b = self.req("GET", page)
        assert st == 200, (page, st, b[:300])
        m = re.search(rb'name="csrf" (?:content|value)="([^"]+)"', b)
        return m.group(1).decode()


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def iso(ms):
    return datetime.fromtimestamp(ms / 1000, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def now_ms():
    return int(time.time() * 1000)


def row(up, **kw):
    r = {"uptime_ms": up, "trigger": "periodic", "state": 1, "thickness_mm": 0.0, "defrost_request": 0,
         "heater_on": 0, "cap_delta_pct": 0.5, "cap_counts": 1000000.0, "res_log10": 6.5, "temp_c": 21.5,
         "chip_temp_c": 41.0, "cap_temp_c": 5.0}
    r.update(kw)
    return r


def batch(dev, rows, boot=3, uptime=None, **kw):
    b = {"schema": 1, "device_id": dev, "fw": "test-1", "boot": boot,
         "uptime_ms": uptime if uptime is not None else max(r["uptime_ms"] for r in rows) + 500,
         "time_utc": None, "clock": "none", "window_s": 2, "rows": rows}
    b.update(kw)
    return b


def relay_line(token, b):
    body = json.dumps(b, separators=(",", ":")).encode()
    sig = hmac.new(hashlib.sha256(token.encode()).digest(), body, hashlib.sha256).hexdigest()
    return sig + " " + body.decode() + "\n"


def bearer(tok):
    return {"Authorization": "Bearer " + tok}


# ---------------------------------------------------------------- server

@pytest.fixture(scope="module")
def srv(tmp_path_factory):
    root = tmp_path_factory.mktemp("icesense-server")
    app, data = root / "app", root / "data"
    shutil.copytree(REPO / "server", app, ignore=shutil.ignore_patterns("config.local.php", "*.sqlite*", "mail"))
    data.mkdir()
    port = free_port()
    log = open(root / "php.log", "w")
    proc = subprocess.Popen([PHP, "-S", f"127.0.0.1:{port}", "-t", str(app)], cwd=app, stdout=log, stderr=log)
    base = f"http://127.0.0.1:{port}"
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            break
        except OSError:
            time.sleep(0.1)

    class S:
        pass
    s = S()
    s.base, s.app, s.data, s.root = base, app, data, root
    s.web = Http(base)              # signed-in browser (after setup)
    s.anon = Http(base)
    s.tokens = {}

    def manage(*args, stdin=""):
        out = subprocess.run([PHP, str(app / "manage.php"), *args], cwd=app, capture_output=True, text=True,
                             input=stdin)
        assert out.returncode == 0, out.stdout + out.stderr
        return out.stdout
    s.manage = manage

    def configure():
        (app / "config.local.php").write_text(
            "<?php\n"
            f"define('SETUP_KEY', '{SETUP_KEY}');\n"
            f"define('DATA_DIR', {json.dumps(str(data))});\n"
            "define('FORCE_HTTPS', false);\n")
    s.configure = configure

    def clear_fails():
        with sqlite3.connect(data / "auth.sqlite") as db:
            db.execute("DELETE FROM auth_log WHERE event = 'login_fail'")
    s.clear_fails = clear_fails

    def fails(kind):
        with sqlite3.connect(data / "auth.sqlite") as db:
            return db.execute("SELECT COUNT(*) FROM auth_log WHERE event = 'login_fail' AND auth_type = ?",
                              (kind,)).fetchone()[0]
    s.fails = fails

    def rdb(sql, *args):
        with sqlite3.connect(data / "icesense.sqlite") as db:
            return db.execute(sql, args).fetchall()
    s.rdb = rdb

    yield s
    proc.terminate()
    proc.wait(5)
    log.close()


# ---------------------------------------------------------------- first run

def test_not_configured_answers_503(srv):
    st, _, b = srv.anon.req("GET", "index.php")
    assert st == 503 and b"config.local.php" in b
    st, _, _ = srv.anon.req("POST", "api/ingest.php", b"{}")
    assert st == 503


def test_setup_needs_the_key(srv):
    srv.configure()
    st, h, _ = srv.web.req("GET", "index.php")
    assert st in (302, 303) and "setup.php" in h["Location"]
    form = {"csrf": srv.web.csrf("setup.php"), "setup_key": "wrong-key-wrong-key", "username": ADMIN[0],
            "display_name": "", "email": "", "password": ADMIN[1], "password2": ADMIN[1]}
    st, _, b = srv.web.req("POST", "setup.php", form=form)
    assert b"Wrong setup key" in b
    assert srv.fails("system") == 1
    form["setup_key"] = SETUP_KEY
    form["csrf"] = srv.web.csrf("setup.php")
    st, h, _ = srv.web.req("POST", "setup.php", form=form)
    assert st in (302, 303)
    srv.clear_fails()
    # setup is closed now
    st, h, _ = srv.anon.req("GET", "setup.php")
    assert st in (302, 303)


def test_login_and_pages(srv):
    srv.web = Http(srv.base)
    st, _, j = srv.web.json("POST", "api/auth.php", form={
        "action": "user_login", "username": ADMIN[0], "password": ADMIN[1], "csrf": srv.web.csrf("index.php")})
    assert j["ok"], j
    st, h, b = srv.web.req("GET", "dashboard.php")
    assert st == 200 and b"No data yet" in b
    assert "default-src 'self'" in h["Content-Security-Policy"]
    for page in ("import.php", "devices.php", "admin.php", "account.php", "raw.php"):
        st, _, b = srv.web.req("GET", page)
        assert st == 200 and b'href="devices.php"' in b, page
    st, h, _ = srv.anon.req("GET", "dashboard.php")
    assert st in (302, 303)


def test_create_tokens(srv):
    for label in ("Board 1", "Board 2", "Spare"):
        out = srv.manage("create-token", label, "api")
        srv.tokens[label] = re.search(r"\bAT-[A-Za-z0-9_-]+", out).group(0)
    st, _, j = srv.anon.json("GET", "api/ping.php", headers=bearer(srv.tokens["Board 1"]))
    assert st == 200 and j["token"] == "Board 1"


# ---------------------------------------------------------------- live ingest

def test_ingest_stores_and_dedupes(srv):
    tok = srv.tokens["Board 1"]
    t0 = now_ms()
    rows = [row(10000 + 2000 * i, time_utc=iso(t0 - 2000 * (9 - i))) for i in range(10)]
    st, h, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", rows), bearer(tok))
    assert st == 200 and j["stored"] == 10 and j["duplicates"] == 0, j
    assert j["rejected_reasons"] == {}                    # an object, also when empty (never [])
    assert "Set-Cookie" not in h
    # same batch again, this time with only the fallback header
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", rows), {"X-Api-Token": tok})
    assert st == 200 and j["stored"] == 0 and j["duplicates"] == 10
    # uptime is keyed in tenths of a second, like the data log: 10050 ms is the 10000 ms row
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [row(10050)]), bearer(tok))
    assert j["duplicates"] == 1


def test_ingest_time_placement(srv):
    tok = srv.tokens["Board 1"]
    before = now_ms()
    b = batch("esp32-noclock0001", [row(40000), row(42000)], boot=7, uptime=100000)
    st, _, j = srv.anon.json("POST", "api/ingest.php", b, bearer(tok))
    assert st == 200 and j["stored"] == 2
    (ts, src), = srv.rdb("SELECT ts, ts_source FROM readings WHERE device_id = 'esp32-noclock0001' AND uptime_ms = 40000")
    assert src == "server"
    assert before - 60000 - 2000 <= ts <= now_ms() - 60000 + 2000
    # an earlier boot without a clock cannot be placed; a bad value is refused per row
    b = batch("esp32-noclock0001", [row(1000, boot=6), row(44000, state=9), row(46000, temp_c="x"), row(48000)],
              boot=7, uptime=100000)
    st, _, j = srv.anon.json("POST", "api/ingest.php", b, bearer(tok))
    assert j["stored"] == 1 and j["rejected"] == 3
    assert j["rejected_reasons"] == {"no_time": 1, "bad_value": 2}


def test_ingest_nulls_and_flags(srv):
    tok = srv.tokens["Board 1"]
    r = row(60000, temp_c=None, cap_temp_c=None, heater_on=True, defrost_request=False)
    del r["chip_temp_c"]
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [r]), bearer(tok))
    assert j["stored"] == 1
    (t, c, h, d), = srv.rdb("SELECT temp_c, chip_temp_c, heater_on, defrost_request FROM readings "
                            "WHERE device_id = 'esp32-test000001' AND uptime_ms = 60000")
    assert (t, c, h, d) == (None, None, 1, 0)
    # fw 0.11: capacitive PCB heater, relay, heater on-time since boot (ms); null = not fitted
    r = row(62000, cap_heater_on=True, relay_on=None, heater_on_time_ms=4294967295, cap_heater_on_time_ms=0)
    bad = [row(64000, relay_on=2), row(66000, heater_on_time_ms=-1), row(68000, cap_heater_on_time_ms=1.5)]
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [r, *bad]), bearer(tok))
    assert j["stored"] == 1 and j["rejected_reasons"] == {"bad_value": 3}
    got, = srv.rdb("SELECT cap_heater_on, relay_on, heater_on_time_ms, cap_heater_on_time_ms FROM readings "
                   "WHERE device_id = 'esp32-test000001' AND uptime_ms = 62000")
    assert got == (1, None, 4294967295, 0)
    # fw 0.12: resistive scan + the pull-up in use; any other pull-up value is refused
    r = row(95000, res_10k_log10=4.1, res_100k_log10=None, res_1m_log10=3.2, res_pullup_ohm=10000)
    bad = [row(96000, res_pullup_ohm=4700), row(97000, res_1m_log10="x")]
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [r, *bad]), bearer(tok))
    assert j["stored"] == 1 and j["rejected_reasons"] == {"bad_value": 2}
    assert srv.rdb("SELECT res_10k_log10, res_100k_log10, res_1m_log10, res_pullup_ohm FROM readings "
                   "WHERE device_id = 'esp32-test000001' AND uptime_ms = 95000") == [(4.1, None, 3.2, 10000)]
    # each heater's power (W) is a batch field, stored with every reading of the batch; null = not fitted
    b = batch("esp32-test000001", [row(70000), row(72000)])
    b.update(heater_power_w=0.25, cap_heater_power_w=None)
    st, _, j = srv.anon.json("POST", "api/ingest.php", b, bearer(tok))
    assert st == 200 and j["stored"] == 2
    assert srv.rdb("SELECT heater_power_w, cap_heater_power_w FROM readings WHERE device_id = 'esp32-test000001' "
                   "AND uptime_ms IN (70000, 72000)") == [(0.25, None)] * 2
    for bad in (-1, "0.2", 10001, True):
        b = batch("esp32-test000001", [row(74000)])
        b["cap_heater_power_w"] = bad
        st, _, j = srv.anon.json("POST", "api/ingest.php", b, bearer(tok))
        assert st == 400 and "cap_heater_power_w" in j["error"], (bad, j)


def test_ingest_refusals(srv):
    tok = srv.tokens["Board 1"]
    good = batch("esp32-test000001", [row(70000)])
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [row(i * 2000) for i in range(501)]),
                             bearer(tok))
    assert st == 413
    st, _, _ = srv.anon.req("POST", "api/ingest.php", "{not json", bearer(tok))
    assert st == 400
    st, _, _ = srv.anon.json("POST", "api/ingest.php", dict(good, schema=2), bearer(tok))
    assert st == 400
    st, _, _ = srv.anon.json("POST", "api/ingest.php", dict(good, device_id="bad id!"), bearer(tok))
    assert st == 400
    st, _, _ = srv.anon.req("GET", "api/ingest.php", headers=bearer(tok))
    assert st == 405
    # the device belongs to Board 1
    st, _, j = srv.anon.json("POST", "api/ingest.php", good, bearer(srv.tokens["Board 2"]))
    assert st == 403 and "another token" in j["error"]


def test_ingest_auth_failures_and_rate_limit(srv):
    good = batch("esp32-test000001", [row(80000)])
    st, h, j = srv.anon.json("POST", "api/ingest.php", good)
    assert st == 401 and h["WWW-Authenticate"].startswith("Bearer")
    st, _, _ = srv.anon.json("POST", "api/ingest.php", good, bearer("AT-not-a-real-token"))
    assert st == 401
    with sqlite3.connect(srv.data / "auth.sqlite") as db:
        tid = db.execute("SELECT id FROM kiosk_tokens WHERE label = 'Spare'").fetchone()[0]
    srv.manage("revoke-token", str(tid))
    st, _, _ = srv.anon.json("POST", "api/ingest.php", good, bearer(srv.tokens["Spare"]))
    assert st == 401
    # a kiosk token never works on the API (kiosks are off here, but the table can hold them)
    kiosk = re.search(r"\bKT-[A-Za-z0-9_-]+", srv.manage("create-token", "Screen", "kiosk")).group(0)
    st, _, _ = srv.anon.json("POST", "api/ingest.php", good, bearer(kiosk))
    assert st == 401
    assert srv.fails("api") == 4
    srv.anon.json("POST", "api/ingest.php", good, bearer("AT-still-wrong"))
    # the address is blocked now: wrong tokens and the web login get 429 ...
    st, _, _ = srv.anon.json("POST", "api/ingest.php", good, bearer("AT-still-wrong"))
    assert st == 429
    other = Http(srv.base)
    st, _, j = other.json("POST", "api/auth.php", form={
        "action": "user_login", "username": ADMIN[0], "password": ADMIN[1], "csrf": other.csrf("index.php")})
    assert not j["ok"] and "Too many" in j["error"]
    # ... but a valid token still gets in: boards behind one NAT must not suffer for a neighbour
    st, _, j = srv.anon.json("POST", "api/ingest.php", good, bearer(srv.tokens["Board 1"]))
    assert st == 200 and j["stored"] == 1
    srv.clear_fails()


def test_parallel_uploads_all_succeed(srv):
    """Real hosts run requests in parallel: writers must wait for each other, not fail."""
    script = srv.root / "race.php"
    script.write_text("""<?php
require $argv[1] . '/config.php';
require $argv[1] . '/lib/readings.php';
$w = (int)$argv[2]; $ok = 0;
for ($i = 0; $i < 15; $i++) {
    $rows = [];
    for ($k = 0; $k < 100; $k++) $rows[] = ['uptime_ms' => 9000000 + ($w * 100 + $i) * 300000 + $k * 2000, 'state' => 1];
    $b = ['schema' => 1, 'device_id' => 'esp32-race' . ($i % 3), 'boot' => 1,
          'uptime_ms' => end($rows)['uptime_ms'] + 500, 'rows' => $rows];
    try { ingest_batch($b, 1, 'live', '127.0.0.1'); $ok++; } catch (Throwable $e) { echo $e->getMessage(), "\n"; }
}
echo "ok=$ok\n";
""")
    procs = [subprocess.Popen([PHP, str(script), str(srv.app), str(w)], stdout=subprocess.PIPE, text=True)
             for w in range(10)]
    outs = [p.communicate(timeout=120)[0] for p in procs]
    assert all(o.strip().endswith("ok=15") for o in outs), outs
    assert srv.rdb("SELECT COUNT(*) FROM readings WHERE device_id LIKE 'esp32-race%'") == [(15000,)]


@pytest.mark.skipif(hasattr(os, "geteuid") and os.geteuid() == 0, reason="root ignores file permissions")
def test_database_error_is_503_json(srv):
    db = srv.data / "icesense.sqlite"
    db.chmod(0o444)
    try:
        st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [row(81000)]),
                                 bearer(srv.tokens["Board 1"]))
    finally:
        db.chmod(0o644)
    assert st == 503 and not j["ok"] and "try again" in j["error"]
    # SQLite made the -shm read-only too if it created it just now; the next request must still be able to write
    shm = srv.data / "icesense.sqlite-shm"
    if not shm.exists():
        shm.write_bytes(b"")
    shm.chmod(0o444)
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [row(83000)]),
                             bearer(srv.tokens["Board 1"]))
    assert st == 200 and j["stored"] == 1, j


def test_send_sample_tool_live(srv):
    out = subprocess.run([sys.executable, "server/tools/send_sample.py", "--url", srv.base, "--token",
                          srv.tokens["Board 1"], "--device", "esp32-sample000001", "--hours", "1", "--seed", "1"],
                         cwd=REPO, capture_output=True, text=True, timeout=300)
    assert out.returncode == 0, out.stdout + out.stderr
    assert "'stored': 1800" in out.stdout + out.stderr


# ---------------------------------------------------------------- relay

def test_relay_cors_and_ping(srv):
    st, h, _ = srv.anon.req("OPTIONS", "api/relay.php", headers={
        "Origin": "http://icesense.local", "Access-Control-Request-Method": "POST"})
    assert st == 204 and h["Access-Control-Allow-Origin"] == "*"
    st, h, j = srv.anon.json("GET", "api/relay.php?ping=1")
    assert st == 200 and j["ok"] and h["Access-Control-Allow-Origin"] == "*"


def test_relay_claims_and_places_rows(srv):
    tok = srv.tokens["Board 2"]
    t_export = now_ms() - 3600 * 1000           # exported an hour ago
    rows = [row(40000), row(42000, time_utc=iso(t_export - 30000)), row(5000, boot=4)]
    b = batch("esp32-relay000001", rows, boot=5, uptime=100000, time_utc=iso(t_export), source="relay")
    st, h, j = srv.anon.json("POST", "api/relay.php", relay_line(tok, b), {"Content-Type": "text/plain",
                                                                            "Origin": "http://192.168.4.1"})
    assert st == 200 and h["Access-Control-Allow-Origin"] == "*", j
    assert (j["stored"], j["rejected"]) == (2, 1) and j["lines"][0]["rejected_reasons"] == {"no_time": 1}
    got = dict(srv.rdb("SELECT uptime_ms, ts FROM readings WHERE device_id = 'esp32-relay000001'"))
    assert abs(got[40000] - (t_export // 1000 * 1000 - 60000)) < 1000       # batch time − (100 s − 40 s)
    assert got[42000] == (t_export - 30000) // 1000 * 1000                  # its own clock
    with sqlite3.connect(srv.data / "auth.sqlite") as db:
        b2 = db.execute("SELECT id FROM kiosk_tokens WHERE label = 'Board 2'").fetchone()[0]
    assert srv.rdb("SELECT token_id FROM devices WHERE device_id = 'esp32-relay000001'") == [(b2,)]


def test_relay_needs_time_and_signature(srv):
    tok = srv.tokens["Board 2"]
    b = batch("esp32-relay000001", [row(50000)], boot=5, uptime=100000, source="relay")   # time_utc null
    st, _, j = srv.anon.json("POST", "api/relay.php", relay_line(tok, b), {"Content-Type": "text/plain"})
    assert st == 400 and "time_utc" in j["lines"][0]["error"]
    b["time_utc"] = iso(now_ms())
    line = relay_line(tok, b)
    tampered = line.replace('"state":1', '"state":4')
    st, _, j = srv.anon.json("POST", "api/relay.php", tampered + tampered, {"Content-Type": "text/plain"})
    assert st == 401 and j["lines"][0]["status"] == 401
    assert srv.fails("relay") == 1                    # one per request, not per line
    # a board claimed by Board 2 can't be relayed with Board 1's key
    st, _, j = srv.anon.json("POST", "api/relay.php", relay_line(srv.tokens["Board 1"], b), {"Content-Type": "text/plain"})
    assert st == 401
    srv.clear_fails()


def test_relay_file_from_tool_and_mixed_results(srv, tmp_path):
    f = tmp_path / "relay.txt"
    out = subprocess.run([sys.executable, "server/tools/send_sample.py", "--token", srv.tokens["Board 1"],
                          "--device", "esp32-relayfile01", "--relay-file", str(f), "--window", "60",
                          "--hours", "6", "--seed", "2"], cwd=REPO, capture_output=True, text=True, timeout=300)
    assert out.returncode == 0, out.stderr
    text = f.read_text()
    st, _, j = srv.anon.json("POST", "api/relay.php", text, {"Content-Type": "text/plain"})
    assert st == 200 and j["ok"] and j["stored"] == 360 and j["rejected"] == 0, j
    st, _, j = srv.anon.json("POST", "api/relay.php", text + "garbage line\n", {"Content-Type": "text/plain"})
    assert st == 200 and not j["ok"] and j["duplicates"] == 360 and j["lines"][-1]["status"] == 400


# ---------------------------------------------------------------- reading it back

def test_series_and_states(srv):
    st, _, j = srv.anon.json("GET", "api/series.php?device=esp32-sample000001")
    assert st == 401
    st, _, j = srv.web.json("GET", "api/series.php?device=esp32-sample000001&points=300")
    assert st == 200 and j["ok"]
    s = j["series"]
    assert s["rows"] == 1800 and len(s["t"]) <= 320 and s["bucket_ms"] >= 6000
    for k in ("thickness", "cap", "res", "res10k", "res100k", "res1m", "temp", "chip", "captemp", "heater", "capheater", "relay", "defrost", "energy",
              "gaps"):
        assert k in s and len(s[k]) == len(s["t"]) or k == "gaps"
    assert set(j["on_time"]) == {"heater", "cap_heater"} and j["on_time"]["heater"] > 0   # send_sample.py counts it
    # energy: on-time x the power each batch sent (send_sample.py: 0.25 W main, 0.5 W capacitive)
    e, ot = j["energy_wh"], j["on_time"]
    assert e["heater"] == pytest.approx(ot["heater"] * 0.25 / 3.6e6, abs=1e-6)
    assert e["cap_heater"] == pytest.approx(ot["cap_heater"] * 0.5 / 3.6e6, abs=1e-6)
    assert e["total"] == pytest.approx(e["heater"] + e["cap_heater"], abs=1e-6)
    line = [v for v in s["energy"] if v is not None]
    assert line == sorted(line) and line[-1] == pytest.approx(e["total"], abs=1e-6)   # cumulative from the range start
    assert j["latest"]["heater_power_w"] == 0.25 and j["latest"]["cap_heater_power_w"] == 0.5
    assert j["latest"]["res_pullup_ohm"] in (10000, 100000, 1000000) and j["latest"]["cap_delta_pct"] is not None
    assert any(v is not None for v in s["res100k"])                    # send_sample.py sends the scan (fw 0.12.1)
    assert j["device"]["online"] and j["latest"]["state_name"] in ("unknown", "clear", "condensation", "frost", "ice", "melting")
    assert j["states"] and all(len(c) == 2 for c in j["states"])
    st, _, j = srv.web.json("GET", "api/series.php?device=nope")
    assert st == 404


def test_heater_on_time_in_range(srv):
    """The boards count on-time since boot: per boot newest - oldest in the range, summed over the boots."""
    tok = srv.tokens["Board 1"]
    dev = "esp32-ontime00001"
    b1 = [row(u, heater_on_time_ms=ms) for u, ms in ((2000, 0), (4000, 1500), (6000, 3500), (8000, 3500))]
    b2 = [row(u, heater_on_time_ms=ms, cap_heater_on=0, cap_heater_on_time_ms=0)      # capacitive heater fitted, off
          for u, ms in ((2000, 400), (4000, 2400), (6000, 2401), (8000, 2401))]
    for rows_, boot, pw in ((b1, 3, (0.2, None)), (b2, 4, (0.5, 1.0))):              # boot 4: another heater
        b = batch(dev, rows_, boot=boot)
        b["heater_power_w"], b["cap_heater_power_w"] = pw
        st, _, j = srv.anon.json("POST", "api/ingest.php", b, bearer(tok))
        assert j["stored"] == 4, j
    st, _, j = srv.web.json("GET", f"api/series.php?device={dev}")
    # boot 3: 3.5 s; boot 4: 2.001 s (its 0.4 s before the first reading is left out); cap: boot 4 only, 0
    assert j["on_time"] == {"heater": 3500 + 2001, "cap_heater": 0}
    # energy = all raw on-time x the NEWEST power (boot 4: 0.5 W main, 1 W cap): 5.501 s x 0.5 W = 2.7505 J
    assert j["energy_wh"] == {"heater": round(2.7505 / 3600, 7), "cap_heater": 0.0, "total": round(2.7505 / 3600, 7)}
    assert j["power_w"] == {"heater": 0.5, "cap_heater": 1.0}
    s = j["series"]
    line = [v for v in s["energy"] if v is not None]
    assert line == sorted(line) and line[-1] == j["energy_wh"]["total"]           # cumulative over the range
    assert j["latest"]["cap_heater_on"] == 0 and j["latest"]["relay_on"] is None
    st, _, j = srv.web.json("GET", f"api/series.php?device={dev}&from=0&to=1")
    assert j["on_time"] == {"heater": None, "cap_heater": None}                     # no readings in the range
    assert j["energy_wh"] == {"heater": None, "cap_heater": None, "total": None}
    st, _, b = srv.web.req("GET", f"export.php?device={dev}")
    rows_ = list(csv.DictReader(io.StringIO(b.decode())))
    assert [r["heater_on_time_ms"] for r in rows_ if r["boot"] == "3"] == ["0", "1500", "3500", "3500"]
    assert {r["relay_on"] for r in rows_} == {""} and rows_[-1]["cap_heater_on_time_ms"] == "0"
    assert (rows_[0]["heater_power_w"], rows_[0]["cap_heater_power_w"], rows_[-1]["cap_heater_power_w"]) == ("0.2", "", "1")


def test_energy_uses_the_newest_power_for_all_data(srv):
    """Only the raw on-time counts: energy = on-time x the device's NEWEST reported power, also for older readings
    (a corrected wattage in config.h recalculates everything)."""
    tok, dev = srv.tokens["Board 1"], "esp32-power00000001"
    rows = [row(up, heater_on_time_ms=ms) for up, ms in ((10000, 0), (12000, 1000), (14000, 2000))]
    b = batch(dev, rows, boot=9, uptime=15000); b.update(heater_power_w=10.0)
    assert srv.anon.json("POST", "api/ingest.php", b, bearer(tok))[2]["stored"] == 3
    rows = [row(up, heater_on_time_ms=ms) for up, ms in ((16000, 3000), (18000, 4000))]
    b = batch(dev, rows, boot=9, uptime=19000); b.update(heater_power_w=20.0)
    assert srv.anon.json("POST", "api/ingest.php", b, bearer(tok))[2]["stored"] == 2
    st, _, j = srv.web.json("GET", f"api/series.php?device={dev}")
    assert st == 200 and j["on_time"]["heater"] == 4000 and j["power_w"]["heater"] == 20.0
    assert j["energy_wh"]["heater"] == pytest.approx(4000 * 20.0 / 3.6e6, abs=1e-7)   # not 2000 x 10 + 2000 x 20


def test_old_database_gets_the_new_columns(tmp_path):
    """A readings DB from before fw 0.11 (user_version 1) gets the output / on-time columns, old rows keep NULL."""
    db = tmp_path / "old.sqlite"
    with sqlite3.connect(db) as c:
        c.executescript("""
            CREATE TABLE readings (id INTEGER PRIMARY KEY, device_id TEXT NOT NULL, boot INTEGER NOT NULL,
                uptime_ms INTEGER NOT NULL, ts INTEGER NOT NULL, ts_source TEXT NOT NULL, received_at INTEGER NOT NULL,
                trig TEXT, state INTEGER, thickness_mm REAL, defrost_request INTEGER, heater_on INTEGER,
                cap_delta_pct REAL, cap_counts REAL, res_log10 REAL, temp_c REAL, chip_temp_c REAL, cap_temp_c REAL,
                UNIQUE (device_id, boot, uptime_ms));
            INSERT INTO readings (device_id, boot, uptime_ms, ts, ts_source, received_at, heater_on)
                VALUES ('esp32-old', 1, 2000, 1, 'server', 1, 1);
            PRAGMA user_version = 1;""")
    code = (f"define('DATA_DB_PATH', {json.dumps(str(db))}); require {json.dumps(str(REPO / 'server/lib/readings.php'))};"
            "rdb(); rdb_schema(rdb()); echo 'ok';")                                  # second call: already done
    out = subprocess.run([PHP, "-r", code], capture_output=True, text=True)
    assert out.returncode == 0 and out.stdout.endswith("ok"), out.stdout + out.stderr
    with sqlite3.connect(db) as c:
        cols = [r[1] for r in c.execute("PRAGMA table_info(readings)")]
        assert cols[-10:] == ["cap_heater_on", "relay_on", "heater_on_time_ms", "cap_heater_on_time_ms",
                              "heater_power_w", "cap_heater_power_w",                       # 2 (fw 0.11.0)
                              "res_10k_log10", "res_100k_log10", "res_1m_log10", "res_pullup_ohm"]   # 4 (fw 0.12.1)
        assert c.execute("PRAGMA user_version").fetchone()[0] == 4
        assert c.execute("SELECT heater_on, cap_heater_on, heater_on_time_ms FROM readings").fetchall() == [(1, None, None)]


def test_export_csv(srv):
    st, h, b = srv.web.req("GET", "export.php?device=esp32-noclock0001")
    assert st == 200 and "text/csv" in h["Content-Type"] and "esp32-noclock0001" in h["Content-Disposition"]
    rows = list(csv.DictReader(io.StringIO(b.decode())))
    assert list(rows[0].keys()) == EXPORT_COLUMNS
    assert len(rows) == 3 and {r["time_source"] for r in rows} == {"server"}
    assert rows[0]["uptime_s"] == "40.0" and rows[0]["state_name"] == "clear"
    st, _, b = srv.web.req("GET", "export.php?device=esp32-relayfile01&from=0&to=1")
    assert b.decode().strip().split(",") == EXPORT_COLUMNS          # header only
    st, _, _ = srv.anon.req("GET", "export.php?device=esp32-noclock0001")
    assert st in (302, 303, 401)


def test_devices_api(srv):
    csrf = srv.web.csrf("devices.php")
    st, _, j = srv.web.json("GET", "api/devices.php")
    assert {d["id"] for d in j["devices"]} >= {"esp32-test000001", "esp32-relay000001", "esp32-relayfile01"}
    st, _, j = srv.web.json("POST", "api/devices.php", form={"action": "rename", "device": "esp32-test000001",
                                                             "label": "Cold room 2", "csrf": csrf})
    assert j["ok"]
    st, _, b = srv.web.req("GET", "dashboard.php")
    assert b"Cold room 2" in b
    st, _, j = srv.web.json("POST", "api/devices.php", form={"action": "rename", "device": "esp32-test000001",
                                                             "label": "x", "csrf": "wrong"})
    assert st in (400, 403)
    # release: Board 2 may now take over the device
    srv.web.json("POST", "api/devices.php", form={"action": "release", "device": "esp32-test000001", "csrf": csrf})
    st, _, j = srv.anon.json("POST", "api/ingest.php", batch("esp32-test000001", [row(90000)]),
                             bearer(srv.tokens["Board 2"]))
    assert st == 200 and j["stored"] == 1
    # delete needs the id typed again
    st, _, j = srv.web.json("POST", "api/devices.php", form={"action": "delete", "device": "esp32-relayfile01",
                                                             "confirm": "nope", "csrf": csrf})
    assert st == 422
    st, _, j = srv.web.json("POST", "api/devices.php", form={"action": "delete", "device": "esp32-relayfile01",
                                                             "confirm": "esp32-relayfile01", "csrf": csrf})
    assert j["ok"] and j["deleted"] == 360
    assert srv.rdb("SELECT COUNT(*) FROM readings WHERE device_id = 'esp32-relayfile01'") == [(0,)]


def test_viewer_cannot_manage_devices(srv):
    srv.manage("create-user", "viewer1", "viewer", stdin="Viewer-Pass-123\nViewer-Pass-123\n")
    v = Http(srv.base)
    st, _, j = v.json("POST", "api/auth.php", form={"action": "user_login", "username": "viewer1",
                                                    "password": "Viewer-Pass-123", "csrf": v.csrf("index.php")})
    assert j["ok"], j
    st, _, b = v.req("GET", "dashboard.php")
    assert st == 200 and b'href="devices.php"' not in b
    st, _, _ = v.req("GET", "devices.php")
    assert st in (302, 303, 403)
    st, _, j = v.json("POST", "api/devices.php", form={"action": "delete", "device": "esp32-test000001",
                                                       "confirm": "esp32-test000001", "csrf": v.csrf("dashboard.php")})
    assert st == 403
    st, _, j = v.json("GET", "api/series.php?device=esp32-test000001")
    assert st == 200


# ---------------------------------------------------------------- raw captures (schema/rawcapture-format.md)

RAW_COLUMNS = ["session", "seq", "i", "boot", "uptime_ms", "utc_ms", "time_utc", "flags", "cap_ok",
               "cap_amplitude_warning", "cap_code", "res0_ok", "res0_code", "res1_ok", "res1_code", "t0_ok", "t0_c",
               "t1_ok", "t1_c", "heater_on", "res_saturated"]
# The worked example of the spec: session 1a2b3c4d, seq 0, boot 17, 3 samples.
SPEC_BLOCK_HEX = ("42 01 37 00 4d 3c 2b 1a 00 00 00 00 11 00 00 00 78 e0 01 00 00 ba e1 21 9b 01 00 00 e8 03 03 00"
                  "7d 4e 61 bc 00 50 fb 80 0d 00 15 80 15 7d 99 01 04 00 00 00 7c 00 00 08 ff 01 00 48 35 e3 86")
SPEC_SAMPLES = [(0x7d, 12345678, -1200, 3456, 5376, 5504), (0x7d, 12345601, -1198, 3456, 5376, 5504),
                (0x7c, 12345601, -1198, 3460, 5248, 5504)]
SPEC_UTC = 1765800000000
RAW_DEV = "esp32-raw0000001"


def raw_rec(rtype, payload, version=1):
    """One record of a capture: header, payload, IEEE CRC-32 (a small local encoder, independent of lab/)."""
    head = struct.pack("<BBH", rtype, version, len(payload))
    return head + payload + struct.pack("<I", zlib.crc32(head + payload))


def raw_session(dev, session, boot=17, rate=1, **kw):
    j = {"format": 1, "device_id": dev, "session": session, "fw": "0.11.0", "boot": boot, "start_uptime_ms": 123000,
         "start_utc": None, "clock": "none", "rate_hz": rate, "period_ms": 1000 // rate, "block_samples": 60,
         "window_s": 2, "cap": {"chip": "FDC2214", "baseline_counts": None}, "params": {"ice_pct": 20.0}}
    j.update(kw)
    return raw_rec(0x53, json.dumps(j, separators=(",", ":")).encode())


def _varint(d):
    u = 2 * d if d >= 0 else -2 * d - 1
    out = bytearray()
    while True:
        b, u = u & 0x7F, u >> 7
        out.append(b | (0x80 if u else 0))
        if not u:
            return bytes(out)


def raw_block_payload(session, seq, samples, boot=17, uptime=0, utc=0, period=1000):
    p = struct.pack("<IIIIQHH", int(session, 16), seq, boot, uptime, utc, period, len(samples))
    p += struct.pack("<BIhhhh", *samples[0])
    for prev, cur in zip(samples, samples[1:]):
        p += bytes([cur[0]]) + b"".join(_varint(cur[k] - prev[k]) for k in range(1, 6))
    return p


def raw_block(session, seq, samples, **kw):
    return raw_rec(0x42, raw_block_payload(session, seq, samples, **kw))


def raw_samples(n, k=0):
    return [(0x7d, 12000000 + 37 * (i + k) - (i % 7) * 900, -1000 + i, 3000 - 2 * i, 5376 + (i % 3), 5504 - i)
            for i in range(n)]


def raw_post(srv, body, tok, boot=17, uptime=400000):
    hdr = {**bearer(tok), "X-Api-Token": tok, "Content-Type": "application/octet-stream"}
    if boot is not None:
        hdr["X-Ice-Boot"] = str(boot)
    if uptime is not None:
        hdr["X-Ice-Uptime-Ms"] = str(uptime)
    return srv.anon.json("POST", "api/raw.php", body, hdr)


def raw_csv(client, dev, ses):
    st, h, b = client.req("GET", f"api/raw_export.php?device={dev}&session={ses}&format=csv")
    assert st == 200 and "text/csv" in h["Content-Type"], (st, b[:300])
    return list(csv.DictReader(io.StringIO(b.decode())))


def login(srv, user, password):
    c = Http(srv.base)
    st, _, j = c.json("POST", "api/auth.php", form={"action": "user_login", "username": user, "password": password,
                                                    "csrf": c.csrf("index.php")})
    assert j["ok"], j
    return c


def test_raw_spec_example_decodes(srv):
    """The spec's hex is what the format says, and the PHP decoder reads it back."""
    spec = bytes.fromhex(SPEC_BLOCK_HEX)
    assert len(spec) == 63
    assert raw_block("1a2b3c4d", 0, SPEC_SAMPLES, uptime=123000, utc=SPEC_UTC) == spec   # the test's encoder agrees
    script = srv.root / "rawdecode.php"
    script.write_text("""<?php
require $argv[1] . '/lib/rawcapture.php';
$out = [];
foreach (raw_records(hex2bin($argv[2])) as $r) {
    $h = raw_block_header($r['payload']);
    $out[] = ['head' => $h, 'samples' => iterator_to_array(raw_block_samples($r['payload'])),
              'csv' => iterator_to_array(raw_block_csv($r['payload'], $h['utc_ms']), false)];
}
echo json_encode($out);
""")
    res = subprocess.run([PHP, str(script), str(srv.app), spec.hex()], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    [blk] = json.loads(res.stdout)
    assert blk["head"] == {"session": 0x1a2b3c4d, "seq": 0, "boot": 17, "uptime_ms": 123000, "utc_ms": SPEC_UTC,
                           "period_ms": 1000, "n": 3}
    assert [tuple(x) for x in blk["samples"]] == SPEC_SAMPLES
    assert [",".join(map(str, r)) for r in blk["csv"]] == [
        "1a2b3c4d,0,0,17,123000,1765800000000,2025-12-15T12:00:00.000Z,125,1,0,12345678,1,-1200,1,3456,1,21,1,21.5,1,0",
        "1a2b3c4d,0,1,17,124000,1765800001000,2025-12-15T12:00:01.000Z,125,1,0,12345601,1,-1198,1,3456,1,21,1,21.5,1,0",
        "1a2b3c4d,0,2,17,125000,1765800002000,2025-12-15T12:00:02.000Z,124,0,0,,1,-1198,1,3460,1,20.5,1,21.5,1,0"]
    # temperatures: 4 decimals, half to even like Python's format(), zeros trimmed
    script.write_text("""<?php
require $argv[1] . '/lib/rawcapture.php';
echo json_encode(array_map('raw_temp_c', [5377, 8, -8, -1, 0, -128, 24, 40, -5377, 32767, -32768]));
""")
    res = subprocess.run([PHP, str(script), str(srv.app)], capture_output=True, text=True)
    want = [f"{v / 256:.4f}".rstrip("0").rstrip(".") for v in (5377, 8, -8, -1, 0, -128, 24, 40, -5377, 32767, -32768)]
    assert json.loads(res.stdout) == want


def test_raw_upload_stores_and_dedupes(srv):
    tok = srv.tokens["Board 1"]
    spec = bytes.fromhex(SPEC_BLOCK_HEX)
    b1 = raw_block("1a2b3c4d", 1, raw_samples(60), uptime=126000, utc=SPEC_UTC + 3000)
    b2 = raw_block("1a2b3c4d", 2, raw_samples(60, 60), uptime=186000, utc=SPEC_UTC + 63000)
    b3 = raw_block("1a2b3c4d", 3, raw_samples(7, 120), uptime=246000, utc=SPEC_UTC + 123000)
    srv.raw_body = raw_session(RAW_DEV, "1a2b3c4d") + spec + b1 + b2 + b3     # what the export must give back
    st, h, j = raw_post(srv, raw_session(RAW_DEV, "1a2b3c4d") + spec + b1 + b2, tok)
    assert st == 200, j
    assert j["ok"] and j["session"] == "1a2b3c4d" and (j["stored"], j["duplicates"]) == (3, 0)
    assert re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ", j["server_time"]) and "Set-Cookie" not in h
    st, _, j = raw_post(srv, raw_session(RAW_DEV, "1a2b3c4d") + spec + b1 + b2, tok)
    assert st == 200 and (j["stored"], j["duplicates"]) == (0, 3)
    st, _, j = raw_post(srv, raw_session(RAW_DEV, "1a2b3c4d") + b2 + b3, tok)
    assert st == 200 and (j["stored"], j["duplicates"]) == (1, 1)
    [s] = srv.rdb("SELECT blocks, samples, bytes, max_seq, first_ms, last_ms, boot, rate_hz, period_ms "
                  "FROM raw_sessions WHERE device_id = ?", RAW_DEV)
    assert s == (4, 130, len(spec + b1 + b2 + b3), 3, SPEC_UTC, SPEC_UTC + 123000 + 6000, 17, 1.0, 1000)
    assert srv.rdb("SELECT seq, time_source, utc_ms FROM raw_blocks WHERE device_id = ? ORDER BY seq", RAW_DEV) == [
        (0, "device", SPEC_UTC), (1, "device", SPEC_UTC + 3000), (2, "device", SPEC_UTC + 63000),
        (3, "device", SPEC_UTC + 123000)]
    assert srv.rdb("SELECT data FROM raw_blocks WHERE device_id = ? AND seq = 0", RAW_DEV) == [(spec,)]
    # the board shows up as a device, owned by the token
    with sqlite3.connect(srv.data / "auth.sqlite") as db:
        b1id = db.execute("SELECT id FROM kiosk_tokens WHERE label = 'Board 1'").fetchone()[0]
    assert srv.rdb("SELECT token_id FROM devices WHERE device_id = ?", RAW_DEV) == [(b1id,)]


def test_raw_time_placement(srv):
    tok = srv.tokens["Board 1"]
    dev, ses = "esp32-rawtime001", "00c0ffee"
    smp = raw_samples(60)
    future = now_ms() + 2 * 86400 * 1000
    # 1) the board rebooted (now boot 10) and has no clock: boot-9 blocks cannot be placed yet
    st, _, j = raw_post(srv, raw_session(dev, ses, boot=9) + raw_block(ses, 0, smp, boot=9, uptime=1000)
                        + raw_block(ses, 1, smp, boot=9, uptime=61000, utc=future), tok, boot=10, uptime=5000)
    assert st == 200 and j["stored"] == 2
    assert srv.rdb("SELECT COUNT(*) FROM raw_blocks WHERE device_id = ? AND utc_ms IS NULL", dev) == [(2,)]
    # 2) a block of the request's boot: arrival - age; the earlier blocks of that boot follow from it
    before = now_ms()
    st, _, j = raw_post(srv, raw_session(dev, ses, boot=9) + raw_block(ses, 3, smp, boot=9, uptime=181000)
                        + raw_block(ses, 4, smp, boot=11, uptime=1000), tok, boot=9, uptime=200000)
    after = now_ms()
    assert st == 200 and j["stored"] == 2
    got = {r[0]: r[1:] for r in srv.rdb("SELECT seq, utc_ms, time_source FROM raw_blocks WHERE device_id = ?", dev)}
    t3, src3 = got[3]
    assert src3 == "server" and before - 19000 <= t3 <= after - 19000
    assert got[0] == (t3 - 180000, "session") and got[1] == (t3 - 120000, "session")
    assert got[4] == (None, None)                     # another boot without a clock: kept, no time
    rows = raw_csv(srv.web, dev, ses)
    assert {r["time_utc"] for r in rows if r["seq"] == "4"} == {""} and rows[0]["utc_ms"] == str(t3 - 180000)
    assert rows[0]["time_utc"].endswith("Z") and len(rows[0]["time_utc"]) == 24
    # 3) a block with the board's clock places a time-less block of the same upload (header of another boot)
    dev2, ses2, t = "esp32-rawtime002", "0badcafe", now_ms() - 3600 * 1000
    st, _, j = raw_post(srv, raw_session(dev2, ses2, boot=9) + raw_block(ses2, 0, smp, boot=9, uptime=50000, utc=t)
                        + raw_block(ses2, 1, smp, boot=9, uptime=110000), tok, boot=8, uptime=1000)
    assert st == 200 and j["stored"] == 2
    assert srv.rdb("SELECT seq, utc_ms, time_source FROM raw_blocks WHERE device_id = ? ORDER BY seq", dev2) == [
        (0, t, "device"), (1, t + 60000, "session")]
    # headers missing: no server time, but still accepted
    st, _, j = raw_post(srv, raw_session(dev2, "0badcaff", boot=9) + raw_block("0badcaff", 0, smp, boot=9), tok,
                        boot=None, uptime=None)
    assert st == 200 and srv.rdb("SELECT utc_ms FROM raw_blocks WHERE device_id = ? AND session = ?",
                                 dev2, 0x0badcaff) == [(None,)]


def test_raw_malformed_is_400(srv):
    tok = srv.tokens["Board 1"]
    dev, ses = "esp32-rawbad0001", "0000abcd"
    S = raw_session(dev, ses)
    B = raw_block(ses, 0, raw_samples(5))
    pay = raw_block_payload(ses, 1, raw_samples(5))
    bad = {
        "bad crc": S + B[:-1] + bytes([B[-1] ^ 1]),
        "truncated": S + B[:-3],
        "block first": B + S,
        "no session": B,
        "empty": b"",
        "session only": S,
        "block of another session": S + raw_block("0000abce", 0, raw_samples(5)),
        "bad json": raw_rec(0x53, b'{"format":1,"device_id":') + B,
        "json array": raw_rec(0x53, b"[1,2]") + B,
        "no device_id": raw_session(None, ses) + B,
        "bad session id": raw_session(dev, "ABCD0000") + B,
        "format 2": raw_session(dev, ses, format=2) + B,
        "second session": S + B + raw_session(dev, "0000abce"),
        "bytes after samples": S + raw_rec(0x42, pay + b"\x00"),
        "samples cut short": S + raw_rec(0x42, pay[:-2]),
        "n zero": S + raw_rec(0x42, pay[:26] + b"\x00\x00" + pay[28:]),
        "too many samples": S + raw_block(ses, 0, raw_samples(61)),
        "value out of range": S + raw_rec(0x42, struct.pack("<IIIIQHH", 0xabcd, 0, 17, 0, 0, 1000, 2)
                                          + struct.pack("<BIhhhh", 0x7d, 0, 0, 0, 0, 0) + b"\x7d\x01\x00\x00\x00\x00"),
        "record version 2": S + raw_rec(0x42, raw_block_payload(ses, 0, raw_samples(5)), version=2),
        "garbage": b"hello world, not a capture",
    }
    for why, body in bad.items():
        st, _, j = raw_post(srv, body, tok)
        assert st == 400 and not j["ok"] and j["error"], (why, st, j)
    assert srv.rdb("SELECT COUNT(*) FROM raw_blocks WHERE device_id = ?", dev) == [(0,)]
    # an unknown record type with a valid CRC is skipped
    st, _, j = raw_post(srv, S + raw_rec(0x58, b"future stuff") + B, tok)
    assert st == 200 and j["stored"] == 1, j
    # the same session record twice is fine
    st, _, j = raw_post(srv, S + B + S + raw_block(ses, 1, raw_samples(5)), tok)
    assert st == 200 and (j["stored"], j["duplicates"]) == (1, 1), j


def test_raw_size_and_auth(srv):
    body = raw_session(RAW_DEV, "1a2b3c4d") + bytes.fromhex(SPEC_BLOCK_HEX)
    st, _, j = raw_post(srv, b"\x00" * (1024 * 1024 + 1), srv.tokens["Board 1"])
    assert st == 413 and not j["ok"]
    st, _, j = raw_post(srv, body, srv.tokens["Board 2"])               # RAW_DEV belongs to Board 1
    assert st == 403 and "another token" in j["error"]
    st, h, j = srv.anon.json("POST", "api/raw.php", body, {"Content-Type": "application/octet-stream"})
    assert st == 401 and h["WWW-Authenticate"].startswith("Bearer")
    st, _, _ = raw_post(srv, body, "AT-not-a-real-token")
    assert st == 401
    st, _, _ = srv.anon.req("GET", "api/raw.php", headers=bearer(srv.tokens["Board 1"]))
    assert st == 405
    srv.clear_fails()


def test_raw_export_csv_and_bin(srv):
    viewer = login(srv, "viewer1", "Viewer-Pass-123")             # created in test_viewer_cannot_manage_devices
    st, h, b = viewer.req("GET", f"api/raw_export.php?device={RAW_DEV}&session=1a2b3c4d&format=bin")
    assert st == 200 and h["Content-Type"] == "application/octet-stream"
    assert "esp32-raw0000001-raw-1a2b3c4d.bin" in h["Content-Disposition"]
    assert b == srv.raw_body                                       # session record + blocks in seq order, exact bytes
    rows = raw_csv(viewer, RAW_DEV, "1a2b3c4d")
    assert list(rows[0].keys()) == RAW_COLUMNS and len(rows) == 130
    assert [rows[2][k] for k in ("seq", "i", "uptime_ms", "utc_ms", "time_utc", "flags", "cap_ok", "cap_code",
                                 "res1_code", "t0_c", "t1_c", "heater_on")] == [
        "0", "2", "125000", "1765800002000", "2025-12-15T12:00:02.000Z", "124", "0", "", "3460", "20.5", "21.5", "1"]
    exp = raw_samples(60)
    assert [int(r["cap_code"]) for r in rows[3:63]] == [s[1] for s in exp]
    assert [r["t0_c"] for r in rows[3:6]] == ["21", "21.0039", "21.0078"]
    assert rows[-1]["seq"] == "3" and rows[-1]["i"] == "6" and rows[-1]["utc_ms"] == str(SPEC_UTC + 123000 + 6000)
    st, _, j = viewer.json("GET", f"api/raw_export.php?device={RAW_DEV}&session=1a2b3c4d&format=xml")
    assert st == 400
    st, _, j = viewer.json("GET", f"api/raw_export.php?device={RAW_DEV}&session=deadbeef")
    assert st == 404
    st, _, _ = srv.anon.req("GET", f"api/raw_export.php?device={RAW_DEV}&session=1a2b3c4d")
    assert st == 401


def test_raw_page_gaps_and_delete(srv):
    tok = srv.tokens["Board 1"]
    dev, ses = "esp32-rawgaps001", "0000beef"
    st, _, j = raw_post(srv, raw_session(dev, ses, rate=5) + raw_block(ses, 0, raw_samples(60), period=200)
                        + raw_block(ses, 3, raw_samples(60), period=200, uptime=36000), tok)
    assert st == 200 and j["stored"] == 2
    st, h, b = srv.web.req("GET", "raw.php")
    page = b.decode()
    assert st == 200 and "default-src 'self'" in h["Content-Security-Policy"]
    assert "1a2b3c4d" in page and "0000beef" in page and "2 missing" in page and "blocks 1–2" in page
    assert "5 Hz" in page and 'data-action="delete"' in page and "<script>" not in page and "style=" not in page
    viewer = login(srv, "viewer1", "Viewer-Pass-123")
    st, _, b = viewer.req("GET", "raw.php")
    assert st == 200 and b"0000beef" in b and b'data-action="delete"' not in b and b'href="raw.php"' in b
    st, _, j = viewer.json("POST", "api/raw_sessions.php", form={"action": "delete", "device": dev, "session": ses,
                                                                 "csrf": viewer.csrf("raw.php")})
    assert st == 403
    st, _, j = srv.web.json("POST", "api/raw_sessions.php", form={"action": "delete", "device": dev, "session": ses,
                                                                  "csrf": "wrong"})
    assert st == 400
    csrf = srv.web.csrf("raw.php")
    st, _, j = srv.web.json("POST", "api/raw_sessions.php", form={"action": "delete", "device": dev, "session": ses,
                                                                  "csrf": csrf})
    assert st == 200 and j["ok"] and j["deleted_blocks"] == 2
    assert srv.rdb("SELECT COUNT(*) FROM raw_blocks WHERE device_id = ?", dev) == [(0,)]
    assert srv.rdb("SELECT COUNT(*) FROM raw_sessions WHERE device_id = ?", dev) == [(0,)]
    st, _, j = srv.web.json("POST", "api/raw_sessions.php", form={"action": "delete", "device": dev, "session": ses,
                                                                  "csrf": csrf})
    assert st == 404
    # deleting a device deletes its raw captures too
    st, _, j = srv.web.json("POST", "api/devices.php", form={"action": "delete", "device": "esp32-rawbad0001",
                                                             "confirm": "esp32-rawbad0001", "csrf": csrf})
    assert j["ok"] and j["deleted_raw_blocks"] == 2
    assert srv.rdb("SELECT COUNT(*) FROM raw_sessions WHERE device_id = 'esp32-rawbad0001'") == [(0,)]


def test_raw_retention_and_db_error(srv):
    old = now_ms() - 10 * 86400 * 1000
    srv.rdb("UPDATE raw_sessions SET updated = ? WHERE device_id = 'esp32-rawtime002'", old)
    script = srv.root / "rawpurge.php"
    script.write_text("""<?php
require $argv[1] . '/config.php';
require $argv[1] . '/lib/rawstore.php';
echo raw_purge(5, true);
""")
    res = subprocess.run([PHP, str(script), str(srv.app)], capture_output=True, text=True)
    assert res.returncode == 0 and res.stdout == "2", res.stdout + res.stderr
    assert srv.rdb("SELECT COUNT(*) FROM raw_blocks WHERE device_id = 'esp32-rawtime002'") == [(0,)]
    assert srv.rdb("SELECT COUNT(*) FROM raw_sessions WHERE device_id = ?", RAW_DEV) == [(1,)]
    if hasattr(os, "geteuid") and os.geteuid() == 0:
        return                                                     # root ignores file permissions
    db = srv.data / "icesense.sqlite"
    db.chmod(0o444)
    try:
        st, _, j = raw_post(srv, raw_session(RAW_DEV, "1a2b3c4d") + raw_block("1a2b3c4d", 9, raw_samples(3)),
                            srv.tokens["Board 1"])
    finally:
        db.chmod(0o644)
    assert st == 503 and not j["ok"] and "try again" in j["error"]


GOLDEN = REPO / "tests" / "data" / "rawcapture_golden"


@pytest.mark.skipif(not (GOLDEN.with_suffix(".bin").exists() and GOLDEN.with_suffix(".csv").exists()),
                    reason="tests/data/rawcapture_golden.bin/.csv not there")
def test_raw_golden_file_round_trip(srv):
    """lab/rawcapture.py's golden capture: the server accepts it and exports the same CSV, byte for byte."""
    body = GOLDEN.with_suffix(".bin").read_bytes()
    tok = re.search(r"\bAT-[A-Za-z0-9_-]+", srv.manage("create-token", "Golden", "api")).group(0)
    st, _, j = raw_post(srv, body, tok, boot=None, uptime=None)
    assert st == 200 and j["stored"] > 0 and j["duplicates"] == 0, j
    with sqlite3.connect(srv.data / "auth.sqlite") as db:
        tid = db.execute("SELECT id FROM kiosk_tokens WHERE label = 'Golden'").fetchone()[0]
    [(dev, ses)] = srv.rdb("SELECT s.device_id, s.session FROM raw_sessions s JOIN devices d USING (device_id) "
                           "WHERE d.token_id = ?", tid)
    st, _, b = srv.web.req("GET", f"api/raw_export.php?device={dev}&session={ses:08x}&format=csv")
    assert st == 200 and b == GOLDEN.with_suffix(".csv").read_bytes()
    st, _, b = srv.web.req("GET", f"api/raw_export.php?device={dev}&session={ses:08x}&format=bin")
    assert st == 200 and b == body

# ---------------------------------------------------------------- firmware side: lib/serverlink and the simulator

FW_TOKEN = "AT-0123456789abcdef0123456789abcdef01234567"   # fixed token of tests/cpp/serverlink_test.cpp


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ not installed")
def test_firmware_batches_are_accepted(srv, tmp_path):
    """The exact bytes lib/serverlink writes (live batch + signed relay lines) go into the real server."""
    lib = REPO / "firmware" / "lib" / "serverlink"
    exe, relay, live = tmp_path / "serverlink_test", tmp_path / "relay.txt", tmp_path / "live.json"
    subprocess.run(["g++", "-std=c++11", "-O1", f"-I{lib}", str(REPO / "tests" / "cpp" / "serverlink_test.cpp"),
                    str(lib / "serverlink.cpp"), "-o", str(exe)], check=True)
    res = subprocess.run([str(exe), str(relay), str(live)], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    with sqlite3.connect(srv.data / "auth.sqlite") as db:   # the test's token, as if made on the admin page
        db.execute("INSERT INTO kiosk_tokens (label, token_hash, kind) VALUES ('Firmware test', ?, 'api')",
                   (hashlib.sha256(FW_TOKEN.encode()).hexdigest(),))
    sent = now_ms()
    st, _, j = srv.anon.json("POST", "api/ingest.php", live.read_bytes(),
                             {**bearer(FW_TOKEN), "X-Api-Token": FW_TOKEN, "Content-Type": "application/json"})
    assert st == 200 and j["stored"] == 1, j
    [(ts, src)] = srv.rdb("SELECT ts, ts_source FROM readings WHERE device_id = 'esp32-a4cf12345678' AND boot = 7")
    assert src == "server" and abs(ts - (sent - (123456 - 2000))) < 5000    # placed by uptime: no clock on the board
    st, _, j = srv.anon.json("POST", "api/relay.php", relay.read_bytes(), {"Content-Type": "text/plain"})
    assert st == 200 and all(x["ok"] for x in j["lines"]) and len(j["lines"]) == 3, j
    assert j["stored"] + j["rejected"] == 7 and j["stored"] >= 5      # boot-4 rows without a time: no_time
    got = srv.rdb("SELECT uptime_ms, cap_heater_on, relay_on, heater_on_time_ms, cap_heater_on_time_ms FROM readings "
                  "WHERE device_id = 'esp32-a4cf12345678' AND boot = 5 AND uptime_ms >= 140000 ORDER BY uptime_ms")
    assert got == [(140000, 1, 0, 52000, 61000), (200000, 1, None, 112000, 121000)]   # fw 0.11 log columns
    assert set(srv.rdb("SELECT heater_power_w, cap_heater_power_w FROM readings "
                       "WHERE device_id = 'esp32-a4cf12345678' AND boot IN (4, 5)")) == {(0.25, 0.5)}
    [(live_on, pw, cpw)] = srv.rdb("SELECT heater_on_time_ms, heater_power_w, cap_heater_power_w FROM readings "
                                   "WHERE device_id = 'esp32-a4cf12345678' AND boot = 7")
    assert (live_on, pw, cpw) == (4294967295, 0.25, None)
    assert srv.rdb("SELECT res_10k_log10, res_100k_log10, res_1m_log10, res_pullup_ohm FROM readings "
                   "WHERE device_id = 'esp32-a4cf12345678' AND boot = 7") == [(4.123, None, 3.5, 100000)]   # live scan
    assert srv.rdb("SELECT COUNT(*) FROM readings WHERE device_id = 'esp32-a4cf12345678' AND boot = 5 "
                   "AND (res_pullup_ohm IS NOT NULL OR res_10k_log10 IS NOT NULL)") == [(0,)]   # relay rows: no scan
    st, _, j = srv.anon.json("POST", "api/relay.php", relay.read_bytes(), {"Content-Type": "text/plain"})
    assert j["stored"] == 0 and j["duplicates"] >= 5                  # sending twice is harmless


def test_simulator_uploads_live_and_relays_the_log(srv):
    """simulator/device.py with --upload against the server, then its phone relay: the log rows are duplicates."""
    from simulator.device import VirtualDevice
    tok = re.search(r"\bAT-[A-Za-z0-9_-]+", srv.manage("create-token", "Simulator", "api")).group(0)
    dev = VirtualDevice(device_id="sim-e2e-001", window_s=2.0)
    dev.upload = True
    dev.set_time({"epoch_ms": now_ms()})
    dev.set_server({"enabled": True, "url": srv.base + "/", "token": tok, "interval_s": 10})
    dev.server_test()
    for _ in range(150):
        dev.tick()
    for _ in range(4):          # 100 rows per POST; a full batch makes the next round due at once
        dev.upload_step()
    s = dev.server_json()
    assert s["test"] == {"state": "ok", "message": 'Server reached, token "Simulator" accepted.'}
    assert s["state"] == "ok" and s["sent_rows"] == 150 and s["queued_rows"] == 0 and s["lost_rows"] == 0, s
    rows = srv.rdb("SELECT uptime_ms, ts_source FROM readings WHERE device_id = 'sim-e2e-001' ORDER BY uptime_ms")
    assert len(rows) == 150 and {r[1] for r in rows} == {"device"}
    assert [r[0] for r in rows] == [round(i * 2000) for i in range(150)]
    text, hdr = dev.phone_relay("all")
    st, _, j = srv.anon.json("POST", "api/relay.php", text, {"Content-Type": "text/plain"})
    assert st == 200 and j["stored"] == 0 and j["duplicates"] == int(hdr["X-Relay-Rows"]) > 0, j
    # a wrong token on the device: the server says so, the rows stay queued on the device
    dev.set_server({"token": "AT-not-a-real-token-000000"})
    for _ in range(5):
        dev.tick()
    dev.upload_step()
    s = dev.server_json()
    assert s["state"] == "error" and s["last_http"] == 401 and s["queued_rows"] == 5 and s["retry_in_s"] > 200

