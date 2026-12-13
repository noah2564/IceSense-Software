<?php
/**
 * Phone relay: board data carried by a phone (or a saved file) from a board
 * without internet. No login, no token, no cookie: each line is signed by the
 * board with its API token, and the server checks the signature against the
 * token hash it stores. The token itself never leaves the board.
 *
 *   GET  api/relay.php?ping=1            -> {"ok":true,"server_time":"…Z"}  (reachability check)
 *   POST api/relay.php  (text/plain)     one or more lines:  <64 hex HMAC> <batch-json>\n
 *        HMAC = HMAC-SHA256(key = SHA-256(token) as 32 raw bytes, msg = batch-json bytes as sent)
 *        batch-json = the api/ingest.php body + "source":"relay", time_utc required
 *   -> {"ok":…, "stored":n, "duplicates":n, "rejected":n, "lines":[{…per line…}], "server_time":"…Z"}
 *
 * CORS is open (*) because the board's own page (http://192.168.4.1 or
 * icesense-xxxx.local) posts here straight from the phone's browser.
 */

define('AUTH_NO_SESSION', true);
require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/readings.php';

header('Access-Control-Allow-Origin: *');
header('Access-Control-Allow-Methods: GET, POST, OPTIONS');
header('Access-Control-Allow-Headers: Content-Type');
header('Access-Control-Max-Age: 86400');

$method = $_SERVER['REQUEST_METHOD'];
if ($method === 'OPTIONS') { http_response_code(204); exit; }
if (FORCE_HTTPS && !is_https()) json_out(['ok' => false, 'error' => 'This endpoint needs https://.'], 403);
if ($method === 'GET' && isset($_GET['ping'])) json_out(['ok' => true, 'server_time' => iso_utc(now_ms())]);
if ($method !== 'POST') json_out(['ok' => false, 'error' => 'POST only.'], 405);
if ($block = rate_limit_blocked()) json_out(['ok' => false, 'error' => $block], 429);

try {
    $body = read_body(RELAY_MAX_BYTES);
} catch (IngestError $e) {
    json_out(['ok' => false, 'error' => $e->getMessage()], $e->status);
}

$lines  = [];
$totals = ['stored' => 0, 'duplicates' => 0, 'rejected' => 0];
$okLines = 0;
$worst = 200;
$badSig = [];   // device ids of lines with a wrong signature
foreach (preg_split('/\r?\n/', $body) as $n => $line) {
    if (trim($line) === '') continue;
    [$tokenId, $batch, $err, $status] = relay_verify_line(trim($line));
    if ($tokenId === null) {
        if ($status === 401) {
            $badSig[] = preg_match('/"device_id":"([^"]{1,64})"/', $line, $m) ? $m[1] : '?';
        }
        $lines[] = ['line' => $n + 1, 'ok' => false, 'status' => $status, 'error' => $err];
        $worst = max($worst, $status);
        continue;
    }
    try {
        $res = ingest_batch($batch, $tokenId, 'relay');
    } catch (IngestError $e) {
        $lines[] = ['line' => $n + 1, 'ok' => false, 'status' => $e->status, 'error' => $e->getMessage()];
        $worst = max($worst, $e->status);
        continue;
    } catch (PDOException $e) {
        error_log('IceSense relay: ' . $e->getMessage());
        $lines[] = ['line' => $n + 1, 'ok' => false, 'status' => 503,
                    'error' => 'Database busy or unavailable, try again later.'];
        $worst = max($worst, 503);
        continue;
    }
    $okLines++;
    foreach ($totals as $k => $_) $totals[$k] += $res[$k];
    $lines[] = ['line' => $n + 1, 'ok' => true] + $res;
}

// One failure per request, not per line: a stale file (data signed before the
// token was rotated) must not lock the phone's address out after one retry.
if ($badSig) {
    log_event('login_fail', 'relay', '', count($badSig) . ' line(s) with a wrong signature: '
              . implode(', ', array_unique($badSig)));
}

if (!$lines) json_out(['ok' => false, 'error' => 'No relay lines in the request.'], 400);

// 200 as soon as one line went in (per-line results tell the rest); otherwise
// the most telling error: 401 bad signature, 403 claimed device, 400 malformed.
json_out(['ok' => $okLines === count($lines)] + $totals + ['lines' => $lines, 'server_time' => iso_utc(now_ms())],
         $okLines > 0 ? 200 : $worst);
