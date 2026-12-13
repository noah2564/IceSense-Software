<?php
/**
 * CSV download of one device's readings at full resolution.
 *
 *   export.php?device=<id>&from=<ms>&to=<ms>      (from/to optional: everything)
 *
 * Columns are the board's data-log columns (boot,uptime_s,time_utc,trigger,…)
 * plus device_id and time_source, so lab/replay.py reads the file directly.
 */

require_once __DIR__ . '/lib/auth.php';
require_once __DIR__ . '/lib/readings.php';

$auth = require_login();

$dev    = (string)($_GET['device'] ?? '');
$device = $dev !== '' ? device_get($dev) : null;
if (!$device) { http_response_code(404); exit('Unknown device.'); }

$from = isset($_GET['from']) && is_numeric($_GET['from']) ? (int)$_GET['from'] : 0;
$to   = isset($_GET['to']) && is_numeric($_GET['to']) ? (int)$_GET['to'] : PHP_INT_MAX;

log_event('data_export', $auth['type'], $auth['username'] ?? $auth['label'] ?? '',
          $dev . ($from > 0 || $to < PHP_INT_MAX
              ? ' ' . ($from > 0 ? iso_utc($from) : 'start') . ' to ' . ($to < PHP_INT_MAX ? iso_utc($to) : 'end')
              : ' (all)'));

$name = preg_replace('/[^A-Za-z0-9._-]/', '_', $dev)
      . ($from > 0 ? '-' . gmdate('Ymd-Hi', intdiv($from, 1000)) : '')
      . ($to < PHP_INT_MAX ? '-' . gmdate('Ymd-Hi', intdiv($to, 1000)) : '') . '.csv';

@set_time_limit(0);   // big ranges take a while on shared hosting
header('Content-Type: text/csv; charset=utf-8');
header('Content-Disposition: attachment; filename="' . $name . '"');
header('Cache-Control: no-store');

$out = fopen('php://output', 'w');
fwrite($out, implode(',', EXPORT_COLUMNS) . "\n");
$n = 0;
foreach (export_rows($dev, $from, $to) as $row) {
    fwrite($out, implode(',', $row) . "\n");   // every field is a number, a fixed word or an id: no quoting needed
    if (++$n % 5000 === 0) flush();
}
fclose($out);
