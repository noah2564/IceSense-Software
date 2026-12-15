"""Checks what the host run of the real firmware did. Exit code 1 on any failure."""
import json, re, sys, collections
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
res_channels = [c for c in tel[-1]["telemetry"]["channels"] if c["kind"] == "resistive"]
check([c["channel_id"] for c in res_channels] == ["res-1"] and all(k in res_channels[0]["resistive"] for k in
      ("voltage_v", "pullup_ohm", "resistance_ohm", "log10_resistance")),
      "one resistive channel (res-1) with voltage, pull-up in use, resistance and log10")
# auto-range: the trace spans ~37 kOhm .. ~9 MOhm, so the 100k and the 1M pull-up are both used
pulls = collections.Counter(c["resistive"]["pullup_ohm"] for m in tel for c in m["telemetry"]["channels"] if c["channel_id"] == "res-1")
check(pulls[100000] > 0 and pulls[1000000] > 0, f"chosen range was 100k and 1M at times ({dict(pulls)})")
logs = [c["resistive"]["log10_resistance"] for m in tel for c in m["telemetry"]["channels"] if c["channel_id"] == "res-1"]
trace = [float(l.split(",")[2]) for l in open("trace.csv")]
check(abs(min(logs) - min(trace)) < 0.1 and abs(max(logs) - max(trace)) < 0.1,
      f"resistance follows the trace across ranges (log10 {min(logs):.2f}..{max(logs):.2f}, trace {min(trace):.2f}..{max(trace):.2f})")
check(not any(c.get("quality", {}).get("status") == "bad" for m in tel for c in m["telemetry"]["channels"] if c["channel_id"] == "res-1"),
      "no resistive window without a usable sample")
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
check(list(raw) == ["temp_main", "temp_cap", "temp_chip", "cap", "res"] and all(x["ok"] for x in raw.values()),
      "/api/raw lists all five sensors, all read fine")
check("amplitude_warning" not in raw["cap"]["values"], "no FDC amplitude warning flagged without one")
check(raw["temp_main"]["values"]["temp_c"] is not None and raw["cap"]["values"]["code"] > 0
      and raw["cap"]["values"]["freq_hz"] > 0 and raw["cap"]["values"]["status"] == "0x0008"
      and raw["res"]["values"]["ohm"] > 0 and raw["res"]["values"]["volts"] > 0
      and raw["res"]["values"]["pullup_ohm"] in (10000, 100000, 1000000),
      "/api/raw has the single-sample values (temperature, FDC code/frequency/STATUS, ADC volts, pull-up, ohms)")
check(find(12, "GET", "/api/raw", "noauth")[4] == "401", "/api/raw needs login")
live = json.loads(find(12, "GET", "/api/live")[5])
check(set(live) == {"boot_count", "uptime_ms", "cap_counts", "cap_delta_pct", "res_log10", "res_pullup_ohm",
                    "res_10k_log10", "res_100k_log10", "res_1m_log10", "res_age_ms", "temp_c", "cap_temp_c",
                    "chip_temp_c"}, "/api/live has the live-view keys")
check(abs(live["cap_counts"] - raw["cap"]["values"]["code"]) <= 0.01 * raw["cap"]["values"]["code"]
      and live["temp_c"] is not None and live["chip_temp_c"] is not None
      and live["res_pullup_ohm"] == raw["res"]["values"]["pullup_ohm"] and 0 <= live["res_age_ms"] <= 6000
      and abs(10 ** live["res_log10"] - raw["res"]["values"]["ohm"]) <= 0.01 * raw["res"]["values"]["ohm"],
      "/api/live: capacitance = mean of the newest samples, resistance = latest 2 s measurement, temperatures")
check(find(12, "GET", "/api/live", "noauth")[4] == "401", "/api/live needs login")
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
hist_cols = ("uptime_s,state,state_name,thickness_mm,defrost_request,heater_on,cap_delta_pct,cap_counts,res_log10,temp_c,"
             "chip_temp_c,cap_temp_c,cap_heater_on,relay_on,heater_on_time_ms,cap_heater_on_time_ms,"
             "res_10k_log10,res_100k_log10,res_1m_log10")
csv = find(630, "GET", "/api/history.csv")[5]
check(csv.startswith(hist_cols), "history CSV has the agreed columns (data log order, then the three scan columns)")
scan_rows = [l.split(",") for l in csv.split(" ")[1:] if l]
with_scan = [r for r in scan_rows if any(r[16:19])]
check(len(with_scan) > 0.8 * len(scan_rows) and all(r[8] and abs(float(x) - float(r[8])) < 0.1 for r in with_scan for x in r[16:19] if x)
      and {sum(1 for x in r[16:19] if x) for r in with_scan} >= {2, 3},
      f"chart history has each range's scan value next to the chosen one, and they agree ({len(with_scan)} of {len(scan_rows)} windows)")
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
                 "heater_on", "cap_delta_pct", "cap_counts", "res_log10", "temp_c", "chip_temp_c", "cap_temp_c",
                 "cap_heater_on", "relay_on", "heater_on_time_ms", "cap_heater_on_time_ms"], "data log CSV has the agreed columns")
check(recs and all(r["relay_on"] == "" for r in recs), "relay state column empty in every record (PIN_RELAY -1: not fitted)")
check(recs and all(r["heater_on"] in "01" and r["cap_heater_on"] in "01" and r["heater_on"] and r["cap_heater_on"] and
                   r["heater_on_time_ms"].isdigit() and r["cap_heater_on_time_ms"].isdigit() for r in recs),
      "both heaters' state and on-time in every record (host check builds with heater pins 36 and 21)")
check(recs and all(r.get("chip_temp_c") for r in recs), "chip temperature in every data log record")
check(recs and all(r.get("cap_temp_c") for r in recs), "capacitive temperature in every data log record")
check(recs and recs[0]["trigger"] == "boot", "first data log record after power-up is marked 'boot'")
periodic = [float(r["uptime_s"]) for r in recs if r["trigger"] == "periodic"]
changes = [float(r["uptime_s"]) for r in recs if r["trigger"] == "change"]
# a change record on the window where a periodic one was due takes its place: skip gaps with a change inside
gaps = [b - a for a, b in zip(periodic, periodic[1:]) if not any(a < c < b for c in changes)]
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
check([r[4] for r in man] == ["200", "200", "409", "400", "400"],
      "manual output: both heaters accepted, relay refused without a relay pin (409), bad mode / output rejected")
before = [(r["heater_on"], r["cap_heater_on"]) for r in recs if 20 <= float(r["uptime_s"]) < 35]
check(before and all(h == ("1", "0") for h in before),
      "each heater on its own LM75A: main PCB heater on (main PCB < 5 C), capacitive PCB heater off (sensor board 20 C)")
s36 = state_at(36)
h36, c36 = s36["heater"], s36["cap_heater"]
check(not h36["on"] and h36["manual"] == "off" and 0 < h36["manual_left_s"] <= 600 and h36["hard_max_c"] == 35 and h36["fitted"],
      "main PCB heater forced off over the thermostat, with the time left until automatic")
check(c36["on"] and c36["manual"] == "on" and c36["fitted"] and c36["temp_c"] == 20 and 900 <= c36["on_time_ms"] <= 1100,
      "capacitive PCB heater forced on over its thermostat (its own sensor reads 20 C); on-time counts from the switch")
def energy_ok(h, w): return h["power_w"] == w and abs(h["energy_wh"] - round(h["on_time_ms"] * w / 3.6e6, 6)) < 1e-9
check(energy_ok(h36, 0.208) and energy_ok(c36, 0.5) and h36["energy_wh"] > 0,
      f"each heater reports its power and energy = on-time x power ({h36['energy_wh']} Wh, {c36['energy_wh']} Wh)")
check(all(r["heater_on"] == "0" and r["cap_heater_on"] == "1" for r in recs if 37 <= float(r["uptime_s"]) <= 630),
      "data log records the forced heaters")
s637 = state_at(637)
h637, c637 = s637["heater"], s637["cap_heater"]
check("manual" not in h637 and h637["on"] and "manual" not in c637 and c637["on"],
      "both heaters back to their thermostats (on: both PCBs below 5 C now) after 10 min")
ot = [int(r["heater_on_time_ms"]) for r in recs if 37 <= float(r["uptime_s"]) <= 630]
check(ot and len(set(ot)) == 1 and ot[0] == h36["on_time_ms"] and 10000 <= ot[0] <= 34000,
      f"main PCB heater on-time frozen while forced off ({ot[0] if ot else None} ms, = /api/state)")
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
duty = re.search(r"resistance duty: ticks=(\d+) measurements=(\d+) left_on=(\d+)", serial)
ticks, meas, left_on = map(int, duty.groups()) if duty else (0, 0, -1)
check(left_on == 0 and ticks > 6000 and abs(meas - ticks / 20) <= ticks / 200,
      f"resistive sensor powered only while measured: {meas} measurements in {ticks} ticks (one per 2 s), never left on")
check("own access point" in serial and "other network    : \"FactoryNet\"" in serial and "line3-evap.local" in serial
      and "factory-secret-9" not in serial, "serial shows the WiFi setup (access point, network, .local name), never the password")
# ---- data server upload (lib/serverlink + the upload task; fake server in stubs/HTTPClient.h, scripted by harness.cpp)
import hashlib, hmac
TOKEN = "AT-hostcheck0123456789abcdef0123456789abcd"
up_v = Draft202012Validator(json.load(open("../../schema/upload.schema.json")))
reqs = [json.loads(l) for l in open("upload.jsonl")]
ingest = [r for r in reqs if r["url"].endswith("/api/ingest.php")]
pings = [r for r in reqs if r["url"].endswith("/api/ping.php")]
check(ingest and all(r["url"] == "https://data.example.com/icesense/api/ingest.php" and r["method"] == "POST" for r in ingest),
      "uploads go to <url>/api/ingest.php (trailing slash of the URL removed)")
check(all(r["headers"].get("Authorization") == "Bearer " + TOKEN and r["headers"].get("X-Api-Token") == TOKEN and
          r["headers"].get("User-Agent", "").startswith("IceSense/") for r in ingest + pings) and
      all(r["headers"].get("Content-Type") == "application/json" for r in ingest),
      "token sent as 'Authorization: Bearer' and 'X-Api-Token', JSON body")
bad = [(r["t"], e.message[:120]) for r in ingest for e in up_v.iter_errors(r["body"])]
if bad: print("  invalid upload:", bad[0])
check(not bad, f"all {len(ingest)} upload bodies valid against schema/upload.schema.json")
check(all(r["body"]["device_id"] == "esp32-a4cf12345678" and r["body"]["boot"] == 1 and r["body"]["window_s"] == 2 and
          r["body"]["status"]["free_heap"] > 0 for r in ingest), "batch carries device id, boot, window length and board status")
check(all(r["body"]["heater_power_w"] == 0.208 and r["body"]["cap_heater_power_w"] == 0.5 for r in ingest),
      "batch carries each heater's power (HEATER_MAIN_POWER_W, HEATER_CAP_POWER_W) for the server's energy")
rows_all = [row for r in ingest for row in r["body"]["rows"]]
check(ingest[0]["body"]["rows"][0]["trigger"] == "boot" and {x["trigger"] for x in rows_all} == {"boot", "change", "periodic"}
      and all(x["time_utc"] for x in rows_all), "rows carry trigger boot/change/periodic and time_utc once the clock is set")
# heater on-time (heater_on_time_ms, cap_heater_on_time_ms): total since boot, exact to the ms. Uptime is exact in the rows.
urows = sorted({x["uptime_ms"]: x for x in rows_all}.values(), key=lambda x: x["uptime_ms"])
def on_time_ok(flag, ms):
    for a, b in zip(urows, urows[1:]):
        du, dn = b["uptime_ms"] - a["uptime_ms"], b[ms] - a[ms]
        if du > 2200: continue
        want = (dn == du) if a[flag] and b[flag] else (dn == 0) if not a[flag] and not b[flag] else 0 <= dn <= du
        if not want or b[ms] > b["uptime_ms"]: return False
    return True
check(len(urows) > 250 and on_time_ok("heater_on", "heater_on_time_ms") and on_time_ok("cap_heater_on", "cap_heater_on_time_ms"),
      f"heater on-time exact to the ms: + the uptime between two rows while on, + 0 while off ({len(urows)} rows)")
cap_since = {x["uptime_ms"] - x["cap_heater_on_time_ms"] for x in urows if x["uptime_ms"] > 36000}
check(len(cap_since) == 1 and 35000 <= min(cap_since) < 35100 and
      all(x["cap_heater_on_time_ms"] == 0 for x in urows if x["uptime_ms"] < 35000),
      f"capacitive PCB heater on-time = time since the output test switched it on ({cap_since})")
def accepted_req(r): return r["code"] == 200 and r["reply"].startswith("{")
acc = [x["uptime_ms"] for r in ingest if accepted_req(r) for x in r["body"]["rows"]]
dropped = [x["uptime_ms"] for r in ingest if r["code"] == 400 for x in r["body"]["rows"]]
sent = sorted({x["uptime_ms"] for x in rows_all if x["uptime_ms"] <= max(acc + dropped)})
check(len(acc) == len(set(acc)), "no window accepted twice")
check(sorted(acc + dropped) == sent and max(b - a for a, b in zip(sent, sent[1:])) <= 2200 and len(dropped) == 4,
      f"every window up to the last answer arrived ({len(acc)}), through 500s, a timeout and a 401 period; only the 400 batch dropped")
def after(t): return next(r for r in ingest if r["t"] > t)
f500 = [r for r in ingest if r["code"] == 500]
check(len(f500) == 2 and f500[1]["t"] - f500[0]["t"] == 30000 and after(f500[1]["t"])["t"] - f500[1]["t"] == 60000,
      "5xx: back-off 30 s, then 60 s (exponential)")
tmo = [r for r in ingest if r["code"] < 0]
check(len(tmo) == 1 and after(tmo[0]["t"])["t"] - tmo[0]["t"] == 30000, "network timeout: back-off 30 s")
f401 = [r for r in ingest if r["code"] == 401]
check(len(f401) == 1 and after(f401[0]["t"])["t"] - f401[0]["t"] >= 300000, "401: one request, then nothing for 5 min")
i413 = next(i for i, r in enumerate(ingest) if r["code"] == 413)
burst = [r for r in ingest if r["t"] == ingest[i413]["t"]]
check(len(ingest[i413]["body"]["rows"]) > 50 and ingest[i413 + 1]["body"]["rows"][0] == ingest[i413]["body"]["rows"][0] and
      max(len(r["body"]["rows"]) for r in burst[1:]) <= 50 and not any(r["new_conn"] for r in burst[1:]),
      "413: same rows again at once in half-size batches, on the same connection (keep-alive)")
check(max(len(json.dumps(r["body"], separators=(",", ":"))) for r in ingest) <= 24576, "upload bodies fit SERVER_BODY_BYTES")
html = [r for r in ingest if r["code"] == 200 and not accepted_req(r)]
check(len(html) == 1 and html[0] is ingest[-1], "a web page instead of the server (wrong URL): stop, retry in 5 min")
check(not [r for r in ingest if 16000 <= r["t"] < 17000], "no upload while the WiFi is down")
def srv_post(t): return [r for r in rows if r[1] == "POST" and r[2] == "/api/server" and int(r[0]) == t]
check([r[4] for r in srv_post(3)] == ["400", "400", "400", "400", "200", "200"],
      "data server settings validated (on without URL/token, URL scheme, interval range, token format)")
g3 = json.loads(find(3, "GET", "/api/server")[5])
check(g3["enabled"] and g3["url"] == "https://data.example.com/icesense" and g3["token_set"] and g3["interval_s"] == 10 and
      g3["firmware_defaults"] is False and
      g3["status"]["state"] == "ok" and g3["status"]["sent_rows"] == 1, "GET /api/server: settings, token only as token_set, status")
check(state_at(3)["clock"]["source"] == "server", "clock set from the server reply while nothing else had set it")
check(json.loads(find(17, "GET", "/api/server")[5])["status"]["state"] == "waiting_wifi", "status 'waiting_wifi' while the WiFi is down")
check(len(pings) == 1 and state_at(30)["server"]["test"] == {"state": "ok", "message": 'Server reached, token "Board 1" accepted.'},
      "Test button: ping.php from the upload task, result on the card")
s300 = state_at(300)["server"]
check(s300["state"] == "error" and "Invalid, revoked" in s300["last_error"] and s300["last_http"] == 401 and
      200 <= s300["retry_in_s"] <= 300, "401 shown on the page with the server's message and the time to the next try")
s614 = state_at(614)["server"]
check(s614["state"] == "error" and "not from the IceSense data server" in s614["last_error"] and s614["lost_rows"] == 4 and
      s614["queued_rows"] >= 5, "wrong URL reported; dropped rows counted as lost")
leak = [r for r in rows if TOKEN in r[5]] + ([1] if TOKEN in serial else []) + ([1] if TOKEN.encode() in open("relay.txt", "rb").read() else [])
check(not leak, "API token never in a reply, the relay lines or the console")
# ---- phone relay: signed lines from the data log
key = hashlib.sha256(TOKEN.encode()).digest()
rl = open("relay.txt", "rb").read().split(b"\n")
check(rl[-1] == b"", "relay text ends with a newline")
lines, sig_ok = [], True
for ln in rl[:-1]:
    sig, body = ln.split(b" ", 1)
    sig_ok &= hmac.compare_digest(sig.decode(), hmac.new(key, body, hashlib.sha256).hexdigest())
    lines.append(json.loads(body))
check(lines and sig_ok, f"every relay line ({len(lines)}) verifies: HMAC-SHA256 keyed with SHA-256(token), over the exact JSON")
rbad = [e.message[:120] for b in lines for e in up_v.iter_errors(b)]
check(not rbad and all(b["source"] == "relay" and b["time_utc"] and b["window_s"] == 10 and b["heater_power_w"] == 0.208 and
                       b["cap_heater_power_w"] == 0.5 for b in lines),
      "relay lines valid against the upload schema, source relay, with the board time and heater power")
check(all(len({x.get("boot", b["boot"]) for x in b["rows"]}) == 1 and len(b["rows"]) <= 60 for b in lines), "at most 60 rows per line, no mixed boots")
rrows = [x for b in lines for x in b["rows"]]
log_now = [dict(zip(header, l.split(","))) for l in log_resp[log_resp.index("boot,uptime_s"):].split(" ")[1:] if l]
def num(v): return None if v == "" else float(v)
same = len(rrows) == len(log_now) and all(
    x["uptime_ms"] == round(float(r["uptime_s"]) * 1000) and x["trigger"] == r["trigger"] and x["time_utc"] == r["time_utc"] and
    x["state"] == int(r["state"]) and x["heater_on"] == int(r["heater_on"]) and x["defrost_request"] == int(r["defrost_request"]) and
    x["cap_heater_on"] == int(r["cap_heater_on"]) and x["relay_on"] is None and r["relay_on"] == "" and
    x["heater_on_time_ms"] == int(r["heater_on_time_ms"]) and x["cap_heater_on_time_ms"] == int(r["cap_heater_on_time_ms"]) and
    all(x[k] == num(r[k]) for k in ("thickness_mm", "cap_delta_pct", "cap_counts", "res_log10", "temp_c", "chip_temp_c", "cap_temp_c"))
    for x, r in zip(rrows, log_now))
check(same, f"relay rows = the data log records, value for value ({len(rrows)} rows)")
hdr = open("relay_headers.txt").read()
check(f"X-Relay-Rows: {len(rrows)}" in hdr and f"X-Relay-Lines: {len(lines)}" in hdr and
      f"X-Relay-Last: 1:{rrows[-1]['uptime_ms']}" in hdr, "relay counts and the last row in the headers")
rel = [r for r in rows if r[2].startswith("/api/phone-relay")]
check([(r[1], r[2], r[4]) for r in rel] == [("GET", "/api/phone-relay?since=all", "200"), ("GET", "/api/phone-relay", "200"),
      ("POST", "/api/phone-relay/ack", "200"), ("POST", "/api/phone-relay/ack", "400"), ("GET", "/api/phone-relay?since=last", "200"),
      ("GET", "/api/phone-relay", "401")] and f"X-Relay-Rows: {len(rrows)}" in rel[1][5] and "X-Relay-Rows: 0" in rel[4][5],
      "relay since=last: everything before an ack, nothing new after it; ack validated; login needed")
fd = find(633, "POST", "/api/server/defaults")
fds = json.loads(fd[5])["server"] if fd[4] == "200" else {}
check(fds.get("firmware_defaults") is True and fds.get("enabled") is False and fds.get("url") == "" and
      fds.get("token_set") is False and fds.get("interval_s") == 30 and fds.get("state") == "off",
      "\"Use firmware defaults\": saved server settings removed (no secrets.h values here: upload off, no URL or token)")
# ---- raw data capture (the harness checks the files, uploads, downloads and the resume itself; see harness.cpp)
check([r[4] for r in posts("/api/rawcap", 41)] == ["400", "400", "200", "200", "409"],
      "raw capture API: bad rate / duration rejected, stop while idle is a no-op, start, second start refused (409)")
check(find(41, "GET", "/api/rawcap", "noauth")[4] == "401" and find(216, "GET", "/api/rawcap/download?session=00000001", "noauth")[4] == "401",
      "raw capture status and download need login")
dl = [r for r in rows if r[2].startswith("/api/rawcap/download") and r[3] == "auth"]
check([r[4] for r in dl] == ["404", "400", "200", "200"] and "application/octet-stream" not in dl[0][5],
      "raw download: unknown session 404, no session 400, sessions as .bin files")
dels = [r[4] for r in posts("/api/rawcap", 597)]
check(dels == ["200", "409", "404", "200", "200"], "raw delete: the recording session refused (409), unknown 404, one and 'all'")
raw_up = [r for r in reqs if r["url"].endswith("/api/raw.php")]
check(raw_up and all(r["headers"].get("Content-Type") == "application/octet-stream" and r["headers"].get("X-Ice-Boot") == "1"
      for r in raw_up) and max(r["body_bytes"] for r in raw_up) <= 32768,
      f"raw blocks uploaded to <url>/api/raw.php as binary bodies of at most 32 kB ({len(raw_up)} requests)")
print("biggest MQTT message bytes:", max(len(json.dumps(m, separators=(',', ':'))) for _, m, _ in msgs))
sys.exit(1 if fails else 0)
