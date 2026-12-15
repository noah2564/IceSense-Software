import base64
import json
import re
import threading
import urllib.error
import urllib.request

import pytest

from simulator.device import VirtualDevice, serve


def start(dev, password=None):
    srv = serve(dev, "127.0.0.1", 0, password)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, f"http://127.0.0.1:{srv.server_address[1]}"


def call(url, body=None, auth=None):
    req = urllib.request.Request(url, data=None if body is None else json.dumps(body).encode(),
                                 method="GET" if body is None else "POST",
                                 headers={"Content-Type": "application/json"})
    if auth:
        req.add_header("Authorization", "Basic " + base64.b64encode(auth.encode()).decode())
    try:
        with urllib.request.urlopen(req) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


@pytest.fixture
def dev():
    return VirtualDevice(cycle_s=600, window_s=2.0)


@pytest.fixture
def api(dev):
    srv, base = start(dev)
    yield base
    srv.shutdown()


def run_windows(dev, n):
    return [dev.tick() for _ in range(n)]


def test_full_cycle_reaches_ice_requests_defrost_and_recovers(dev):
    ws = run_windows(dev, 300)
    names = [w["state_name"] for w in ws]
    for s in ("clear", "condensation", "frost", "ice", "melting"):
        assert s in names
    assert any(w["defrost_request"] for w in ws)
    assert ws[-1]["state_name"] == "clear" and not ws[-1]["defrost_request"]
    assert max(w["thickness_mm"] for w in ws) > 3


def test_relay_is_disabled_by_default_and_follows_request_when_enabled(dev):
    ws = run_windows(dev, 300)
    assert not any(w["relay_on"] for w in ws)
    dev.set_relay(True)
    ws = run_windows(dev, 300)
    assert any(w["relay_on"] for w in ws)
    assert all(w["relay_on"] == w["defrost_request"] for w in ws)


def test_state_endpoint(dev, api):
    run_windows(dev, 200)
    code, body = call(api + "/api/state")
    s = json.loads(body)
    assert code == 200 and s["state_name"] == "ice" and s["thickness_calibrated"] is False
    assert s["baseline"]["captured"] and s["relay"] == {"enabled": False, "on": False, "fitted": True}
    for k in ("heater", "cap_heater"):                                # main PCB and capacitive PCB heater
        assert s[k]["fitted"] and s[k]["on"] is False and "manual" not in s[k] and s[k]["on_time_ms"] == 0
    assert s["params"]["ice_pct"] == 20.0
    assert s["raw"]["res_pullup_ohm"] in (10000, 100000, 1000000)     # pull-up range behind res_log10
    assert isinstance(s["internal_temp_c"], float)
    assert isinstance(s["cap_temp_c"], float)
    assert s["last_restart"] == {"reason": "power_on"}       # firmware adds "note" after a watchdog/software restart


def test_raw_endpoint(dev, api):
    r = json.loads(call(api + "/api/raw")[1])                   # before the first window: nothing read yet
    ids = [x["id"] for x in r["sensors"]]
    assert ids == ["temp_main", "temp_cap", "temp_chip", "cap", "res"]   # firmware order
    assert not r["sensors"][0]["ok"] and r["sensors"][0]["age_ms"] is None
    run_windows(dev, 3)
    r = json.loads(call(api + "/api/raw")[1])
    s = {x["id"]: x for x in r["sensors"]}
    assert all(x["ok"] and x["error"] is None for x in s.values())
    assert s["cap"]["values"]["code"] > 0 and s["res"]["values"]["ohm"] > 0
    assert isinstance(s["temp_main"]["values"]["temp_c"], float) and r["sample_rate_hz"] == 10
    assert set(s["cap"]["values"]) == {"code", "freq_hz", "tank_pf", "sensor_pf", "status"}
    assert set(s["res"]["values"]) >= {"volts", "pullup_ohm", "ohm"}
    assert s["res"]["values"]["pullup_ohm"] in (10000, 100000, 1000000) and 0 < s["res"]["values"]["volts"] < 3.3
    assert {"ohm_10k", "ohm_100k", "ohm_1m"} <= set(s["res"]["values"])   # the scan: every range's reading


LIVE_KEYS = {"boot_count", "uptime_ms", "cap_counts", "cap_delta_pct", "res_log10", "res_pullup_ohm",
             "res_10k_log10", "res_100k_log10", "res_1m_log10", "res_age_ms", "temp_c", "cap_temp_c", "chip_temp_c"}


def test_live_endpoint(dev, api):
    """GET /api/live (firmware liveJson(), the page's 4 Hz view): same keys, time between windows, resistance
    from the latest 2 s measurement."""
    ws = run_windows(dev, 30)
    r = json.loads(call(api + "/api/live")[1])
    assert set(r) == LIVE_KEYS and r["boot_count"] == dev.boot_count
    last = ws[-1]["uptime_s"] * 1000
    assert last <= r["uptime_ms"] <= last + dev.window_s * 1000     # after the newest window, before the next
    assert r["res_pullup_ohm"] in (10000, 100000, 1000000) and 0 <= r["res_age_ms"] < 2000
    assert isinstance(r["cap_delta_pct"], float) and isinstance(r["temp_c"], float)
    dev._tick_wall -= 0.3 / dev.speed                                 # 300 ms later: same 2 s measurement or the next
    r2 = json.loads(call(api + "/api/live")[1])
    assert r2["uptime_ms"] >= r["uptime_ms"]
    if r2["uptime_ms"] // 2000 == r["uptime_ms"] // 2000:
        assert r2["res_log10"] == r["res_log10"]


def test_res_hold_test(dev, api):
    run_windows(dev, 3)
    assert call(api + "/api/res/hold", {"range": "2k"})[0] == 400
    assert call(api + "/api/res/hold", {})[0] == 400
    code, body = call(api + "/api/res/hold", {"range": "100k"})
    assert code == 200 and json.loads(body) == {"hold": "100k", "for_ms": 120000}
    res = {x["id"]: x for x in json.loads(call(api + "/api/raw")[1])["sensors"]}["res"]["values"]
    h = res["hold"]
    assert h["range"] == "100k" and h["pullup_ohm"] == 100000 and 0 < h["volts"] < 3.3 and h["left_ms"] > 0
    assert json.loads(call(api + "/api/res/hold", {"range": "off"})[1]) == {"hold": None}
    assert "hold" not in {x["id"]: x for x in json.loads(call(api + "/api/raw")[1])["sensors"]}["res"]["values"]
    call(api + "/api/res/hold", {"range": "1m"})
    run_windows(dev, int(130 / dev.window_s) + 1)             # ends by itself after 2 minutes
    assert "hold" not in {x["id"]: x for x in json.loads(call(api + "/api/raw")[1])["sensors"]}["res"]["values"]


def test_history_csv_columns_and_rows(dev, api):
    run_windows(dev, 10)
    code, body = call(api + "/api/history.csv")
    lines = body.decode().strip().split("\n")
    assert lines[0] == ("uptime_s,state,state_name,thickness_mm,defrost_request,heater_on,cap_delta_pct,"
                        "cap_counts,res_log10,temp_c,chip_temp_c,cap_temp_c,cap_heater_on,relay_on,"
                        "heater_on_time_ms,cap_heater_on_time_ms,"
                        "res_10k_log10,res_100k_log10,res_1m_log10")   # firmware HISTORY_CSV_HEADER
    assert len(lines) == 11 and all(len(l.split(",")) == 19 for l in lines)
    r = lines[2].split(",")
    assert lines[1].split(",")[0] == "0.0" and r[5] == r[12] == r[13] == "0"   # one decimal; heaters, relay off
    assert r[14] == r[15] == "0"                                               # no on-time yet
    # the chosen value agrees with every range that can measure it (scan columns empty at a rail)
    for l in lines[1:]:
        c = l.split(",")
        assert any(c[16:19]) and all(abs(float(x) - float(c[8])) < 0.05 for x in c[16:19] if x)


def test_history_csv_since_returns_only_newer_rows(dev, api):
    run_windows(dev, 10)                                    # uptime 0, 2, ..., 18 s
    rows = lambda q: call(api + "/api/history.csv" + q)[1].decode().strip().split("\n")[1:]
    assert [r.split(",")[0] for r in rows("?since=12.0")] == ["14.0", "16.0", "18.0"]
    assert len(rows("?since=11.96")) == 3 and len(rows("?since=18")) == 0   # compared in tenths
    assert len(rows("?since=abc")) == 9 and len(rows("")) == 10             # unparseable = 0


def test_page_is_served(api):
    code, body = call(api + "/")
    assert code == 200 and b"ICE-SENSE" in body


def test_params_validation_and_update(dev, api):
    assert call(api + "/api/params", {"ice_pct": 25})[0] == 200
    assert dev.params.ice_pct == 25
    for bad in ({"nope": 1}, {"ice_pct": "x"}, {"ice_pct": 1e9}, {"confirm_windows": 1.5},
                {"defrost_off_mm": 5, "defrost_on_mm": 2}):
        code, msg = call(api + "/api/params", bad)
        assert code == 400, bad
    assert dev.params.ice_pct == 25 and dev.params.confirm_windows == 2   # rejected = unchanged
    call(api + "/api/params/defaults", {})
    assert dev.params.ice_pct == 20.0


def test_relay_endpoint_rejects_non_boolean(api):
    assert call(api + "/api/relay", {"enabled": "yes"})[0] == 400
    assert call(api + "/api/relay", {"enabled": True})[0] == 200


def test_manual_output_test_forces_outputs_then_returns_to_auto(dev, api):
    assert call(api + "/api/manual", {"output": "relay", "mode": "maybe"})[0] == 400
    assert call(api + "/api/manual", {"output": "fan", "mode": "on"})[0] == 400
    for bad in ({"output": 1, "mode": "on"}, {"output": ["relay"], "mode": "on"}, {"output": "relay", "mode": 1}):
        assert call(api + "/api/manual", bad)[0] == 400, bad
    code, body = call(api + "/api/manual", {"output": "relay", "mode": "on"})
    s = json.loads(body)
    assert code == 200 and s["relay"]["on"] and s["relay"]["manual"] == "on" and s["relay"]["manual_left_s"] == 600
    assert not s["relay"]["enabled"]                                   # the saved setting is not touched
    ws = run_windows(dev, 10)
    assert all(w["relay_on"] for w in ws)                              # forced on, also without a defrost request
    s = json.loads(call(api + "/api/manual", {"output": "heater", "mode": "on"})[1])
    assert s["heater"]["on"] and s["heater"]["manual"] == "on" and not s["cap_heater"]["on"]
    ws = run_windows(dev, 5)                                           # 2 s windows
    assert [w["heater_on_time_ms"] for w in ws] == [0, 2000, 4000, 6000, 8000]   # on-time since boot, per window
    assert all(w["heater_on"] and not w["cap_heater_on"] and w["cap_heater_on_time_ms"] == 0 for w in ws)
    s = json.loads(call(api + "/api/manual", {"output": "cap_heater", "mode": "on"})[1])
    assert s["cap_heater"]["on"] and s["cap_heater"]["manual"] == "on" and s["heater"]["on"]
    run_windows(dev, 305)                                              # > 600 s later: all automatic again
    s = json.loads(call(api + "/api/state")[1])
    assert "manual" not in s["relay"] and not any("manual" in s[k] or s[k]["on"] for k in ("heater", "cap_heater"))
    assert s["heater"]["on_time_ms"] == 600000 and s["cap_heater"]["on_time_ms"] == 600000   # 10 min forced on each
    # energy = on-time x power: 600 s x 0.208 W = 124.8 J = 0.034667 Wh; 600 s x 0.5 W = 0.083333 Wh
    assert (s["heater"]["power_w"], s["heater"]["energy_wh"]) == (0.208, 0.034667)
    assert (s["cap_heater"]["power_w"], s["cap_heater"]["energy_wh"]) == (0.5, 0.083333)
    log = call(api + "/api/log.csv")[1].decode().strip().split("\n")
    assert log[0].endswith(",cap_temp_c,cap_heater_on,relay_on,heater_on_time_ms,cap_heater_on_time_ms")
    code, body = call(api + "/api/restart", {})
    assert code == 200 and json.loads(body) == {"restarting": True}


def test_baseline_without_auto_baseline_starts_unknown_then_works():
    dev = VirtualDevice(auto_baseline=False)
    ws = run_windows(dev, 20)
    assert {w["state_name"] for w in ws} == {"unknown"}
    assert not any(w["defrost_request"] for w in ws)
    with pytest.raises(ValueError):
        VirtualDevice(auto_baseline=False).capture_baseline()   # nothing measured yet
    dev.capture_baseline()
    assert "clear" in [w["state_name"] for w in run_windows(dev, 20)]


def test_baseline_taken_on_a_dirty_sensor_hides_the_deposit():
    """A technician capturing the baseline while iced up gets wrong results: the UI warns about it."""
    dev = VirtualDevice(auto_baseline=False)
    run_windows(dev, 150)            # iced up
    dev.capture_baseline()
    ws = run_windows(dev, 5)
    assert ws[-1]["cap_delta_pct"] < 5


def test_basic_auth(dev):
    srv, base = start(dev, password="pw")
    try:
        assert call(base + "/api/state")[0] == 401
        assert call(base + "/api/state", auth="service:wrong")[0] == 401
        assert call(base + "/api/state", auth="service:pw")[0] == 200
        assert call(base + "/api/relay", {"enabled": True})[0] == 401
    finally:
        srv.shutdown()


def test_state_file_persists_settings(tmp_path):
    f = str(tmp_path / "nvs.json")
    d1 = VirtualDevice(state_file=f)
    d1.set_relay(True)
    d1.set_params({"ice_pct": 33})
    d2 = VirtualDevice(state_file=f)
    assert d2.relay_enabled and d2.params.ice_pct == 33 and d2.boot_count == d1.boot_count + 1


def test_data_log_records_boot_periodic_and_changes(dev):
    dev.set_log({"interval_s": 10})
    run_windows(dev, 300)
    rows = list(dev.log)
    assert rows[0]["trigger"] == "boot"
    periodic = [r["uptime_s"] for r in rows if r["trigger"] == "periodic"]
    assert all(10 <= b - a <= 12 for a, b in zip(periodic, periodic[1:]))
    assert {"frost", "ice", "melting"} <= {r["state_name"] for r in rows if r["trigger"] == "change"}


def test_data_log_api(dev, api):
    assert call(api + "/api/log", {"interval_s": 1})[0] == 400
    assert call(api + "/api/log", {"retention_h": 0.5})[0] == 400
    assert call(api + "/api/log", {"enabled": "yes"})[0] == 400
    code, body = call(api + "/api/log", {"interval_s": 2, "retention_h": 1})
    assert code == 200 and json.loads(body)["log"]["interval_s"] == 2
    run_windows(dev, 2000)                                   # 4000 s > 1 h retention
    assert len(dev.log) == 1800
    code, body = call(api + "/api/log.csv")
    lines = body.decode().strip().split("\n")
    assert lines[0].startswith("boot,uptime_s,time_utc,trigger") and len(lines) == 1801
    s = json.loads(call(api + "/api/log/clear", {})[1])
    assert s["log"]["records"] == 0


def test_browser_time(dev, api):
    assert json.loads(call(api + "/api/state")[1])["clock"]["source"] == "none"
    assert call(api + "/api/time", {"epoch_ms": 12})[0] == 400
    s = json.loads(call(api + "/api/time", {"epoch_ms": 1800000000000})[1])
    assert s["clock"]["source"] == "manual" and s["clock"]["utc"].startswith("2027-01-15")


def test_wifi_settings(tmp_path):
    f = str(tmp_path / "nvs.json")
    d = VirtualDevice(state_file=f)
    srv, api = start(d)
    try:
        net = json.loads(call(api + "/api/state")[1])["net"]
        assert net["sta_status"] == "not configured" and net["hostname"] == "icesense" and net["ap_ip"] == "192.168.4.1"
        assert net["device_name"] == net["ap_ssid"]
        scan = json.loads(call(api + "/api/wifi/scan")[1])
        assert not scan["running"] and "FactoryNet" in [n["ssid"] for n in scan["networks"]]
        for bad in ({"ssid": "FactoryNet"}, {"ssid": "FactoryNet", "pass": "short"}, {"hostname": "-x"},
                    {"pass": "secret123"}, {"ssid": 5, "pass": ""}):
            assert call(api + "/api/wifi", bad)[0] == 400, bad
        code, body = call(api + "/api/wifi", {"ssid": "FactoryNet", "pass": "factory-secret-9", "hostname": "Line3"})
        net = json.loads(body)["net"]
        assert code == 200 and net["sta_connected"] and net["sta_ip"] and net["hostname"] == "line3"
        assert b"factory-secret-9" not in body
        assert call(api + "/api/wifi", {"hostname": "line4"})[0] == 200          # name only: password kept
        assert d.sta_pass == "factory-secret-9"
        assert VirtualDevice(state_file=f).sta_ssid == "FactoryNet"              # survives a restart
        net = json.loads(call(api + "/api/wifi", {"ssid": "Nowhere", "pass": ""})[1])["net"]
        assert net["sta_status"] == "network not found" and not net["sta_connected"]
        net = json.loads(call(api + "/api/wifi", {"ssid": ""})[1])["net"]
        assert net["sta_status"] == "not configured"
    finally:
        srv.shutdown()


def test_serial_console(tmp_path):
    f = str(tmp_path / "nvs.json")
    d = VirtualDevice(state_file=f)
    run_windows(d, 3)
    srv, api = start(d)
    try:
        c = json.loads(call(api + "/api/console?from=0&files=1")[1])
        assert "boot #1" in c["text"] and c["text"].count(" thick=") == 3
        assert c["from"] == 0 and not c["more"] and c["files"] == [] and c["save"] is False
        assert json.loads(call(api + f"/api/console?from={c['next']}")[1])["text"] == ""   # nothing new yet
        assert call(api + "/api/console", {"save": "yes"})[0] == 400
        r = json.loads(call(api + "/api/console", {"save": True})[1])
        assert r["save"] and r["files"][0]["boot"] == 1
        run_windows(d, 2)
        text = call(api + "/api/console/file?boot=1")[1].decode()
        assert text.startswith("\nsim-001 fw sim boot #1") and text.count("thick=") == 5   # since boot, not only since saving
        assert call(api + "/api/console/file?boot=9")[0] == 404
        d.con_print("x" * 40000 + "\n")                                    # more than the RAM ring holds
        c = json.loads(call(api + "/api/console?from=0")[1])
        assert c["from"] > 0 and c["more"] and len(c["text"]) == 3072
        assert VirtualDevice(state_file=f).console_save                    # setting survives a restart
        assert json.loads(call(api + "/api/console/clear", {})[1])["files"] == []
    finally:
        srv.shutdown()


def test_status_led(tmp_path):
    """Firmware /api/state "led" + POST /api/led, /api/led/identify (lib/statusled): the simulator reports the same."""
    f = str(tmp_path / "nvs.json")
    dev = VirtualDevice(auto_baseline=False, state_file=f)
    srv, api = start(dev)
    try:
        led = json.loads(call(api + "/api/state")[1])["led"]
        assert led["fitted"] and led["main"] == "no_baseline" and led["mode"] == "on" and led["brightness"] == "low"
        assert led["lit"] and led["health"] == [] and led["special"] is None
        run_windows(dev, 5)
        dev.capture_baseline()
        run_windows(dev, 10)
        assert json.loads(call(api + "/api/state")[1])["led"]["main"] == "clear"
        for bad in ({"mode": "dim"}, {"mode": 1}, {"brightness": 2}, {"brightness": "max"}):
            assert call(api + "/api/led", bad)[0] == 400, bad
        led = json.loads(call(api + "/api/led", {"mode": "off", "brightness": "high"})[1])["led"]
        assert led["mode"] == "off" and led["brightness"] == "high" and not led["lit"]   # past the boot window
        led = json.loads(call(api + "/api/led/identify", {})[1])["led"]
        assert led["special"] == "identify" and led["lit"]
        run_windows(dev, 6)                                            # rainbow over: status for a while, also in Off
        led = json.loads(call(api + "/api/state")[1])["led"]
        assert led["special"] is None and led["lit"]
        call(api + "/api/manual", {"output": "heater", "mode": "on"})
        assert json.loads(call(api + "/api/state")[1])["led"]["health"] == ["attention"]
        assert VirtualDevice(state_file=f).led_mode == "off"          # kept like NVS led_mode
    finally:
        srv.shutdown()


# ---- data server upload settings and the phone relay (firmware: srvJson(), relayStream())
SRV_TOKEN = "AT-simulator-test-0123456789"


def test_data_server_settings(dev, api):
    st, b = call(api + "/api/server")
    j = json.loads(b)
    assert st == 200 and j["enabled"] is False and j["url"] == "" and j["token_set"] is False
    assert j["interval_s"] == 30 and j["status"]["state"] == "off" and j["firmware_defaults"] is True
    for bad in ({"enabled": True}, {"url": "ftp://data.example.com"}, {"url": "https://a b"}, {"interval_s": 5},
                {"interval_s": 301}, {"token": "has space x"}, {"token": "short"}, {"enabled": "yes"},
                {"insecure": 1}):
        assert call(api + "/api/server", bad)[0] == 400, bad
    st, b = call(api + "/api/server", {"enabled": True, "url": "https://data.example.com/ice//", "token": SRV_TOKEN})
    s = json.loads(b)["server"]
    assert st == 200 and SRV_TOKEN.encode() not in b
    assert s["url"] == "https://data.example.com/ice" and s["token_set"] and s["state"] == "ok"   # simulator: pretends
    st, b = call(api + "/api/server", {"token": "", "interval_s": 60})                         # "" keeps the token
    assert json.loads(b)["server"]["token_set"] and json.loads(b)["server"]["interval_s"] == 60
    assert json.loads(call(api + "/api/server/test", {})[1])["server"]["test"]["state"] == "ok"
    assert SRV_TOKEN.encode() not in call(api + "/api/server")[1]
    assert SRV_TOKEN not in dev.console_json()["text"]
    assert json.loads(call(api + "/api/server")[1])["firmware_defaults"] is False          # saved on the page
    st, b = call(api + "/api/server/defaults", {})                                            # "Use firmware defaults"
    s = json.loads(b)["server"]
    assert st == 200 and s["firmware_defaults"] and not s["enabled"] and s["url"] == "" and not s["token_set"]
    assert s["interval_s"] == 30 and s["state"] == "off"


def test_firmware_defaults_come_back_after_page_settings(tmp_path):
    """--server-url/--token play secrets.h: page settings win, also after a restart; the button restores them."""
    sf = str(tmp_path / "state.json")
    dev = VirtualDevice(state_file=sf)
    dev.srv_defaults = {**dev.srv_defaults, "url": "https://built.in/ice", "token": SRV_TOKEN, "enabled": True}
    dev.server_defaults()
    assert dev.server_json()["url"] == "https://built.in/ice" and dev.server_json()["enabled"]
    dev.set_server({"url": "https://other.example", "enabled": False})
    dev2 = VirtualDevice(state_file=sf)                                     # restart: the saved settings stay
    assert dev2.server_json()["url"] == "https://other.example" and not dev2.server_json()["firmware_defaults"]
    dev2.srv_defaults = dict(dev.srv_defaults)
    s = dev2.server_defaults()["server"]
    assert s["url"] == "https://built.in/ice" and s["enabled"] and s["token_set"] and s["firmware_defaults"]
    assert not VirtualDevice(state_file=sf).srv_saved                       # nothing saved any more


def test_phone_relay_lines_are_signed_and_follow_the_ack(dev, api):
    import hashlib
    import hmac as hm
    import time
    from jsonschema import Draft202012Validator

    def get(path):
        try:
            with urllib.request.urlopen(api + path) as r:
                return r.status, r.headers, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.headers, e.read()

    run_windows(dev, 200)
    st, _, b = get("/api/phone-relay")
    assert st == 409 and b"clock" in b
    call(api + "/api/time", {"epoch_ms": int(time.time() * 1000)})
    st, _, b = get("/api/phone-relay")
    assert st == 409 and b"token" in b
    call(api + "/api/server", {"url": "https://data.example.com", "token": SRV_TOKEN})
    run_windows(dev, 100)
    st, h, b = get("/api/phone-relay?since=all")
    assert st == 200 and b.endswith(b"\n")
    key = hashlib.sha256(SRV_TOKEN.encode()).digest()
    schema = Draft202012Validator(json.load(open("schema/upload.schema.json")))
    rows = []
    for line in b.split(b"\n")[:-1]:
        sig, body = line.split(b" ", 1)
        assert hm.compare_digest(sig.decode(), hm.new(key, body, hashlib.sha256).hexdigest())
        batch = json.loads(body)
        assert not list(schema.iter_errors(batch)) and batch["source"] == "relay" and batch["time_utc"]
        assert (batch["heater_power_w"], batch["cap_heater_power_w"]) == (0.208, 0.5)   # for the server's energy
        assert len(batch["rows"]) <= 60
        rows += batch["rows"]
    assert len(rows) == len(dev.log) == int(h["X-Relay-Rows"]) > 5
    assert rows[0]["trigger"] == "boot" and rows[0]["time_utc"] is None and rows[-1]["time_utc"]
    assert h["X-Relay-Last"] == "1:%d" % rows[-1]["uptime_ms"]
    assert call(api + "/api/phone-relay/ack", {"boot": 1, "uptime_ms": "x"})[0] == 400
    boot, up = map(int, h["X-Relay-Last"].split(":"))
    assert call(api + "/api/phone-relay/ack", {"boot": boot, "uptime_ms": up})[0] == 200
    st, h, b = get("/api/phone-relay?since=last")
    assert st == 200 and b == b"" and h["X-Relay-Rows"] == "0" and "X-Relay-Last" not in h
    run_windows(dev, 60)                                  # 2 min more: new periodic records only
    st, h, b = get("/api/phone-relay")
    new = [r for line in b.split(b"\n")[:-1] for r in json.loads(line.split(b" ", 1)[1])["rows"]]
    assert new and all(r["uptime_ms"] > up for r in new) and len(new) == int(h["X-Relay-Rows"])


def test_raw_capture_api(dev, api):
    """/api/rawcap mirror (schema/rawcapture-format.md): start/status/stop/download/delete and the error codes."""
    from lab import rawcapture as rc
    from lab import replay_raw as rr

    def get(path):
        try:
            with urllib.request.urlopen(api + path) as r:
                return r.status, r.headers, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.headers, e.read()

    st, _, b = get("/api/rawcap")
    j = json.loads(b)
    assert st == 200 and j["active"] is False and j["sessions"] == [] and j["bytes_max"] == 1572864
    assert j["upload"] == {"enabled": False, "pending_blocks": 0, "sent_blocks": 0, "lost_blocks": 0,
                           "last_ok_utc": "", "last_error": ""}
    for bad in ({"action": "start", "rate_hz": 3}, {"action": "start", "rate_hz": True},
                {"action": "start", "duration_s": -1}, {"action": "start", "duration_s": 30 * 86400 + 1},
                {"action": "start", "duration_s": 1.5}, {"action": "jump"}, {}, {"action": "delete"}):
        assert call(api + "/api/rawcap", bad)[0] == 400, bad
    st, b = call(api + "/api/rawcap", {"action": "start", "rate_hz": 2, "duration_s": 0})
    j = json.loads(b)
    assert st == 200 and j["active"] and re.fullmatch(r"[0-9a-f]{8}", j["session"]) and j["ends_in_s"] is None
    sid = j["session"]
    assert call(api + "/api/rawcap", {"action": "start", "rate_hz": 1})[0] == 409
    run_windows(dev, 400)                                    # 800 s at 2 Hz = 1600 samples, 26 full blocks
    j = json.loads(get("/api/rawcap")[2])
    assert j["samples"] == 1600 and j["blocks"] == 26 and j["rate_hz"] == 2 and j["upload"]["pending_blocks"] == 26
    assert j["sessions"][0]["session"] == sid and j["sessions"][0]["active"] and j["bytes_used"] > 26 * 400
    assert call(api + "/api/rawcap", {"action": "delete", "session": sid})[0] == 409
    assert call(api + "/api/rawcap", {"action": "stop"})[0] == 200
    j = json.loads(get("/api/rawcap")[2])
    assert not j["active"] and j["sessions"][0]["blocks"] == 27 and not j["sessions"][0]["active"]
    st, h, data = get("/api/rawcap/download?session=" + sid)
    assert st == 200 and h["Content-Type"] == "application/octet-stream" and len(data) == j["bytes_used"]
    c = rc.decode(data)
    assert c.error is None and [b.seq for b in c.blocks] == list(range(27))
    assert sum(len(b.samples) for b in c.blocks) == 1600 and len(c.blocks[-1].samples) == 40
    meta = c.sessions[int(sid, 16)]
    assert meta["rate_hz"] == 2 and meta["period_ms"] == 500 and meta["device_id"] == "sim-001"
    assert meta["params"]["ice_pct"] == 20.0 and meta["cap"]["baseline_counts"] > 0 and meta["start_utc"] is None
    assert all(b.utc_ms == 0 and b.boot == 1 for b in c.blocks)
    # the simulated codes replay into the scenario's cycle
    names = {r["state_name"] for r in rr.replay(
        [rr.Session(int(sid, 16), meta, list(rc.iter_samples(c.blocks)))], rr.Options())}
    assert {"clear", "condensation", "frost", "ice", "melting"} <= names
    assert get("/api/rawcap/download?session=00000001")[0] == 404
    assert get("/api/rawcap/download")[0] == 400
    assert call(api + "/api/rawcap", {"action": "delete", "session": "00000001"})[0] == 404
    # a timed capture with the clock set ends by itself
    call(api + "/api/time", {"epoch_ms": 1765800000000})
    sid2 = json.loads(call(api + "/api/rawcap", {"action": "start", "duration_s": 100})[1])["session"]
    assert json.loads(get("/api/rawcap")[2])["ends_in_s"] == 100
    run_windows(dev, 60)
    j = json.loads(get("/api/rawcap")[2])
    assert not j["active"] and [s["session"] for s in j["sessions"]] == [sid, sid2]
    c2 = rc.decode(get("/api/rawcap/download?session=" + sid2)[2])
    assert sum(len(b.samples) for b in c2.blocks) == 100 and c2.blocks[0].utc_ms > 0
    assert c2.sessions[int(sid2, 16)]["start_utc"].endswith("Z")
    assert call(api + "/api/rawcap", {"action": "delete", "session": sid})[0] == 200
    j = json.loads(call(api + "/api/rawcap", {"action": "delete", "session": "all"})[1])
    assert j["sessions"] == [] and j["bytes_used"] == 0


def test_raw_capture_upload_pretends_or_posts_to_raw_php(dev):
    """Without --upload the blocks count as sent; with it they go to <url>/api/raw.php as one binary body."""
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    from lab import rawcapture as rc

    dev.set_server({"enabled": True, "url": "https://data.example.com", "token": SRV_TOKEN})
    dev.rawcap_post({"action": "start"})
    run_windows(dev, 70)                                     # 140 s at 1 Hz: 2 blocks
    u = dev.rawcap_json()["upload"]
    assert u["enabled"] and u["sent_blocks"] == 2 and u["pending_blocks"] == 0
    dev.rawcap_post({"action": "stop"})                      # + the short last block (pretend: sent too)

    got = []

    class Fake(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_POST(self):
            body = self.rfile.read(int(self.headers["Content-Length"]))
            got.append((self.path, dict(self.headers), body))
            if self.path == "/api/raw.php":
                c = rc.decode(body)
                reply = {"ok": True, "session": rc.session_hex(c.blocks[0].session), "stored": len(c.blocks),
                         "duplicates": 0, "server_time": "2026-12-15T12:00:00Z"}
            else:
                reply = {"ok": True, "server_time": "2026-12-15T12:00:00Z"}
            out = json.dumps(reply).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(out)))
            self.end_headers()
            self.wfile.write(out)

    fake = ThreadingHTTPServer(("127.0.0.1", 0), Fake)
    threading.Thread(target=fake.serve_forever, daemon=True).start()
    try:
        dev.upload = True
        dev.set_server({"url": "http://127.0.0.1:%d" % fake.server_address[1]})
        sid = dev.rawcap_post({"action": "start"})["session"]
        run_windows(dev, 200)                                # 400 s: 6 blocks, fewer than RAW_UPLOAD_MIN_BLOCKS
        dev.upload_step()
        assert not [g for g in got if g[0] == "/api/raw.php"]
        dev.rawcap_post({"action": "stop"})                  # session ended: everything goes
        dev.upload_step()
        raw = [g for g in got if g[0] == "/api/raw.php"]
        assert len(raw) == 1
        _, hdr, body = raw[0]
        assert hdr["Content-Type"] == "application/octet-stream" and hdr["Authorization"] == "Bearer " + SRV_TOKEN
        assert hdr["X-Ice-Boot"] == "1" and int(hdr["X-Ice-Uptime-Ms"]) == int(dev.t * 1000)
        c = rc.decode(body)
        assert c.error is None and list(c.sessions) == [int(sid, 16)] and [b.seq for b in c.blocks] == list(range(7))
        assert body == dev.rawcap_download(sid)
        u = dev.rawcap_json()["upload"]
        assert u["sent_blocks"] == 3 + 7 and u["pending_blocks"] == 0 and u["last_ok_utc"] == "2026-12-15T12:00:00Z"
        dev.upload_step()
        assert len([g for g in got if g[0] == "/api/raw.php"]) == 1     # nothing left to send
    finally:
        fake.shutdown()
