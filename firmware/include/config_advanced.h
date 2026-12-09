#pragma once
// ICE-SENSE internals: chip constants, buffer sizes, web/WiFi/log/console/MQTT settings.
// Rarely changed; the hardware and the tuning values are in config.h, which includes this file.

// ---- Protocol (changing these breaks existing MQTT consumers)
#define SCHEMA_VERSION            "1.0.0"
#define MQTT_TOPIC_PREFIX         "ice/v1"
#define STATUS_INTERVAL_S         60      // MQTT status message period
#define OUTQ_MAX                  20      // messages kept in RAM while offline (oldest dropped first)
#define MQTT_BUFFER_BYTES         4096

// ---- Sensor task internals
#define ROLL_LEN                  20      // most recent raw samples kept for baseline capture (~2 s)
#define BASELINE_MIN_SAMPLES      10
#define WIN_QUEUE_LEN             8       // finished windows waiting for the main loop
#define CHIP_TEMP_INTERVAL_MS     1000UL  // ESP32 on-die temperature sensor read interval (internal_temp_c)

// ---- MCP3426 chip constants (datasheet)
#define MCP3426_CONVERSION_TIMEOUT_MS 25  // 14-bit conversion is about 16.7 ms
#define MCP3426_REFERENCE_V       2.048   // internal reference, volts
#define MCP3426_ZIN_DIFF_OHM_X1   2.25e6  // differential input impedance at PGA x1; the model divides by gain
#define MCP3426_ZIN_CM_OHM        25.0e6  // common-mode impedance from each ADC input to ground

// ---- FDC2214 timing and CONFIG register (0x1A) bit fields
#define FDC2214_POWERUP_DELAY_MS  2       // TI requires >= 2 ms after SD goes LOW
#define FDC2214_RESET_DELAY_MS    2       // reset settling wait
#define FDC2214_CONVERSION_TIMEOUT_MS 20  // bounds sensor task latency so two 14-bit ADC reads fit under 100 ms
#define FDC2214_CONFIG_ACTIVE_CHAN_CH0       (0u << 14)
#define FDC2214_CONFIG_SLEEP_MODE_EN         (0u << 13)
#define FDC2214_CONFIG_RESERVED_BIT12        (1u << 12)
#define FDC2214_CONFIG_SENSOR_ACTIVATE_SEL   (0u << 11)
#define FDC2214_CONFIG_RESERVED_BIT10        (1u << 10)
#define FDC2214_CONFIG_REF_CLK_SRC           ((unsigned)(FDC2214_USE_EXTERNAL_CLKIN) << 9)
#define FDC2214_CONFIG_RESERVED_BIT8         (0u << 8)
#define FDC2214_CONFIG_INTB_DIS              (1u << 7)
#define FDC2214_CONFIG_HIGH_CURRENT_DRV      (0u << 6)
#define FDC2214_CONFIG_RESERVED_LOW          0x0001u
#define FDC2214_CONFIG_CH0  (FDC2214_CONFIG_ACTIVE_CHAN_CH0 | FDC2214_CONFIG_SLEEP_MODE_EN | \
                             FDC2214_CONFIG_RESERVED_BIT12 | FDC2214_CONFIG_SENSOR_ACTIVATE_SEL | \
                             FDC2214_CONFIG_RESERVED_BIT10 | FDC2214_CONFIG_REF_CLK_SRC | \
                             FDC2214_CONFIG_RESERVED_BIT8 | FDC2214_CONFIG_INTB_DIS | \
                             FDC2214_CONFIG_HIGH_CURRENT_DRV | FDC2214_CONFIG_RESERVED_LOW)

// ---- Serial console on the web page (/api/console)
#define CONSOLE_RING_BYTES        32768   // RAM copy of the serial output (power of two); survives software resets
#define CONSOLE_CHUNK             3072    // bytes per /api/console reply
#define CONSOLE_DIR               "/console"   // opt-in saved output on the log partition, one file per boot
#define CONSOLE_FILE_MAX          (256UL * 1024UL)
#define CONSOLE_KEEP_FILES        4       // newest boots kept
#define CONSOLE_FLUSH_MS          2000UL  // how often new output is appended to the file

// ---- Technician web page and login
#define HISTORY_LEN               900     // windows kept in RAM for the charts / CSV (30 min at 2 s)
#define SESSION_SLOTS             4       // browsers that can stay logged in at once (phone, laptop, ...)
#define SESSION_DAYS              7       // login cookie lifetime; a reboot logs everyone out
#define LOGIN_MAX_FAILS           5       // wrong passwords in a row before a short lockout
#define LOGIN_LOCKOUT_S           30

// ---- WiFi. The access point is always on; the factory network is set on the web page and stored in
// NVS (secrets.h WIFI_SSID is only the default until the page saves something).
#define AP_SSID_PREFIX            "icesense-"
#define MDNS_DEFAULT_HOSTNAME     "icesense"   // -> http://icesense.local (unique name per device if several)
#define STA_RETRY_FAST_MS         10000UL      // reconnect attempts right after boot / new credentials
#define STA_FAST_TRIES            6            // then slower, because each attempt scans all channels and
#define STA_RETRY_SLOW_MS         60000UL      //   briefly disturbs the access point
#define STA_APPLY_DELAY_MS        800UL        // let the HTTP reply reach the browser before switching

// ---- On-device data log (LittleFS, survives power cycles; see lib/datalog)
// Defaults only: interval, retention and on/off are changed on the web page and stored in NVS.
// Records are written at most once per detection window, so the effective interval is rounded up to
// the window length. State and defrost changes are always logged in addition to the periodic records.
// The log has its own LittleFS partition ("logfs", see partitions_icesense.csv), so `pio run -t uploadfs`
// (web pages, partition "spiffs") leaves it alone. Flashing a different partition table can still erase it.
#define LOG_PARTITION_LABEL       "logfs"
#define LOG_MOUNT_PATH            "/logfs"
#define LOG_DIR                   "/log"
#define LOG_DEFAULT_ENABLED       1
#define LOG_DEFAULT_INTERVAL_S    60      // 2..3600 s
#define LOG_DEFAULT_RETENTION_H   168     // 1..8784 h; the log also stops growing when flash is full
#define LOG_FS_RESERVE_BYTES      (64UL * 1024UL)  // kept free for the web pages and LittleFS itself
#define LOG_CSV_HEADER "boot,uptime_s,time_utc,trigger,state,state_name,thickness_mm,defrost_request," \
                       "heater_on,cap_delta_pct,cap_counts,res_log10,temp_c,chip_temp_c,cap_temp_c\n"
