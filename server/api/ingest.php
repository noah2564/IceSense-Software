<?php
/**
 * Live upload from an IceSense board.
 *
 *   POST api/ingest.php
 *   Authorization: Bearer AT-…        (and/or X-Api-Token: AT-…)
 *   Content-Type: application/json
 *   {"schema":1,"device_id":"esp32-…","fw":"0.8.0","boot":17,"uptime_ms":123456,
 *    "time_utc":"2026-12-13T10:15:30Z"|null,"clock":"ntp","window_s":2,
 *    "heater_power_w":0.208|null,"cap_heater_power_w":0.5|null,   (W while on; stored with each row)
 *    "status":{"rssi_dbm":-61,"free_heap":143210},
 *    "rows":[{"uptime_ms":120000,"time_utc":…,"trigger":"periodic","state":3,
 *             "thickness_mm":0.41,"defrost_request":0,"heater_on":1,"cap_delta_pct":1.23,
 *             "cap_counts":1234567.0,"res_log10":6.12,"temp_c":21.5,"chip_temp_c":41.0,"cap_temp_c":22.0,
 *             "cap_heater_on":0,"relay_on":null,"heater_on_time_ms":81200,"cap_heater_on_time_ms":0}]}
 *
 * 200 {"ok":true,"stored":n,"duplicates":n,"rejected":n,"rejected_reasons":{…},"server_time":"…Z"}
 * 400 malformed (drop the batch) · 401 token · 403 device claimed by another token
 * 413 too big (send fewer rows) · 429 rate-limited · 503 database busy (retry later).
 * Full contract: server/README.md.
 */

define('AUTH_NO_SESSION', true);
require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/readings.php';

if ($_SERVER['REQUEST_METHOD'] !== 'POST') json_out(['ok' => false, 'error' => 'POST only.'], 405);
$api = require_api_token();

try {
    $batch = json_decode(read_body(INGEST_MAX_BYTES), true);
    if ($batch === null) throw new IngestError('Body is not valid JSON.');
    $res = ingest_batch($batch, $api['id'], 'live', client_ip());
} catch (IngestError $e) {
    json_out(['ok' => false, 'error' => $e->getMessage()], $e->status);
} catch (PDOException $e) {
    // Busy beyond the 5 s timeout, disk full, unwritable folder: the board keeps the rows and retries.
    error_log('IceSense ingest: ' . $e->getMessage());
    json_out(['ok' => false, 'error' => 'Database busy or unavailable, try again later.'], 503);
}

json_out(['ok' => true] + $res + ['server_time' => iso_utc(now_ms())]);
