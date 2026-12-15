# ICE-SENSE notes for Claude

## Hardware (verified against MainBoard schematic, 2026-12-07)
- Config is split (refactor/config-cleanup): `config.h` = pins, I2C addresses, heater, sampling, resistive board,
  FDC2214 tuning; `config_advanced.h` (included at the end of config.h) = chip constants, FDC CONFIG bit fields, protocol,
  console, web/login, WiFi, log, MQTT internals.
- All GPIOs and connector pinouts are in one block in `firmware/include/config.h`. Change pins only there; README and
  `docs/architecture.md` mirror it.
- The main PCB has NO heater driver/path (user, 2026-12-15: the old "GPIO36 -> BS107 -> 120 ohm" reading of the schematic
  was wrong; never bring it back, the user does not want GPIO36). Heaters on the DevKit left header (user, 2026-12-15): GPIO17 main,
  GPIO18 capacitive, ACTIVE LOW (user: HIGH = off). setup() writes the off level BEFORE pinMode(OUTPUT) (an output
  starts LOW = on); host check stub records `levelAtOutput` and fails on an on-glitch. Driver needs a pull-up.
  Thermostat (user, 2026-12-15: "turn off at 35 C"): on below 32, off at >= 35, hard max 40 (`#ifndef`; .harness1
  builds with the old 5/8/35 because its scenario is timed on them). HEATER_FORCE_OFF was added and reverted the same day.
  Powers `HEATER_*_POWER_W`: main 10 W, capacitive 6 W (user, 2026-12-15). Only on-time is ever stored; energy is
  computed when shown with the current power (page from /api/state power_w, server from the newest batch power).
  `config.h` keeps a generic `#error` for a heater pin on GPIO33-37 (octal PSRAM) with `BOARD_HAS_PSRAM`.
- J3 op-amp buffers drive GPIO19/20 (native USB D-/D+), so the native USB port is unusable: `ARDUINO_USB_CDC_ON_BOOT=0`,
  flash and monitor via the DevKit's UART port.
- I2C pull-ups are fitted on both buses (user, 2026-12-09); I2C_CLOCK_HZ is 400 kHz.
- Both temperature chips (main PCB U5 and sensor board) are LM75A (user, 2026-12-09; the schematic says LM75B).
  Driver is `lib/lm75a` (class `LM75A`), main address `LM75_MAIN_ADDRESS`, MQTT `sensor_type` "lm75a" (schema keeps
  "lm75b" too, for old data). It decodes 9 bits (0.5 C steps).
- The sensor board (FDC2214 + LM75A, on J1/Wire1) is a separate board; the user says not to dig into its internals.
  The sensing plate was not connected at the first good FDC read (2026-12-09: 10.26 MHz, 13 pF tank < the 39 pF
  FDC_TANK_C_PF, so sensor pF shows "-"); recheck L/C in config.h once the plate is attached.
- I2C addresses are fixed in `config.h` (user, 2026-12-09): LM75A 0x48 on Wire, FDC2214 0x2B and
  LM75A 0x48 on Wire1. No boot scan, address search or ID probe (removed in refactor/fixed-i2c-addresses); the
  boot lines still report a missing/wrong device.
- FDC2214 sample = STATUS.CH0_UNREADCONV, never DRDY: the chip sets STATUS.DRDY only with ERROR_CONFIG.DRDY_2INT
  (datasheet Table 7-37); waiting for DRDY timed out every read on the board (fix/fdc-drdy). ERROR_CONFIG 0x3820
  enables watchdog (STATUS + DATA bit 13, sample dropped) and amplitude warnings (DATA bit 12: sample kept, console
  "amplitude warning" every 60 s). Codes 0 / 0xFFFFFFF = OutOfRange. The Wire stub mirrors this (STATUS 0x0008, DRDY
  only with DRDY_2INT) and has knobs `fdcWatchdog`, `fdcAmplitudeWarning`, `fdcCode` for tests/test_sensor_conversions.py.
- Boot init lines name each sensor, incl. FDC2214 and the resistive board ("Main PCB temperature sensor (LM75A, Wire 0x48) ok" or
  "... failed: <reason>", `initLine()` in main.cpp).
- Failed FDC2214 reads print "FDC2214 read failed (...)" with the reason, decoded STATUS and DATA_CH0 MSB (first
  failure, on a reason change, then at most every 10 s).
- FDC2214: internal oscillator (REF_CLK_SRC=0, typ 43.4 MHz, 35-55) / 1 = fREF 43.4 MHz, out of spec in single-channel
  mode (max 35 MHz, Table 7-1). TODO in `config.h` (candidate 0x2002 / RCOUNT 0x34FA) once tank frequency and
  single-ended vs differential wiring are known; 0x1002 alone fails fIN < fREF/4. Register values left unchanged on purpose.

## Resistive board (feat/autorange-resistance, fw 0.11.0, 2026-12-15)
- The old MCP3426 resistive PCB (J2) is not used at all (user): `lib/mcp3426`, `resistive_model.h`, the front/back
  channels and `res-2` were removed. New board: sensor Sens -> GND; pull-ups 10k/100k/1M from +3V3 via BS250
  P-MOSFETs; LM339 compares Signal/2 against SET 1.0 V, so **Signal LOW = pull-up ON** (floating = LOW = on, so
  `resPinsInit()` is the first call in setup()). MCP6002 follower -> "Out" -> ESP32 ADC (`analogReadMilliVolts`, 12 dB).
- Pins (user, 2026-12-15, feat/res-pins): `PIN_RES_ADC` 3 (J6 pin 1 / DevKit left pin 13, ADC1_CH2),
  `PIN_RES_SIGNAL_10K/_100K/_1M` 39/40/41 (DevKit right header). ADC must be ADC1 (ADC2 = GPIO11..20 fails while
  WiFi runs; the right header has no free ADC1 pin). Any pin -1: boot line "not configured", `/api/raw` res error,
  health degraded, LED 2 yellow.
- Board test 2026-12-15 (standalone sketch `~/Desktop/Development/res_pin_test`, Serial Plotter): the firmware's
  0 V and later 3.147 V (ADC max) on every range were the hardware/sensor; the sketch read the same at those times.
  Neither temperatureRead(), WiFi nor 16-read averaging disturbs the ADC; 10 ms settle read 0.04-0.06 V low -> 25 ms.
- `lib/resrange` (header only, C++11, `tests/test_resrange.py` + `tests/cpp/resrange_test.cpp`). User's design
  (2026-12-15): every reading scans all 3 pull-ups (on, `RES_SETTLE_MS` 25, read), saves them, picks the best and
  averages `RES_FINAL_READS` (4) more reads on it. Best = reading closest to Vcc/2 (`bestRange`; flips at 31.6 k / 316 k =
  the curves' T1/T2; tie, e.g. all saturated when open, -> larger pull-up above Vcc/2). No hysteresis needed (nothing
  stays switched). Scan value blank at a rail (<= 0.05 V / >= 3.05 V). Open = 1M >= 3.05 V (~12 MOhm: ESP32 ADC saturates
  ~3.1 V, the curves' 100 MOhm is unreachable), short = 10k <= 0.05 V.
- Sensor powered only during a reading (user: DC corrodes the plating in moist air): every `RES_MEASURE_INTERVAL_MS`
  (2 s), ~85-115 ms on, then all off. Windows without a reading reuse the last one up to `RES_HOLD_MS`
  (`ResWindow.held`). Host check asserts the pins are all HIGH after every tick and one reading per 2 s (`tickSensors()`
  in harness.cpp). Window = mean of log10 ohm. MQTT `res-1` has `pullup_ohm` (schema 1.2.0); `/api/raw` one `res`
  entry (`volts`, `pullup_ohm`, `ohm`, `ohm_10k/_100k/_1m`, `open`, `short`, `switches`, `on_ms`, `interval_ms`).
- Chart: `/api/history.csv` (HISTORY_CSV_HEADER = data-log columns + `res_10k_log10,res_100k_log10,res_1m_log10`;
  `Hist.scan[]` int16 log10 x 1000 to save RAM; `csvRow(h, .., scan=true)`). Data log, upload, server, MQTT unchanged.
  Page: chosen = wide translucent band (`chart(..., mw=7)`), ranges thin SOLID lines on top, colour per range
  (`RES_RANGES` in index.html: 10k --ok green, 100k --ice blue, 1M --warn orange; user asked for continuous lines +
  colours, feat/res-chart-lines). Overview value = normal ohms ("6.03 MΩ", 3 digits) + "(log10 6.78)" (user, fix/res-ohm-value);
  the chart stays log10 but its y ticks are labelled in Ω (`chart(..., logOhm=true)`: whole decades when 2+ fit). It also has "· 100k" next to it (user: no "pull-up" word, fix/res-range-label) in that colour (`/api/state`
  `raw.res_pullup_ohm`, from `last.resRange`). Chart legends wrap below the title when they would overlap it.
  Simulator rounds each range to 1 mV, like the ADC.
- Server gets the scan too (feat/res-chart-lines, user asked): live batch rows carry `res_10k_log10`,
  `res_100k_log10`, `res_1m_log10` (%.3f, left out at a rail) and `res_pullup_ohm` (serverlink `Row.resScan[]`,
  `resPullupOhm`, written only when set, so relay lines stay byte-identical; `ROW_BYTES_MAX` 640; `Hist.range` int8).
  Not in the data log / relay / MQTT / CSV export. Server: `READING_VALUES` + `READING_COLUMNS_V4`, `user_version` 4
  (ALTER under BEGIN IMMEDIATE, like v2; v3 step now sets the version only if < 3), pull-up must be 10k/100k/1M.
  Dashboard: tiles grouped Ice / Sensors (latest) / Temperatures / Outputs (`.tile-group.n2/n3/n4`, flex-grow =
  tile count), Sensors = capacitance change + resistance (ohm, pull-up in its line colour); resistance chart = grey
  `--res-band` (wide, alpha .35) + `RES_SERIES` lines (10k series-3, 100k series-1, 1M series-2). send_sample.py
  fakes the scan with small per-range offsets.
- Host check: `run.sh` uses config.h's pins (3, 39/40/41) and sets `RES_SETTLE_MS=0` (the stub `delay()` advances the fake clock
  and broke the exact upload back-off checks); Arduino.h stub keeps `g_pin_level[]`, harness `fakeResAdc()` = divider.
- "short" (`/api/raw` `short`, MQTT `short_circuit`, keys unchanged) = 10k at <= 0.05 V = 0 V on every range: a real
  < 150 ohm sensor and no board signal (no +3V3, MCP6002 off, Out unwired) look identical, so the page/health line say
  "0 V on every range ..." and the value shows as "< 154 ohm" (open: "> 12.2 Mohm"). Seen on the board 2026-12-15.
- Hold test (feat/res-hold-test, user asked): Diagnostics "Hold one pull-up on" -> `POST /api/res/hold`, `resTest`
  (sensorMux), sensor task reads that pull-up every tick, normal readings paused, auto-off `RES_TEST_MS` (2 min).
  `resPin` = pull-up on now (3 none); `resRange` = chosen range only (resSelect used to overwrite it, so
  `switches` counted every reading not on 1M). Host check: events 81-86, run.sh `-DRES_TEST_MS=3000` (pause <
  RES_HOLD_MS), hold ticks excluded from the duty check, fails if switches > measurements/4. Simulator mirrors it.
- Open: wire it, measure +3V3 (`RES_VDD_V`) and `RES_OFFSET_V` with known resistors.

## Data log (feat/device-logging)
- `lib/datalog` + `logWindow()` in main.cpp; settings in NVS keys `log_en`, `log_int`, `log_ret_h`. Custom partition
  table `firmware/partitions_icesense.csv` (no OTA): log in its own LittleFS partition `logfs` (`LogFS` in main.cpp),
  web pages in `spiffs`. PlatformIO's uploadfs writes the LAST spiffs/fat/littlefs data partition, so `spiffs` must
  stay last in the CSV; then uploadfs keeps the log (the host check simulates this at t=320).
- Changing a partition's size under an existing LittleFS makes esp_littlefs assert at mount (it can grow,
  not shrink) -> boot loop. `dropOversizedFs()` + `lib/lfsguard` read the superblock and erase it first, so the
  partition gets formatted (content lost). Seen on the board after the logfs/spiffs split (1248 > 1184 blocks).
- Window 5 s (`DEFAULT_WINDOW_S`, user 2026-12-15; was 2 s): a window = mean of its 10 Hz samples, so each log row
  (still every 60 s) is a 5 s average; detection, charts, upload and MQTT run on 5 s steps too (confirm_windows 2 =
  10 s). NVS key moved `winms` -> `win_ms`: every settings save had stored 2000 in `winms`, and the page has no window
  field. Host check: .harness0/1 build with `-DDEFAULT_WINDOW_S=2` (scenario timed in 2 s windows); .harness2 runs
  the 5 s default and checks the old key is ignored.
- Simulator mirrors `/api/log*` and `/api/time` in memory; keep firmware, simulator and `tests/test_simulator.py` in step.
- Host stubs: `stubs/FS.h` is an in-memory filesystem; `settimeofday` is renamed in `stubs/Arduino.h` so tests never
  touch the PC clock.

## WiFi (feat/wifi-provisioning)
- AP `icesense-xxxx` always on; station credentials + mDNS name from the web page (`/api/wifi`, NVS `sta_ssid`,
  `sta_pass`, `mdns_host`; `secrets.h` WIFI_SSID only until NVS has `sta_ssid`). Default name `icesense.local`.
- `icesense-xxxx.local` (= AP SSID, as before the WiFi feature) is an mDNS delegate hostname
  (`updateUniqueName()`): one address for all interfaces, so it gets the STA IP while joined, else the AP IP.
- Retries: 6 x 10 s, then 60 s (each attempt disturbs the AP). New credentials are applied 800 ms after the HTTP
  reply. `WiFi.persistent(false)`; hostname set before `WiFi.mode()`.
- ArduinoJson is pinned to 7.4.3 in platformio.ini and hostcheck/run.sh: string storage differs between 7.x
  versions (7.2 kept `const char*` by pointer), so a local String must be assigned as String, not `.c_str()`.

## Chip temperature (feat/chip-temp)
- `temperatureRead()` (ESP32-S3 on-die sensor) every `CHIP_TEMP_INTERVAL_MS` (1 s, raw: no averaging, user's choice; sensor steps ~0.5-1 C) -> `internal_temp_c` in `/api/state`, MQTT
  status `system` and the page's Status card. Health value only (reads above ambient).
- Also `chip_temp_c` as a column of the chart CSV (solid blue line, shares the left axis, on the temperature chart)
  and of the data log. Log rows written before 0.3.x+chip have one column less.

## Detection ignores temperature (feat/no-temp-detection, algorithm 0.2)
- All temperature sensors sit on PCBs in heated plastic cases (user, 2026-12-09), so none measures the coil.
  `icedetect` takes only cap + resistance: deposit that conducts = condensation (or melting after a solid state),
  deposit that does not = frost/ice; no resistive channel -> deposit counts as solid. `freeze_c` param removed
  (old NVS key `p_freeze_c` is just ignored). Temperature is still measured, shown, logged and sent.
- A temperature sensor fault no longer makes the state unknown; only a missing capacitance does.

## Temperature names on the page (feat/cap-board-temp)
- `temp_c` (detector temperature, always the main-board LM75A on Wire; `TEMP_SOURCE_DETECTOR` was removed) is labelled
  "Main PCB temperature" on the page; protocol keys (`temp_c`, MQTT channel `temp-coil`) were left unchanged.
- `cap_temp_c` = sensor-board LM75A on Wire1, "Capacitive temperature": raw latest read (`capTempC`, NAN on failure,
  key omitted), in `/api/state`, MQTT status `system` (schema too), last column of history CSV and data log (rows
  from before this have one column less), orange line on the temperature chart. Simulator reports the scenario's
  coil temp for it. `chart()` in index.html takes an array of extra lines.

## Serial console on the page (feat/web-console)
- All prints in main.cpp go through `Console` (UART + `conRing`); never call `Serial.` directly there. Core `log_x`
  lines are caught via ROM putc channel 2, ESP-IDF `ESP_LOGx` via `esp_log_set_vprintf`.
- `lib/console` ring (32 kB) lives in `.noinit` (`__NOINIT_ATTR`): kept over software reset/panic/WDT, cleared on
  power-on/brownout or bad checksum. Positions are absolute byte counts; the page follows `next`.
- Opt-in saving (NVS `con_save`) appends to `/console/<boot>.txt` on LogFS every 2 s; `saved` position is in the
  ring, so the previous run's unsaved tail goes to its own file after a reset.
- `/console` exists only after the first save. `FS.open()` of a missing path logs `[E][vfs_api.cpp] ... does not
  exist`, so check `exists()` first (done in `conFiles()`).
- Host stubs: `esp_attr.h`, `esp_log.h`, `esp_rom_sys.h`, portMUX in `freertos/FreeRTOS.h`; harness drives core/IDF
  lines with `stub_ets_print` / `stub_esp_log` (stub vprintf goes to stderr: stdout is the MQTT stream).

## Skip login (feat/skip-login-flag)
- `SKIP_LOGIN` in secrets.h (git-ignored; default 0 set in main.cpp right after `#include "secrets.h"`, since
  config.h is included before it; `-DSKIP_LOGIN=1` in build_flags also works): testing only, `loggedIn()` then
  lets every page/API request through; boot prints a "[web] WARNING: SKIP_LOGIN=1" line. Host check expects
  login, so with the flag on its 3 login checks fail by design. The simulator has no login unless `--password`.

## Page layout (feat/ui-tabs, reviewed with Gemini 2026-12-09)
- Three tabs: Overview (state, live values, charts, Commissioning = baseline + relay enable; banner while no baseline),
  Diagnostics (raw readings, Output test, serial console), Settings (Network, data log, detection parameters, Device +
  restart). URL `#diag` / `#settings` keeps the tab; old `#raw` opens Diagnostics. Header line = uptime, clock, SoC temp (page says "SoC" for the ESP32 on-die sensor; data keys stay internal_temp_c / chip_temp_c).
- Connection dot before "live" (`connShow()`): dim green, pulses once per `/api/state` reply (so it stops when data
  stops); red "no connection" on a failed poll or 5 s without a reply. Kept subtle on purpose (user: must not distract).
- Browser time (`syncClock()`): re-sent every 3 s (3 s fetch timeout) while `clock.source` is "none". A one-shot send
  stalled after page load on the board (ESP32 serves one request at a time) and only a reload set the clock.
- Header = 2 lines on a phone (user): title + device ID (cut with "…" if long) with the live dot on the right, then the
  status line. Log out is in Settings > Device next to Restart, not in the header.
- Each card has its own `.msg` line (`say(id, text, bad)`). Console polls every 1 s while Diagnostics is open, else 5 s.
- Theme (feat/theme-toggle): Settings > Device "Appearance" Auto/Light/Dark, localStorage `icsTheme` (absent = auto =
  prefers-color-scheme). `<html data-theme>` set by a head script before first paint (index + login page); dark colours
  are in CSS twice (`[data-theme=dark]` and the media query with `:not([data-theme=light])`): keep both in step.
  Charts read CSS vars when drawn, so a theme change calls drawCharts(). Output-test buttons are `.seg[data-out]`.
- `[hidden]{display:none!important}` is needed: `.banner` and others set `display`, which beats the hidden attribute.
- Not done (user's earlier choice): chip temp stays on the temperature chart even though ~41 C squashes the PCB lines.
- The simulator reads index.html once at start: restart it after page edits. chrome-devtools MCP needs Chrome remote
  debugging; headless Chrome `--screenshot` works without it, but its window is >= ~500 px wide, so check phone width
  with the page in a 390 px iframe.

## Output test (feat/ui-tabs)
- `POST /api/manual {"output":"heater"|"cap_heater"|"relay","mode":"auto"|"on"|"off"}`: RAM only (`relayMan`,
  `heaterMan[HEATERS]`), automatic again after `MANUAL_OUTPUT_MS` (config.h, 10 min) or a restart. Thermostat keeps
  running underneath; forced-on heater still stops at its `HEATER_*_HARD_MAX_C` or without a valid reading. `on` = pin as
  driven (state + data log).
- Any output with pin -1 (now: both heaters and the relay) is refused with 409 and greyed out on the page (`fitted`).
  The simulator reports `fitted: true` so the relay UI can be tried there.
- `POST /api/restart` reuses `rebootAt` (1.5 s, like the MQTT reboot command).

## Raw readings (feat/raw-readings-tab)
- Diagnostics polls `GET /api/raw` every 0.5 s only while it is open: `rawNow` in main.cpp holds every sensor's latest
  single sample (written in `sensorTick()` under `sensorMux`; `*Ms` = time of the last GOOD read, `*Ok`/`*Err` = latest attempt).
- The chart function in index.html is `drawCharts`, not `history`: a global `history` hides `window.history`.
- Raw tab colours the FDC STATUS (`fdcStatus()` in index.html): green = CH0_UNREADCONV and no error bit, red = ERR_WD,
  orange = ERR_AHW/ALW, grey = no result.
- The simulator's `/api/raw` reports the last window (no sample stream). FDC freq/pF and the ADC code/volts are null there.

## Live view at 4 Hz (feat/live-4hz, user asked 2026-12-15)
- `GET /api/live` (`liveJson()` in main.cpp): capacitance = mean of the newest `LIVE_CAP_SAMPLES` (3) entries of the
  `rollCap` ring (NAN = failed read, skipped), resistance = latest measurement from `rawNow` (still every 2 s: user
  said keep it, the sensor must not be powered more often), temperatures latest (`LIVE_STALE_MS` 3 s). Page only:
  detection / history / log / upload / MQTT keep the 5 s window means.
- Page `pollLive()` every 250 ms while the Overview tab is open and `!document.hidden`, one request at a time
  (`liveBusy`). `live[]` (<= 8000 points, ~33 min) is kept in the browser only; reset on `boot_count` change or uptime
  going back. `withLive()` merges: history rows inside a live stretch (gap > 2 s splits stretches) are replaced by the
  live points; live points copy the previous window's `defrost_request` so the shaded spans carry on. c1-c3 use the
  merged rows, the energy chart the 5 s rows; `chartEnd` gives all charts one right edge. `render()` leaves the
  Overview values (`showVals()`) to the live poll while it is fresh (`LIVE_FRESH_MS` 1.5 s).
- Simulator `live_json()`: time = last window + real time since (x `--speed`), own random stream, resistance per 2 s
  step. Host check: event 12 (did index 33) also GETs `/api/live` (keys, cap = raw code, res = raw ohm, 401).

## Chart time axis (feat/chart-time-axis)
- Charts show a fixed window (select: 5 / 15 / 30 min, default 5, saved in localStorage `icsWin`) ending at the newest
  row; the CSV still has the full HISTORY_LEN (75 min at 5 s windows). X ticks are browser clock time (HH:MM, newest row = now),
  every 1 / 3 / 5 min; lines are clipped to the plot area.

## Review cleanup (refactor/review-cleanup, 2026-12-10)
- Heater runs in the sensor task: `heaterApply()` after every sample, under `sensorMux` (with `heat`, `heaterMan`);
  web/loop read it via `heaterSnapshot()`. A long web download in loop() can no longer freeze the heater output.
  `SENSOR_TASK_STACK_BYTES` 6144, `WIN_QUEUE_LEN` 32 (windows wait while loop() is blocked).
- `saveConfig()` bumps `cfg.version` itself: never `cfg.version++` at a call site. `scheduleReboot()` for restarts.
  `parseParams()` only validates/merges; callers apply + save once (MQTT `set_config` = one config_version).
- MQTT code is entirely under `#if MQTT_ENABLED` (no-op `sendEvent/sendTelemetry/sendStatus`, `mqttBegin/mqttService`).
  Commands run straight from the PubSubClient callback (replies are only queued). Schema 1.2.0 (`SCHEMA_VERSION`,
  `MQTT_TOPIC_PREFIX` in config_advanced.h are used now). `include/secrets.h` has MQTT off, so check MQTT builds with
  the host check (builds both) or a temp copy with `MQTT_ENABLED 1`.
- One CSV row writer (`csvRow()`, columns `CSV_ROW_HEADER`) for history and data log: history now has `heater_on` and the
  log's column order. `GET /api/history.csv?since=<uptime_s>` (compared in tenths) returns newer rows only; the page keeps
  a 900-row cache and refetches in full on a `boot_count` change or uptime going backwards.
- `/api/raw` cap values: `amplitude_warning: true` when the last good sample had CH0_ERR_AW.
- WiFi: `WiFi.setAutoReconnect(false)`, `serviceNetwork()` is the only retry (its spacing protects the AP); disconnect
  reason 8 (ASSOC_LEAVE = our own `WiFi.disconnect()`) is not stored as the failure reason.
- Session cookie: `ice_sess=` must be at the start or after `;`/space.
- Drivers: LM75A `readTemperatureC(float&)` -> bool; FDC2214 `Config` = 7 registers, `begin(cfg, err)`,
  `codeToFrequency(code, fref, CLOCK_DIVIDERS)`, `frequencyToCapacitancePf()`, `STATUS_*`/`DATA_*` bit constants.
  `FDC2214_CONFIG_CH0` is built from `FDC2214_USE_EXTERNAL_CLKIN` (`#ifndef`, so `-D` works).
- Data log: after a partial write the next append first ends the broken line with `\n`.
- Host check: the output test forces the main heater OFF (thermostat has it on below 5 C from ~10 s); the cap heater
  stays off on its own sensor (20 C until 60 s) until forced ON at 35 s; Wire stub LM75 is 9-bit.

## Status LED (feat/status-led, 2026-12-13)
- The DevKit's WS2812 RGB LED, `PIN_STATUS_LED 38` (user: DevKitC-1 v1.1; the core's PIN_NEOPIXEL default 48 is v1.0).
  Written with the core's `neopixelWrite()` from `ledService()` in loop() every 20 ms, only on a change; setup()
  writes dim white first. Pure logic in `lib/statusled` (C++11: the ESP32 toolchain rejects brace-init of structs
  with default member values, the PC tests are C++17, so build with pio after changing it).
- Scheme chosen with the user ("combine" of colour = state and health ticks): main colour 3 s (white breathing starting,
  yellow slow blink no baseline, red fast blink no cap samples, green/cyan/blue/purple clear/condensation/frost/ice,
  cyan breathing melting, orange defrost), then ticks: 1 green ok; yellow 1 net (60 s grace), 2 sensor, 3 attention;
  red 1 cap, 2 web page missing. Codes take turns, red first. Specials: lamp test R-G-B, restart white fast blink,
  Identify rainbow 10 s.
- "Cannot measure" = last window had NO cap samples (`capNoData`); some failed reads = 2 yellow (`capSomeFailed`):
  `fdcFaultActive` trips on any failed read and would make the LED flicker red.
- Modes (NVS `led_mode` 0 on / 1 auto / 2 off, `led_bri` 0 low / 1 high; `POST /api/led`, `/api/led/identify`):
  Auto-off = 10 min after boot/Identify, then dark but wakes for no baseline or red codes (user agreed); Off = boot
  sequence + 15 s and Identify only (user: must still show at boot). Restart blink shows in every mode.
- Page: Overview card "Status LED on the device" (live line + legend), Settings > Device rows. Simulator mirrors
  `led` in /api/state and both routes. Tests: tests/test_statusled.py (C++ unit test in tests/cpp/), simulator test,
  host check (boot white + lamp test, Off dark + NVS, Identify rainbow, restart blink, main follows state).
- Not done: MQTT has no LED fields/commands; WS2812 colour values not yet tuned by eye on the board.

## One-page manuals (docs/manual, 2026-12-13)
- `technician.html` (on site: connect, commission, LED legend, troubleshooting; no build details; passwords, Vin range
  and lab contact are blank lines to write in, never print secrets.h values) and `lab.html` (hardware, flashing,
  tests, where settings live, debugging, API, open items). `build.sh` prints both with headless Chrome to the PDFs
  next to them (committed). Each must stay ONE A4 page: check the page count after edits (pypdf).
- Update them with any user-visible change (LED scheme, page tabs, API, version in the header).

## Firmware overview (docs/firmware.md, 2026-12-13)
- Standalone "how it works" for the team: file map, main.cpp section map, Mermaid block flowcharts (big picture,
  setup, sensor task, processWindow, icedetect classify), upload task + phone relay, storage/NVS keys, safety nets, timing, where to change what.
  Written for FW 0.11.0 / algorithm 0.2. Update it when tasks, timing, partitions, NVS keys, detection rules or
  file layout change. Mermaid labels are all quoted (`A["..."]`); never use `end` as a node id.

## Watchdog / self-restart (feat/watchdog)
- Task watchdog (IDF 4.4 API `esp_task_wdt_init(s, panic)`, re-init allowed) armed by `wdtArm()` at the end of
  setup() (after the slow LittleFS steps) with `WDT_TIMEOUT_S` 60 s: loop() checks in each pass (`wdtLoopAlive()`), the
  sensor task each sample. 60 s, not 30: an MQTT TLS connect can block loop() ~35 s (DNS 14 s + TCP 8 + TLS 8 + CONNACK 5).
  Any new long blocking work in loop() (downloads, file walks) must call `wdtLoopAlive()` per chunk.
- `wdtTrace` in `.noinit` keeps loop()'s step (`loopStep()`), both tasks' last check-in and the software-restart note;
  `restartReport()` turns it into `lastRestart` (`/api/state.last_restart.note`, console, MQTT boot event). Hung task =
  the one whose check-in is > half the timeout older than the other's. `scheduleReboot(why)` always takes a reason.
- Low heap: `heapCheck()` restarts after `WDT_LOW_HEAP_MS` below `WDT_MIN_FREE_HEAP` (20 kB; check against the
  real free heap on the board, ~180 kB in the host stub).
- Host stubs: `stubs/esp_task_wdt.h` records init/add/reset (`g_wdt`), `g_reset_reason` and `ESP.freeHeap` are settable;
  harness `did[]` (one flag per `at()` event) is 96 long, grow it when adding events past index 95; check for a free index (66-78 raw capture, 79-80 dual heater, 81-86 res hold test).

## Data server (server/, on main since 2026-12-13)
- Merged into main by the user (cd38369); no longer a separate branch. `server/` (PHP app), `schema/upload.schema.json`,
  `schema/relay-format.md`, `tests/test_server.py`. Board side: next section (`server/FIRMWARE_PROMPT.md` = its spec).
- `server/` = copy of the `~/Desktop/Development/templates/loginpage` template (upgraded there on `feat/api-tokens`:
  API tokens `AT-` in `kiosk_tokens.kind='api'`, `require_api_token()`, `AUTH_NO_SESSION`, `SETUP_KEY`). Template
  docs = `server/AUTH_README.md`. Fix generic auth bugs in the template too.
- Deploy target: shared PHP hosting (Apache + .htaccess, FTP), HTTPS, PHP >= 8.1. `config.local.php` (git-ignored,
  `SETUP_KEY`, optional `DATA_DIR`, `FORCE_HTTPS false` for local http) is required: without it every page is 503.
  No seeded admin: first admin via setup.php + setup key. Roles viewer/admin only; kiosks off; mail/2FA off.
- Two SQLite DBs in DATA_DIR: `auth.sqlite` (template) and `icesense.sqlite` (`devices`, `readings`
  UNIQUE(device_id, boot, uptime_ms), `meta`). Row `uptime_ms` is floored to 100 ms on ingest (data log has
  uptime_s with one decimal) so a live row and its relayed log row dedupe.
- Time: row `time_utc` if >= 2024 and <= now+1 day, else ref - (batch.uptime_ms - row.uptime_ms) for rows of the
  batch's boot (ref = arrival for live, batch `time_utc` for relay), else rejected `no_time`.
- Device claim: first token that writes owns the device_id (403 for others; Devices page "Release token").
- Ingest transaction is `BEGIN IMMEDIATE` (review 2026-12-13): a deferred BEGIN that reads `devices` first failed at
  once with "database is locked" under parallel uploads (SQLite skips busy_timeout when a reader upgrades); 16
  parallel writers lost 397/480 batches. Test: `test_parallel_uploads_all_succeed` (php CLI processes, because
  Herd's `php -S` ignores PHP_CLI_SERVER_WORKERS, so HTTP tests are always serial). DB errors -> JSON 503.
- SQLite creates `icesense.sqlite-shm`/`-wal` with the DB file's mode: if the DB was read-only when they were created,
  they stayed 0444 and EVERY later write failed ("attempt to write a readonly database" -> 503) even after the DB was
  writable again. Fixed 2026-12-14 (feat/dual-heater, own commit): `rdb()` gives a non-writable `-shm`/`-wal` the DB's
  mode when the DB is writable. `test_database_error_is_503_json` forces a 0444 `-shm` and checks the next write works
  (before the fix it made the next test fail in ~1 of 27 full runs, then 3 of 4 once timing shifted).
- `require_api_token()` accepts a valid token before the per-IP block (boards behind one NAT); only failures get 429.
  Same change in the template (`feat/api-tokens`). `rejected_reasons` is always a JSON object (`(object)`).
- Size: ~203 B per reading = ~8.7 MB per board per day at 2 s windows (measured), ~3.5 MB at the 5 s default.
- Relay: line = HMAC-SHA256(key = sha256(token) raw, msg = exact JSON bytes) + " " + JSON. Server verifies with the
  stored token hash. Bad signatures = ONE `login_fail` (type relay) per request (rate limit 5/15 min per IP also
  locks the web login), so senders must stop on 401; per-line `status` in the reply. import.js stops on it.
- Dashboard: uPlot 1.6.32 vendored (`assets/vendor/`), strict CSP (no inline JS/CSS; CSSOM `el.style` is fine).
  Colours in `assets/icesense.css` (dataviz palette, validated light on #fff and dark on #1e293b; dark values twice:
  media query + `[data-theme=dark]`). Lanes for state/defrost/heater are drawn on the canvas (`drawLanes`); x ticks
  one line, 24 h. `.container > * {min-width:0}` keeps phones from scrolling sideways.
- Range presets (`RANGES` in dashboard.js): 1m 5m 15m 1h 3h 6h 24h 7d 30d, one for all charts, last pick in localStorage
  `icsRange` (URL hash wins). X axis has its own `X_INCRS` (uPlot's default jumps 1 -> 5 min: a 5 min range on a phone
  got one label) and `xSpace` (80 px for HH:MM:SS up to 30 min). Refresh 10 s up to 1 h, else 30 s. On a phone the
  preset bar scrolls sideways (`#ranges` overflow-x).
- `api/series.php` buckets (AVG, MAX for heater/defrost), null row + `gaps` at holes > max(3 buckets, 180 s);
  states from `LAG()`, exact. Export = data-log columns + `device_id,time_source`.
- Tests: `tests/test_server.py` runs `php -S` on a temp copy (skipped without php; `PHP=` env picks one), 31 steps
  in file order sharing one server. On this Mac: `PATH="$HOME/.config/herd-lite/bin:$PATH"` (PHP 8.4) or
  `PHP=/Applications/XAMPP/xamppfiles/bin/php` (8.2): both pass. `server/tools/send_sample.py` fakes a board
  (live, `--live`, `--no-clock`, `--relay-file`, `--relay-post`); it logs to stderr.
- Screenshots without the chrome-devtools MCP: headless Chrome via CDP (Node 24 WebSocket) with `Network.setCookie`
  for the session and `Emulation.setDeviceMetricsOverride` (390 px works there, unlike `--screenshot`).

## Data server upload on the board (fw 0.10.0; secrets.h defaults + "Use firmware defaults" 0.10.1)
- Pure logic in `lib/serverlink` (C++11, PC-tested by tests/test_serverlink.py): batch JSON writer (same number formats as
  the CSV), data-log line parser (13-15 columns), SHA-256/HMAC, `RelayWriter`, retry policy `next()`, ISO time, URL check.
  main.cpp section "data server upload" behind `SERVER_UPLOAD_ENABLED` (config_advanced.h, default 1, `SERVER_*`).
- Task "upload" on core 0, prio 1, 10 kB stack, NOT on the task watchdog (every call has a timeout); `srvStep()` every
  200 ms (the host check calls it directly). Rows come straight from the hist ring (`histMux`, `histSeq`, `Hist.trig`);
  `srvNextSeq` = first window not accepted; windows that leave the 75 min ring = `lost_rows` (not while upload is off).
- NVS `srv_en`, `srv_ins`, `srv_int`, `srv_url`, `srv_tok` (token never printed or returned: `token_set` only),
  `rly_boot`/`rly_up` (phone-relay position). Saving settings = kick: fresh retry state, send now.
- secrets.h `SERVER_URL`/`SERVER_TOKEN`/`SERVER_UPLOAD_ON` (user, 2026-12-14; `#ifndef` fallbacks in main.cpp, so old
  secrets.h files build) = defaults until NVS has `srv_url` (any page save writes it), like `WIFI_SSID`. Invalid ->
  ignored with a console line; too long -> static_assert. Host check `.harness2` (`-DHC_SRV_DEFAULTS`) tests it.
- Flashing (`upload`, `uploadfs`) never touches `nvs`, so page-saved server settings outlive a reflash. "Use firmware
  defaults" button = `POST /api/server/defaults`: removes only the `srv_*` keys (`SRV_NVS_KEYS`; check `isKey` first,
  ESP32 `Preferences::remove()` logs an error for a missing key), reloads via `srvReadCfg()`, kicks. `SrvCfg.fromFw`
  -> `firmware_defaults` in the server JSON (page greys the button, shows "settings built into the firmware").
  Simulator: `--server-url`/`--token` are its built-in defaults (`srv_defaults`, `srv_saved`).
- Retry: network/5xx back-off 30 s doubling to 300 s; 400/422 drop the batch (counted lost); 413 halve rows (min 10) and
  resend at once; 401/403/429 and a non-JSON 200 (wrong URL) hold 5 min. `srvHold` (.noinit) keeps the back-off over
  software resets, so a boot loop cannot hammer the server.
- TLS: `certs/x509_crt_bundle.bin` (137 Mozilla CAs, committed) from `scripts/gen_ca_bundle.py` (pre-script, writes only
  when missing; own DER walk because the pio penv has no `cryptography`; checked against openssl). Embedded with
  `board_build.embed_files`, symbol `_binary_certs_x509_crt_bundle_bin_start`. No cert date check in this core
  (MBEDTLS_HAVE_TIME_DATE off): TLS works before the clock is set. HTTPClient keep-alive reuses one TLS connection per round.
- Clock from a reply's `server_time` only while the source is none -> `ClockSource::Server` ("server"; MQTT
  `ts_source` "server_sync").
- Phone relay endpoint is `/api/phone-relay` (NOT `/api/relay`: that is the defrost-relay output). Two passes over the
  log (count for the `X-Relay-*` headers, then chunked); 503 if max alloc heap < batch + `RELAY_HEAP_RESERVE`. Page:
  IndexedDB `icesense-relay`, POSTs <= 50 lines / 1 MB as text/plain (no CORS preflight) to `{url}/api/relay.php`;
  deletes ok and 400/413 lines, stops on 401/403, 429 -> 15 min pause; retries every 10 s, on `online` and page load.
  Tried in headless Chrome against php -S (incl. server down -> kept -> drained on reload). "Save file" also acks.
- Status LED: upload errors do NOT tick (prompt default, user not asked yet); the yellow net tick = WiFi/MQTT only.
- Host check: stubs `HTTPClient.h` (scripted fake server `g_http`, log -> `upload.jsonl`) and `WiFiClientSecure.h`;
  `.harness0` now runs first (both write http.tsv). Checks back-off spacing, 413 halving + keep-alive, no lost rows,
  token never leaked, relay HMAC and rows = log CSV. Events 50-64 are the upload/relay scenario.
- Simulator: upload only pretends unless `--upload` (`--server-url`/`--token` preset). tests/test_server.py ends with
  two e2e steps: real serverlink bytes (C++ test writes `relay.txt` + live batch) and the simulator, against php -S.
- Size (fw 0.11.0): flash 37.9 % of 3 MB, RAM 39.7 % (130 kB). Not yet run on the board: check the "[server] upload task: N bytes stack left,
  heap ..." console line after the first upload (TLS needs ~40-50 kB heap without PSRAM).
- Open: board test; LED decision (ask the user); MQTT has no server-status fields.

## Two heaters, output state + heater on-time and energy (feat/dual-heater, fw 0.11.0, 2026-12-14)
- Main PCB heater `PIN_HEATER_MAIN` (thermostat on the main-board LM75A, Wire, `temp_c`) and capacitive PCB heater
  `PIN_HEATER_CAP` (sensor-board LM75A, Wire1, `cap_temp_c`), each with `HEATER_MAIN_*` / `HEATER_CAP_*` limits (shared
  min on/off, max on, cooldown). Heaters on 17/18 (fw 0.12.3); `PIN_RELAY` -1 = "not defined yet": a -1 pin is never pinMode/digitalWrite,
  409 in the output test, empty/null data columns. Pins are `#ifndef`, so `-DPIN_HEATER_MAIN=17` works; `#error` if the
  two are equal. `TEMP_SOURCE_HEATER` is gone.
- main.cpp: table `HEATER_DEF[HEATERS]` (key "heater"/"cap_heater", names, pin, level, limits), `heater[]`, `heat[]`
  (`HeaterNow`), `heaterMan[]`; `heaterApply(i, now)` in the sensor task, `heaterSnapshot()` for loop/web.
- On-time: `HeaterNow.onMs` = uint32 ms on since boot, added where the pin switches (`now - appliedMs` while on);
  `heaterSnapshot()` adds the running part, so each row is exact to the ms, independent of the log interval (user asked
  for "more exact than the log cycle"). Delta of two rows of one boot = on-time between them. Lost on reboot after the
  last row (<= one log interval).
- Energy (user asked: show it + a chart of total energy vs time with the heater-on places marked): power while on =
  `HEATER_MAIN_POWER_W` / `HEATER_CAP_POWER_W` (both 0 = unknown) in config.h,
  `#ifndef`; `static_assert` in main.cpp stops the build if a fitted heater has power <= 0. `/api/state` heater objects:
  `power_w`, `energy_wh` (when fitted). Batches (live + relay) carry `heater_power_w` / `cap_heater_power_w` (null = not
  fitted; serverlink `Batch` fields, -1 = null; relay lines of old boots get the current values).
- Device page: Overview row "Heater energy since boot", Output test "= X mWh at P W", canvas `c4` = total energy since
  boot (from the history CSV on-times x `power_w`) with heater-on spans shaded (`spans()`: edges from the on-time deltas,
  exact; `chart()` got `bands` + `floor0` params; default band = defrost request), legend `#eLeg` (flex-wrap for phones).
- Server: power stored per reading (REAL columns, in `READING_COLUMNS_V2`, now a name => type map; 400 outside 0-10000 W).
  `chart_series()` computes per-reading on-time deltas with `LAG() OVER (PARTITION BY boot ORDER BY uptime_ms)`, x the
  device's NEWEST power for all rows (`heater_power()`, user 2026-12-15: keep raw time, convert with the current
  wattage; powers now 10 W main / 6 W cap; series.php `power_w`) -> `series.energy` (Wh since range start, cumulative per bucket) and totals `on_time` / `energy_wh` (replaced
  `heater_on_time()`). Dashboard: "Heater energy in range" tile, chart `c-energy` (uPlot, y from 0, `drawEnergyBands`
  in `drawClear`: main = `--series-2`, cap = `--series-3`, MAX per bucket), totals text `#energy-total`; export appends
  `heater_power_w,cap_heater_power_w` after `time_source`.
- `CSV_ROW_HEADER` (history + data log) appends `cap_heater_on,relay_on,heater_on_time_ms,cap_heater_on_time_ms`
  after `cap_temp_c`; rows before 0.11.0 end at `cap_temp_c`. Hist record +8 B on-times -> RAM +7.2 kB.
  `/api/state` has `heater` and `cap_heater` objects (`fitted`, `on_time_ms` only when fitted).
- serverlink: Row gains `capHeater`, `relay`, `heaterOnMs`, `capHeaterOnMs` (-1 = null), `ROW_BYTES_MAX` 512 (was 420),
  log parser takes 13-19 columns. Server: `READING_COLUMNS_V2`, migration to `PRAGMA user_version` 2 (ALTER ADD COLUMN
  under BEGIN IMMEDIATE), lanes Main htr / Cap htr / Relay, export columns before `device_id`. Schema `$defs/on_time`
  (0..2^32-1 or null), `$defs/power`.
- Simulator reports both heaters fitted (no thermostat model: on only when forced; power 0.25 / 0.5 W, fake test values);
  `send_sample.py` fakes on-times and sends the same powers.
- Host check: `.harness1` builds with `-DPIN_HEATER_MAIN=17 -DPIN_HEATER_CAP=18 -DHEATER_MAIN_POWER_W=0.25 -DHEATER_CAP_POWER_W=0.5` (checks
  per-pin levels, independence, exact on-time vs uptime, energy in state, powers in batches); `.harness0` builds with `-DPIN_HEATER_MAIN=-1 -DPIN_HEATER_CAP=-1` (no GPIO but FDC SD touched, 409, empty columns); `.harness2` runs the shipped 17/18. Stub
  `g_pins[49]` records pinMode/digitalWrite, `g_cap_temperature_c` drives the Wire1 LM75A (NAN = follow `g_temperature_c`).
- Not done: MQTT has no heater/relay/energy fields; real heater powers not measured (cap heater unknown).

## Raw data capture (feat/raw-capture, fw 0.11.0, 2026-12-15)
- User asked: on-demand raw logging, difference "compression" with a full value every so often, 1 Hz, uploaded to the
  server in bigger chunks. Contract = `schema/rawcapture-format.md` (binary records + CRC-32, session JSON record,
  blocks of 60 samples: keyframe + zigzag LEB128 deltas; board API `/api/rawcap*`; upload `/api/raw.php`). Keep the
  three implementations in step: `firmware/lib/rawcapture` (C++11), `lab/rawcapture.py` (reference), `server/lib/rawcapture.php`.
- "1 Hz" = one single un-averaged sample per second (every 10th sensor tick), my assumption, user not asked; 2/5/10 Hz
  selectable. Fields: FDC code, resistance (res0 = ADC mV of the chosen range, res1 = range index; latest reading,
  merge of autorange + raw capture 2026-12-15, my choice from the user's "merge all"), both LM75A (1/256 C, latest
  read), heater (either one) + ok flags. Session record `res` = board constants (`board: autorange`).
- Golden files `tests/data/rawcapture_golden.{bin,csv}` (`python -m lab.rawcapture --make-golden`): C++ decodes AND
  re-encodes them byte for byte (tests/test_rawcapture.py), PHP export matches the CSV byte for byte (test_server).
  CSV t*_c: 4 decimals, trailing zeros cut, ties half-to-even (golden temps are 1/16 C steps so all languages agree).
- Board: sensor task fills the block under `sensorMux`, queue (4 blocks) -> loop() `rawService()` writes
  `/raw/<session>-<part>.bin` (64 kB parts, each starts with the session record) on logfs. Budget `RAW_MAX_BYTES`
  1.5 MB; raw keeps `RAW_FS_RESERVE_BYTES` 256 kB free so the data log always wins. NVS `raw_on/raw_rate/raw_end`
  (resume after restart as a new session; timed ones only once the clock is set; started without clock = `raw_end` 1,
  never resumes), `rawup_ses/rawup_seq` upload cursor (0xFFFFFFFF = all sent). Session id = esp_random mixed with
  boot + uptime (RNG is pseudo before WiFi). Session record numbers written as text (ArduinoJson printed 6 digits).
- Upload: in `srvRound` after the windows went through, own `serverlink::Retry` (404 from a server without raw.php
  never delays windows), <= 8 bodies per round, one part file per body (<= 32 kB, 413 halves down to 4 kB), sends at
  >= 10 waiting blocks or session end. 400 drops (lost). Lost counts only while upload is on. Not in the phone relay.
- Server: schema v3 (v2 = dual-heater reading columns; `raw_sessions`, `raw_blocks` with the exact block bytes; `CREATE TABLE IF NOT EXISTS` upgrade),
  `api/raw.php` (whole body decoded first, any error = 400 and nothing stored), `api/raw_export.php?format=csv|bin`
  (any logged-in user), `api/raw_sessions.php` (admin delete), page `raw.php` "Raw captures" in the nav. Device delete
  removes raw data. Block time: device utc, else arrival - uptime diff (same boot, headers X-Ice-Boot/X-Ice-Uptime-Ms),
  else 'session'-derived from a timed block of the same session. `RAW_RETENTION_DAYS` (0 = keep) deletes whole
  sessions. SQLite: a correlated subquery cannot ORDER BY an outer column (derived table in raw_fill_session_times).
- Lab: `lab/replay_raw.py` rebuilds windows of any length (mean/median/trimmed, decimate, baseline from session or
  auto) and runs `algorithm/icedetect` with `--set`/`--sweep`; `lab/sensor_model.py` mirrors lib/resrange
  (convert, bestRange; BOARD = config.h RES_*) and capacitiveDeltaPct (tested against config.h and the C++ header).
- Simulator mirrors `/api/rawcap*` (FDC code = K/sqrt(counts), own random stream so windows don't change); real POST
  to raw.php only with `--upload`.
- Host check events 66-78 = raw scenario (did[96]; dual-heater uses 79-80). Open: not run on the board (boot scan
  speed, 32 kB buffer next to TLS without PSRAM, 10 Hz loop timing); no event markers yet; server theme toggle in the
  template top bar is an emoji (pre-existing).

## Build / test
- Firmware: `~/.platformio/penv/bin/pio run` in `firmware/` (needs `include/secrets.h`; a new worktree has none, it is
  git-ignored: copy it from the main checkout, never commit it). macOS has no `timeout` command.
- `firmware/hostcheck/run.sh` compiles the real main.cpp against `stubs/` (incl. its own `stubs/secrets.h`, found
  before `include/secrets.h`) and replays a frost cycle; needs `jsonschema`. When main.cpp uses a new Arduino API,
  extend the stub, never `#ifdef` main.cpp. Build outputs there are git-ignored.
- `pytest tests` (needs requirements-dev.txt). `algorithm/testvectors.csv` inputs are rounded to 9 decimals so the
  file is identical on every platform; regenerate with `python -m algorithm.gen_testvectors` after algorithm changes.
- No system pytest on this Mac: use a venv (`python3 -m venv`, `pip install -r requirements-dev.txt`).
- Branches: only `main` (on origin) plus short-lived task branches. Worktrees go in `.claude/worktrees/`
  (git-ignored); remove the worktree and its branch once merged.
- Connected board (2026-12-07): ESP32-S3 rev v0.2, embedded 8 MB PSRAM, 8 MB quad flash = N8R8, on the UART port
  `/dev/cu.usbserial-*`.
- Reference docs: TI TIDA-01465 (TIDUD79) and SNOA973 describe the same capacitive frost method (FDC2214, mesh
  electrode, grounded evaporator as the second plate).
