#pragma once
// Compile-time constants. Everything runtime-changeable (window length, detection parameters,
// baseline, relay enable) lives in the persisted settings in main.cpp and is changed from the web
// page or by MQTT commands.

#define FW_VERSION      "0.5.0"
#define SCHEMA_VERSION  "1.0.0"
#define MQTT_TOPIC_PREFIX "ice/v1"

// ---- Main-board pin map (MainBoard schematic, ESP32-S3-DevKitC-1-N8R8 = U1)
// Every GPIO the main board routes is listed here; change pins only in this block.
// Connector pinouts as drawn on the schematic (2x4 headers, MH1/MH2 = GND):
//   J1 CapSensor (sensor board: FDC2214 + LM75A): 1 GPIO5, 2 GND, 3 GPIO6, 4 +5V, 5 GND, 6 GND, 7 GPIO7, 8 GPIO4
//      Only +5V is supplied: the sensor board must regulate its own 3.3 V (FDC2214 VDD max 3.6 V).
//   J2 I2C (resistive/MCP3426 board):  1 +3V3, 2 +3V3, 3 GND, 4 GPIO1 (SCL), 5 GND, 6 GPIO2 (SDA), 7 +3V3, 8 GND
//   J3 ADC: 2 -> U4B buffer -> GPIO19, 4 -> U4A buffer -> GPIO20, 6/8 +3V3, 5/7 +5V, 1/3 GND
//   J6 screw terminal: 1 GPIO3, 2 GND, 3 Vin (board supply; U2 -> +3V3 at ~3.36 V, U3 -> +5V at ~5.2 V)
//   J7 test pad on the heater MOSFET drain. U5 LM75B (A2..A0 = GND -> 0x48) is on Wire.
//   No I2C pull-up resistors exist on the main board or the DevKit (see I2C_CLOCK_HZ).
#if defined(__has_include)
  #if __has_include(<sdkconfig.h>)
    #include <sdkconfig.h>   // CONFIG_IDF_TARGET_*: lets the editor check this file on its own, too
  #endif
#endif
#if !CONFIG_IDF_TARGET_ESP32S3
  #error "ICE-SENSE firmware requires ESP32-S3"
#endif
#define PIN_I2C_A_SDA       2   // Wire:  U5 LM75B + J2 pin 6 (MCP3426 board)
#define PIN_I2C_A_SCL       1   // Wire:  U5 LM75B + J2 pin 4
#define PIN_I2C_B_SDA       6   // Wire1: J1 pin 3 -> sensor board (FDC2214, LM75A)
#define PIN_I2C_B_SCL       5   // Wire1: J1 pin 1
#define PIN_FDC2214_SD      4   // J1 pin 8. FDC2214 SD is active HIGH shutdown; hold LOW to run
#define PIN_FDC2214_INTB    7   // J1 pin 7. Input only; STATUS is polled and INTB is disabled
// J3 analog inputs, unused. U4 (powered from +5V) actively drives these pins, which are also the
// DevKit's native USB D-/D+: native USB is unusable on this board, so Serial runs on the UART port
// (ARDUINO_USB_CDC_ON_BOOT=0 in platformio.ini). They are ADC2 pins, unreliable while WiFi runs.
// Keep J3 inputs <= 3.3 V: a +5V-powered buffer can push more than 3.3 V into the ESP32.
#define PIN_ESP_ADC_J3_2   19   // J3 pin 2 -> U4B (pins 5/6/7) -> GPIO19 (USB D-, ADC2_CH8)
#define PIN_ESP_ADC_J3_4   20   // J3 pin 4 -> U4A (pins 3/2/1) -> GPIO20 (USB D+, ADC2_CH9)
#define PIN_SPARE_J6        3   // J6 pin 1, unused. Strapping pin (JTAG source select); sits next to Vin
// Heater: GPIO36 -> R3 -> Q1 BS107 gate (R4 pull-down); drain switches R5 = 120 ohm from +5V
// (~42 mA, ~0.2 W) plus indicator LED D1 via R6 = 1k18.
// WARNING: on N8R8 modules GPIO33..37 are wired inside the module to the octal PSRAM. The PCB is
// already made, so the heater stays on GPIO36; this only works while PSRAM stays disabled (no
// BOARD_HAS_PSRAM / no qio_opi memory type). The guard below breaks the build if that changes.
#define PIN_HEATER         36   // active HIGH; R4 gate pull-down keeps it off at boot
#define HEATER_ACTIVE_LEVEL HIGH
#define PIN_RELAY          -1   // no defrost-request output on this board
#define RELAY_ACTIVE_LEVEL HIGH
#if defined(BOARD_HAS_PSRAM) && (PIN_HEATER >= 33) && (PIN_HEATER <= 37)
  #error "PIN_HEATER is an octal-PSRAM pin on ESP32-S3-N8R8: disable PSRAM or move the heater"
#endif

// ---- I2C buses and device addresses
// 100 kHz because no external pull-ups are fitted and the ESP32 internal ones (~45 kOhm) are far too
// weak for 400 kHz. Add 4.7 kOhm pull-ups to 3.3 V on both buses before raising this again.
#define I2C_CLOCK_HZ              400000UL
#define I2C_TIMEOUT_MS            20


#define LM75B_I2C_ADDRESS         0x48  // main-board LM75 on Wire
#define LM75_SENSOR_ADDRESS       0x48  // sensor-board LM75A on Wire1

#define TEMP_SOURCE_DETECTOR      0     // 0 = main board (Wire), 1 = sensor board (Wire1)
#define TEMP_SOURCE_HEATER        0
#define TEMP_READ_INTERVAL_MS     300   // LM75A converts in up to 300 ms

// TODO: placeholders, choose your own
#define HEATER_ENABLED            1
#define HEATER_ON_BELOW_C         5.0
#define HEATER_OFF_ABOVE_C        8.0
#define HEATER_HARD_MAX_C         35.0
#define HEATER_MIN_ON_MS          30000UL
#define HEATER_MIN_OFF_MS         30000UL
#define HEATER_MAX_ON_MS          900000UL
#define HEATER_COOLDOWN_MS        300000UL
#define HEATER_SENSOR_TIMEOUT_MS  5000UL


#define MCP3426_I2C_ADDRESS       0x68  // A0 variant is expected; verify with the boot I2C scan
#define FDC2214_I2C_ADDRESS       0x2B  // ADDR pin high on the sensor board

// ---- MCP3426 conversion settings
#define MCP3426_CHANNEL_FRONT     0     // Assumed CH1 = IN1+ front node minus IN1- reference
#define MCP3426_CHANNEL_BACK      1     // Assumed CH2 = IN2+ back node minus IN2- reference
#define MCP3426_RESOLUTION_BITS   14    // 14-bit / 60 SPS leaves time for two-channel scans
#define MCP3426_GAIN              1     // PGA x1; raise only after measuring the real front end
#define MCP3426_CONTINUOUS        0     // One-shot conversion
#define MCP3426_CONVERSION_TIMEOUT_MS 25 // 14-bit conversion is about 16.7 ms
#define MCP3426_REFERENCE_V       2.048 // Internal reference, volts

// ---- Resistive front end: 3V3 -> 1M -> sensor node -> sensor -> GND; shared 40k/40k reference
#define RES_R_FIXED_OHM           1.0e6
#define RES_R_REF_TOP_OHM         40.0e3
#define RES_R_REF_BOTTOM_OHM      40.0e3
#define MCP3426_ZIN_DIFF_OHM_X1   2.25e6 // Differential input impedance at PGA x1; model divides by gain
#define MCP3426_ZIN_CM_OHM       25.0e6 // Common-mode impedance from each ADC input to ground
#define RES_VDD_V                 3.3   // Nominal supply; replace with measured board value
#define RES_VDIFF_OFFSET_V        0.0   // Calibrate only after bring-up with known resistors
#define RES_MIN_OHM               1.0e3
#define RES_MAX_OHM               1.0e9

// ---- FDC2214 channel-0 setup
#define FDC2214_POWERUP_DELAY_MS  2     // TI requires >=2 ms after SD goes LOW
#define FDC2214_RESET_DELAY_MS    2     // Bound/reset settling wait
#define FDC2214_CONVERSION_TIMEOUT_MS 20 // Bound sensor task latency so two 14-bit ADC reads fit under 100 ms
#define FDC2214_REFERENCE_CLOCK_HZ 43400000UL // internal oscillator, typ 43.4 MHz (35-55 MHz, datasheet 6.5)
#define FDC2214_DEBUG              0     // Set to 1 to log code, inferred frequency and tank capacitance
/*
#ifndef FDC2214_USE_EXTERNAL_CLKIN
#define FDC2214_USE_EXTERNAL_CLKIN 0 // 0 selects the internal oscillator; set 1 only when CLKIN is provided
#endif
*/
#define FDC2214_USE_EXTERNAL_CLKIN 0 // 0 = internal oscillator (CONFIG.REF_CLK_SRC=0); 1 only with a clock on CLKIN
#define FDC2214_CONFIG_ACTIVE_CHAN_CH0       (0u << 14)
#define FDC2214_CONFIG_SLEEP_MODE_EN          (0u << 13)
#define FDC2214_CONFIG_RESERVED_BIT12         (1u << 12)
#define FDC2214_CONFIG_SENSOR_ACTIVATE_SEL    (0u << 11)
#define FDC2214_CONFIG_RESERVED_BIT10         (1u << 10)
#define FDC2214_CONFIG_REF_CLK_SRC            ((unsigned)(FDC2214_USE_EXTERNAL_CLKIN) << 9)
#define FDC2214_CONFIG_RESERVED_BIT8          (0u << 8)
#define FDC2214_CONFIG_INTB_DIS               (1u << 7)
#define FDC2214_CONFIG_HIGH_CURRENT_DRV       (0u << 6)
#define FDC2214_CONFIG_RESERVED_LOW           0x0001u
#define FDC2214_CONFIG_CH0                    (FDC2214_CONFIG_ACTIVE_CHAN_CH0 | FDC2214_CONFIG_SLEEP_MODE_EN | \
                                               FDC2214_CONFIG_RESERVED_BIT12 | FDC2214_CONFIG_SENSOR_ACTIVATE_SEL | \
                                               FDC2214_CONFIG_RESERVED_BIT10 | FDC2214_CONFIG_REF_CLK_SRC | \
                                               FDC2214_CONFIG_RESERVED_BIT8 | FDC2214_CONFIG_INTB_DIS | \
                                               FDC2214_CONFIG_HIGH_CURRENT_DRV | FDC2214_CONFIG_RESERVED_LOW)
/*
#define FDC2214_RCOUNT_CH0        0x0000 // TODO: calculate from actual tank and sample-rate requirements
#define FDC2214_SETTLECOUNT_CH0   0x0000 // TODO: determine from actual tank settling time
#define FDC2214_CLOCK_DIVIDERS_CH0 0x0000 // TODO: select FIN/FREF dividers from tank frequency
#define FDC2214_DRIVE_CURRENT_CH0 0x0000 // TODO: set after measuring sensor oscillation amplitude
#define FDC2214_TANK_SETTINGS_VALID 0    // Set to 1 only after all four values above are measured/validated
#define FDC2214_MUX_CONFIG_CH0    0x020D // Autoscan off; retain TI's required reserved/deglitch field values
// ERROR_CONFIG (datasheet Table 7-37): WD_ERR2OUT|AH_WARN2OUT|AL_WARN2OUT (DATA_CH0 bits 13/12) and WD_ERR2INT
// (STATUS.ERR_WD). With 0x0000 the chip reports no errors at all. DRDY_2INT stays 0, so STATUS.DRDY never
// sets: the driver polls STATUS.CH0_UNREADCONV instead. INTB stays off (CONFIG.INTB_DIS).
#define FDC2214_ERROR_CONFIG      0x3820
#define FDC_TANK_L_UH             0.0   // TODO: populate with measured tank inductance to enable capacitance conversion
#define FDC_TANK_C_PF             0.0   // TODO: populate parasitic/tank capacitance to enable capacitance conversion
*/
#define FDC2214_RCOUNT_CH0        0x60AC // (24748*16+4)/43.4 MHz = 9.1 ms per conversion (~110 SPS). Must be >= 0x0100
#define FDC2214_SETTLECOUNT_CH0   0x000A // datasheet value, margin over the computed ~8
#define FDC2214_CLOCK_DIVIDERS_CH0 0x1001 // FIN_SEL=01 (differential, up to 8.75 MHz), FREF_DIVIDER=1 -> fREF=43.4 MHz
// TODO(datasheet SNOSCZ5 Table 7-1): single-channel mode (autoscan off) allows fREF <= 35 MHz, so
// 43.4 MHz is out of spec; fIN must also stay < fREF/4. A plate on one IN pin against a grounded target
// is the "single-ended" configuration, for which the datasheet asks FIN_SEL=b10. Candidate once the
// sensor board's tank frequency and wiring are known: 0x2002 (FIN_SEL=b10, fREF=21.7 MHz) with RCOUNT
// 0x34FA (~10 ms). FIN_SEL x fREF stays the same, so raw codes keep their scale. FREF_DIVIDER=2 alone
// (0x1002) does not work: fIN = f_sensor (~5.9 MHz) would exceed fREF/4 = 5.4 MHz.
#define FDC2214_DRIVE_CURRENT_CH0 0x7800 // IDRIVE=01111b; confirm amplitude on a scope
#define FDC2214_TANK_SETTINGS_VALID 1
#define FDC2214_MUX_CONFIG_CH0    0x020D // Autoscan off; TI's required reserved/deglitch field values
// ERROR_CONFIG (datasheet Table 7-37): WD_ERR2OUT|AH_WARN2OUT|AL_WARN2OUT (DATA_CH0 bits 13/12) and WD_ERR2INT
// (STATUS.ERR_WD). With 0x0000 the chip reports no errors at all. DRDY_2INT stays 0, so STATUS.DRDY never
// sets: the driver polls STATUS.CH0_UNREADCONV instead. INTB stays off (CONFIG.INTB_DIS).
#define FDC2214_ERROR_CONFIG      0x3820
#define FDC_TANK_L_UH             18.5
#define FDC_TANK_C_PF             39.0


// ---- Sampling and detection window
#define SAMPLE_RATE_HZ              10    // 10 Hz; MCP3426 one-shot at 14-bit is 60 SPS
#define DEFAULT_WINDOW_S            2     // one detection result (and one MQTT telemetry message) per window
#define MIN_WINDOW_S                1
#define MAX_WINDOW_S                60
#define STATUS_INTERVAL_S           60
#define CHIP_TEMP_INTERVAL_MS       1000UL   // ESP32 on-die temperature sensor read interval (shown as internal_temp_c)

// ---- serial console on the web page (/api/console)
#define CONSOLE_RING_BYTES          32768   // RAM copy of the serial output (power of two); survives software resets
#define CONSOLE_CHUNK               3072    // bytes per /api/console reply
#define CONSOLE_DIR                 "/console"   // opt-in saved output on the log partition, one file per boot
#define CONSOLE_FILE_MAX            (256UL * 1024UL)
#define CONSOLE_KEEP_FILES          4       // newest boots kept
#define CONSOLE_FLUSH_MS            2000UL  // how often new output is appended to the file
#define ROLL_LEN                    20    // most recent raw samples kept for baseline capture (~2 s)
#define BASELINE_MIN_SAMPLES        10
#define WIN_QUEUE_LEN               8     // finished windows waiting for the main loop

// ---- Technician web page
#define HISTORY_LEN                 900   // windows kept in RAM for the charts / CSV (30 min at 2 s)
#define AP_SSID_PREFIX              "icesense-"
// ---- Joining another WiFi (factory network): set on the web page, stored in NVS (secrets.h WIFI_SSID is
// only the default until the page saves something). The access point stays on as a fallback.
#define MDNS_DEFAULT_HOSTNAME       "icesense"   // -> http://icesense.local (unique name per device if several)
#define STA_RETRY_FAST_MS           10000UL      // reconnect attempts right after boot / new credentials
#define STA_FAST_TRIES              6            // then slower, because each attempt scans all channels and
#define STA_RETRY_SLOW_MS           60000UL      //   briefly disturbs the access point
#define STA_APPLY_DELAY_MS          800UL        // let the HTTP reply reach the browser before switching
#define SESSION_SLOTS               4     // browsers that can stay logged in at once (phone, laptop, ...)
#define SESSION_DAYS                7     // login cookie lifetime; a reboot logs everyone out
#define LOGIN_MAX_FAILS             5     // wrong passwords in a row before a short lockout
#define LOGIN_LOCKOUT_S             30

// ---- On-device data log (LittleFS, survives power cycles; see lib/datalog)
// Defaults only: interval, retention and on/off are changed on the web page and stored in NVS.
// Records are written at most once per detection window, so the effective interval is rounded up to
// the window length. State and defrost changes are always logged in addition to the periodic records.
// The log has its own LittleFS partition ("logfs", see partitions_icesense.csv), so `pio run -t uploadfs`
// (web pages, partition "spiffs") leaves it alone. Flashing a different partition table can still erase it.
#define LOG_PARTITION_LABEL         "logfs"
#define LOG_MOUNT_PATH              "/logfs"
#define LOG_DIR                     "/log"
#define LOG_DEFAULT_ENABLED         1
#define LOG_DEFAULT_INTERVAL_S      60    // 2..3600 s
#define LOG_DEFAULT_RETENTION_H     168   // 1..8784 h; the log also stops growing when flash is full
#define LOG_FS_RESERVE_BYTES        (64UL * 1024UL)  // kept free for the web pages and LittleFS itself
#define LOG_CSV_HEADER "boot,uptime_s,time_utc,trigger,state,state_name,thickness_mm,defrost_request," \
                       "heater_on,cap_delta_pct,cap_counts,res_log10,temp_c,chip_temp_c,cap_temp_c\n"
// ---- MQTT (optional, research phase)
#define OUTQ_MAX            20      // messages kept in RAM while offline (oldest dropped first)
#define MQTT_BUFFER_BYTES   4096
