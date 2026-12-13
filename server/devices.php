<?php
/** Devices (admins): what has uploaded, which token owns each board, rename / release / delete. */

require_once __DIR__ . '/lib/auth.php';
require_once __DIR__ . '/lib/readings.php';
require_once __DIR__ . '/lib/layout.php';

$auth    = require_admin();
$devices = device_list();
$stats   = device_stats();
$now     = now_ms();

// Token labels live in the auth database.
$tokens = [];
foreach (db()->query("SELECT id, label, is_active, expires_at FROM kiosk_tokens WHERE kind = 'api'") as $t) {
    $tokens[(int)$t['id']] = $t;
}
$activeTokens = count(array_filter($tokens, fn($t) => (int)$t['is_active'] === 1));
$totalRows    = array_sum(array_map(fn($s) => (int)$s['n'], $stats));

page_start('Devices', 'devices', $auth, ['assets/devices.js']);
?>
<main class="container wide">

    <section class="panel">
        <div class="panel-head"><h2>Server</h2></div>
        <div class="kv-inline">
            <span>Address for the boards: <code><?= e(app_base_url()) ?></code></span>
            <span>Database: <b><?= e(fmt_bytes(data_db_bytes())) ?></b>, <?= number_format($totalRows) ?> readings</span>
            <span>Kept: <b><?= DATA_RETENTION_DAYS > 0 ? (int)DATA_RETENTION_DAYS . ' days' : 'forever' ?></b>
                <span class="muted">(DATA_RETENTION_DAYS)</span></span>
            <span>API tokens: <b><?= $activeTokens ?></b> active · <a href="admin.php#tokens">create or revoke</a></span>
        </div>
        <?php if (!$activeTokens): ?>
        <p class="msg warn">No active API token. Create one (type API) under <a href="admin.php#tokens">Users &amp; tokens</a>
            and enter it in the board's Settings → Data server.</p>
        <?php endif; ?>
    </section>

    <section class="panel">
        <div class="panel-head">
            <h2>Devices</h2>
            <span class="muted small">A board belongs to the first token that uploads for it; other tokens are refused
                until you release it.</span>
        </div>
        <p class="msg" id="msg" hidden></p>
        <?php if (!$devices): ?>
            <p class="muted">No board has uploaded yet.</p>
        <?php else: ?>
        <div class="table-wrap">
            <table>
                <thead><tr>
                    <th>Device</th><th>Last upload</th><th>Readings</th><th>Firmware</th><th>Token</th>
                    <th class="actions">Actions</th>
                </tr></thead>
                <tbody>
                <?php foreach ($devices as $d):
                    $id     = $d['device_id'];
                    $s      = $stats[$id] ?? ['n' => 0, 'first_ts' => null, 'last_ts' => null];
                    $online = $d['last_live'] !== null && $now - (int)$d['last_live'] <= ONLINE_AFTER_S * 1000;
                    $tok    = $d['token_id'] !== null ? ($tokens[(int)$d['token_id']] ?? null) : null;
                ?>
                    <tr data-device="<?= e($id) ?>">
                        <td class="wrap">
                            <a href="dashboard.php#d=<?= e(rawurlencode($id)) ?>&amp;r=24h"><b><?= e(device_title($d)) ?></b></a>
                            <?php if ($d['label'] !== ''): ?><br><span class="mono small muted"><?= e($id) ?></span><?php endif; ?>
                        </td>
                        <td>
                            <span class="conn<?= $online ? ' online' : '' ?>"><span class="dot" aria-hidden="true"></span>
                                <?= $online ? 'online' : 'offline' ?></span><br>
                            <span class="small muted">live <?= e(ago($d['last_live'] !== null ? (int)$d['last_live'] : null)) ?>
                            <?php if ($d['last_relay'] !== null): ?> · relay <?= e(ago((int)$d['last_relay'])) ?><?php endif; ?></span>
                        </td>
                        <td>
                            <?= number_format((int)$s['n']) ?><br>
                            <span class="small muted"><?= $s['first_ts'] !== null ? 'since ' . ts_cell((int)$s['first_ts']) : '' ?></span>
                        </td>
                        <td><span class="mono small"><?= e($d['fw'] ?: '–') ?></span>
                            <?php if ($d['last_rssi'] !== null): ?><br><span class="small muted"><?= (int)$d['last_rssi'] ?> dBm</span><?php endif; ?>
                        </td>
                        <td>
                            <?php if ($d['token_id'] === null): ?>
                                <span class="badge">none</span>
                            <?php elseif (!$tok): ?>
                                <span class="badge off">deleted token</span>
                            <?php else: ?>
                                <?= e($tok['label']) ?><?= (int)$tok['is_active'] === 1 ? '' : ' <span class="badge off">revoked</span>' ?>
                            <?php endif; ?>
                            <?php if ($d['last_ip']): ?><br><span class="small muted mono"><?= e($d['last_ip']) ?></span><?php endif; ?>
                        </td>
                        <td class="actions">
                            <form class="rename-form" data-action="rename">
                                <input name="label" maxlength="60" placeholder="Name" value="<?= e($d['label']) ?>"
                                       aria-label="Name for <?= e($id) ?>">
                                <button class="btn small" type="submit">Rename</button>
                            </form>
                            <?php if ($d['token_id'] !== null): ?>
                            <button class="btn small" type="button" data-action="release"
                                    title="Let another token upload for this board">Release token</button>
                            <?php endif; ?>
                            <a class="btn small" href="export.php?device=<?= e(rawurlencode($id)) ?>">Export all</a>
                            <button class="btn small danger" type="button" data-action="delete">Delete</button>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
        <?php endif; ?>
    </section>
</main>
<?php page_end();
