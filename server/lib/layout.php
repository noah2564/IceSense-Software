<?php
/** Shared page frame for the IceSense pages: head, top bar with navigation, footer. */

/**
 * @param string $active  'dashboard' | 'raw' | 'import' | 'devices' | 'admin' | 'account'
 * @param string[] $scripts  extra scripts under assets/ (loaded with defer)
 */
function page_start(string $title, string $active, array $auth, array $scripts = [], array $styles = []): void
{
    $nav = ['dashboard' => ['dashboard.php', 'Dashboard'], 'raw' => ['raw.php', 'Raw captures'],
            'import' => ['import.php', 'Import']];
    if (is_admin($auth)) {
        $nav['devices'] = ['devices.php', 'Devices'];
        $nav['admin']   = ['admin.php', 'Users & tokens'];
    }
    $nav['account'] = ['account.php', 'Account'];
    ?>
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="csrf" content="<?= e(csrf_token()) ?>">
<title><?= e($title) ?> — <?= e(APP_NAME) ?></title>
<link rel="stylesheet" href="assets/style.css">
<?php foreach ($styles as $s): ?><link rel="stylesheet" href="<?= e($s) ?>">
<?php endforeach; ?>
<link rel="stylesheet" href="assets/icesense.css">
<script src="assets/theme.js"></script>
<?php foreach ($scripts as $s): ?><script src="<?= e($s) ?>" defer></script>
<?php endforeach; ?>
</head>
<body>
<header class="topbar">
    <span class="brand"><?= e(APP_NAME) ?></span>
    <nav>
        <?php foreach ($nav as $key => [$href, $label]): ?>
            <a href="<?= e($href) ?>"<?= $key === $active ? ' class="active" aria-current="page"' : '' ?>><?= e($label) ?></a>
        <?php endforeach; ?>
        <span class="muted nav-user"><?= e($auth['display_name'] ?? $auth['label'] ?? '') ?></span>
        <a class="btn small" href="logout.php">Log out</a>
        <button type="button" class="theme-toggle" aria-label="Switch theme"></button>
    </nav>
</header>
<?php
}

function page_end(): void
{
    echo "</body>\n</html>\n";
}

/** "3 min ago" style age, for server-rendered pages. */
function ago(?int $ms): string
{
    if ($ms === null) return 'never';
    $s = max(0, intdiv(now_ms() - $ms, 1000));
    if ($s < 90)     return $s . ' s ago';
    if ($s < 5400)   return round($s / 60) . ' min ago';
    if ($s < 172800) return round($s / 3600) . ' h ago';
    return round($s / 86400) . ' days ago';
}

/** 1.2 MB style size. */
function fmt_bytes(int $n): string
{
    foreach (['B', 'kB', 'MB', 'GB'] as $i => $u) {
        if ($n < 1000 ** ($i + 1) || $u === 'GB') return ($i ? number_format($n / 1000 ** $i, 1) : $n) . ' ' . $u;
    }
    return $n . ' B';
}

/** Local time for server-rendered pages; the browser rewrites [data-ts] cells to its own zone. */
function ts_cell(?int $ms): string
{
    if ($ms === null) return '<span class="muted">–</span>';
    return '<time data-ts="' . $ms . '" datetime="' . e(iso_utc($ms)) . '">' . e(gmdate('Y-m-d H:i', intdiv($ms, 1000))) . ' UTC</time>';
}

/** Base URL of this app (what a board's "Data server URL" setting needs). */
function app_base_url(): string
{
    $dir = rtrim(str_replace('\\', '/', dirname($_SERVER['SCRIPT_NAME'] ?? '/')), '/');
    return (is_https() ? 'https' : 'http') . '://' . ($_SERVER['HTTP_HOST'] ?? 'localhost') . $dir;
}
