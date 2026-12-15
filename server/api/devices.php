<?php
/**
 * Devices: list (any signed-in user), and admin actions (POST + CSRF):
 *   action=rename  device=<id> label=<text>   name shown instead of the id ('' = id again)
 *   action=release device=<id>                forget which token may write for it
 *   action=delete  device=<id> confirm=<id>   delete the device, ALL its readings and raw captures
 */

require_once __DIR__ . '/../lib/auth.php';
require_once __DIR__ . '/../lib/readings.php';

if ($_SERVER['REQUEST_METHOD'] === 'GET') {
    require_login(null, true);
    $now = now_ms();
    json_out(['ok' => true, 'devices' => array_map(fn($d) => [
        'id'        => $d['device_id'],
        'title'     => device_title($d),
        'last_seen' => (int)$d['last_seen'],
        'online'    => $d['last_live'] !== null && $now - (int)$d['last_live'] <= ONLINE_AFTER_S * 1000,
    ], device_list())]);
}

$admin = require_admin(true);
if ($_SERVER['REQUEST_METHOD'] !== 'POST') json_out(['ok' => false, 'error' => 'GET or POST only.'], 405);
csrf_check();

$dev    = (string)($_POST['device'] ?? '');
$device = $dev !== '' ? device_get($dev) : null;
if (!$device) json_out(['ok' => false, 'error' => 'Unknown device.'], 404);

switch ($_POST['action'] ?? '') {
    case 'rename':
        $label = trim((string)($_POST['label'] ?? ''));
        if (mb_strlen($label) > 60) json_out(['ok' => false, 'error' => 'At most 60 characters.'], 422);
        rdb()->prepare('UPDATE devices SET label = ? WHERE device_id = ?')->execute([$label, $dev]);
        log_event('device_rename', 'system', $dev, "'$label' by " . $admin['username']);
        json_out(['ok' => true]);

    case 'release':
        rdb()->prepare('UPDATE devices SET token_id = NULL WHERE device_id = ?')->execute([$dev]);
        log_event('device_release', 'system', $dev, 'token claim cleared by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'delete':
        if (($_POST['confirm'] ?? '') !== $dev) {
            json_out(['ok' => false, 'error' => 'Type the device id to confirm.'], 422);
        }
        $pdo = rdb();
        $pdo->beginTransaction();
        $st = $pdo->prepare('DELETE FROM readings WHERE device_id = ?');
        $st->execute([$dev]);
        $rows = $st->rowCount();
        $st = $pdo->prepare('DELETE FROM raw_blocks WHERE device_id = ?');
        $st->execute([$dev]);
        $rawBlocks = $st->rowCount();
        $pdo->prepare('DELETE FROM raw_sessions WHERE device_id = ?')->execute([$dev]);
        $pdo->prepare('DELETE FROM devices WHERE device_id = ?')->execute([$dev]);
        $pdo->commit();
        log_event('device_delete', 'system', $dev, "$rows readings and $rawBlocks raw capture blocks deleted by "
                  . $admin['username']);
        json_out(['ok' => true, 'deleted' => $rows, 'deleted_raw_blocks' => $rawBlocks]);

    default:
        json_out(['ok' => false, 'error' => 'Unknown action.'], 400);
}
