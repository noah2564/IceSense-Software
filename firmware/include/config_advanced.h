#pragma once
// ICE-SENSE internals: chip constants, buffer sizes, web/WiFi/log/console/MQTT settings.
// Rarely changed; the hardware and the tuning values are in config.h, which includes this file.

// ---- Protocol (changing these breaks existing MQTT consumers)
#define SCHEMA_VERSION            "1.2.0"   // schema/ice-sensing.schema.jsonc $id
#define MQTT_TOPIC_PREFIX         "ice/v1"  // topics: <prefix>/<device_id>/<message_type>
#define STATUS_INTERVAL_S         60      // MQTT status message period
#define OUTQ_MAX                  20      // messages kept in RAM while offline (oldest dropped first)
#define MQTT_BUFFER_BYTES         4096

// ---- Data server upload (lib/serverlink, server/ in this repo). URL, token, interval and on/off are set on the web
// page (Settings > Data server, NVS srv_*); 0 here compiles the upload and the phone relay out.
#ifndef SERVER_UPLOAD_ENABLED
#define SERVER_UPLOAD_ENABLED     1
#endif
#define SERVER_INTERVAL_DEFAULT_S 30      // seconds between upload rounds (page: 10..300)
#define SERVER_INTERVAL_MIN_S     10
#define SERVER_INTERVAL_MAX_S     300
#define SERVER_BATCH_ROWS         100     // windows per POST at most (halved after a 413)
#define SERVER_BODY_BYTES         24576   // JSON buffer of one POST (~350 B per window: ~70 fit), malloc'd per round
#define SERVER_POSTS_PER_ROUND    20      // after that the rest waits for the next round
#define SERVER_TIMEOUT_MS         5000    // TCP connect and waiting for the reply
#define SERVER_TLS_TIMEOUT_S      8       // TLS handshake
#define SERVER_TASK_STACK_BYTES   10240   // upload task (TLS handshake on this stack; free space printed once)
#define RELAY_ROWS_PER_LINE       60      // phone relay: data-log rows per signed line (~17 KB of JSON at most)
#define RELAY_HEAP_RESERVE        40000   // /api/phone-relay answers 503 unless this much heap stays free beside its buffer

// ---- Raw data capture (lib/rawcapture, schema/rawcapture-format.md). Files /raw/<session>-<part>.bin on the log
// partition. The data log wins the space: raw capture keeps RAW_FS_RESERVE_BYTES free on the partition and deletes
// its own oldest part first, while the data log only trims below LOG_FS_RESERVE_BYTES, so the two never fight.
#define RAW_DIR                   "/raw"
#define RAW_BLOCK_SAMPLES         60      // samples per block; each block starts with full values (1 min at 1 Hz)
#define RAW_MAX_BYTES             (1536UL * 1024UL)  // all raw files together; over it the oldest part is deleted
#define RAW_PART_BYTES            (64UL * 1024UL)    // one file; each starts with the session record
#define RAW_FS_RESERVE_BYTES      (256UL * 1024UL)   // free space on the log partition that raw capture never uses
#define RAW_MAX_PARTS             64      // parts known at once (RAM table, ~40 B each); more = oldest deleted
#define RAW_QUEUE_BLOCKS          4       // full blocks waiting for loop() to write them (~1.1 kB each)
#define RAW_SESSION_BYTES         1536    // session record (JSON) buffer
#define RAW_MAX_DURATION_S        (30UL * 86400UL)
#define RAW_UPLOAD_MAX_BYTES      32768   // body of one POST to <url>/api/raw.php (halved after a 413)
#define RAW_UPLOAD_MIN_BYTES      4096    // smallest body limit: a session record plus one block always fit
#define RAW_UPLOAD_MIN_BLOCKS     10      // upload while recording once this many blocks wait (10 min at 1 Hz)
#define RAW_POSTS_PER_ROUND       8       // raw POSTs per upload round, after the windows

// ---- Sensor task internals
#define ROLL_LEN                  20      // most recent raw samples kept for baseline capture (~2 s)
#define BASELINE_MIN_SAMPLES      10
// ---- Live view (GET /api/live, the page polls it every 250 ms while the Overview is visible)
#define LIVE_CAP_SAMPLES          3       // capacitance = mean of the newest samples (3 at 10 Hz = 300 ms, <= ROLL_LEN)
#define LIVE_STALE_MS             3000UL  // a temperature older than this is left out (null)
#define WIN_QUEUE_LEN             32      // finished windows waiting for the main loop (~2.5 min at 5 s; a long
                                          // log download blocks the loop, the sensor task keeps measuring)
#define SENSOR_TASK_STACK_BYTES   6144    // sensor task: I2C drivers, heaters, console printf buffers
#define CHIP_TEMP_INTERVAL_MS     1000UL  // ESP32 on-die temperature sensor read interval (internal_temp_c)


// ---- FDC2214 timing and CONFIG register (0x1A, Table 7-35)
#define FDC2214_CONVERSION_TIMEOUT_MS 20  // bounds sensor task latency (leaves room for resistance range switching)
// ACTIVE_CHAN = CH0, SLEEP_MODE_EN = 0, reserved bit 12 = 1, SENSOR_ACTIVATE_SEL = 0 (full current), reserved
// bit 10 = 1, REF_CLK_SRC (bit 9) = FDC2214_USE_EXTERNAL_CLKIN, INTB_DIS (bit 7) = 1, HIGH_CURRENT_DRV = 0,
// reserved bits 5:0 = 000001.
#define FDC2214_CONFIG_CH0  (0x1481u | ((unsigned)(FDC2214_USE_EXTERNAL_CLKIN) << 9))

// ---- Serial console on the web page (/api/console)
#define CONSOLE_RING_BYTES        32768   // RAM copy of the serial output (power of two); survives software resets
#define CONSOLE_CHUNK             3072    // bytes per /api/console reply
#define CONSOLE_DIR               "/console"   // opt-in saved output on the log partition, one file per boot
#define CONSOLE_FILE_MAX          (256UL * 1024UL)
#define CONSOLE_KEEP_FILES        4       // newest boots kept
#define CONSOLE_FLUSH_MS          2000UL  // how often new output is appended to the file

// ---- Technician web page and login
#define HISTORY_LEN               900     // windows kept in RAM for the charts / CSV (75 min at 5 s)
#define SESSION_SLOTS             4       // browsers that can stay logged in at once (phone, laptop, ...)
#define SESSION_DAYS              7       // login cookie lifetime; a reboot logs everyone out
#define LOGIN_MAX_FAILS           5       // wrong passwords in a row before a short lockout
#define LOGIN_LOCKOUT_S           30

// ---- Status LED (lib/statusled; pin PIN_STATUS_LED in config.h). Mode and brightness are set on the web page
// (Settings > Device; NVS led_mode 0 on / 1 auto-off / 2 off, led_bri 0 low / 1 high).
#define LED_SERVICE_MS            20        // frame period, driven from loop()
#define LED_LEVEL_LOW             24        // brightness: value of a full channel (of 255). Default
#define LED_LEVEL_HIGH            110
#define LED_AWAKE_MS              600000UL  // Auto-off: lit this long after boot; Auto-off/Off: after Identify
#define LED_BOOT_SHOW_MS          15000UL   // Off: lit this long after boot (plus the lamp test)
#define LED_IDENTIFY_MS           10000UL   // Identify: rainbow this long
#define LED_NET_GRACE_MS          60000UL   // network warning only after this long without the WiFi / broker
#define LED_DROPPED_SHOW_MS       60000UL   // "windows dropped" counts as a warning for this long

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
#define LOG_FS_RESERVE_BYTES      (64UL * 1024UL)  // kept free on the log partition for LittleFS itself (and console files)
// Columns of one window, shared by the data log and the chart history (/api/history.csv). heater_on (main PCB),
// cap_heater_on (capacitive PCB) and relay_on are the outputs as driven at the end of the window, empty = not fitted.
// heater_on_time_ms / cap_heater_on_time_ms: total on-time of that heater since boot, exact to the ms (the difference
// of two rows of one boot = on-time between them, whatever the log interval; x heater power = energy).
// Log rows written before fw 0.11.0 end at cap_temp_c (or earlier).
#define CSV_ROW_COLUMNS "state,state_name,thickness_mm,defrost_request,heater_on,cap_delta_pct,cap_counts," \
                        "res_log10,temp_c,chip_temp_c,cap_temp_c,cap_heater_on,relay_on,heater_on_time_ms," \
                        "cap_heater_on_time_ms"
#define CSV_ROW_HEADER CSV_ROW_COLUMNS "\n"
#define LOG_CSV_HEADER     "boot,uptime_s,time_utc,trigger," CSV_ROW_HEADER
// the chart history also has each range's resistance from the scan (chart only: not in the data log or the upload)
#define HISTORY_CSV_HEADER "uptime_s," CSV_ROW_COLUMNS ",res_10k_log10,res_100k_log10,res_1m_log10\n"
