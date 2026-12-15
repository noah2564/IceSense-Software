# Architecture (edge-first hybrid)

```
 ESP32-S3-DevKitC-1-N8R8 (works alone)             laptop, research phase only
 sensor task (core 1): Wire LM75A + MCP3426,       lab/logger.py   MQTT -> CSV + JSONL (schema-validated)
   Wire1 FDC2214, heaters -> window (5 s) -> queue   lab/replay.py   re-run algorithm/icedetect.py on recorded data,
 main loop: icedetect -> state, thickness,                          fit mm_per_pct from reference measurements
   defrost request -> relay (default off)                  |
   web page + API (LittleFS gz, basic auth)       tune in Python, regenerate algorithm/testvectors.csv,
   optional MQTT (same schema)  ------------------>        port to firmware/lib/icedetect (C++)
```

* **One algorithm, two languages.** `algorithm/icedetect.py` is the reference. `firmware/lib/icedetect` is a line-by-line port.
  `algorithm/testvectors.csv` (generated from Python) is replayed through the C++ port by `tests/test_cpp_equivalence.py`.
* **One schema.** `schema/ice-sensing.schema.jsonc` (commented source) -> `.json` via `build_schema.py`. MQTT messages carry `ice_assessment`.
* **Same UI everywhere.** `firmware/web/index.html` is served by the ESP32 and by `python -m simulator.device`, same HTTP API.
* **Data log:** `lib/datalog` appends CSV records to segment files in `/log` on its own LittleFS partition (`logfs`, separate from the web
  pages so `uploadfs` keeps it) (closed segments carry their
  line count in the file name, so boot only counts lines of the open segment). Retention = `retention_h * 3600 /
  interval_s` records; whole oldest segments are deleted, and also whenever free flash drops below 64 kB.
  **Decision:** retention by record count, not timestamps, because the device often has no wall clock.
* **Decision:** the page polls `/api/state` every second instead of WebSocket/SSE (simpler, robust on the ESP32 WebServer). Revisit if latency matters.

## Main board and sensors
The target is ESP32-S3-DevKitC-1-N8R8. Both 3.3 V I2C buses run at 400 kHz with external pull-ups. Device addresses are fixed
in `config.h` (no scan or probing). All sensor transactions run in the sensor task. FDC2214 is at `0x2B` (ADDR high,
`FDC2214_I2C_ADDRESS`). Its GPIO4 SD input is active HIGH shutdown: firmware holds it LOW and waits at least 2 ms before I2C. Firmware
polls STATUS and disables INTB because its polarity is not confirmed.

| Bus / signal | GPIO | Device or purpose |
|---|---:|---|
| Wire SDA / SCL | 2 / 1 | LM75A `0x48` (U5); via J2 pins 6/4: MCP3426 expected `0x68` (CH1 front, CH2 back) |
| Wire1 SDA / SCL | 6 / 5 | via J1 pins 3/1: FDC2214 `0x2B` (LC-tank frequency code), LM75A `0x48` |
| FDC2214 SD / INTB | 4 / 7 | J1 pins 8/7: active-HIGH shutdown / unused input; STATUS polling instead |
| Main PCB heater | -1 | `PIN_HEATER_MAIN`, not defined yet (36 = BS107 driver on the current PCB); thermostat on the main-board LM75A |
| Capacitive PCB heater | -1 | `PIN_HEATER_CAP`, not defined yet; thermostat on the sensor-board LM75A |
| Relay | -1 | `PIN_RELAY`, defrost-request output, not fitted |
| J3 ADC pins 2 / 4 | 19 / 20 | Defined but intentionally unused: USB D-/D+ and ADC2 |
| Spare J6 pin 1 | 3 | Defined but unused; J6 pin 3 is the Vin supply input |

GPIO36 is one of the octal-PSRAM pins (GPIO33-37) on N8R8 modules. The PCB is already made, so PSRAM stays disabled
and `config.h` fails the build if `BOARD_HAS_PSRAM` is set. The J3 buffers drive GPIO19/20 (native USB), so Serial
runs on UART0 and the DevKit's UART port is used for flashing and monitoring.

The FDC2214 measures LC-tank frequency code. Because tank capacitance is proportional to $1/f^2$ and frequency is
proportional to code, firmware reports total-tank capacitance change as:

$$\Delta C_{pct}=\left[\left(\frac{code_{base}}{code_{window}}\right)^2-1\right]\,100$$

This estimate does not need L or reference frequency. `deposit_pct`, `ice_pct`, and `mm_per_pct` remain placeholders
and must be calibrated against real data. The optional absolute capacitance conversion remains disabled until tank
values are known.

The resistive front end is now modeled as 3.3 V through 1 MOhm to each sensor node, with the sensor on the low side
to ground and a shared 40 kOhm / 40 kOhm midpoint reference. MCP3426 CH1 (code channel 0) reads front node minus
reference; CH2 (code channel 1) reads back node minus reference. Both are sampled one-shot at 14-bit / 60 SPS and
reported as `res-1` and `res-2`. Firmware averages differential voltage per window and performs one log-domain
bisection inversion per side using the divider plus MCP3426 differential/common-mode input impedances. The detector
uses the lower side resistance as `res_log10`; this side-combination rule is explicitly provisional.

Above about 10 MOhm, inferred resistance is approximate because MCP3426 input impedance and tolerance matter; treat
that range as dry. The supply is nominally 3.3 V until measured. Bring-up should substitute known 100 kOhm, 1 MOhm,
and 10 MOhm resistors for both sensors and tune the input-impedance model only if those measurements disagree.

## Hardware TODOs
- Measure the board 3.3 V supply and replace the nominal `RES_VDD_V` value.
- Verify CH1/front and CH2/back wiring of the MCP3426 (`0x68`, `MCP3426_I2C_ADDRESS`).
- Validate the front/back combination rule: firmware currently selects the lower resistance as the wetter side.
- Validate the MCP3426 input-impedance model with known resistors, particularly above 10 MOhm.
- Measure the FDC2214 tank inductor/capacitor, the electrode's actual channel, and the dependent RCOUNT, SETTLECOUNT, clock-divider and drive-current values. Current values in `config.h` are first estimates (L 18.5 uH, C 39 pF); confirm the drive amplitude (1.2-1.8 Vpk) on a scope.
- Verify whether the FDC board has its own 3.3 V regulator and pull-ups. Connector J1 supplies +5 V while the FDC2214 chip allows at most 3.6 V.
- Verify the FDC2214 INTB polarity. Firmware polls STATUS instead of relying on INTB.
- FDC2214 runs single-channel with fREF = 43.4 MHz (internal oscillator), but the datasheet allows at most 35 MHz there; measure the tank frequency and apply the `CLOCK_DIVIDERS` TODO in `config.h`.
- Check that Q1 (BS107, VGS(th) up to 3 V) fully switches the heater with a 3.3 V gate: measure the drain (J7) with the heater on.
- Define the heater pins (`PIN_HEATER_MAIN`, `PIN_HEATER_CAP`) and `PIN_RELAY` once the boards are fixed; all are -1 now.
- Measure each heater's power and set `HEATER_MAIN_POWER_W` / `HEATER_CAP_POWER_W` (main is 5 V / 120 ohm = 0.208 W by calculation, cap unknown).
- Keep J3 inputs below 3.3 V: U4 is powered from +5 V and drives the ESP32 pins directly.
- Calibrate `deposit_pct`, `ice_pct`, and `mm_per_pct` against real FDC2214 data; existing values are placeholders.

## Self-restart (watchdogs)
- Crash (panic) and code stuck with interrupts off (interrupt watchdog): the chip restarts by itself.
- Hang without a crash: the ESP-IDF task watchdog watches `loop()` and the sensor task (`WDT_TIMEOUT_S`, 60 s, reset on
  timeout). Long downloads check in per chunk; MQTT-over-TLS connect timeouts are capped (TCP 8 s, handshake 8 s) so a
  connect stays under the timeout. The heaters run in the sensor task: a hang there leaves the pins as they were until the reset.
- Free heap below `WDT_MIN_FREE_HEAP` for `WDT_LOW_HEAP_MS` (a leak): planned restart ("free heap low").
- The next boot reports how the run ended: console line `[wdt] previous run ended: ...`, `/api/state.last_restart`,
  Settings > Device "Last restart", MQTT boot event `details.restart_note`. The IDF's own `task_wdt:` line naming the hung
  task also lands in the console ring.

## HTTP API
`GET /` page, `GET /api/state`, `GET /api/history.csv[?since=<uptime_s>]` (chart history, same columns as the data log
after its `trigger`; `since` returns only newer rows, the page polls that), `POST /api/baseline`, `POST /api/params` (partial JSON), `POST /api/params/defaults`,
`POST /api/relay {"enabled":bool}`, `GET /api/log.csv` (on-device data log), `POST /api/log` (`enabled`, `interval_s`,
`retention_h`, partial), `POST /api/log/clear`, `POST /api/time {"epoch_ms"}` (sets the clock from the browser
unless NTP has synced; MQTT then reports `ts_source: "manual"`), `POST /api/wifi` (`ssid`, `pass`, `hostname`,
partial; `ssid:""` forgets the network, `pass` may be omitted to keep it for the same SSID), `GET /api/wifi/scan`
(asynchronous: `{"running":true}` until the list is ready), `GET /api/console?from=<pos>[&files=1]` (serial output from
byte position `pos`, at most 3 kB per reply: `start`, `from`, `next`, `more`, `text`, `save`, `boot`, `files`),
`POST /api/console {"save":bool}`, `GET /api/console/file?boot=N`, `POST /api/console/clear`,
`POST /api/manual {"output":"heater"|"cap_heater"|"relay","mode":"auto"|"on"|"off"}` (Output test: RAM only, automatic
again after `MANUAL_OUTPUT_MS`; 409 for an output whose pin is < 0, 400 for anything else wrong), `POST /api/restart`
(`{"restarting":true}`, restarts 1.5 s later; sessions are lost), `POST /api/led {"mode":"on"|"auto"|"off",
"brightness":"low"|"high"}` (status LED setting, either or both, NVS `led_mode`/`led_bri`), `POST /api/led/identify`
(rainbow for 10 s), `GET /api/server` (data-server settings + `status`; the token only as `token_set`), `POST /api/server`
(`enabled`, `url`, `token`, `interval_s` 10-300, `insecure`, partial; `token:""` keeps it; NVS `srv_*`), `POST
/api/server/test` (GET `<url>/api/ping.php` in the upload task; result in `/api/state.server.test`), `POST
/api/server/defaults` ("Use firmware defaults": deletes the saved `srv_*` keys, the `secrets.h` `SERVER_URL` /
`SERVER_TOKEN` / `SERVER_UPLOAD_ON` defaults apply again; `firmware_defaults: true` in the server block), `GET
/api/phone-relay?since=last|all` (data log as signed relay lines, `schema/relay-format.md`; headers `X-Relay-Rows`,
`X-Relay-Lines`, `X-Relay-Last` = `boot:uptime_ms`; 409 without clock, token or log), `POST /api/phone-relay/ack
{"boot","uptime_ms"}` (NVS `rly_boot`/`rly_up`: `since=last` starts after it). `/api/state.server` = settings plus
`state` (`off`|`starting`|`ok`|`error`|`waiting_wifi`), `last_ok_utc`, `last_error`, `last_http`, `retry_in_s`,
`queued_rows`, `lost_rows`, `sent_rows`, `test{state,message}`. `/api/state` includes `led` (`fitted`, `mode`, `brightness`, `lit` = not dark because of the mode,
`main` = `starting`|`no_baseline`|`cap_fault`|`clear`|`condensation`|`melting`|`frost`|`ice`|`defrost`, `health[]` =
active tick codes `cap`, `web`, `net`, `sensor`, `attention`, `special` = `lamp_test`|`restart`|`identify`|null), `relay` (`enabled`, `on`, `fitted`,
and `manual`, `manual_left_s` while forced), `heater` (main PCB) and
`cap_heater` (capacitive PCB), each `fitted`, `on` = pin as driven, `enabled`, `on_below_c`, `off_above_c`, `hard_max_c`,
`temp_c` (its thermostat's reading), and only when fitted `on_time_ms` (exact on-time since boot), `power_w`
(`HEATER_*_POWER_W`) and `energy_wh` (= on-time x power, to 1 uWh); `manual`, `manual_left_s`), `last_restart` (`reason` = ESP-IDF reset reason as in MQTT status,
`note` when known: where a task-watchdog reset hung, or why a software restart was asked for), `internal_temp_c` (ESP32 on-die
sensor, read every 1 s, raw; the chip runs above ambient, so it is a health value, not a measurement; it is also the column
`chip_temp_c` of `/api/history.csv` and the data log, and is drawn on the temperature chart), `cap_temp_c` (sensor-board
LM75A on Wire1, "Capacitive temperature" on the page; latest raw reading every 300 ms, omitted when the read fails; also in
MQTT status `system` and the column after `chip_temp_c` in the CSVs), `log`, `clock` and `net`
(`sta_ssid`, `sta_status`, `sta_connected`, `sta_ip`, `rssi_dbm`, `ap_ssid`, `ap_ip`, `hostname`, `device_name` = also answers as `<device_name>.local`; never the password).
`GET /api/raw` (Diagnostics tab, polled every 0.5 s while open): the latest single sample of each sensor, not averaged:
`sensors[]` = `temp_main`, `temp_cap`, `temp_chip`, `cap`, `res_front`, `res_back`, each with `name`, `part` (chip, bus,
address), `ok` (latest attempt), `error`, `age_ms` (of the last good reading, null = never) and `values` (from the last good
reading): `temp_c`; FDC `code`, `freq_hz`, `tank_pf` (whole L-C tank), `sensor_pf` (minus `FDC_TANK_C_PF`), `status` (STATUS
register as hex), `amplitude_warning: true` when the last good sample had DATA_CH0.CH0_ERR_AW set; MCP3426 `adc_code`, `volts`, `ohm` (divider model), `saturated`, `open`, `short`.
`GET/POST /api/rawcap`, `GET /api/rawcap/download?session=` (on-demand raw capture, Diagnostics tab, polled every 2 s while
open): fields, actions and error codes in `schema/rawcapture-format.md` ("Board web API"); uploaded to `<url>/api/raw.php`.
Login page + session cookie; HTTP basic auth (`UI_USER`/`UI_PASS` in `secrets.h`). Plain HTTP: the access point is protected by WPA2, there is no TLS.

## MQTT commands (optional)
`set_config` (`config.algorithm.parameters`, `config.reporting.telemetry_interval_s` = window length 1-60 s), `capture_baseline`,
`set_output` (`params: {output:"relay", enabled:bool}`), `get_status`, `reboot`.

## Not done / open
Thresholds are placeholders and thickness is uncalibrated. Sensor acquisition has passed host simulation and the
ESP32-S3 PlatformIO build, but the analog chains have not yet been characterized on the assembled board.
