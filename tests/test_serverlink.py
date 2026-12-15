"""Unit test of the data-server link logic (firmware/lib/serverlink): SHA-256/HMAC, upload JSON, data-log parsing,
relay lines, retry policy, time. The C++ side checks itself; the relay lines it writes are verified here with
Python's hmac and the upload schema, the way the server checks them."""
import hashlib
import hmac
import json
import os
import shutil
import subprocess

import pytest
from jsonschema import Draft202012Validator

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "firmware", "lib", "serverlink")
TEST_CPP = os.path.join(ROOT, "tests", "cpp", "serverlink_test.cpp")
TOKEN = "AT-0123456789abcdef0123456789abcdef01234567"   # same as in serverlink_test.cpp
SCHEMA = json.load(open(os.path.join(ROOT, "schema", "upload.schema.json")))


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ not installed")
def test_serverlink(tmp_path):
    exe, out = str(tmp_path / "serverlink_test"), tmp_path / "relay.txt"
    # -std=c++11: the ESP32 toolchain's language level (brace-init of structs with default members fails there)
    subprocess.run(["g++", "-std=c++11", "-O1", "-Wall", "-Wextra", "-Werror", f"-I{LIB}", TEST_CPP,
                    os.path.join(LIB, "serverlink.cpp"), "-o", exe], check=True)
    res = subprocess.run([exe, str(out)], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    assert res.stdout.strip().endswith("0 failures")

    key = hashlib.sha256(TOKEN.encode()).digest()
    v = Draft202012Validator(SCHEMA)
    lines = out.read_bytes().split(b"\n")
    assert lines[-1] == b"" and len(lines) == 4
    batches = []
    for line in lines[:-1]:
        sig, body = line.split(b" ", 1)
        assert hmac.compare_digest(sig.decode(), hmac.new(key, body, hashlib.sha256).hexdigest())
        b = json.loads(body)
        assert not list(v.iter_errors(b)), list(v.iter_errors(b))[0].message
        assert b["source"] == "relay" and b["boot"] == 5 and b["time_utc"] == "2026-12-13T10:04:20Z"
        assert len({r.get("boot", b["boot"]) for r in b["rows"]}) == 1, "boots mixed in one line"
        assert 1 <= len(b["rows"]) <= 3
        batches.append(b)
    rows = [r for b in batches for r in b["rows"]]
    assert [(r.get("boot", 5), r["uptime_ms"]) for r in rows] == [
        (4, 500), (4, 60400), (5, 1000), (5, 62100), (5, 80000), (5, 140000), (5, 200000)]
    old = rows[0]                                       # older firmware line: no chip/cap temperature, no clock
    assert old["time_utc"] is None and old["chip_temp_c"] is None and old["cap_temp_c"] is None
    assert old["cap_delta_pct"] is None and old["temp_c"] == 21.5 and old["trigger"] == "boot"
    assert rows[2]["cap_counts"] == 12345677.5          # log text survives exactly (double, same decimals)
    assert rows[4] == {"uptime_ms": 80000, "time_utc": "2026-12-13T10:01:20Z", "trigger": "change", "state": 3,
                       "thickness_mm": 1.25, "defrost_request": 0, "heater_on": 0, "cap_delta_pct": 12.3,
                       "cap_counts": 11000000.0, "res_log10": 7.1, "temp_c": 20.5, "chip_temp_c": 41.5,
                       "cap_temp_c": -1.5, "cap_heater_on": None, "relay_on": None, "heater_on_time_ms": None,
                       "cap_heater_on_time_ms": None}   # written before fw 0.11: no output / on-time columns
    assert rows[6]["heater_on"] == 1 and rows[6]["defrost_request"] == 1
    assert [(r["cap_heater_on"], r["relay_on"], r["heater_on_time_ms"], r["cap_heater_on_time_ms"]) for r in rows[5:]] \
        == [(1, 0, 52000, 61000), (1, None, 112000, 121000)]   # empty relay_on = not fitted
