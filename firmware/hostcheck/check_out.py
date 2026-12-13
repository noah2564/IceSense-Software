"""Checks what the host run of the real firmware did. Exit code 1 on any failure."""
import json, sys, collections
from jsonschema import Draft202012Validator

fails = []
def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok: fails.append(what)

# ---- MQTT messages: schema-valid, ordered
schema = json.load(open("../../schema/ice-sensing.schema.json"))
v = Draft202012Validator(schema)
msgs = []
for line in open("out.tsv"):
    topic, payload = line.rstrip("\n").split("\t", 1)
    m = json.loads(payload)
    errs = list(v.iter_errors(m))
    if errs: print("  invalid:", topic, errs[0].message[:150])
    msgs.append((topic, m, errs))
check(msgs and not any(e for _, _, e in msgs), f"all {len(msgs)} MQTT messages valid against the schema")
check(all(t.rsplit("/", 1)[1] == m["message_type"] and t.split("/")[2] == m["device_id"] for t, m, _ in msgs), "topic matches message_type and device_id")
check([m["seq"] for _, m, _ in msgs] == list(range(len(msgs))), "seq strictly increasing from 0")
tel = [m for _, m, _ in msgs if m["message_type"] == "telemetry"]
check(290 <= len(tel) <= 330, f"about one telemetry message per 2 s window ({len(tel)})")
res_channels = [c for c in tel[-1]["telemetry"]["channels"] if c["channel_id"] in ("res-1", "res-2")]
check(len(res_channels) == 2 and all("voltage_v" in c["resistive"] and
    "resistance_ohm" in c["resistive"] and "log10_resistance" in c["resistive"] for c in res_channels),
    "front and back resistive channels report differential voltage, inferred resistance and log10")
if len(res_channels) == 2:
    check(res_channels[0]["resistive"]["resistance_ohm"] < res_channels[1]["resistive"]["resistance_ohm"],
        "combined resistive feature uses the lower-resistance (wetter) side")
status = next((m["status"] for _, m, _ in msgs if m["message_type"] == "status"), None)
cap_status = next((s for s in status["sensors"] if s["channel_id"] == "cap-1"), {}) if status else {}
check(cap_status.get("baseline_valid") is False, "persisted zero baseline is reported invalid after reboot")

# ---- on-device detection produced the expected cycle
seq = []
for m in tel:
    s = m["telemetry"]["ice_assessment"]["state"]
    if not seq or seq[-1] != s: seq.append(s)
print("  state sequence:", " > ".join(seq))
for want in ("clear", "condensation", "frost", "ice", "melting"):
    check(want in seq, f"state '{want}' reached")
check(any(m["telemetry"]["ice_assessment"]["defrost_recommended"] for m in tel), "defrost recommended during ice")
check(max(m["telemetry"]["ice_assessment"]["thickness_mm_est"] for m in tel) > 3, "thickness estimate rises above 3 mm")
events = [m["event"] for _, m, _ in msgs if m["message_type"] == "event"]
types = collections.Counter(e["event_type"] for e in events)
check(types["ice_state_changed"] >= 5 and types["defrost_recommended"] >= 2 and types["baseline_updated"] == 2, f"events: {dict(types)}")

# ---- commands over MQTT
acks = {m["command_ack"]["command_id"]: m["command_ack"] for _, m, _ in msgs if m["message_type"] == "command_ack"}
check(acks.get("c1", {}).get("result") == "completed", "set_config with algorithm.parameters acknowledged")
check(acks.get("c2", {}).get("result") == "completed", "set_output relay acknowledged")

# ---- web API
rows = [l.rstrip("\n").split("\t", 5) for l in open("http.tsv")]
def find(t, method, path, auth="auth"):
    return next(r for r in rows if int(r[0]) == t and r[1] == method and r[2] == path and r[3] == auth)
def state_at(t): return json.loads(find(t, "GET", "/api/state")[5])
check(find(6, "GET", "/api/state", "noauth")[4] == "401", "request without credentials is refused (401)")
check(abs(state_at(12).get("internal_temp_c", 0) - 41.25) <= 0.06, "chip temperature in /api/state")
check(status and status["system"].get("internal_temp_c") is not None, "chip temperature in the MQTT status")
check(state_at(12).get("cap_temp_c") is not None, "capacitive (sensor-board LM75A) temperature in /api/state")
raw = {x["id"]: x for x in json.loads(find(12, "GET", "/api/raw")[5])["sensors"]}
check(list(raw) == ["temp_main", "temp_cap", "temp_chip", "cap", "res_front", "res_back"] and all(x["ok"] for x in raw.values()),
      "/api/raw lists all six sensors, all read fine")
check("amplitude_warning" not in raw["cap"]["values"], "no FDC amplitude warning flagged without one")
check(raw["temp_main"]["values"]["temp_c"] is not None and raw["cap"]["values"]["code"] > 0
      and raw["cap"]["values"]["freq_hz"] > 0 and raw["cap"]["values"]["status"] == "0x0008"
      and raw["res_front"]["values"]["ohm"] > 0 and raw["res_back"]["values"]["adc_code"] is not None,
      "/api/raw has the single-sample values (temperature, FDC code/frequency/STATUS, ADC code, ohms)")
check(find(12, "GET", "/api/raw", "noauth")[4] == "401", "/api/raw needs login")
check(any(m["status"]["system"].get("cap_temp_c") is not None for _, m, _ in msgs if m["message_type"] == "status"),
      "capacitive temperature in a later MQTT status (the boot one comes before the first read)")
for path in ("/generate_204", "/hotspot-detect.html", "/connecttest.txt"):
    row = find(0, "GET", path, "noauth")
    check(row[4] == "302" and "Location: /" in row[5], f"{path} redirects unauthenticated clients to /")
redirect = find(0, "GET", "/redirect", "noauth")
check(redirect[4] == "302" and "Location: http://www.msftconnecttest.com/" in redirect[5],
      "/redirect sends unauthenticated clients to the Microsoft connectivity test URL")
root = find(0, "GET", "/", "noauth")
check(root[4] == "302" and "Location: /login" in root[5], "/ without a session redirects to /login")
logins = [r for r in rows if r[1] == "POST" and r[2] == "/login"]
check(len(logins) == 2 and logins[0][4] == "303" and "Location: /login?e=wrong" in logins[0][5],
      "wrong password is refused")
check(len(logins) == 2 and logins[1][4] == "303" and "Set-Cookie: ice_sess=" in logins[1][5]
      and "HttpOnly" in logins[1][5], "correct password sets an HttpOnly session cookie")
check(find(7, "GET", "/")[4] == "200" and "gz" in find(7, "GET", "/")[5], "page served with the session cookie")
check(find(8, "POST", "/api/params")[4] == "200", "valid parameter change accepted")
bad = [r for r in rows if r[2] == "/api/params" and r[4] == "400"]
check(len(bad) == 3, "invalid parameter changes rejected (wrong type, unknown name, hysteresis violated)")
check(find(11, "POST", "/api/relay")[4] == "400", "relay request with non-boolean rejected")
def relay(s): return (s["relay"]["enabled"], s["relay"]["on"])
check(relay(state_at(12)) == (False, False) and state_at(12)["relay"]["fitted"] is False, "relay disabled by default, reported as not fitted (PIN_RELAY -1)")
check(state_at(60)["defrost_request"] is False, "no defrost request while clear")
s450 = state_at(450)
check(s450["defrost_request"] and relay(s450) == (True, True), "relay closes on defrost request once enabled")
check(s450["state_name"] == "ice" and s450["thickness_calibrated"] is False, "state 'ice', thickness flagged uncalibrated")
s630 = state_at(630)
check(s630["state_name"] == "clear" and not s630["relay"]["on"], "cycle ends clear, relay open")
hist_cols = "uptime_s,state,state_name,thickness_mm,defrost_request,heater_on,cap_delta_pct,cap_counts,res_log10,temp_c,chip_temp_c,cap_temp_c"
csv = find(630, "GET", "/api/history.csv")[5]
check(csv.startswith(hist_cols), "history CSV has the agreed columns (same order as the data log)")
def hist_uptimes(text): return [float(l.split(",")[0]) for l in text.split(" ")[1:] if l]
full = hist_uptimes(csv)
since = find(630, "GET", "/api/history.csv?since=600")[5]
newer = hist_uptimes(since)
check(since.startswith(hist_cols) and newer and all(u > 600 for u in newer) and newer == [u for u in full if u > 600],
      f"/api/history.csv?since=600 returns only the newer rows ({len(newer)} of {len(full)})")
# ---- on-device data log and wall clock
def posts(path, t): return [r for r in rows if r[1] == "POST" and r[2] == path and int(r[0]) == t]
# ---- status LED (lib/statusled): main colour, health ticks, settings
def led(t): return state_at(t)["led"]
def led_main(s): return "defrost" if s["defrost_request"] else s["state_name"] if s["state"] else "starting"
l1 = led(1)
check(l1["fitted"] and l1["main"] == "no_baseline" and l1["mode"] == "on" and l1["brightness"] == "low" and l1["lit"],
      "status LED: yellow 'no baseline' before the baseline, mode on, low brightness")
check(all(led(t)["main"] == led_main(state_at(t)) for t in (60, 300, 450, 630)),
      "status LED main colour follows the ice state and the defrost request")
check(led(450)["health"] == ["attention"], "status LED: 'attention' code (3 yellow ticks) while the output test forces the heater")
check(led(637)["health"] == [], "status LED: all fine (green tick) once the output test ended")
check([r[4] for r in posts("/api/led", 37)] == ["200", "400", "400"], "LED setting accepted; bad mode and brightness rejected")
check(led(38)["mode"] == "off" and led(38)["brightness"] == "high" and not led(38)["lit"], "LED mode Off: dark after the boot window")
check(led(40)["special"] == "identify" and led(40)["lit"], "Identify: rainbow")
check(led(52)["special"] is None and led(52)["lit"] and led(52)["mode"] == "off", "after Identify the status shows again, also in Off")
cfg = posts("/api/log", 2)
check(cfg and cfg[0][4] == "200" and json.loads(cfg[0][5])["log"]["interval_s"] == 10, "log interval set to 10 s")
check([r[4] for r in posts("/api/log", 3)] == ["400", "400", "400"],
      "invalid log settings rejected (interval below 2 s, non-boolean enabled, fractional retention)")
tm = posts("/api/time", 4)
check([r[4] for r in tm] == ["400", "200"] and json.loads(tm[1][5])["clock"]["source"] == "manual",
      "browser time accepted only when plausible, clock source 'manual'")
check(json.loads(posts("/api/time", 13)[0][5])["clock"]["source"] == "ntp", "NTP sync takes precedence over browser time")
log_resp = find(631, "GET", "/api/log.csv")[5]
check('Content-Disposition: attachment; filename="' in log_resp, "data log downloads as a file")
log_rows = log_resp[log_resp.index("boot,uptime_s"):].split(" ")
header = log_rows[0].split(",")
recs = [dict(zip(header, l.split(","))) for l in log_rows[1:] if l]
check(header == ["boot", "uptime_s", "time_utc", "trigger", "state", "state_name", "thickness_mm", "defrost_request",
                 "heater_on", "cap_delta_pct", "cap_counts", "res_log10", "temp_c", "chip_temp_c", "cap_temp_c"], "data log CSV has the agreed columns")
check(recs and all(r.get("chip_temp_c") for r in recs), "chip temperature in every data log record")
check(recs and all(r.get("cap_temp_c") for r in recs), "capacitive temperature in every data log record")
check(recs and recs[0]["trigger"] == "boot", "first data log record after power-up is marked 'boot'")
periodic = [float(r["uptime_s"]) for r in recs if r["trigger"] == "periodic"]
gaps = [b - a for a, b in zip(periodic, periodic[1:])]
check(len(periodic) > 50 and all(10 <= g <= 12.1 for g in gaps), f"periodic log records every 10 s ({len(periodic)} records)")
changes = [r for r in recs if r["trigger"] == "change"]
check(len(changes) >= 6 and {"frost", "ice", "melting"} <= {r["state_name"] for r in changes},
      f"every state/defrost change logged ({len(changes)} change records)")
check(all(r["time_utc"].endswith("Z") for r in recs), "records carry UTC time once the clock is set")
check(any(r["defrost_request"] == "1" for r in recs), "defrost request visible in the log")
cleared = [r for r in rows if r[2] == "/api/log/clear"]
check(cleared and json.loads(cleared[0][5])["log"]["records"] == 0 and
      find(634, "GET", "/api/log.csv")[5].strip().endswith(" " + ",".join(header)), "clearing the log leaves only the header")
# ---- output test (manual heater / relay) and restart
man = posts("/api/manual", 35)
check([r[4] for r in man] == ["200", "409", "400", "400"],
      "manual output: heater accepted, relay refused without a relay pin (409), bad mode / output rejected")
before = [r["heater_on"] for r in recs if 20 <= float(r["uptime_s"]) < 35]
check(before and all(h == "1" for h in before), "thermostat has the heater on below 5 C (log, before the test)")
h36 = state_at(36)["heater"]
check(not h36["on"] and h36["manual"] == "off" and 0 < h36["manual_left_s"] <= 600 and h36["hard_max_c"] == 35,
      "heater forced off over the thermostat, with the time left until automatic")
check(all(r["heater_on"] == "0" for r in recs if 37 <= float(r["uptime_s"]) <= 630), "data log records the forced-off heater")
h637 = state_at(637)["heater"]
check("manual" not in h637 and h637["on"], "heater back to the thermostat (on) after 10 min")
check(state_at(12)["last_restart"] == {"reason": "power_on"}, "/api/state reports the power-on start")
check(state_at(45)["last_restart"] == {"reason": "task_watchdog", "note": "loop() hung in: web request"},
      "/api/state reports a task-watchdog reset and where loop() hung")
rs = posts("/api/restart", 639)
check(rs and rs[0][4] == "200" and json.loads(rs[0][5])["restarting"] is True, "restart request accepted")
# ---- WiFi station + mDNS name
scan = [r for r in rows if r[2] == "/api/wifi/scan"]
nets = json.loads(scan[-1][5])
check([json.loads(r[5])["running"] for r in scan] == [True, True, False] and
      [n["ssid"] for n in nets["networks"]] == ["FactoryNet", 'Guest "x"'] and nets["networks"][0]["rssi_dbm"] == -48 and
      nets["networks"][1]["open"], "network scan is asynchronous, one entry per SSID (strongest), open networks marked")
wifi = posts("/api/wifi", 14)
check([r[4] for r in wifi] == ["400", "400", "400", "400", "200"],
      "WiFi settings validated (password for a new network, 8-64 chars, hostname format, pass without ssid)")
net = json.loads(wifi[-1][5])["net"]
check(net["sta_ssid"] == "FactoryNet" and net["hostname"] == "line3-evap" and net["ap_ip"] == "192.168.4.1" and
      net["ap_ssid"].startswith("icesense-") and net["device_name"] == net["ap_ssid"], "state shows the joined network, the .local name (lower case) and the access point")
check(not any("factory-secret-9" in r[5] for r in rows), "WiFi password never sent back to the browser")
check(state_at(16)["net"]["sta_status"] == "rejected, wrong password?" and not state_at(16)["net"]["sta_connected"],
      "wrong WiFi password reported on the page")
s12 = state_at(12)["net"]
check(s12["sta_connected"] and s12["sta_ip"] == "192.168.1.50" and s12["hostname"] == "icesense",
      "default name icesense(.local), IP shown when connected")
forget = json.loads(posts("/api/wifi", 18)[0][5])["net"]
check(forget["sta_ssid"] == "" and forget["sta_status"] == "not configured", "network can be forgotten")
serial = open("err.log", encoding="utf-8", errors="replace").read()
check("own access point" in serial and "other network    : \"FactoryNet\"" in serial and "line3-evap.local" in serial
      and "factory-secret-9" not in serial, "serial shows the WiFi setup (access point, network, .local name), never the password")
print("biggest MQTT message bytes:", max(len(json.dumps(m, separators=(',', ':'))) for _, m, _ in msgs))
sys.exit(1 if fails else 0)
