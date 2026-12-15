# ICE-SENSE, edge-first iteration

ESP32 detects ice on an evaporator by itself (capacitive + resistive; temperature is only reported), shows it on its own web page for the
service technician, and can drive a defrost-request relay. A laptop is only needed for research (log, replay, tune).
Branch `edge-first`; `main` holds the first ESP32 + server iteration.

## Try it without hardware
```bash
pip install -r requirements-dev.txt
python -m simulator.device --speed 20            # open http://localhost:8080
python -m pytest tests                           # algorithm, C++ equivalence, simulator API, lab tools, firmware sync
firmware/hostcheck/run.sh                        # compiles the REAL firmware on the PC against stubs, checks behaviour + schema
```
## On the board
```bash
cd firmware && cp include/secrets.h.example include/secrets.h   # set UI password!
pio run -t upload && pio run -t uploadfs                         # firmware, then web page
```
Join WiFi `icesense-xxxx` (password in `secrets.h`), open http://192.168.4.1/ (user `service`). Clean and dry sensor -> "Capture baseline".
One-page manuals: [technician](docs/manual/technician.pdf) (on site, passwords left blank to write in) and
[lab / project team](docs/manual/lab.pdf); sources are the `.html` files next to them, `docs/manual/build.sh` prints them.
How the firmware works inside (file map, flowcharts, timing, where to change what): [docs/firmware.md](docs/firmware.md).
Use the DevKit's **UART** USB port. The firmware uses its own partition table (`partitions_icesense.csv`: one 3 MB app
slot, ~4.6 MB LittleFS for the data log, 256 KB LittleFS for the web page), so after switching to it run both
commands once.

### Web page
Three tabs. **Overview**: ice state, thickness, defrost request, live values, charts, and Commissioning (capture
baseline, enable the relay); a banner asks for a baseline while none is captured. **Diagnostics**: raw sensor readings
(polled only while open), Output test, serial console. **Settings**: Network, data log, detection parameters, Device
(versions, status LED, restart). The header line shows uptime, device clock and SoC (ESP32-S3) temperature.

Output test switches the two heaters (main PCB, capacitive PCB) and the relay to Auto / On / Off by hand to check the
wiring; outputs whose pin is still `-1` are greyed out ("not fitted"). It is not saved: each output goes back
to automatic after 10 minutes (`MANUAL_OUTPUT_MS` in `config.h`) or at a restart. A forced-on heater still switches off
at its `HEATER_*_HARD_MAX_C` and without a valid reading from its own temperature sensor.

### Heaters
Two heaters, one output pin each, each with its own thermostat on its own LM75A (`config.h`):

| Heater | Pin | Thermostat sensor | Settings |
|---|---|---|---|
| Main PCB heater | `PIN_HEATER_MAIN` | main-board LM75A (Wire, "Main PCB temperature") | `HEATER_MAIN_*` |
| Capacitive PCB heater | `PIN_HEATER_CAP` | sensor-board LM75A (Wire1, "Capacitive temperature") | `HEATER_CAP_*` |

The heaters are on GPIO17 (main) and GPIO18 (capacitive), DevKit left header (the main PCB has no heater driver).
They are **active low**: pin HIGH = off, LOW = on (`HEATER_*_ACTIVE_LEVEL`). The firmware writes HIGH before making the
pin an output, but the pin floats from reset until setup() runs, so each driver needs a pull-up to stay off then.
**For now both heaters are held off** (`HEATER_FORCE_OFF 1` in `config.h`: pins HIGH, output test "on" refused);
set it to 0 to let the thermostats run. A pin set to `-1` (now: `PIN_RELAY`) is never touched: the page shows "not fitted", the data columns stay empty.

Each heater counts its exact on-time since boot (milliseconds, added up where the pin is switched, not sampled per log
row). Every data-log / history row and every upload carries `heater_on_time_ms` and `cap_heater_on_time_ms`, so the
difference between any two rows of one boot is the on-time between them, whatever the log interval.

**Energy** = on-time x heater power. Each heater's power while on is `HEATER_MAIN_POWER_W` / `HEATER_CAP_POWER_W` in
`config.h` (both 48 W = about 24 V x 2 A, user's estimate, not measured). Set it together with the
pin: the build stops if a fitted heater has no power. The device page shows the energy since boot per heater and in
total (Overview, Output test) and a **heater energy** chart: the total since boot as a line, with the spans where each
heater was on shaded behind it (span edges from the on-time counters, so exact). Each upload carries the powers
(`heater_power_w`, `cap_heater_power_w`); the data server stores them with every reading and shows the energy used in
the chosen range as a tile, a cumulative chart with the heater-on spans, and a total per heater.

### Status LED
The RGB LED on the ESP32 DevKit (GPIO38 on the DevKitC-1 v1.1) shows the device status without a phone. It repeats a
cycle of about 4 s: the **main colour** for 3 s (what the device reports), a short dark gap, then 1-3 short **ticks**
(is the device itself OK). The Overview tab shows what it is showing right now, in words, with this legend.

| Main colour | Meaning |
|---|---|
| White, breathing | Starting: no result yet (a few seconds after power-on or a baseline capture) |
| Yellow, slow blink | No baseline: detection off. Capture one with the sensor clean and dry |
| Red, fast blink | Cannot measure: no capacitive samples (sensor board, J1) |
| Green / cyan / blue / purple | Clear / condensation / frost / ice |
| Cyan, breathing | Melting |
| Orange | Defrost requested (the relay closes if enabled) |

| Ticks | Meaning |
|---|---|
| 1 green | All fine |
| 1 yellow | Network: saved WiFi not joined for 1 min, or MQTT broker unreachable |
| 2 yellow | Sensor reads failing: resistive channel, a temperature chip, or some capacitive reads |
| 3 yellow | Needs attention: output test running, data log not writable, windows dropped, or a `SKIP_LOGIN` build |
| 1 red | Capacitive sensor: no samples (with the red main colour) |
| 2 red | Web page files missing: run `pio run -t uploadfs` |

Several codes take turns, one per cycle, red first. Special: dim white = firmware starting; red, green, blue = lamp test
right after start (proves the pin and all three colours); white fast blink = restart in a moment; rainbow = Identify;
a colour that never changes and no ticks = firmware busy (a long download) or stuck.
Settings > Device: **On** (default), **Auto-off** (on for 10 min after power-on or Identify, then dark unless there is
no baseline or a red code), **Off** (only the power-on sequence and ~15 s, and 10 min after Identify); brightness
**Low** / **High**; **Identify** (rainbow for 10 s, to find one unit among several). Stored in NVS. Colours and timing:
`lib/statusled`; levels and times: `LED_*` in `config_advanced.h`.

### Data log on the device
The device logs to its own flash partition (LittleFS, label `logfs`) and keeps the log across power cycles: one CSV record per interval plus one
at every state or defrost change; the first record after power-up is marked `boot`. Interval (2-3600 s, default
60 s), retention (1-8784 h, default 7 days) and on/off are set on the web page (Settings, "Data log on the device") and stored
in NVS. At 60 s the ~4.6 MB partition holds about 5 weeks. Retention counts logged time: without a battery-backed
clock, power-off time is not counted. Wall-clock time comes from NTP when the device is on a WiFi network, otherwise
from the technician's browser when the page is opened; records without a set clock have an empty `time_utc` but
always carry `boot` and `uptime_s`. `pio run -t uploadfs` only rewrites the web partition and keeps the log; flashing a different partition table
can erase it.

### Serial console on the web page
Card "Serial console" (Diagnostics tab) shows everything the device prints on its serial port since it started (boot line,
one "ok"/"failed" line per sensor, `[E][Wire...]` core errors, WiFi), so a missing sensor is visible without a USB cable. The device
keeps the last 32 kB in RAM; that RAM survives a crash or software restart (not a power cycle), so the page still
shows the last lines before it, under a `---- restart (panic) ----` line. Not shown: the ROM boot text and the
crash backtrace itself (the chip prints those straight to the UART). Opt-in "Save to flash" writes each boot's output
to `/console/<boot>.txt` on the log partition (every 2 s, up to 256 kB per boot, last 4 boots kept, downloadable
from the card); it is off by default because it writes to flash continuously.

### Joining the factory WiFi
The device always keeps its own access point `icesense-xxxx` (http://192.168.4.1). On the web page, card "Network" (Settings tab),
it can also join another WiFi ("Search networks", pick one, password, "Save & connect"). It is then reachable on that
network at **http://icesense.local**, at **http://icesense-xxxx.local** (its access-point name, unique per device)
and at its IP address (all shown on the page and on the serial port). The first name can be changed there; give
each device its own when several share a network. `icesense-xxxx.local` points to the factory-network IP while
joined (ESP-IDF announces such an extra name with one address for both networks), else to 192.168.4.1. mDNS (`.local`)
works on Windows 10+, macOS, iOS and Linux; some Android browsers and networks with client isolation do not resolve
it, so the IP address is the fallback. Credentials are stored in NVS (`secrets.h` `WIFI_SSID`/`WIFI_PASS` are only
the default until the page saves a network) and never sent back to a browser. While joining, the access point moves
to the factory network's channel, so a phone on `icesense-xxxx` may drop for a few seconds. The serial port prints
the WiFi setup at boot and after every change (access point, joined network with IP, `.local` name, why a connection
failed: "network not found" / "wrong password?").

## Main board
Firmware targets the ESP32-S3-DevKitC-1-N8R8. All pins live in one block in
[firmware/include/config.h](firmware/include/config.h), checked against the MainBoard schematic (connector pinouts
are listed there; rarely changed internals are in `config_advanced.h`). Flash and monitor through the DevKit's **UART** USB port: the native "USB" port shares
GPIO19/20 with the J3 op-amp buffers, so `ARDUINO_USB_CDC_ON_BOOT=0`.

Bus A (`Wire`) connects the main-board LM75A at `0x48` (address fixed in `config.h`, no scan; J2, the old
MCP3426 resistive board, is no longer used). Bus B (`Wire1`) goes via J1 to the sensor board: FDC2214 at `0x2B` and an LM75A at
`0x48`. Both buses run at 400 kHz with external I2C pull-ups. FDC2214 SD is active HIGH, so GPIO4 is driven
LOW and allowed to settle for at least 2 ms before access. STATUS is polled (a sample is ready when CH0_UNREADCONV is set) and INTB is disabled.

| Signal | GPIO | Connector / use |
|---|---:|---|
| Wire SDA / SCL | 2 / 1 | U5 LM75A, J2 pins 6 / 4 (unused) |
| Resistive board Out / Signal 1, 2, 3 | 3 / 39, 40, 41 | `PIN_RES_ADC` (J6 pin 1, ADC1_CH2) / `PIN_RES_SIGNAL_10K`, `_100K`, `_1M` (DevKit right header, LOW = pull-up on) |
| Wire1 SDA / SCL | 6 / 5 | J1 pins 3 / 1 (sensor board: FDC2214 + LM75A) |
| FDC2214 SD / INTB | 4 / 7 | J1 pins 8 / 7; shutdown output / unused status input |
| Main PCB heater | 17 | `PIN_HEATER_MAIN`, DevKit left header, active low (HIGH = off; driver needs a pull-up) |
| Capacitive PCB heater | 18 | `PIN_HEATER_CAP`, DevKit left header, active low (HIGH = off; driver needs a pull-up) |
| Relay | -1 | `PIN_RELAY` (defrost request), not fitted |
| J3 ADC pins 2 / 4 | 19 / 20 | Via U4 buffers; unused (USB D-/D+, ADC2) |
| Spare J6 pin 1 | 3 | Unused (J6 pin 3 is the Vin supply input) |
| Status LED | 38 | The DevKit's own RGB LED (WS2812-type, DevKitC-1 v1.1; 48 on v1.0); not routed to the main board |

GPIO33-37 are the octal-PSRAM pins of N8R8 modules: an output there only works with PSRAM disabled, and `config.h`
fails the build if a heater pin is one of them while `BOARD_HAS_PSRAM` is set. Check the module with
`esptool.py --chip esp32s3 flash_id` ("Embedded PSRAM 8MB" = R8). See [docs/architecture.md](docs/architecture.md)
for open hardware items.

The FDC2214 returns LC-tank frequency code, not capacitance. The existing code-delta feature is retained unchanged;
`deposit_pct`, `ice_pct`, and `mm_per_pct` must be recalibrated using real sensor data.

Resistance comes from the multi-range resistive board (`lib/resrange`): the sensor sits between Sens and GND, and
one of three pull-ups (10k / 100k / 1M) ties Sens to +3.3 V. The pull-ups are BS250 P-MOSFETs driven by LM339s, so
a Signal pin LOW switches that pull-up ON. An MCP6002 follower drives Sens into an ESP32 ADC pin, and
`R = Rpullup * V / (3.3 V - V)`. Every reading first scans all three pull-ups (one value each, kept for the chart).
It then picks the one whose voltage is closest to 1.65 V (best resolution; the choice changes at 31.6 k and 316 k)
and averages `RES_FINAL_READS` more reads on it: that is the value used. To spare the plating (DC corrodes it in a
moist environment) the sensor is powered only during this: one reading every 2 s (`RES_MEASURE_INTERVAL_MS`),
~85-115 ms on, all pull-ups off in between. The window value is the mean of log10 R. The page's resistance chart
shows the chosen value as a grey band with the three range lines over it. The
range is about 150 ohm to 12 MOhm (the ESP32 ADC saturates near 3.1 V). Above that is "open" (dry, not a fault).
The four pins are placeholders (-1) until the wiring is decided; until then resistance reports "not configured".

Open hardware items: wire the heater drivers to GPIO17/18 with a pull-up (active low) and measure their power; keep J3 inputs below 3.3 V (U4 runs from +5 V); wire the resistive board and set
its pins, then check it with known resistors (1k, 47k, 470k, 4.7M); measure the FDC tank frequency and fix the out-of-spec 43.4 MHz single-channel
reference clock (see the TODO in `config.h`). Do not infer these from placeholders.

## Data server
`server/` is a PHP + SQLite web app for any PHP host: boards upload every detection window with a per-board API token;
signed-in users see charts per device, export CSV and import relay files; admins manage devices, users and tokens.
Boards without internet can send their data log through a phone (phone relay) or a saved file. Deploy guide, device API
and troubleshooting: [`server/README.md`](server/README.md). Contract: `schema/upload.schema.json`,
`schema/relay-format.md`. Board side (firmware 0.10.0, `firmware/lib/serverlink/`): Settings › **Data server** on the
board's page (server address, API token, interval, Test) and Settings › **Phone relay** (Send via this phone, Save file).
Defaults for freshly flashed boards: `SERVER_URL`, `SERVER_TOKEN`, `SERVER_UPLOAD_ON` in `secrets.h`. Settings saved on
the page win and survive flashing; the card's **Use firmware defaults** button goes back to the `secrets.h` values.
```bash
python server/tools/send_sample.py --url https://<host>/icesense --token AT-...   # fake board, tests a deployed server
python -m pytest tests/test_server.py                                            # end-to-end against php -S (needs php)
python -m simulator.device --upload --server-url http://127.0.0.1:8080 --token AT-...  # simulated board that really uploads
```

## Research phase
`docker compose -f lab/docker-compose.yml up -d`, set `MQTT_ENABLED 1`, then `python lab/logger.py`, later `python lab/replay.py data/windows.csv`.

Raw captures (single samples, `schema/rawcapture-format.md`) replay with other windows, aggregations and parameters:
```bash
python lab/rawcapture.py capture.bin -o samples.csv                          # decode to CSV (--info: summary)
python lab/replay_raw.py capture.bin --window 10 --agg median --set confirm_windows=3 -o timeline.csv
python lab/replay_raw.py capture.bin --sweep window=1,2,5 --sweep confirm_windows=1,3,5
```

Docs: `docs/firmware.md` (firmware overview), `docs/architecture.md`, `docs/outputs.md`. Status: thresholds are placeholders, thickness uncalibrated, not yet run on hardware.
