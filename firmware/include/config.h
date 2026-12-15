#pragma once
// ICE-SENSE compile-time configuration: the hardware and the values you tune.
//   config.h          (this file) pins, I2C addresses, heater, sampling, sensor front ends
//   config_advanced.h chip constants, register bit fields, web/WiFi/log/console/MQTT internals
// Runtime settings (window length, detection parameters, baseline, relay, WiFi, log) are stored in NVS
// and changed from the web page or by MQTT commands; the values here are only their defaults.

#define FW_VERSION      "0.11.0"

#if defined(__has_include)
  #if __has_include(<sdkconfig.h>)
    #include <sdkconfig.h>   // CONFIG_IDF_TARGET_*: lets the editor check this file on its own, too
  #endif
#endif
#if !CONFIG_IDF_TARGET_ESP32S3
  #error "ICE-SENSE firmware requires ESP32-S3"
#endif

// =====================================================================================================
// Main-board pin map (MainBoard schematic, U1 = ESP32-S3-DevKitC-1-N8R8). Change pins only here.
// Connectors (2x4 headers, MH1/MH2 = GND):
//   J1 CapSensor (sensor board: FDC2214 + LM75A): 1 GPIO5, 2 GND, 3 GPIO6, 4 +5V, 5 GND, 6 GND, 7 GPIO7, 8 GPIO4
//      Only +5V is supplied: the sensor board must regulate its own 3.3 V (FDC2214 VDD max 3.6 V).
//   J2 I2C (resistive/MCP3426 board): 1 +3V3, 2 +3V3, 3 GND, 4 GPIO1 (SCL), 5 GND, 6 GPIO2 (SDA), 7 +3V3, 8 GND
//   J3 ADC: 2 -> U4B buffer -> GPIO19, 4 -> U4A buffer -> GPIO20, 6/8 +3V3, 5/7 +5V, 1/3 GND
//   J6 screw terminal: 1 GPIO3, 2 GND, 3 Vin (board supply; U2 -> +3V3 at ~3.36 V, U3 -> +5V at ~5.2 V)
//   J7 test pad on the main PCB heater MOSFET drain.
// =====================================================================================================
#define PIN_I2C_A_SDA       2   // Wire:  U5 LM75A + J2 pin 6 (MCP3426 board)
#define PIN_I2C_A_SCL       1   // Wire:  U5 LM75A + J2 pin 4
#define PIN_I2C_B_SDA       6   // Wire1: J1 pin 3 -> sensor board (FDC2214, LM75A)
#define PIN_I2C_B_SCL       5   // Wire1: J1 pin 1
#define PIN_FDC2214_SD      4   // J1 pin 8. FDC2214 SD is active HIGH shutdown; held LOW to run
#define PIN_FDC2214_INTB    7   // J1 pin 7. Input only; STATUS is polled and INTB is disabled

// Two heaters, one per PCB, each with its own output pin and its own thermostat on that PCB's LM75A
// (values in "Temperature and heaters" below). -1 = heater not fitted: the pin is never touched, the output test
// refuses it and the data columns stay empty. Both are -1 until the heaters are wired (user, 2026-12-14).
// `-D PIN_HEATER_...=<gpio>` in build_flags also works (the host check builds with 36 and 21).
// Main PCB heater: the current main PCB has a driver on GPIO36 -> R3 -> Q1 BS107 gate (R4 pull-down keeps it off
// while the pin is not driven); the drain switches R5 = 120 ohm from +5V (~42 mA, ~0.2 W) plus LED D1 via R6 = 1k18.
// GPIO33..37 are wired to the octal PSRAM inside N8R8 modules, so a heater there only works while PSRAM stays
// disabled (no BOARD_HAS_PSRAM / no qio_opi memory type): the build stops otherwise.
#ifndef PIN_HEATER_MAIN
#define PIN_HEATER_MAIN    -1   // not defined yet; 36 = the driver on the current main PCB
#endif
#define HEATER_MAIN_ACTIVE_LEVEL HIGH
// Capacitive PCB heater (sensor board): pin and driver not defined yet.
#ifndef PIN_HEATER_CAP
#define PIN_HEATER_CAP     -1
#endif
#define HEATER_CAP_ACTIVE_LEVEL HIGH
#if defined(BOARD_HAS_PSRAM) && ((PIN_HEATER_MAIN >= 33 && PIN_HEATER_MAIN <= 37) || \
                                 (PIN_HEATER_CAP >= 33 && PIN_HEATER_CAP <= 37))
  #error "a heater pin is an octal-PSRAM pin on ESP32-S3-N8R8: disable PSRAM or move the heater"
#endif
#if PIN_HEATER_MAIN >= 0 && PIN_HEATER_MAIN == PIN_HEATER_CAP
  #error "PIN_HEATER_MAIN and PIN_HEATER_CAP must be different pins"
#endif

#define PIN_RELAY          -1   // defrost-request output: not defined yet (-1 = not fitted)
#define RELAY_ACTIVE_LEVEL HIGH

// Status LED: the DevKit's own RGB LED (WS2812-type, not routed to the main board). GPIO38 on the
// ESP32-S3-DevKitC-1 v1.1 fitted here (user, 2026-12-13); GPIO48 on a v1.0 DevKit; -1 = no LED.
// What it shows: lib/statusled and the README "Status LED" table.
#define PIN_STATUS_LED     38

// Unused pins, listed so every routed GPIO is here.
// J3 inputs: U4 (powered from +5V) drives these pins, which are also the DevKit's native USB D-/D+, so
// native USB is unusable and Serial runs on the UART port (ARDUINO_USB_CDC_ON_BOOT=0). ADC2 pins,
// unreliable while WiFi runs. Keep J3 inputs <= 3.3 V: the +5V buffer can push more into the ESP32.
#define PIN_ESP_ADC_J3_2   19   // J3 pin 2 -> U4B (pins 5/6/7) -> GPIO19 (USB D-, ADC2_CH8)
#define PIN_ESP_ADC_J3_4   20   // J3 pin 4 -> U4A (pins 3/2/1) -> GPIO20 (USB D+, ADC2_CH9)
#define PIN_SPARE_J6        3   // J6 pin 1. Strapping pin (JTAG source select); sits next to Vin

// =====================================================================================================
// I2C: two buses at 400 kHz, external pull-ups fitted on both (user, 2026-12-09).
// Addresses are fixed 7-bit values: the firmware does not scan or probe.
// =====================================================================================================
#define I2C_CLOCK_HZ              400000UL
#define I2C_TIMEOUT_MS            20

#define LM75_MAIN_ADDRESS         0x48  // Wire:  U5 LM75A on the main PCB (A2..A0 = GND)
#define MCP3426_I2C_ADDRESS       0x68  // Wire:  resistance ADC on the J2 board
#define FDC2214_I2C_ADDRESS       0x2B  // Wire1: capacitance sensor (ADDR pin high)
#define LM75_SENSOR_ADDRESS       0x48  // Wire1: LM75A on the sensor board

// =====================================================================================================
// Temperature and heaters
// =====================================================================================================
// Detection reports the main-board LM75A as temp_c ("Main PCB temperature"); the sensor-board LM75A is cap_temp_c.
#define TEMP_READ_INTERVAL_MS     300   // LM75A converts in up to 300 ms

// Each heater is a thermostat (lib/heater) on its own PCB's LM75A:
//   main PCB heater (PIN_HEATER_MAIN, data heater_on)       <- main-board LM75A (Wire, temp_c)
//   capacitive PCB heater (PIN_HEATER_CAP, cap_heater_on)   <- sensor-board LM75A (Wire1, cap_temp_c)
// TODO: placeholders, choose your own
#define HEATER_MAIN_ENABLED       1
#define HEATER_MAIN_ON_BELOW_C    5.0
#define HEATER_MAIN_OFF_ABOVE_C   8.0
#define HEATER_MAIN_HARD_MAX_C    35.0
#define HEATER_CAP_ENABLED        1
#define HEATER_CAP_ON_BELOW_C     5.0
#define HEATER_CAP_OFF_ABOVE_C    8.0
#define HEATER_CAP_HARD_MAX_C     35.0
// Power of each heater while on (W), for energy = exact on-time x power (page, data server). Set it together with
// the pin: measured (V x I) or V^2/R of the element. The build stops if a fitted heater has no power (<= 0).
#ifndef HEATER_MAIN_POWER_W
#define HEATER_MAIN_POWER_W       0.208   // current main PCB: 5 V over R5 120 ohm (LED D1, ~0.01 W, not counted)
#endif
#ifndef HEATER_CAP_POWER_W
#define HEATER_CAP_POWER_W        0.0     // not known yet
#endif
// Timing, the same for both heaters.
#define HEATER_MIN_ON_MS          30000UL
#define HEATER_MIN_OFF_MS         30000UL
#define HEATER_MAX_ON_MS          900000UL
#define HEATER_COOLDOWN_MS        300000UL
#define HEATER_SENSOR_TIMEOUT_MS  5000UL   // no good reading of its own LM75A for this long -> that heater off

// Manual output test (web page, Diagnostics tab): forces a heater or the relay on or off. RAM only, never saved:
// back to automatic after this time or at a restart. A forced-on heater still switches off at its
// HEATER_*_HARD_MAX_C and without a valid reading of its own temperature sensor.
#define MANUAL_OUTPUT_MS          600000UL

// Self-restart. loop() and the sensor task must each check in with the ESP-IDF task watchdog at least every
// WDT_TIMEOUT_S, else the chip resets (a hang without a crash; crashes restart by themselves). Keep it above the
// longest legitimate block of loop(): an MQTT connect over TLS can take ~35 s (DNS 14 s + TCP 8 s + handshake
// 8 s + CONNACK 5 s); downloads check in per chunk. The heaters run in the sensor task, so a hung sensor task
// leaves the heater pins as they were for at most this long (the reset switches them off).
// Free heap that stays below WDT_MIN_FREE_HEAP for WDT_LOW_HEAP_MS (a leak) also restarts the device.
#define WDT_TIMEOUT_S             60
#define WDT_MIN_FREE_HEAP         20000UL
#define WDT_LOW_HEAP_MS           60000UL

// =====================================================================================================
// Sampling and detection window
// =====================================================================================================
#define SAMPLE_RATE_HZ            10    // 10 Hz; MCP3426 one-shot at 14-bit is 60 SPS
// Each window = the mean of its samples: one detection result, chart point, upload row and MQTT telemetry message.
// A data-log row is one window, so its values are 5 s averages (user, 2026-12-15; was 2 s).
#ifndef DEFAULT_WINDOW_S
#define DEFAULT_WINDOW_S          5
#endif
#define MIN_WINDOW_S              1
#define MAX_WINDOW_S              60
// Raw data capture (Diagnostics > Raw data capture, schema/rawcapture-format.md): single, un-averaged samples
// recorded on demand, 1, 2, 5 or 10 per second; internals (budget, part size, upload) in config_advanced.h (RAW_*).
#define RAW_DEFAULT_RATE_HZ       1

// =====================================================================================================
// Resistive channel: MCP3426 + front end 3V3 -> 1M -> sensor node -> sensor -> GND, shared 40k/40k reference
// =====================================================================================================
#define MCP3426_CHANNEL_FRONT     0     // Assumed CH1 = IN1+ front node minus IN1- reference
#define MCP3426_CHANNEL_BACK      1     // Assumed CH2 = IN2+ back node minus IN2- reference
#define MCP3426_RESOLUTION_BITS   14    // 14-bit / 60 SPS leaves time for two-channel scans
#define MCP3426_GAIN              1     // PGA x1; raise only after measuring the real front end

#define RES_R_FIXED_OHM           1.0e6
#define RES_R_REF_TOP_OHM         40.0e3
#define RES_R_REF_BOTTOM_OHM      40.0e3
#define RES_VDD_V                 3.3   // Nominal supply; replace with measured board value
#define RES_VDIFF_OFFSET_V        0.0   // Calibrate only after bring-up with known resistors
#define RES_MIN_OHM               1.0e3
#define RES_MAX_OHM               1.0e9

// =====================================================================================================
// Capacitive channel: FDC2214 channel 0 (register values, datasheet SNOSCZ5)
// =====================================================================================================
#ifndef FDC2214_USE_EXTERNAL_CLKIN
#define FDC2214_USE_EXTERNAL_CLKIN 0     // 0 = internal oscillator (CONFIG.REF_CLK_SRC=0); 1 only with a clock on CLKIN
#endif
#define FDC2214_REFERENCE_CLOCK_HZ 43400000UL // internal oscillator, typ 43.4 MHz (35-55 MHz, datasheet 6.5)

#define FDC2214_RCOUNT_CH0         0x60AC // (24748*16+4)/43.4 MHz = 9.1 ms per conversion (~110 SPS). Must be >= 0x0100
#define FDC2214_SETTLECOUNT_CH0    0x000A // datasheet value, margin over the computed ~8
#define FDC2214_CLOCK_DIVIDERS_CH0 0x1001 // FIN_SEL=01 (differential, up to 8.75 MHz), FREF_DIVIDER=1 -> fREF=43.4 MHz
// TODO(datasheet Table 7-1): single-channel mode (autoscan off) allows fREF <= 35 MHz, so 43.4 MHz is out of
// spec; fIN must also stay < fREF/4. A plate on one IN pin against a grounded target is the "single-ended"
// configuration, for which the datasheet asks FIN_SEL=b10. Candidate once the sensor board's tank frequency
// and wiring are known: 0x2002 (FIN_SEL=b10, fREF=21.7 MHz) with RCOUNT 0x34FA (~10 ms). FIN_SEL x fREF stays
// the same, so raw codes keep their scale. FREF_DIVIDER=2 alone (0x1002) does not work: fIN = f_sensor
// (~5.9 MHz) would exceed fREF/4 = 5.4 MHz.
#define FDC2214_DRIVE_CURRENT_CH0  0x7800 // IDRIVE=01111b; confirm amplitude on a scope
#define FDC2214_MUX_CONFIG_CH0     0x020D // Autoscan off; TI's required reserved/deglitch field values
// ERROR_CONFIG (Table 7-37): WD_ERR2OUT|AH_WARN2OUT|AL_WARN2OUT (DATA_CH0 bits 13/12) and WD_ERR2INT
// (STATUS.ERR_WD). With 0x0000 the chip reports no errors at all. DRDY_2INT stays 0, so STATUS.DRDY never
// sets: the driver polls STATUS.CH0_UNREADCONV instead. INTB stays off (CONFIG.INTB_DIS).
#define FDC2214_ERROR_CONFIG       0x3820

// Tank, only for the pF values on the Raw readings tab: tank pF = 1 / ((2 pi f)^2 L), sensor pF = tank pF minus
// the fixed C. First estimates; L = 0 hides both values.
#define FDC_TANK_L_UH              18.5
#define FDC_TANK_C_PF              39.0

#include "config_advanced.h"
