<?php
/**
 * Raw capture upload from an IceSense board (schema/rawcapture-format.md, "Data server upload").
 *
 *   POST api/raw.php
 *   Authorization: Bearer AT-…        (and/or X-Api-Token: AT-…)
 *   Content-Type: application/octet-stream
 *   X-Ice-Boot: 17                    board's boot counter when sending
 *   X-Ice-Uptime-Ms: 723000           board's millis() when sending
 *   body = 1 session record + 1..N block records of that session (at most RAW_MAX_BYTES)
 *
 * 200 {"ok":true,"session":"1a2b3c4d","stored":n,"duplicates":n,"server_time":"…Z"}
 * 400 malformed (bad CRC, truncated, wrong order, block of another session, bad JSON): drop these blocks
 * 401 token · 403 device claimed by another token · 413 too big (send fewer blocks) · 429 rate-limited
 * 503 database busy (retry later).
 */

define('AUTH_NO_SESSION', true);
require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/rawstore.php';

if ($_SERVER['REQUEST_METHOD'] !== 'POST') json_out(['ok' => false, 'error' => 'POST only.'], 405);
$api = require_api_token();

/** An X-Ice-… header as a non-negative integer, null if absent or not one. */
function header_uint(string $key): ?int
{
    $v = trim((string)($_SERVER[$key] ?? ''));
    return preg_match('/^\d{1,15}$/', $v) ? (int)$v : null;
}

try {
    $res = raw_ingest(read_body(RAW_MAX_BYTES), $api['id'], header_uint('HTTP_X_ICE_BOOT'),
                      header_uint('HTTP_X_ICE_UPTIME_MS'), client_ip());
} catch (RawFormatError $e) {
    json_out(['ok' => false, 'error' => $e->getMessage()], 400);
} catch (IngestError $e) {
    json_out(['ok' => false, 'error' => $e->getMessage()], $e->status);
} catch (PDOException $e) {
    error_log('IceSense raw upload: ' . $e->getMessage());
    json_out(['ok' => false, 'error' => 'Database busy or unavailable, try again later.'], 503);
}

json_out(['ok' => true] + $res + ['server_time' => iso_utc(now_ms())]);
