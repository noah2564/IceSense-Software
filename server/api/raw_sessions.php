<?php
/**
 * Raw capture sessions, admin actions (POST + CSRF):
 *   action=delete device=<id> session=<8 hex>   delete the session and all its blocks
 */

require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/rawstore.php';

$admin = require_admin(true);
if ($_SERVER['REQUEST_METHOD'] !== 'POST') json_out(['ok' => false, 'error' => 'POST only.'], 405);
csrf_check();

$dev = (string)($_POST['device'] ?? '');
$sid = raw_session_from_hex($_POST['session'] ?? null);
if ($dev === '' || $sid === null || !raw_session_get($dev, $sid)) {
    json_out(['ok' => false, 'error' => 'Unknown device or session.'], 404);
}

switch ($_POST['action'] ?? '') {
    case 'delete':
        $n = raw_delete($dev, $sid);
        log_event('raw_delete', 'system', $dev, raw_session_hex($sid) . ": $n blocks deleted by " . $admin['username']);
        json_out(['ok' => true, 'deleted_blocks' => $n]);

    default:
        json_out(['ok' => false, 'error' => 'Unknown action.'], 400);
}
