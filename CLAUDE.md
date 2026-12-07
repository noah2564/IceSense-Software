# ICE-SENSE notes for Claude

## Hardware (verified against MainBoard schematic, 2026-12-07)
- All GPIOs and connector pinouts are in one block in `firmware/include/config.h`. Change pins only there; README and
  `docs/architecture.md` mirror it.
- Heater = GPIO36 -> BS107 -> 120 ohm from +5 V. GPIO36 is an octal-PSRAM pin on N8R8. The PCB is already made, so PSRAM
  must stay disabled. `config.h` has an `#error` if `BOARD_HAS_PSRAM` is set.
- J3 op-amp buffers drive GPIO19/20 (native USB D-/D+), so the native USB port is unusable: `ARDUINO_USB_CDC_ON_BOOT=0`,
  flash and monitor via the DevKit's UART port.
- No I2C pull-ups on the main board, so both buses run at 100 kHz until 4.7 k pull-ups are added.
- The sensor board (FDC2214 + LM75A, on J1/Wire1) is a separate board; the user says not to dig into its internals.
- FDC2214: fREF = 40 MHz in single-channel mode is out of spec (max 35 MHz, datasheet Table 7-1). There is a TODO in
  `config.h` (candidate 0x2002 / RCOUNT 0x30D4) once the tank frequency is measured. Register values are left unchanged
  on purpose.

## Build / test
- Firmware: `~/.platformio/penv/bin/pio run` in `firmware/` (needs `include/secrets.h`).
- `firmware/hostcheck/run.sh` currently fails to compile: stubs lack WiFi/WebServer/String members main.cpp uses.
- `pytest tests`: `test_test_vectors_are_up_to_date_with_the_python_reference` fails (algorithm/testvectors.csv is
  stale). Both failures were there before 2026-12-07.
- Reference docs: TI TIDA-01465 (TIDUD79) and SNOA973 describe the same capacitive frost method (FDC2214, mesh
  electrode, grounded evaporator as the second plate).
