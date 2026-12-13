<?php
/** Downloads the auth log as CSV, honouring the current filter + search. */

require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/log.php';

$admin = require_admin();

$filter = $_GET['f'] ?? 'all';
$search = trim($_GET['q'] ?? '');
$rows   = log_rows($filter, $search, 100000);

log_event('log_export', 'system', $admin['username'],
          count($rows) . ' rows' . ($search !== '' ? ", search '$search'" : ''));

header('Content-Type: text/csv; charset=utf-8');
header('Content-Disposition: attachment; filename="auth-log-' . gmdate('Ymd-His') . '.csv"');

$out = fopen('php://output', 'w');

// The empty $escape argument is required: it keeps output RFC 4180 compliant
// and silences PHP 8.4's deprecation of the default backslash escaping.
$csv = fn(array $row) => fputcsv($out, $row, ',', '"', '');

$csv(['created_at_utc', 'event', 'auth_type', 'subject', 'ip', 'user_agent', 'details']);
foreach ($rows as $r) {
    $csv([$r['created_at'], $r['event'], $r['auth_type'],
          $r['subject'], $r['ip'], $r['user_agent'], $r['details']]);
}
fclose($out);
