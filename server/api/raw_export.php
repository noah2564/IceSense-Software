<?php
/**
 * Download of one raw capture session (any signed-in user).
 *
 *   api/raw_export.php?device=<id>&session=<8 hex>&format=csv|bin
 *
 * bin = a capture file: the session record, then every block record in seq
 * order (what lab/rawcapture.py reads). csv = one row per sample, columns
 * RAW_CSV_COLUMNS, times as placed by the server (empty when unknown).
 */

require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/rawstore.php';

$auth = require_login(['user'], true);

$dev    = (string)($_GET['device'] ?? '');
$sid    = raw_session_from_hex($_GET['session'] ?? null);
$format = (string)($_GET['format'] ?? 'csv');
if (!in_array($format, ['csv', 'bin'], true)) json_out(['ok' => false, 'error' => 'format must be csv or bin.'], 400);
$s = $dev !== '' && $sid !== null ? raw_session_get($dev, $sid) : null;
if (!$s) json_out(['ok' => false, 'error' => 'Unknown device or session.'], 404);

$hex = raw_session_hex($sid);
log_event('raw_export', $auth['type'], $auth['username'] ?? $auth['label'] ?? '', "$dev $hex $format");

@set_time_limit(0);   // a month at 10 Hz is millions of rows
$name = preg_replace('/[^A-Za-z0-9._-]/', '_', $dev) . '-raw-' . $hex . '.' . $format;
header($format === 'csv' ? 'Content-Type: text/csv; charset=utf-8' : 'Content-Type: application/octet-stream');
header('Content-Disposition: attachment; filename="' . $name . '"');
header('Cache-Control: no-store');

$out = fopen('php://output', 'w');
$n = 0;
if ($format === 'bin') {
    foreach (raw_export_bin($s) as $rec) {
        fwrite($out, $rec);
        if (++$n % 500 === 0) flush();
    }
} else {
    fwrite($out, implode(',', RAW_CSV_COLUMNS) . "\n");
    foreach (raw_export_csv($s) as $row) {
        fwrite($out, implode(',', $row) . "\n");   // numbers, hex and ISO times only: no quoting needed
        if (++$n % 5000 === 0) flush();
    }
}
fclose($out);
