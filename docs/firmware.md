# ICE-SENSE firmware: how it works

A self-contained overview of the ESP32-S3 firmware in `firmware/`: what it does, where each part lives, and how the
pieces run together. Written for firmware version 0.12.2 (`FW_VERSION` in `config.h`), detection algorithm 0.2.
The flowcharts are Mermaid: they render on GitHub and in VS Code with a Mermaid preview extension.

## 1. What it does, in one paragraph

The board measures a sensing electrode on the evaporator coil ten times a second: **capacitance** (FDC2214) and
**resistance** (10k/100k/1M board on an ESP32 ADC pin: all three read, the best one averaged), plus two **temperatures** (LM75A). Every 5 s it averages
those samples into one **window**, compares the capacitance with a **baseline** captured while the sensor was clean,
and decides the coil state: *clear, condensation, frost, ice, melting* (or *unknown* without a baseline). From the
capacitance change it estimates a deposit **thickness** and latches a **defrost request** when that stays high.
It shows all of this on its own **web page** over its own WiFi access point, on the DevKit's **RGB LED**, writes a
**data log** to flash, can **upload** every window to the IceSense **data server** over HTTPS (or hand the log to
the technician's phone, which forwards it later), and can optionally publish over **MQTT**. It also runs two small
**heater thermostats**, for the main PCB and the capacitive PCB. It works alone: the server, MQTT and a laptop are all optional.

## 2. Big picture

```mermaid
---
config:
  look: classic
  theme: neutral
---
flowchart LR
  subgraph HW["Hardware"]
    FDC["FDC2214<br/>capacitance<br/>Wire1 0x2B"]
    RES["Resistive board<br/>10k / 100k / 1M scan<br/>ESP32 ADC + 3 range pins"]
    TM["LM75A main PCB<br/>Wire 0x48"]
    TS["LM75A sensor board<br/>Wire1 0x48"]
  end

  subgraph SENS["Sensor task, 10 Hz"]
    RD["read every sensor"]
    ACC["add to window statistics"]
    HEAT["two heater thermostats<br/>main PCB + capacitive PCB"]
  end

  subgraph LOOP["loop(), main task"]
    DET["processWindow()<br/>ice detection"]
    WEB["web server<br/>page + JSON API"]
    NET["WiFi AP + station<br/>DNS, mDNS, NTP"]
    MQ["MQTT, optional"]
    LEDS["status LED"]
  end

  HW --> RD --> ACC
  RD --> HEAT --> PIN["PIN_HEATER_MAIN, PIN_HEATER_CAP<br/>-1 = not fitted yet"]
  ACC -- "every 5 s: one RawWindow<br/>through a queue of 32" --> DET
  DET --> HIST["chart history<br/>RAM, 75 min"]
  DET --> LOG["data log<br/>flash, logfs"]
  DET --> RELAY["relay<br/>not fitted on this board"]
  DET --> MQ
  DET --> LEDS
  HIST --> WEB
  LOG --> WEB
  WEB <--> NET
  MQ <--> NET

  subgraph UPL["Upload task, core 0"]
    UP["send windows the server<br/>has not accepted yet"]
  end
  HIST --> UP
  UP -- "HTTPS, every 30 s" --> SRV["IceSense data server"]
  LOG -- "signed lines<br/>phone relay" --> PHONE["technician's phone<br/>forwards when online"]
  PHONE --> SRV
```

Three tasks do all the work:

| Task | Runs | Does | Never does |
|---|---|---|---|
| **Sensor task** (`sensorTask()`, FreeRTOS, core 1, priority 3) | every 100 ms, fixed rate | all I2C traffic, window statistics, both heater outputs | networking, flash writes |
| **Main loop** (Arduino `loop()`, core 1, priority 1) | as fast as it can, ~2 ms pause per pass | detection, web, WiFi, MQTT, LED, data log, console saving | I2C |
| **Upload task** (`srvTask()`, FreeRTOS, core 0, priority 1) | every 200 ms checks if an upload round is due | data-server HTTPS uploads, the Test button | I2C, flash writes |

The sensor task has the higher priority, so a slow web request cannot delay sampling or freeze the heaters. The
upload task has its own core, so DNS, TLS and a slow server never stall the web page. The WiFi stack itself runs in
ESP-IDF tasks on core 0.

How data crosses between them:

- **Windows**: a FreeRTOS queue (`winQueue`, 32 entries, about 2.5 min at 5 s). If `loop()` is blocked longer, new
  windows are dropped and counted (`winDropped`, shown as an LED warning).
- **Latest samples, baseline ring, heater state**: plain structs guarded by one mutex (`sensorMux`).
- **Sensor-board temperature**: one `volatile float` (`capTempC`).
- **Chart history → upload**: `loop()` writes the history ring, the upload task copies rows out of it (`histMux`).
- **Upload settings and status**: web handlers ↔ upload task under `srvMux`.

## 3. Where everything is

| Path | What is in it |
|---|---|
| `firmware/src/main.cpp` | The whole application (~2500 lines): setup/loop, sensor task, window processing, web API, login, WiFi, MQTT, data-server upload, LED glue, console mirror, watchdog. Map below. |
| `firmware/include/config.h` | Things you tune: pins, I2C addresses, heater limits, sample rate and window length, resistive board pins and range thresholds, FDC2214 registers, `FW_VERSION`. |
| `firmware/include/config_advanced.h` | Rarely changed: chip constants, buffer sizes, login, WiFi retry timing, data log defaults, console, LED timing, MQTT topic prefix, CSV column list. |
| `firmware/include/secrets.h` | Git-ignored; copy from `secrets.h.example`. Web login (`UI_USER`/`UI_PASS`), access point password, default WiFi, default data server (`SERVER_URL`, `SERVER_TOKEN`, `SERVER_UPLOAD_ON`), MQTT on/off and broker, `SKIP_LOGIN` (testing only). |
| `firmware/lib/fdc2214/` | FDC2214 driver: wake, reset, ID check, register setup, read one conversion (polls `STATUS.CH0_UNREADCONV`), code to frequency/pF. |
| `firmware/lib/resrange/` | `resrange.h`: multi-range resistance (divider inversion, best range = reading closest to Vcc/2, rails, open/short limits). Header only, C++11. |
| `firmware/lib/lm75a/` | LM75A temperature driver (9-bit, 0.5 °C steps). |
| `firmware/lib/icedetect/` | The detection algorithm. A line-by-line C++ port of `algorithm/icedetect.py`; no Arduino code, tested on the PC. |
| `firmware/lib/heater/` | Heater thermostat (hysteresis, min on/off, max on-time, hard max), header-only. |
| `firmware/lib/datalog/` | Data log: CSV lines in segment files, retention, trimming when flash fills. |
| `firmware/lib/statusled/` | What colour the LED shows when (pure logic, tested on the PC). |
| `firmware/lib/console/` | 32 kB ring buffer that keeps the serial output for the web page. |
| `firmware/lib/lfsguard/` | Reads a LittleFS superblock so an oversized old filesystem is erased instead of crashing the boot. |
| `firmware/lib/rawcapture/` | Raw capture format (`schema/rawcapture-format.md`): block encoder (keyframe + zigzag varint differences), record framing with CRC-32, reader (tested on the PC). |
| `firmware/lib/serverlink/` | Data-server upload logic without Arduino code (tested on the PC): batch JSON writer, data-log line parser, SHA-256/HMAC for signed phone-relay lines, retry policy. |
| `firmware/certs/x509_crt_bundle.bin` | Root CAs for HTTPS to the data server, built into the firmware (made by `scripts/gen_ca_bundle.py` if missing). |
| `firmware/web/index.html`, `login.html` | The technician page (one file each, no external files). `scripts/gzip_web.py` gzips them into `firmware/data/` before every build. |
| `firmware/partitions_icesense.csv` | Flash layout (section 7). |
| `firmware/platformio.ini` | Build settings: ESP32-S3 DevKitC-1, Arduino framework, PubSubClient, ArduinoJson 7.4.3 (pinned). |
| `firmware/hostcheck/` | Builds the real `main.cpp` on a PC against fake hardware (`stubs/`) and replays a frost cycle (section 11). |

### Map of `main.cpp`

The file is split by `// ======` banner comments, in this order:

| Section | Key functions / data |
|---|---|
| serial console mirror | `Console` (use instead of `Serial`), `conRing`, hooks for core and ESP-IDF log lines |
| settings | `Settings cfg` (window, baseline, relay, log settings), `PARAMS[]` table of detection parameters |
| state | `Stats` (running mean/std), `RawWindow`, `rawNow`, `hist[]`, `last` (latest result), fault flags, WiFi variables |
| helpers | clock helpers (`timeSynced()`, `utcIso()`), `resetReasonStr()`, `consoleBegin()` |
| watchdog / self-restart | `wdtArm()`, `wdtLoopAlive()`, `restartReport()`, `heapCheck()`, `scheduleReboot()` |
| persistence | `loadSettings()`, `saveConfig()`, `loadNet()`, `saveNet()`, mDNS names, `staStart()` |
| sensors (sensor task) | `initSensors()`, `sensorTick()`, `sensorTask()`, `heaterApply()`, `capacitiveDeltaPct()`, `resPinsInit()`, `resSelect()`, `resSample()` |
| outputs / history | `relayApply()`, `setManual()` (output test), `csvRow()`, `logWindow()`, `histPush()` |
| messages (optional MQTT) | message builders `sendTelemetry()`, `sendStatus()`, `sendEvent()`, out queue |
| detection per window | `processWindow()`: the heart of the main loop (section 5) |
| status LED | `ledMain()`, `ledHealth()`, `ledService()` |
| raw data capture: files (main loop) | `rawPart[]` table, `rawService()` (writes queued blocks, trims to the budget), start/stop/resume, boot scan of `/raw` |
| data server upload (optional) | `srvTask()` → `srvStep()` → `srvRound()` (one upload round), `srvLoad()`/`srvSave()` settings, `srvStart()` |
| operations shared by web and MQTT | `parseParams()`, `captureBaseline()`, `setRelay()` |
| web server | `stateJson()`, `rawJson()`, login + sessions, `relayStream()` (phone relay), `setupServerRoutes()`, `setupWeb()` with every route |
| MQTT commands and connection | `handleCommand()`, `connectMqtt()`, `mqttService()` |
| WiFi station | `serviceNetwork()` (reconnects, status lines) |
| arduino entry points | `setup()`, `loop()` |

## 4. Boot: `setup()`

```mermaid
---
config:
  look: classic
  theme: neutral
---
flowchart TD
  A(["Power on or reset"]) --> B["Console ring: keep it after a reset,<br/>clear it after power-on or brownout"]
  B --> C["LED dim white = starting<br/>fitted heater and relay pins OFF"]
  C --> D["NVS: load settings and parameters<br/>boot counter + 1, device ID from MAC"]
  D --> E["Print how the previous run ended<br/>watchdog trace in .noinit RAM"]
  E --> F["Mount flash: spiffs = web page<br/>logfs = data log, open the data log"]
  F --> G["WiFi: access point icesense-xxxx always on<br/>+ join the saved network if any"]
  G --> H["DNS responder, NTP, mDNS names, MQTT client,<br/>data-server settings, web routes"]
  H --> I["Create the window queue,<br/>arm the task watchdog, 60 s"]
  I --> J["Start the sensor task on core 1<br/>and the upload task on core 0"]
  J --> K["LED lamp test: red, green, blue"]
  K --> L(["loop() runs forever"])
```

Things worth knowing:

- Every sensor prints one boot line on the serial port and in the page console, e.g.
  `Capacitance sensor (FDC2214, Wire1 0x2B) ok` or `... failed: <reason>`. I2C addresses are fixed; there is no scan.
- If the web page files are missing, the device still runs, the API still works, and the LED shows 2 red ticks.
- If a filesystem is from an older, bigger partition layout, it is erased first (`dropOversizedFs()`), because
  mounting it would make LittleFS assert and boot-loop.

## 5. One sample and one window

### Sensor task: every 100 ms

```mermaid
---
config:
  look: classic
  theme: neutral
---
flowchart TD
  A["Start: both I2C buses at 400 kHz,<br/>check each sensor, configure FDC2214"] --> B
  B["Check in with the watchdog"] --> C["FDC2214: wait for a conversion<br/>max 20 ms, read the 28-bit code"]
  C --> D["Resistance, every 2 s only: 10k, 100k, 1M each on + 10 ms + read;<br/>best = closest to 1.65 V, 4 reads averaged; all off"]
  D --> E{"300 ms since the<br/>last temperature read?"}
  E -- yes --> F["Read both LM75A"]
  E -- no --> G
  F --> G["Store the latest raw values for the Diagnostics tab<br/>+ capacitance code in the baseline ring of 20"]
  G --> H["Each heater: own thermostat on its own LM75A,<br/>drive its pin, add up the exact on-time"]
  H --> I{"Window time up?<br/>default 5 s"}
  I -- no --> W["Wait for the next 100 ms tick"]
  I -- yes --> J["Pack mean, min, max, std, failures<br/>into a RawWindow and queue it"]
  J --> W
  W --> B
```

A failed read just leaves that sample out of the window and is counted. FDC2214 failures are printed with the
reason (first one, on a change of reason, then at most every 10 s).

### Main loop: each window → result (`processWindow()`)

```mermaid
---
config:
  look: classic
  theme: neutral
---
flowchart TD
  A["RawWindow from the queue"] --> B["Resistance: mean of the samples' log10 ohm<br/>(computed in the sensor task)"]
  A --> C["Capacitance change vs the baseline:<br/>dC% = ((base / code)² − 1) × 100"]
  B --> D["res_log10"]
  C --> E["icedetect: classify, confirm,<br/>thickness, defrost request"]
  D --> E
  E --> F["Relay output"]
  E --> G["Chart history row, RAM<br/>= the upload task's source"]
  E --> H["Data log row:<br/>boot / change / periodic"]
  E --> I["Serial line: state, thickness, values"]
  E --> J["Sensor fault flags, MQTT events<br/>and telemetry"]
```

- **Why that capacitance formula?** The FDC2214 measures the frequency of an L-C tank, and C ∝ 1/f². The code is
  proportional to f, so the ratio of codes gives the relative change of the tank capacitance without knowing L or
  the exact reference clock.
- **Baseline** = the mean of the last ≤ 20 raw codes (about 2 s, at least 10 valid) when the technician presses
  "Capture baseline". Stored in NVS (`capbase`). Capturing resets the detector, so the state is *unknown* for the
  next few windows.
- **Temperature is not used for detection.** All temperature chips sit on PCBs in heated cases, not on the coil, so
  they are only shown, logged and sent.

## 6. Detection algorithm (`lib/icedetect`)

Each window, `classify()` picks a raw state from two inputs: `dC%` (absolute value) and `res_log10`.

```mermaid
---
config:
  look: classic
  theme: neutral
---
flowchart TD
  A{"Baseline captured and<br/>capacitance samples in the window?"} -- no --> U["UNKNOWN"]
  A -- yes --> B{"Previous state solid<br/>AND liquid AND deposit?"}
  B -- yes --> M["MELTING"]
  B -- no --> C{"Deposit or liquid?"}
  C -- neither --> CL["CLEAR"]
  C -- yes --> D{"Liquid?"}
  D -- yes --> CO["CONDENSATION"]
  D -- no --> E{"dC% ≥ ice_pct, 20 %?"}
  E -- yes --> IC["ICE"]
  E -- no --> FR["FROST"]
```

- **Deposit** = `dC% ≥ deposit_pct` (5 %). **Liquid** = `res_log10 < liquid_log10` (5.5, about 316 kΩ): a film
  that conducts is water. No resistance reading = treated as not liquid (a deposit then counts as solid).
- **Solid** = frost, ice or melting.
- **Confirmation**: the reported state changes only after the same new raw state was seen `confirm_windows` (2)
  windows in a row.
- **Thickness** (solid states only, else 0) = `dC% × mm_per_pct` (0.1, **not calibrated yet**), capped at `max_mm` (15).
- **Defrost request** (latched, hysteresis): on after thickness ≥ `defrost_on_mm` (2.0) for `defrost_on_windows` (3)
  windows; off after thickness ≤ `defrost_off_mm` (0.5) for `defrost_off_windows` (2) windows; always off while
  *unknown*.
- All ten parameters (defaults shown) can be changed on the web page (Settings) or by MQTT and are stored in NVS.
  Their limits are in `PARAMS[]` in `main.cpp` and must match `algorithm/icedetect.py` (a test checks this).
- State numbers are fixed: 0 unknown, 1 clear, 2 condensation, 3 frost, 4 ice, 5 melting.

## 7. Where data and settings live

**Flash** (`partitions_icesense.csv`, 8 MB, no OTA):

| Partition | Size | Holds |
|---|---|---|
| `nvs` | 20 kB | Settings (namespace `ice`, below) |
| `factory` | 3 MB | The firmware (~0.9 MB) |
| `logfs` | ~4.6 MB | LittleFS: data log `/log/*.csv`, saved console output `/console/<boot>.txt`, raw captures `/raw/<session>-<part>.bin` (≤ 1.5 MB) |
| `spiffs` | 256 kB | LittleFS: web pages `index.html.gz`, `login.html.gz`. Must stay the **last** data partition: `pio run -t uploadfs` writes the last one, so the log survives page uploads. |
| `coredump` | 64 kB | Crash dump |

**NVS keys** (survive power cycles and firmware updates): `cfgver` (config version), `win_ms` (window length; the old `winms` held the former 2 s default and is ignored),
`capbase` (baseline), `relayen`, `log_en`, `log_int`, `log_ret_h`, `p_*` (the ten detection parameters),
`sta_ssid`, `sta_pass`, `mdns_host` (WiFi), `con_save`, `led_mode`, `led_bri`, `boot` (boot counter),
`srv_en`, `srv_ins`, `srv_int`, `srv_url`, `srv_tok` (data server; the token is never printed or sent back),
`rly_boot`, `rly_up` (how far the phone relay got), `raw_on`, `raw_rate`, `raw_end` (raw capture running, to resume
after a restart), `rawup_ses`, `rawup_seq` (raw upload cursor). `saveConfig()` writes the detection/log/relay settings and bumps
the config version.

**RAM that survives a reset** (not a power cycle), in `.noinit`: the 32 kB console ring, the watchdog trace and the
upload back-off (so a boot loop cannot hammer the server).

**RAM only** (lost at restart): chart history (900 windows = 75 min at 5 s; also what the upload sends, so windows
not uploaded within 75 min are lost to the live upload, but still in the data log), login sessions (4), output-test
state, the MQTT out queue (20 messages).

**Data log**: one CSV row per interval (default 60 s, 2-3600 s), plus one at every state or defrost change; the first
row after power-up is marked `boot`. Retention default 7 days, counted in records (the device often has no clock);
the oldest whole segment files are deleted first, also when free flash drops below 64 kB. Columns:
`boot, uptime_s, time_utc, trigger, state, state_name, thickness_mm, defrost_request, heater_on, cap_delta_pct,
cap_counts, res_log10, temp_c, chip_temp_c, cap_temp_c, cap_heater_on, relay_on, heater_on_time_ms,
cap_heater_on_time_ms` (the last four since 0.11.0; older rows end at `cap_temp_c`). `heater_on` = main PCB heater.
An output with pin -1 leaves its columns empty. The on-time columns are milliseconds on since boot, counted where the
pin switches (exact to 1 ms, not sampled per row): the difference of two rows of one boot is the on-time between them.

**Raw capture** (on demand, Diagnostics › Raw data capture; format `schema/rawcapture-format.md`): one single,
un-averaged sample every 1 s (2/5/10 Hz selectable) of FDC code, both ADC codes, both LM75A values, heater and
ok flags. Blocks of 60 samples: the first with full values, the rest as differences (~8 B per sample, ~0.75 MB/day at
1 Hz). The sensor task fills the block under `sensorMux` and queues it; loop() appends it to the part file (64 kB
parts, each starting with the session record). Budget 1.5 MB; raw keeps 256 kB free on `logfs`, so the data log
always wins the space; the oldest part goes first. A restart ends the session; an open-ended or still-running timed
capture resumes as a new session (timed ones once the clock is set).

**Clock**: NTP when the device has joined a network with internet; else the browser sends its time when the page is
open; else the data server's reply sets it (only while nothing else has); else there is no wall clock and rows only
carry `boot` + `uptime_s`.

## 8. What the outside world sees

### Network

- **Access point** `icesense-xxxx` (last 4 hex digits of the MAC), always on, password `AP_PASS` in `secrets.h`,
  page at http://192.168.4.1. A DNS responder answers every name with that address (captive-portal style).
- **Station**: optionally joins another WiFi, set on the page (stored in NVS). Retries every 10 s six times, then
  every 60 s (each try briefly disturbs the access point).
- **Names**: `http://icesense.local` (changeable) and `http://icesense-xxxx.local` (unique per device).

### Web page and API

Login page + session cookie (4 browsers, 7 days, lost at restart; 5 wrong passwords → 30 s lockout). Scripts can use
HTTP basic auth (`curl -u service:<pass>`). Plain HTTP: the WPA2 access point is the protection.

The page only fetches JSON and CSV; charts and everything else are drawn in the browser. On every tab it polls
`/api/state` once a second and `/api/console` every 5 s. It also sends the browser's clock (`/api/time`) while the
device has none. The Overview's live values and its capacitance, resistance and temperature charts come from
`/api/live` at 4 Hz (`liveJson()`: capacitance = mean of the newest `LIVE_CAP_SAMPLES` samples, resistance = latest
2 s measurement, latest temperatures); the browser keeps those points (lost on reload) and the 5 s history fills
the rest. Detection, the history, log, upload and MQTT still use the 5 s window means.

| Tab | Shows | Extra polling while open |
|---|---|---|
| Overview | state, thickness, defrost, live values, charts, Commissioning (baseline, relay) | `/api/history.csv?since=<last row>` every 5 s (new chart rows only), `/api/live` every 250 ms while the browser tab is visible |
| Diagnostics | raw sensor readings, raw data capture, output test, serial console | `/api/raw` every 0.5 s, `/api/rawcap` every 2 s, `/api/console` every 1 s |
| Settings | network, data server, phone relay, data log, detection parameters, device (LED, restart, log out) | — |

Main routes: `GET /api/state`, `GET /api/live`, `GET /api/raw`, `GET /api/history.csv`, `GET /api/log.csv`, `GET/POST /api/console`,
`POST /api/baseline`, `/api/params`, `/api/params/defaults`, `/api/relay` (the defrost relay), `/api/manual`
(output test, 10 min), `/api/res/hold` (hold one pull-up on, 2 min), `/api/log`, `/api/log/clear`, `/api/wifi`, `GET /api/wifi/scan`, `POST /api/time`, `/api/led`,
`/api/led/identify`, `/api/restart`, `GET/POST /api/server`, `POST /api/server/test`, `GET /api/phone-relay`,
`POST /api/phone-relay/ack`, `GET/POST /api/rawcap` (start / stop / delete), `GET /api/rawcap/download?session=`.
Full field list: `docs/architecture.md` ("HTTP API").

### Data server upload (on by default in the build, `SERVER_UPLOAD_ENABLED`; off until set up)

- **Settings › Data server**: server address, API token (from the server's admin page), interval (10-300 s, default
  30 s), Test button. Stored in NVS (`srv_*`).
- **Defaults in `secrets.h`**: `SERVER_URL`, `SERVER_TOKEN`, `SERVER_UPLOAD_ON 1` make a freshly flashed board upload
  from its first boot. They apply until the page saves its settings once (NVS `srv_url` exists), like `WIFI_SSID`.
  Bad values are ignored with a console line; too long ones stop the build. The token ends up in the firmware image.
- **Saved settings survive flashing**: `upload` writes the app, `uploadfs` the web pages; neither touches `nvs`. The
  card's **Use firmware defaults** button (`POST /api/server/defaults`) deletes only the `srv_*` keys, so the
  `secrets.h` values apply again (WiFi, baseline and the data log stay). `/api/state.server.firmware_defaults` = true
  while nothing is saved.
- **Live upload**: each round the upload task POSTs the windows the server has not accepted yet, straight from the
  30-min history, to `<url>/api/ingest.php` (≤ 100 windows per POST, ≤ 20 POSTs per round). HTTPS with the built-in
  CA list; the board must be on a WiFi network with internet.
- **When it fails**: network error or 5xx → wait 30 s, doubling up to 5 min; 413 (too big) → halve the batch and
  resend; 400/422 → drop that batch (counted as lost); 401/403/429 or a wrong URL → wait 5 min. Status, last error and
  counts show on the page (`/api/state.server`). Upload errors are not shown on the LED.
- **Raw capture upload**: after the windows of a round went through, blocks waiting on the board go to
  `<url>/api/raw.php` as binary bodies (session record + blocks of one part file, ≤ 32 kB, ≤ 8 per round), once ≥ 10
  blocks wait or the session ended. Own retry state (a server without raw.php never delays the windows); 400 drops
  the blocks, 413 halves the body (min 4 kB). Not sent by the phone relay.
- **Phone relay** (board without internet): Settings › Phone relay downloads the data log as HMAC-signed lines
  (`/api/phone-relay`), keeps them in the phone's browser storage and sends them to the server's `/api/relay.php`
  once the phone has internet. "Save file" stores them as a file instead. Format: `schema/relay-format.md`.

### Status LED (GPIO38, the DevKit's RGB LED)

A ~4 s cycle: **main colour** for 3 s, then 1-3 **ticks** for health.

| Main colour | Meaning |
|---|---|
| white, breathing | starting, no result yet |
| yellow, slow blink | no baseline |
| red, fast blink | no capacitive samples |
| green / cyan / blue / purple | clear / condensation / frost / ice |
| cyan, breathing | melting |
| orange | defrost requested |

| Ticks | Meaning |
|---|---|
| 1 green | all fine |
| 1 yellow | saved WiFi or MQTT broker missing > 1 min |
| 2 yellow | some sensor reads failing |
| 3 yellow | needs attention (output test, data log not writable, dropped windows, `SKIP_LOGIN` build) |
| 1 red | capacitive sensor gives nothing |
| 2 red | web page files missing |

Specials: lamp test R-G-B after boot, white fast blink before a restart, rainbow for Identify. Modes On / Auto-off /
Off and brightness are set on the page. A colour that never changes = `loop()` is busy or stuck.

### MQTT (optional, off by default: `MQTT_ENABLED 0` in `secrets.h`)

Topics `ice/v1/<device_id>/<type>`: `telemetry` every window, `status` every 60 s, `event` on state/defrost/fault
changes and at boot, `command_ack`, `online` (last will). Commands on `.../cmd`: `set_config`, `capture_baseline`,
`set_output`, `get_status`, `reboot`. Messages follow `schema/ice-sensing.schema.jsonc` (version 1.2.0). Up to 20
messages wait in RAM while offline.

### Outputs on the board

- **Heaters**: main PCB heater (`PIN_HEATER_MAIN`, thermostat on the main-PCB LM75A; GPIO36 → BS107 → 120 Ω from 5 V
  on the current PCB) and capacitive PCB heater (`PIN_HEATER_CAP`, thermostat on the sensor-board LM75A). Both pins
  are -1 (not defined yet): the pin is never touched, the page says "not fitted". Each: on at ≤ 5 °C, off at ≥ 8 °C,
  minimum 30 s on and 30 s off, at most 15 min on then 5 min cooldown, always off at ≥ 35 °C or when its last good
  reading is older than 5 s (`HEATER_MAIN_*` / `HEATER_CAP_*`, placeholders). Each counts its exact on-time since boot
  (`heaterApply()` adds `now - last switch` while on). Energy = on-time × `HEATER_*_POWER_W` (W while on; the build
  stops if a fitted heater has none): `/api/state` `power_w` + `energy_wh`, the page's heater energy chart (since boot,
  heater-on spans shaded), and every upload batch sends the powers so the server can do the same per range.
- **Relay** (defrost request): code exists, but this board has none (`PIN_RELAY -1`). Disabled by default even when
  fitted; the technician enables it.
- **Output test** (Diagnostics): forces either heater or the relay on/off for 10 min, RAM only (409 when the pin is
  -1). A forced-on heater still obeys the 35 °C limit and the stale-reading rule.

## 9. Safety nets

| Problem | What happens |
|---|---|
| Crash (panic) | Chip restarts by itself. |
| A task hangs (endless loop, stuck socket) | Task watchdog: `loop()` and the sensor task must each check in every 60 s, else reset. Long downloads check in per chunk. The upload task is not watched: every network call in it has a timeout (5 s connect/reply, 8 s TLS). |
| Data server down, or the board boot-loops | Upload back-off up to 5 min, kept across software resets. |
| Memory leak | Free heap below 20 kB for 60 s → planned restart. |
| Anything above | Next boot prints why: `[wdt] previous run ended: ...`, also in `/api/state.last_restart` and the MQTT boot event. |
| Temperature sensor dead | Its heater off (stale reading > 5 s); the other heater keeps running. |
| No baseline / no capacitance | State *unknown*, no defrost request, LED yellow / red. |
| Web page not uploaded | Device works, API works, LED 2 red ticks. |
| Old oversized filesystem | Erased and reformatted instead of boot-looping. |
| PSRAM enabled by mistake | Build fails (`#error` in `config.h`): GPIO36 is a PSRAM pin on this module. |

## 10. Timing cheat sheet

| What | Period | Set in |
|---|---|---|
| Sensor sample | 100 ms (10 Hz) | `SAMPLE_RATE_HZ` |
| LM75A reads | 300 ms | `TEMP_READ_INTERVAL_MS` |
| Detection window | 5 s (1-60 s) | `DEFAULT_WINDOW_S`, MQTT `set_config` |
| ESP32 chip temperature | 1 s | `CHIP_TEMP_INTERVAL_MS` |
| LED frame | 20 ms | `LED_SERVICE_MS` |
| Console saved to flash (opt-in) | 2 s | `CONSOLE_FLUSH_MS` |
| Raw capture sample (on demand) | 1 s (1/2/5/10 Hz) | web page, `RAW_DEFAULT_RATE_HZ` |
| Data log row | 60 s + every change | web page, `LOG_DEFAULT_INTERVAL_S` |
| MQTT status | 60 s | `STATUS_INTERVAL_S` |
| Data-server upload round | 30 s (10-300 s) | web page, `SERVER_INTERVAL_DEFAULT_S` |
| WiFi reconnect | 10 s × 6, then 60 s | `STA_RETRY_*` |
| Task watchdog | 60 s | `WDT_TIMEOUT_S` |

## 11. Build, flash, test

On the board, from `firmware/`:

```bash
cp include/secrets.h.example include/secrets.h   # once; set UI_PASS and AP_PASS
pio run -t upload        # firmware (use the DevKit's UART USB port, not the native USB one)
pio run -t uploadfs      # web pages (keeps the data log)
pio device monitor       # serial, 115200 baud
```

On the PC, from the repo root (Python in a venv with `requirements-dev.txt`):

```bash
firmware/hostcheck/run.sh   # compile the real main.cpp with fake hardware, replay a frost cycle, check API, MQTT, upload
python -m pytest tests      # algorithm, C++ vs Python equivalence, simulator, data log, LED, serverlink, server, ...
python -m simulator.device  # the same web page without hardware, http://localhost:8080 (--upload to really upload)
```

The native USB port is unusable on this board (GPIO19/20 are driven by the J3 buffers), so `Serial` runs on UART0.

## 12. Where to change what

| I want to change... | Edit | Also keep in step |
|---|---|---|
| a pin or I2C address | `config.h` (pin block) | README and `docs/architecture.md` tables |
| heater pins | `config.h` `PIN_HEATER_MAIN` / `PIN_HEATER_CAP` (-1 = not fitted) | README and `docs/architecture.md` tables |
| heater temperatures/times | `config.h` `HEATER_MAIN_*`, `HEATER_CAP_*`, shared `HEATER_MIN_*`/`MAX_ON`/`COOLDOWN` | — |
| detection thresholds on one device | web page, Settings | nothing (stored in NVS) |
| detection logic or default parameters | `algorithm/icedetect.py` first, then `lib/icedetect` | regenerate `algorithm/testvectors.csv`; `PARAMS[]` limits in `main.cpp` |
| window length default | `config.h` `DEFAULT_WINDOW_S` | — |
| FDC2214 registers | `config.h` FDC2214 block | — |
| the web page | `firmware/web/index.html`, then `pio run -t uploadfs` | the simulator serves the same file |
| an API field or route | `main.cpp` (`stateJson()`, `setupWeb()`) | `simulator/`, `tests/test_simulator.py`, `docs/architecture.md` |
| LED colours or meaning | `lib/statusled` | README table, page legend, `docs/manual/` |
| passwords, default WiFi, MQTT broker | `include/secrets.h` | never commit it |
| data-server address or token on one device | web page, Settings › Data server | nothing (stored in NVS) |
| data-server address or token for every board you flash | `include/secrets.h` `SERVER_URL`/`SERVER_TOKEN`/`SERVER_UPLOAD_ON` | only the default: a page save wins until *Use firmware defaults* |
| upload batch sizes, timeouts, or compile it out | `config_advanced.h` `SERVER_*`, `SERVER_UPLOAD_ENABLED` | `lib/serverlink` tests if the format changes |
| firmware version | `config.h` `FW_VERSION` | manuals' header |

## 13. Known open items

- Thickness (`mm_per_pct`) and all thresholds are placeholders until calibrated on real data.
- FDC2214 reference clock (43.4 MHz) is above the datasheet limit for single-channel mode; a candidate setting is
  in the TODO in `config.h`, waiting for the measured tank frequency.
- Resistive board: pins set (ADC GPIO3, Signals GPIO39/40/41) but not wired/tested yet; the 3.3 V supply
  (`RES_VDD_V`) and offset are unmeasured; check with known resistors once wired.
- No relay on this board; the LED colours are not tuned by eye yet; MQTT has no LED or upload-status fields.
- The data-server upload has not run on the board yet: check the `[server] upload task: N bytes stack left, heap ...`
  console line after the first upload (TLS needs ~40-50 kB of free heap). Whether upload errors should show on the
  LED is still open.
- Raw capture has not run on the board yet: boot scan time of `/raw`, the 32 kB raw upload buffer next to TLS
  without PSRAM (falls back to 16/8/4 kB), loop() timing at 10 Hz. No event markers in the capture yet.
