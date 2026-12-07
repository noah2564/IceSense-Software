# ICE-SENSE, edge-first iteration

ESP32 detects ice on an evaporator by itself (capacitive + resistive + coil temperature), shows it on its own web page for the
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

## Main board
Firmware targets the ESP32-S3-DevKitC-1-N8R8. All pins live in one block in
[firmware/include/config.h](firmware/include/config.h), checked against the MainBoard schematic (connector pinouts
are listed there). Flash and monitor through the DevKit's **UART** USB port: the native "USB" port shares
GPIO19/20 with the J3 op-amp buffers, so `ARDUINO_USB_CDC_ON_BOOT=0`.

Bus A (`Wire`) connects the main-board LM75B at `0x48` and, via J2, the MCP3426 resistive ADC (expected `0x68`,
scanned at boot). Bus B (`Wire1`) goes via J1 to the sensor board: FDC2214 at `0x2A`/`0x2B` (probed) and an LM75A at
`0x48`. Both buses run at 100 kHz because no I2C pull-ups are fitted. FDC2214 SD is active HIGH, so GPIO4 is driven
LOW and allowed to settle for at least 2 ms before access. STATUS is polled and INTB is disabled.

| Signal | GPIO | Connector / use |
|---|---:|---|
| Wire SDA / SCL | 2 / 1 | U5 LM75B, J2 pins 6 / 4 (MCP3426 board) |
| Wire1 SDA / SCL | 6 / 5 | J1 pins 3 / 1 (sensor board: FDC2214 + LM75A) |
| FDC2214 SD / INTB | 4 / 7 | J1 pins 8 / 7; shutdown output / unused status input |
| Heater | 36 | Active-HIGH BS107 gate; switches R5 = 120 ohm from +5 V (~42 mA) plus LED D1 |
| J3 ADC pins 2 / 4 | 19 / 20 | Via U4 buffers; unused (USB D-/D+, ADC2) |
| Spare J6 pin 1 | 3 | Unused (J6 pin 3 is the Vin supply input) |

GPIO36 is one of the octal-PSRAM pins (GPIO33-37) of N8R8 modules. The PCB is already made, so the heater stays there
and PSRAM must stay disabled; `config.h` fails the build if `BOARD_HAS_PSRAM` is set. Check the module with
`esptool.py --chip esp32s3 flash_id` ("Embedded PSRAM 8MB" = R8). See [docs/architecture.md](docs/architecture.md)
for open hardware items.

The FDC2214 returns LC-tank frequency code, not capacitance. The existing code-delta feature is retained unchanged;
`deposit_pct`, `ice_pct`, and `mm_per_pct` must be recalibrated using real sensor data. The MCP3426 voltage is reported,
but resistance and `res_log10` remain unavailable on-device until the resistive front-end circuit is identified.

Open hardware items: add 4.7 kOhm I2C pull-ups (then 400 kHz is possible); check that Q1 turns fully on with a 3.3 V gate
(BS107 threshold is up to 3 V); keep J3 inputs below 3.3 V (U4 runs from +5 V); identify the resistive
excitation/reference/input channel; measure the FDC tank frequency and fix the out-of-spec 40 MHz single-channel
reference clock (see the TODO in `config.h`); confirm the MCP3426 address. Do not infer these from placeholders.

## Research phase
`docker compose -f lab/docker-compose.yml up -d`, set `MQTT_ENABLED 1`, then `python lab/logger.py`, later `python lab/replay.py data/windows.csv`.

Docs: `docs/architecture.md`, `docs/outputs.md`. Status: thresholds are placeholders, thickness uncalibrated, not yet run on hardware.
