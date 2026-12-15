# Outputs towards a controller

Nothing is required by Danfoss yet, so this is an **open concept**. What exists today, and what is only a proposal:

| Output | Status | Notes |
|---|---|---|
| Relay contact "defrost requested" | **implemented**, disabled by default | Closes while the detector's defrost request is latched (hysteresis on the thickness estimate). The technician enables it on the web page (or MQTT `set_output`). Open contact = no request (also when the device is unpowered or the state is unknown). |
| Status LED on the ESP32 DevKit | **implemented**, on by default | Local indication only: colour = ice state or why there is none, short ticks = device health (README "Status LED"). Can be set to Auto-off or Off on the web page. Not an output towards a controller. |
| Numeric values (state, thickness, raw values) | **implemented** | Web page, `GET /api/state`, `GET /api/history.csv`, on-device data log `GET /api/log.csv`, optional MQTT. |
| Heater / relay state and heater on-time | **implemented** (fw 0.11.0) | Each log/history row and upload: `heater_on`, `cap_heater_on`, `relay_on` (empty = pin -1, not fitted) and `heater_on_time_ms`, `cap_heater_on_time_ms` (exact on-time since boot). Energy = on-time x `HEATER_*_POWER_W`: page (since boot, chart) and data server (per range, chart); uploads carry the powers. Not in MQTT. |
| Modbus RTU | proposal only | Needs an RS-485 transceiver. Suggested input registers below. |
| 4-20 mA / 0-10 V | proposal only | Needs a DAC/PWM + driver stage. Suggest thickness 0-15 mm -> 4-20 mA. |

State codes (stable, do not renumber): 0 unknown, 1 clear, 2 condensation, 3 frost, 4 ice, 5 melting.

Proposed Modbus input registers: 0 state, 1 thickness x100 (mm), 2 defrost request, 3 capacitance change x100 (%),
4 log10 resistance x100, 5 main PCB temperature x10 (degC, signed; not used for detection), 6 health flags, 7 window counter.

## Sensor values currently reported
Telemetry has `cap-1`, `res-1` (the multi-range resistive board; `res-2` is gone since firmware 0.11.0) and
`temp-coil`. `cap-1.delta_pct` is the percent change of total LC tank capacitance inferred without absolute L or
reference-clock values:

$$\Delta C_{pct}=\left[\left(\frac{code_{base}}{code_{window}}\right)^2-1\right]100$$

`res-1` reports `voltage_v` (ADC, last sample of the window), `pullup_ohm` (10k / 100k / 1M chosen by the last reading:
the one closest to 1.65 V), `resistance_ohm` (geometric mean of the window's samples) and `log10_resistance` (= the detector's
`res_log10`). The measurable span is ~150 ohm to ~12 MOhm. `open_circuit` (most samples at or above ~12 MOhm) is
normal and means dry, not a health fault. `short_circuit` (key kept for compatibility) means 0 V on every range: a
sensor below ~150 ohm OR no signal from the board (no +3V3, MCP6002 unpowered, Out not on the ADC pin), which the
firmware cannot tell apart; the page says "0 V on every range", not "short circuit". It, a reading without a usable
value, or pins not configured (`PIN_RES_* = -1`) degrade health. Diagnostics "Hold one pull-up on" helps find which.

The divider uses a nominal 3.3 V supply that must be measured and set as `RES_VDD_V`. Bring-up: check known
resistors (1k, 47k, 470k, 4.7M) in place of the sensor and set `RES_OFFSET_V`.

Thickness is **uncalibrated** until `mm_per_pct` has been fitted against reference measurements (`lab/replay.py --reference-col`).
Do not wire the relay into a real defrost control before the thresholds have been verified on the real evaporator.
