# Architecture (edge-first hybrid)

```
 ESP32-S3-DevKitC-1-N8R8 (works alone)             laptop, research phase only
 sensor task (core 1): Wire LM75A, resist. ADC,    lab/logger.py   MQTT -> CSV + JSONL (schema-validated)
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
| Wire SDA / SCL | 2 / 1 | LM75A `0x48` (U5); J2 (old MCP3426 board) unused |
| Resistive board | 3 / 39, 40, 41 | `PIN_RES_ADC` (Out, J6 pin 1, ADC1_CH2), `PIN_RES_SIGNAL_10K/_100K/_1M` (LOW = pull-up on) |
| Wire1 SDA / SCL | 6 / 5 | via J1 pins 3/1: FDC2214 `0x2B` (LC-tank frequency code), LM75A `0x48` |
| FDC2214 SD / INTB | 4 / 7 | J1 pins 8/7: active-HIGH shutdown / unused input; STATUS polling instead |
| Main PCB heater | 17 | `PIN_HEATER_MAIN`, DevKit left header (no driver on the main PCB), active low; thermostat on the main-board LM75A |
| Capacitive PCB heater | 18 | `PIN_HEATER_CAP`, DevKit left header, active low; thermostat on the sensor-board LM75A |
| Relay | -1 | `PIN_RELAY`, defrost-request output, not fitted |
| J3 ADC pins 2 / 4 | 19 / 20 | Defined but intentionally unused: USB D-/D+ and ADC2 |
| Spare J6 pin 1 | 3 | Defined but unused; J6 pin 3 is the Vin supply input |

GPIO33-37 are the octal-PSRAM pins on N8R8 modules: `config.h` fails the build if a heater pin is one of them while
`BOARD_HAS_PSRAM` is set. The J3 buffers drive GPIO19/20 (native USB), so Serial
runs on UART0 and the DevKit's UART port is used for flashing and monitoring.

The FDC2214 measures LC-tank frequency code. Because tank capacitance is proportional to $1/f^2$ and frequency is
proportional to code, firmware reports total-tank capacitance change as:

$$\Delta C_{pct}=\left[\left(\frac{code_{base}}{code_{window}}\right)^2-1\right]\,100$$

This estimate does not need L or reference frequency. `deposit_pct`, `ice_pct`, and `mm_per_pct` remain placeholders
and must be calibrated against real data. The optional absolute capacitance conversion remains disabled until tank
values are known.

The resistive front end is the multi-range board (no MCP3426). The sensor goes from Sens to GND. Pull-ups R1 10k,
R2 100k and R3 1M go from +3.3 V to Sens, each through a BS250 P-MOSFET. Each gate is pulled up (70k) and pulled low
by an LM339 that compares Signal/2 (1k/1k) against SET = 1.0 V, so **Signal LOW = that pull-up on**. A floating Signal
reads low, so all three are on until `setup()` drives the pins (`resPinsInit()`, its first call). U1A (MCP6002
follower) drives Sens to Out -> an ESP32 ADC pin:

$$V = V_{cc}\,\frac{R_s}{R_s+R_{pullup}} \quad\Rightarrow\quad R_s = R_{pullup}\,\frac{V}{V_{cc}-V}$$

Each reading (`resSample()`, every `RES_MEASURE_INTERVAL_MS` = 2 s) is:

1. **Scan:** 10k, 100k, 1M in turn: on, `RES_SETTLE_MS` (25 ms), read (16 averaged `analogReadMilliVolts`). Each
   range's value (`resrange::rangeOhm`, blank when its reading is at a rail: <= `RES_SHORT_V` or >= `RES_OPEN_V`)
   goes to the chart history (`res_10k_log10`, `res_100k_log10`, `res_1m_log10`) and `/api/raw` (`ohm_10k`...).
2. **Choose** (`resrange::bestRange`): the range whose reading is closest to Vcc/2, where the divider resolves
   resistance best (dV/dlnR = V (Vcc - V) / Vcc peaks there). The choice changes where the sensor equals the
   geometric mean of two pull-ups: 31.6 k and 316 k, the T1/T2 of the design curves, so the chosen reading always
   sits between ~0.79 V and ~2.51 V (except below 3.2 k / above 3.2 M). No hysteresis is needed: nothing stays
   switched between readings. Ties (every range saturated by an open sensor) go to the larger pull-up above Vcc/2.
3. **Average:** that range again (it is still on when it is 1M, else re-selected + settled), `RES_FINAL_READS` (4)
   reads averaged -> `res_log10`, the value detection, the log, the server and MQTT use.
4. All pull-ups off.

The sensor is powered only during a reading: DC through a wet sensor corrodes the plating. ~85-115 ms on per 2 s,
~2 % duty instead of 100 %. A window with no new reading (window <= interval) reuses the last one while it is at
most `RES_HOLD_MS` (3 intervals) old. Current always flows the same way (sensor to GND); reversing it would need
hardware. At most one Signal is LOW at a time. A window averages log10 R (`res_log10` = geometric mean), not volts.

The page's resistance chart draws the chosen value as a wide translucent band and the three scan values as thin
solid lines over it, one colour per range (10k green, 100k blue, 1M orange): where two ranges can both measure,
their lines should run together; a range at its rail has no line there. The Overview shows the pull-up in use next
to the value (`/api/state` `raw.res_pullup_ohm`, in that range's colour). The scan columns are in
`/api/history.csv` (RAM) and in live server uploads (`res_10k_log10`, `res_100k_log10`, `res_1m_log10`,
`res_pullup_ohm`, from the hist ring), not in the data log, phone-relay lines or MQTT.

The ESP32-S3 ADC (12 dB) saturates near 3.1 V, so the 1M range ends at `RES_OPEN_V` 3.05 V = ~12 MOhm. At or above
that is open circuit (dry, not a health fault). The design curves' 100 MOhm at 3.27 V is out of reach. At or below
`RES_SHORT_V` 0.05 V on 10k (~150 ohm) is a short (degrades health). The ADC pin should be ADC1 (GPIO1..10): ADC2
reads fail while WiFi runs.

## Hardware TODOs
- Wire the resistive board: Out -> GPIO3 (J6 pin 1), Signal 1/2/3 (10k/100k/1M) -> GPIO39/40/41.
- Measure the board 3.3 V supply and replace the nominal `RES_VDD_V` value.
- Check known resistors (1k, 47k, 470k, 4.7M) and set `RES_OFFSET_V`; on the chart, check the three range lines agree.
- Measure the FDC2214 tank inductor/capacitor, the electrode's actual channel, and the dependent RCOUNT, SETTLECOUNT, clock-divider and drive-current values. Current values in `config.h` are first estimates (L 18.5 uH, C 39 pF); confirm the drive amplitude (1.2-1.8 Vpk) on a scope.
- Verify whether the FDC board has its own 3.3 V regulator and pull-ups. Connector J1 supplies +5 V while the FDC2214 chip allows at most 3.6 V.
- Verify the FDC2214 INTB polarity. Firmware polls STATUS instead of relying on INTB.
- FDC2214 runs single-channel with fREF = 43.4 MHz (internal oscillator), but the datasheet allows at most 35 MHz there; measure the tank frequency and apply the `CLOCK_DIVIDERS` TODO in `config.h`.
- Wire each heater driver to GPIO17/18 with a pull-up: the heaters are active low (HIGH = off), and the pins float from reset until setup().
- Define the heater pins (`PIN_HEATER_MAIN`, `PIN_HEATER_CAP`) and `PIN_RELAY` once the boards are fixed; all are -1 now.
- Measure each heater's power and set `HEATER_MAIN_POWER_W` / `HEATER_CAP_POWER_W` (now 10 W main, 6 W capacitive; only on-time is stored, so a new value recalculates old data).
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
again after `MANUAL_OUTPUT_MS`; 409 for an output whose pin is < 0, 400 for anything else wrong),
`POST /api/res/hold {"range":"10k"|"100k"|"1m"|"off"}` (Diagnostics hold test: that pull-up stays on, read every tick,
normal resistance readings paused, off by itself after `RES_TEST_MS` 2 min; RAM only; 409 when `PIN_RES_*` = -1;
reply `{"hold":"10k","for_ms":120000}` or `{"hold":null}`; `/api/raw` res `values.hold` = `range`, `pullup_ohm`,
`volts`, `ohm` (null at a rail), `left_ms` while it runs), `POST /api/restart`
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
`GET /api/live` (Overview, polled every 250 ms while the browser tab is visible): `boot_count`, `uptime_ms`,
`cap_counts` (mean of the newest `LIVE_CAP_SAMPLES` = 3 samples, 300 ms), `cap_delta_pct` (null without baseline),
`res_log10`, `res_pullup_ohm`, `res_10k_log10`/`res_100k_log10`/`res_1m_log10` (latest measurement, one every
`RES_MEASURE_INTERVAL_MS`; null when older than `RES_HOLD_MS`), `res_age_ms`, `temp_c`, `cap_temp_c`, `chip_temp_c`
(null when older than `LIVE_STALE_MS` 3 s). For the page only: nothing else uses it.
`GET /api/raw` (Diagnostics tab, polled every 0.5 s while open): the latest single sample of each sensor, not averaged:
`sensors[]` = `temp_main`, `temp_cap`, `temp_chip`, `cap`, `res`, each with `name`, `part` (chip, bus,
address), `ok` (latest attempt), `error`, `age_ms` (of the last good reading, null = never) and `values` (from the last good
reading): `temp_c`; FDC `code`, `freq_hz`, `tank_pf` (whole L-C tank), `sensor_pf` (minus `FDC_TANK_C_PF`), `status` (STATUS
register as hex), `amplitude_warning: true` when the last good sample had DATA_CH0.CH0_ERR_AW set; resistive board `volts` (ADC, last sample), `pullup_ohm` (range in use), `ohm`, `ohm_10k`/`ohm_100k`/`ohm_1m` (the scan, null at a rail), `open`, `short`, `switches` (changes of the chosen range since boot), `on_ms` (sensor powered in the last reading), `interval_ms`.
`GET/POST /api/rawcap`, `GET /api/rawcap/download?session=` (on-demand raw capture, Diagnostics tab, polled every 2 s while
open): fields, actions and error codes in `schema/rawcapture-format.md` ("Board web API"); uploaded to `<url>/api/raw.php`.
Login page + session cookie; HTTP basic auth (`UI_USER`/`UI_PASS` in `secrets.h`). Plain HTTP: the access point is protected by WPA2, there is no TLS.

## MQTT commands (optional)
`set_config` (`config.algorithm.parameters`, `config.reporting.telemetry_interval_s` = window length 1-60 s), `capture_baseline`,
`set_output` (`params: {output:"relay", enabled:bool}`), `get_status`, `reboot`.

## Not done / open
Thresholds are placeholders and thickness is uncalibrated. Sensor acquisition has passed host simulation and the
ESP32-S3 PlatformIO build, but the analog chains have not yet been characterized on the assembled board.
