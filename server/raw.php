<?php
/** Raw captures (everyone signed in): sessions uploaded by the boards, CSV / .bin download; admins delete. */

require_once __DIR__ . '/lib/auth.php';
require_once __DIR__ . '/lib/rawstore.php';
require_once __DIR__ . '/lib/layout.php';

$auth     = require_login(['user']);
$admin    = is_admin($auth);
$byDevice = raw_sessions_by_device();
$devices  = [];
foreach (device_list() as $d) $devices[$d['device_id']] = $d;

/** 3725000 ms -> "1 h 2 min" */
function fmt_duration(int $ms): string
{
    $s = intdiv($ms, 1000);
    if ($s < 120)   return $s . ' s';
    if ($s < 7200)  return round($s / 60) . ' min';
    if ($s < 172800) return intdiv($s, 3600) . ' h ' . intdiv($s % 3600, 60) . ' min';
    return round($s / 86400, 1) . ' days';
}

/** [[5, 7], [12, 12]] -> "5–7, 12" */
function fmt_gaps(array $gaps): string
{
    return implode(', ', array_map(fn($g) => $g[0] === $g[1] ? (string)$g[0] : $g[0] . '–' . $g[1], $gaps));
}

page_start('Raw captures', 'raw', $auth, ['assets/raw.js']);
?>
<main class="container wide">

    <section class="panel">
        <div class="panel-head">
            <h2>Raw captures</h2>
            <span class="muted small">Every single sensor sample of a capture (1–10 per second), for replaying the
                detection on a PC with <code>lab/rawcapture.py</code>.</span>
        </div>
        <p class="msg" id="msg" hidden></p>
        <?php if (!$byDevice): ?>
            <p class="muted">No raw capture has been uploaded yet. Start one on the board's own page
                (<b>Diagnostics → Raw capture</b>); the board uploads it together with its data
                (<b>Settings → Data server</b>).</p>
        <?php else: ?>
            <p class="muted small">Times are when the first and last sample were taken, as placed by the server.
                Gaps are block numbers the board has not delivered (yet); the CSV and .bin skip them.</p>
        <?php endif; ?>
    </section>

    <?php foreach ($byDevice as $dev => $sessions):
        $d = $devices[$dev] ?? null; ?>
    <section class="panel">
        <div class="panel-head">
            <h2><?= e($d ? device_title($d) : $dev) ?></h2>
            <?php if ($d && $d['label'] !== ''): ?><span class="mono small muted"><?= e($dev) ?></span><?php endif; ?>
        </div>
        <div class="table-wrap">
            <table class="raw-table">
                <thead><tr>
                    <th>Session</th><th>Start</th><th>Rate</th><th>Duration</th><th>Samples</th><th>Size</th>
                    <th>Gaps</th><th class="actions">Download</th>
                </tr></thead>
                <tbody>
                <?php foreach ($sessions as $s):
                    $hex  = raw_session_hex((int)$s['session']);
                    $meta = json_decode($s['meta'], true) ?: [];
                    $per  = (int)($s['period_ms'] ?? 0);
                    $dur  = $s['first_ms'] !== null ? (int)$s['last_ms'] - (int)$s['first_ms'] + $per
                                                    : (int)$s['samples'] * $per;
                    $gaps = raw_session_gaps($s);
                    $missing = (int)$s['max_seq'] + 1 - (int)$s['blocks'];
                    $q = 'device=' . rawurlencode($dev) . '&session=' . $hex;
                ?>
                    <tr data-device="<?= e($dev) ?>" data-session="<?= e($hex) ?>">
                        <td data-label="Session"><span class="mono"><?= e($hex) ?></span><br>
                            <span class="small muted">boot <?= $s['boot'] !== null ? (int)$s['boot'] : '–' ?><?php
                                if (is_string($meta['fw'] ?? null)): ?> · fw <?= e($meta['fw']) ?><?php endif; ?></span></td>
                        <td data-label="Start"><?= $s['first_ms'] !== null ? ts_cell((int)$s['first_ms']) : '<span class="muted">no time</span>' ?></td>
                        <td data-label="Rate"><?= $s['rate_hz'] !== null ? e(rtrim(rtrim(number_format((float)$s['rate_hz'], 2, '.', ''), '0'), '.')) . ' Hz' : '–' ?></td>
                        <td data-label="Duration"><?= e(fmt_duration(max(0, $dur))) ?></td>
                        <td data-label="Samples"><?= number_format((int)$s['samples']) ?><br>
                            <span class="small muted"><?= number_format((int)$s['blocks']) ?> block<?= (int)$s['blocks'] === 1 ? '' : 's' ?></span></td>
                        <td data-label="Size"><?= e(fmt_bytes((int)$s['bytes'])) ?></td>
                        <td class="wrap" data-label="Gaps"><?php if (!$gaps): ?><span class="muted">none</span><?php else: ?>
                            <span class="badge off"><?= $missing ?> missing</span><br>
                            <span class="small muted">blocks <?= e(fmt_gaps($gaps)) ?><?= count($gaps) >= 20 ? ', …' : '' ?></span>
                        <?php endif; ?></td>
                        <td class="actions">
                            <a class="btn small" href="api/raw_export.php?<?= e($q) ?>&amp;format=csv" download>CSV</a>
                            <a class="btn small" href="api/raw_export.php?<?= e($q) ?>&amp;format=bin" download>.bin</a>
                            <?php if ($admin): ?>
                            <button class="btn small danger" type="button" data-action="delete">Delete</button>
                            <?php endif; ?>
                        </td>
                    </tr>
                <?php endforeach; ?>
                </tbody>
            </table>
        </div>
    </section>
    <?php endforeach; ?>
</main>
<?php page_end();
