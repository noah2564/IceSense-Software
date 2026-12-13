<?php
/** Admin panel: manage users, kiosk and API tokens, and view the auth log. */

require_once __DIR__ . '/lib/auth.php';
require_once __DIR__ . '/lib/log.php';
$admin = require_admin();

$users  = db()->query('SELECT * FROM users ORDER BY username')->fetchAll();
$tokens = db()->query('SELECT * FROM kiosk_tokens ORDER BY label')->fetchAll();

// Levels this admin may hand out, and the groups everyone is in (one query).
$adminRank  = role_rank($admin['role']);
$groups     = AUTH_ENABLE_GROUPS ? group_list(true) : [];
$userGroups = AUTH_ENABLE_GROUPS ? groups_by_user() : [];

// How mail leaves this machine, for the panel further down.
$mailHow = match (MAIL_TRANSPORT) {
    'smtp'  => 'SMTP · ' . SMTP_HOST . ':' . SMTP_PORT,
    'php'   => 'PHP mail()',
    'log'   => 'written to ' . MAIL_LOG_DIR . ', not sent',
    default => 'off',
};

$filter = $_GET['f'] ?? 'all';
$search = trim($_GET['q'] ?? '');
$page   = max(1, (int)($_GET['p'] ?? 1));
$total  = log_count($filter, $search);
$pages  = max(1, (int)ceil($total / LOG_PAGE_SIZE));
$page   = min($page, $pages);
$log    = log_rows($filter, $search, LOG_PAGE_SIZE, ($page - 1) * LOG_PAGE_SIZE);

/** Builds a log URL keeping the other parameters intact. */
function log_url(array $overrides = []): string
{
    $q = array_merge([
        'f' => $_GET['f'] ?? 'all',
        'q' => trim($_GET['q'] ?? ''),
        'p' => max(1, (int)($_GET['p'] ?? 1)),
    ], $overrides);
    if ($q['q'] === '') unset($q['q']);
    if (($q['p'] ?? 1) <= 1) unset($q['p']);
    return '?' . http_build_query($q) . '#log';
}
?>
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="csrf" content="<?= e(csrf_token()) ?>">
<title>Admin — <?= e(APP_NAME) ?></title>
<link rel="stylesheet" href="assets/style.css">
<link rel="stylesheet" href="assets/icesense.css">
<script src="assets/theme.js"></script>
</head>
<body>
<header class="topbar">
    <span class="brand"><?= e(APP_NAME) ?></span>
    <nav>
        <a href="dashboard.php">Dashboard</a>
        <a href="import.php">Import</a>
        <?php if (is_admin()): ?><a href="devices.php">Devices</a>
        <a href="admin.php" class="active" aria-current="page">Users &amp; tokens</a><?php endif; ?>
        <a href="account.php">Account</a>
        <span class="muted"><?= e($admin['display_name']) ?></span>
        <a class="btn small" href="logout.php">Log out</a>
        <button type="button" class="theme-toggle" aria-label="Switch theme"></button>
    </nav>
</header>

<main class="container">

    <?php if (using_default_password($admin)): ?>
    <p class="msg warn">You're signed in with the default password (<code>admin</code>) —
        <a href="account.php">change it now</a>.</p>
    <?php endif; ?>

    <!-- ============================== USERS ============================== -->
    <section class="panel" id="users">
        <div class="panel-head">
            <h2>Users</h2>
            <?php if (!AUTH_ENABLE_USERS): ?>
                <span class="badge off">user logins disabled in config.php — admins can still sign in</span>
            <?php endif; ?>
        </div>

        <div class="table-wrap">
        <table>
            <thead><tr>
                <th>Username</th><th>Display name</th><th>Level</th>
                <?php if (AUTH_ENABLE_GROUPS): ?><th>Groups</th><?php endif; ?>
                <?php if (mail_enabled()): ?><th>Email</th><?php endif; ?>
                <th>Status</th><th>Last login (UTC)</th><th class="actions">Actions</th>
            </tr></thead>
            <tbody>
            <?php foreach ($users as $u):
                $self  = (int)$u['id'] === (int)$admin['id'];
                $uid   = (int)$u['id'];
                // Accounts above your own level are read-only for you.
                $above = role_rank($u['role']) > $adminRank;
                $mine  = $userGroups[$uid] ?? [];
            ?>
            <tr>
                <td><?= e($u['username']) ?><?= $self ? ' <span class="muted">(you)</span>' : '' ?></td>
                <td><?= e($u['display_name']) ?></td>
                <td>
                    <select class="role-select" data-action="user_set_role" data-id="<?= $uid ?>"
                            <?php if ($self): ?>disabled title="You cannot change your own level"
                            <?php elseif ($above): ?>disabled title="This account is above your own level"<?php endif; ?>>
                        <?php if (!role_exists($u['role'])): ?>
                            <option value="" selected disabled><?= e(role_label($u['role'])) ?></option>
                        <?php endif; ?>
                        <?php foreach (roles() as $key => $r): ?>
                            <option value="<?= e($key) ?>"
                                    <?= $u['role'] === $key ? 'selected' : '' ?>
                                    <?= $r['rank'] > $adminRank ? 'disabled' : '' ?>>
                                <?= e($r['label']) ?>
                            </option>
                        <?php endforeach; ?>
                    </select>
                </td>
                <?php if (AUTH_ENABLE_GROUPS): ?>
                <td class="groups-cell">
                    <?= group_badges($mine, 'none') ?>
                    <?php if ($groups && !$above): ?>
                    <button type="button" class="btn small" data-groups-for="<?= $uid ?>"
                            data-username="<?= e($u['username']) ?>"
                            data-group-ids="<?= e(implode(',', array_column($mine, 'id'))) ?>">Edit</button>
                    <?php endif; ?>
                </td>
                <?php endif; ?>
                <?php if (mail_enabled()): ?>
                <td>
                    <?php if ($u['email'] === ''): ?>
                        <span class="muted">none</span>
                    <?php else: ?>
                        <?= e($u['email']) ?>
                        <?php if ($u['email_verified_at'] === null): ?>
                            <span class="badge" title="The owner has not confirmed this address yet">unconfirmed</span>
                        <?php endif; ?>
                    <?php endif; ?>
                    <?php if (twofa_enabled_for($u)): ?>
                        <span class="badge role" title="Signs in with an emailed code">2FA</span>
                    <?php endif; ?>
                </td>
                <?php endif; ?>
                <td><span class="badge <?= $u['is_active'] ? 'ok' : 'off' ?>"><?= $u['is_active'] ? 'active' : 'disabled' ?></span></td>
                <td class="muted"><?= e(fmt_utc($u['last_login_at'])) ?></td>
                <td class="actions">
                    <?php if ($above): ?>
                        <span class="muted small">above your level</span>
                    <?php else: ?>
                    <button type="button" class="btn small" data-password-for="<?= $uid ?>"
                            data-username="<?= e($u['username']) ?>">Set&nbsp;password</button>
                    <?php if (mail_enabled()): ?>
                    <button type="button" class="btn small" data-email-for="<?= $uid ?>"
                            data-username="<?= e($u['username']) ?>"
                            data-email="<?= e($u['email']) ?>">Email</button>
                    <?php endif; ?>
                    <?php if (twofa_available() && (int)$u['twofa_enabled'] === 1): ?>
                    <button type="button" class="btn small" data-action="user_twofa_off" data-id="<?= $uid ?>"
                            data-confirm="Turn two-step sign-in off for <?= e($u['username']) ?>? Use this when they cannot receive codes.">2FA&nbsp;off</button>
                    <?php endif; ?>
                    <button type="button" class="btn small" data-action="user_logout_everywhere" data-id="<?= $uid ?>"
                            data-confirm="Sign <?= e($u['username']) ?> out of every device now?">Sign&nbsp;out</button>
                    <?php if (!$self): ?>
                    <?php if ($u['is_active']): ?>
                        <button type="button" class="btn small" data-action="user_set_active" data-id="<?= $uid ?>"
                                data-active="0" data-confirm="Disable <?= e($u['username']) ?>? They are signed out immediately.">Disable</button>
                    <?php else: ?>
                        <button type="button" class="btn small" data-action="user_set_active" data-id="<?= $uid ?>"
                                data-active="1">Enable</button>
                    <?php endif; ?>
                        <button type="button" class="btn small danger" data-action="user_delete" data-id="<?= $uid ?>"
                                data-confirm="Permanently delete <?= e($u['username']) ?>?">Delete</button>
                    <?php endif; ?>
                    <?php endif; ?>
                </td>
            </tr>
            <?php endforeach; ?>
            </tbody>
        </table>
        </div>

        <form class="js-admin row-form">
            <input type="hidden" name="action" value="user_create">
            <input name="username" placeholder="username" required>
            <input name="display_name" placeholder="display name (optional)">
            <input type="password" name="password" placeholder="password" autocomplete="new-password" required>
            <?php if (mail_enabled()): ?>
            <input type="email" name="email" placeholder="email (optional)" maxlength="254">
            <?php endif; ?>
            <select name="role">
                <?php foreach (assignable_roles($adminRank) as $key => $r): ?>
                    <option value="<?= e($key) ?>" <?= $key === role_default() ? 'selected' : '' ?>>
                        <?= e($r['label']) ?>
                    </option>
                <?php endforeach; ?>
            </select>
            <?php if (AUTH_ENABLE_GROUPS && $groups): ?>
            <span class="check-list inline">
                <?php foreach ($groups as $g): ?>
                    <label class="check"><input type="checkbox" name="group_ids[]" value="<?= (int)$g['id'] ?>">
                        <?= e(group_title($g)) ?></label>
                <?php endforeach; ?>
            </span>
            <?php endif; ?>
            <?php if (mail_enabled() && WELCOME_EMAIL): ?>
            <label class="check" title="Only sent when you fill the email field in">
                <input type="checkbox" name="send_welcome" value="1" checked>
                welcome email
            </label>
            <?php endif; ?>
            <button class="btn primary" type="submit">Add user</button>
        </form>
    </section>

    <!-- ============================== EMAIL ============================== -->
    <section class="panel" id="email">
        <div class="panel-head">
            <h2>Email</h2>
            <span class="badge <?= mail_enabled() ? 'ok' : 'off' ?>"><?= e($mailHow) ?></span>
            <?php if (twofa_available()): ?>
                <span class="badge role">two-step sign-in: <?= e(TWOFA_MODE) ?></span>
            <?php endif; ?>
        </div>
        <p class="muted small">
            Sign-in codes and welcome mail go out this way — change it with
            <code>MAIL_TRANSPORT</code> in <code>config.php</code>.
            <?php if (MAIL_TRANSPORT === 'log'): ?>
                Nothing is being delivered right now: each message is written to disk as a
                <code>.eml</code> file you can open. Sign-in codes still work — they are in the file.
            <?php elseif (!mail_enabled()): ?>
                Email is off, so two-step sign-in and the welcome mail are off with it.
            <?php endif; ?>
        </p>
        <?php if (mail_enabled()): ?>
        <form class="js-admin row-form">
            <input type="hidden" name="action" value="mail_test">
            <input type="email" name="to" placeholder="send a test message to…" maxlength="254"
                   value="<?= e($admin['email'] ?? '') ?>" required>
            <button class="btn primary" type="submit">Send test email</button>
        </form>
        <?php endif; ?>
    </section>

    <!-- ============================== GROUPS ============================== -->
    <?php if (AUTH_ENABLE_GROUPS): ?>
    <section class="panel" id="groups">
        <div class="panel-head">
            <h2>Groups</h2>
            <span class="small muted">flat tags — a user can be in several; use them with
                <code>in_group('name')</code> / <code>require_group('name')</code></span>
        </div>

        <div class="table-wrap">
        <table>
            <thead><tr>
                <th>Name</th><th>Shown as</th><th>Description</th><th>Colour</th>
                <th>Members</th><th class="actions">Actions</th>
            </tr></thead>
            <tbody>
            <?php if (!$groups): ?>
                <tr><td colspan="6" class="muted">No groups yet — create one below.</td></tr>
            <?php endif; ?>
            <?php foreach ($groups as $g):
                $gid = (int)$g['id'];
                $f   = 'gform-' . $gid;   // inputs live in other cells; the form attribute ties them together
            ?>
            <tr>
                <td><input class="mono" form="<?= $f ?>" name="name" value="<?= e($g['name']) ?>" size="14" required></td>
                <td><input form="<?= $f ?>" name="label" value="<?= e($g['label']) ?>" size="14"
                           placeholder="<?= e($g['name']) ?>"></td>
                <td><input form="<?= $f ?>" name="description" value="<?= e($g['description']) ?>"
                           placeholder="what this group is for"></td>
                <td>
                    <select form="<?= $f ?>" name="color">
                        <?php foreach (group_colors() as $key => $label): ?>
                            <option value="<?= e($key) ?>" <?= $g['color'] === $key ? 'selected' : '' ?>><?= e($label) ?></option>
                        <?php endforeach; ?>
                    </select>
                </td>
                <td>
                    <details class="members">
                        <summary><?= (int)$g['member_count'] ?> member<?= (int)$g['member_count'] === 1 ? '' : 's' ?></summary>
                        <ul class="member-list">
                            <?php foreach ($g['members'] as $m): ?>
                            <li>
                                <?= e($m['display_name'] !== '' ? $m['display_name'] : $m['username']) ?>
                                <span class="muted mono small"><?= e($m['username']) ?></span>
                                <span class="badge role"><?= e(role_label($m['role'])) ?></span>
                                <?= (int)$m['is_active'] === 1 ? '' : '<span class="badge off">disabled</span>' ?>
                            </li>
                            <?php endforeach; ?>
                            <?php if (!$g['members']): ?><li class="muted">nobody yet</li><?php endif; ?>
                        </ul>
                    </details>
                </td>
                <td class="actions">
                    <form class="js-admin" id="<?= $f ?>">
                        <input type="hidden" name="action" value="group_update">
                        <input type="hidden" name="id" value="<?= $gid ?>">
                        <button class="btn small" type="submit">Save</button>
                    </form>
                    <button type="button" class="btn small danger" data-action="group_delete" data-id="<?= $gid ?>"
                            data-confirm="Delete group '<?= e(group_title($g)) ?>'? Its <?= (int)$g['member_count'] ?> membership(s) go with it; the accounts stay.">Delete</button>
                </td>
            </tr>
            <?php endforeach; ?>
            </tbody>
        </table>
        </div>

        <form class="js-admin row-form">
            <input type="hidden" name="action" value="group_create">
            <input class="mono" name="name" placeholder="name-in-code, e.g. warehouse" required>
            <input name="label" placeholder="shown as (optional)">
            <input name="description" placeholder="description (optional)">
            <select name="color">
                <?php foreach (group_colors() as $key => $label): ?>
                    <option value="<?= e($key) ?>"><?= e($label) ?></option>
                <?php endforeach; ?>
            </select>
            <button class="btn primary" type="submit">Add group</button>
        </form>
    </section>
    <?php endif; ?>

    <!-- ============================== TOKENS (kiosk + API) ============================== -->
    <?php
    $kinds     = token_kinds();
    $showKind  = AUTH_ENABLE_API_TOKENS || array_filter($tokens, fn($t) => $t['kind'] === 'api');
    $tokTitle  = count($kinds) === 2 ? 'Tokens' : (isset($kinds['api']) ? 'API tokens' : 'Kiosk tokens');
    ?>
    <section class="panel" id="tokens">
        <div class="panel-head">
            <h2><?= e($tokTitle) ?></h2>
            <?php if (!$kinds): ?>
                <span class="badge off">kiosk logins and API tokens disabled in config.php</span>
            <?php endif; ?>
        </div>
        <?php if (isset($kinds['api'])): ?>
        <p class="small muted">API tokens (<code>AT-…</code>) authenticate devices and scripts on your API endpoints
            with an <code>Authorization: Bearer</code> header. They can never sign in to this site.</p>
        <?php endif; ?>

        <div id="token-reveal" class="token-reveal" hidden>
            <p><strong id="token-reveal-title">Token created — copy it now, it won't be shown again:</strong></p>
            <p><code id="new-token"></code> <button type="button" class="btn small" data-copy="#new-token">Copy token</button></p>
            <?php if (KIOSK_ALLOW_URL_LOGIN): ?>
            <div id="token-url-box" hidden>
                <p class="small muted">Kiosk auto-login URL — opens the kiosk view already signed in:</p>
                <p><code id="new-token-url" class="token-url small"></code>
                   <button type="button" class="btn small" data-copy="#new-token-url">Copy link</button></p>
            </div>
            <?php endif; ?>
            <div id="token-api-box" hidden>
                <p class="small muted">Test it — this endpoint answers with the token's label:</p>
                <p><code id="new-token-api" class="small"></code>
                   <button type="button" class="btn small" data-copy="#new-token-api">Copy command</button></p>
            </div>
        </div>

        <div class="table-wrap">
        <table>
            <thead><tr>
                <th>Label</th><?php if ($showKind): ?><th>Type</th><?php endif; ?><th>Status</th><th>Expires (UTC)</th>
                <th>Last used (UTC)</th><th>Last IP</th><th>Created (UTC)</th><th>Rotated (UTC)</th><th class="actions">Actions</th>
            </tr></thead>
            <tbody>
            <?php if (!$tokens): ?>
                <tr><td colspan="<?= $showKind ? 9 : 8 ?>" class="muted">No tokens yet.</td></tr>
            <?php endif; ?>
            <?php foreach ($tokens as $t): $isApi = $t['kind'] === 'api'; ?>
            <tr>
                <td><?= e($t['label']) ?></td>
                <?php if ($showKind): ?>
                <td><span class="badge <?= $isApi ? 'role' : 'kiosk' ?>"><?= $isApi ? 'API' : 'kiosk' ?></span></td>
                <?php endif; ?>
                <td><span class="badge <?= $t['is_active'] ? 'ok' : 'off' ?>"><?= $t['is_active'] ? 'active' : 'revoked' ?></span></td>
                <td class="muted"><?= e(fmt_utc($t['expires_at'])) ?></td>
                <td class="muted"><?= e(fmt_utc($t['last_used_at'])) ?></td>
                <td class="muted"><?= $t['last_used_ip'] !== '' ? e($t['last_used_ip']) : '—' ?></td>
                <td class="muted"><?= e(fmt_utc($t['created_at'])) ?></td>
                <td class="muted"><?= $t['rotated_at'] ? e(fmt_utc($t['rotated_at'])) : '—' ?></td>
                <td class="actions">
                    <button type="button" class="btn small" data-action="token_rotate" data-id="<?= (int)$t['id'] ?>"
                            data-confirm="<?= $isApi
                                ? "Rotate token '" . e($t['label']) . "'? The old token stops working at once — enter the new one on the device."
                                : "Rotate token '" . e($t['label']) . "'? The old token stops working and its devices are signed out — you get a new token to enter on them." ?>">Rotate</button>
                    <?php if ($t['is_active']): ?>
                        <button type="button" class="btn small" data-action="token_set_active" data-id="<?= (int)$t['id'] ?>"
                                data-active="0" data-confirm="Revoke token '<?= e($t['label']) ?>'? <?= $isApi ? 'Requests with it fail immediately.' : 'Devices using it are signed out immediately.' ?>">Revoke</button>
                    <?php else: ?>
                        <button type="button" class="btn small" data-action="token_set_active" data-id="<?= (int)$t['id'] ?>"
                                data-active="1">Re-enable</button>
                    <?php endif; ?>
                    <button type="button" class="btn small danger" data-action="token_delete" data-id="<?= (int)$t['id'] ?>"
                            data-confirm="Permanently delete token '<?= e($t['label']) ?>'?">Delete</button>
                </td>
            </tr>
            <?php endforeach; ?>
            </tbody>
        </table>
        </div>

        <?php if ($kinds): ?>
        <form class="js-admin row-form">
            <input type="hidden" name="action" value="token_create">
            <input name="label" placeholder="<?= isset($kinds['kiosk']) ? 'label, e.g. Lobby kiosk' : 'label, e.g. Sensor 1' ?>" required>
            <?php if (count($kinds) > 1): ?>
            <select name="kind" aria-label="Token type">
                <?php foreach ($kinds as $k => $label): ?>
                    <option value="<?= e($k) ?>"><?= e($label) ?></option>
                <?php endforeach; ?>
            </select>
            <?php else: ?>
            <input type="hidden" name="kind" value="<?= e((string)array_key_first($kinds)) ?>">
            <?php endif; ?>
            <input name="expires_days" type="number" min="1" placeholder="expires in days (empty = never)">
            <button class="btn primary" type="submit">Create token</button>
        </form>
        <?php endif; ?>
    </section>

    <!-- ============================== AUTH LOG ============================== -->
    <section class="panel" id="log">
        <div class="panel-head">
            <h2>Auth log</h2>
            <span class="filters">
                <?php foreach (array_filter(['all' => 'All', 'user' => 'Users', 'kiosk' => 'Kiosks',
                                'api' => AUTH_ENABLE_API_TOKENS ? 'API' : '',
                                'admin' => 'Admin actions', 'mail' => 'Email & 2FA',
                                'fail' => 'Failures']) as $key => $label): ?>
                    <a class="filter <?= $filter === $key ? 'active' : '' ?>"
                       href="<?= e(log_url(['f' => $key, 'p' => 1])) ?>"><?= e($label) ?></a>
                <?php endforeach; ?>
            </span>
        </div>

        <form method="get" class="log-search" action="#log">
            <input type="hidden" name="f" value="<?= e($filter) ?>">
            <input type="search" name="q" value="<?= e($search) ?>"
                   placeholder="Search user, IP, event or details…">
            <button class="btn" type="submit">Search</button>
            <?php if ($search !== ''): ?>
                <a class="btn small" href="<?= e(log_url(['q' => '', 'p' => 1])) ?>">Clear</a>
            <?php endif; ?>
            <a class="btn small" href="api/log_export.php?<?= e(http_build_query(['f' => $filter, 'q' => $search])) ?>">Export CSV</a>
        </form>

        <div class="table-wrap">
        <table class="log">
            <thead><tr>
                <th>Time (UTC)</th><th>Event</th><th>Type</th><th>Subject</th><th>IP</th><th>Details</th>
            </tr></thead>
            <tbody>
            <?php if (!$log): ?>
                <tr><td colspan="6" class="muted">Nothing matches.</td></tr>
            <?php endif; ?>
            <?php foreach ($log as $row):
                $bad = str_ends_with($row['event'], '_fail') || $row['event'] === 'session_revoked';
            ?>
            <tr>
                <td class="muted mono"><?= e(fmt_utc($row['created_at'])) ?></td>
                <td><span class="badge <?= $bad ? 'off' : ($row['event'] === 'login_ok' ? 'ok' : '') ?>"><?= e($row['event']) ?></span></td>
                <td><?= e($row['auth_type']) ?></td>
                <td><?= e($row['subject']) ?></td>
                <td class="mono muted"><?= e($row['ip']) ?></td>
                <td class="muted" title="<?= e($row['user_agent']) ?>"><?= e($row['details']) ?></td>
            </tr>
            <?php endforeach; ?>
            </tbody>
        </table>
        </div>

        <div class="pager">
            <span class="small muted">
                <?= $total ?> entr<?= $total === 1 ? 'y' : 'ies' ?><?= $search !== '' ? ' matching' : '' ?>
                <?php if ($pages > 1): ?>· page <?= $page ?> of <?= $pages ?><?php endif; ?>
                <?= LOG_RETENTION_DAYS > 0 ? '· older than ' . LOG_RETENTION_DAYS . ' days is purged automatically' : '' ?>
            </span>
            <?php if ($pages > 1): ?>
            <span class="pager-links">
                <?php if ($page > 1): ?>
                    <a class="btn small" href="<?= e(log_url(['p' => $page - 1])) ?>">← Newer</a>
                <?php endif; ?>
                <?php if ($page < $pages): ?>
                    <a class="btn small" href="<?= e(log_url(['p' => $page + 1])) ?>">Older →</a>
                <?php endif; ?>
            </span>
            <?php endif; ?>
        </div>
    </section>

</main>

<!-- password dialog, replaces the old window.prompt -->
<dialog id="password-dialog">
    <form method="dialog" id="password-form">
        <h3>Set a new password</h3>
        <p class="muted small">for <strong id="pw-username"></strong> — they will be signed out of every device.</p>
        <label>New password <span class="muted">(min 8 characters)</span>
            <input type="password" id="pw-new" autocomplete="new-password" required>
        </label>
        <label>Repeat password
            <input type="password" id="pw-new2" autocomplete="new-password" required>
        </label>
        <p class="msg error" id="pw-error" hidden></p>
        <menu>
            <button class="btn" value="cancel" type="submit">Cancel</button>
            <button class="btn primary" id="pw-save" value="save" type="button">Set password</button>
        </menu>
    </form>
</dialog>

<!-- address an admin sets on someone else's behalf -->
<dialog id="email-dialog">
    <form method="dialog" id="email-form">
        <h3>Email address</h3>
        <p class="muted small">for <strong id="em-username"></strong> — where sign-in codes and the
            welcome mail go. An address you type here counts as unconfirmed until its owner
            confirms it on their own account page.</p>
        <label>Address <span class="muted">(empty removes it, and turns their 2FA off)</span>
            <input type="email" id="em-address" autocomplete="off" maxlength="254">
        </label>
        <?php if (WELCOME_EMAIL): ?>
        <label class="check"><input type="checkbox" id="em-welcome"> Send the welcome email now</label>
        <?php endif; ?>
        <p class="msg error" id="em-error" hidden></p>
        <menu>
            <button class="btn" value="cancel" type="submit">Cancel</button>
            <button class="btn primary" id="em-save" value="save" type="button">Save</button>
        </menu>
    </form>
</dialog>

<?php if (AUTH_ENABLE_GROUPS): ?>
<!-- per-user group membership -->
<dialog id="groups-dialog">
    <form method="dialog" id="groups-form">
        <h3>Groups</h3>
        <p class="muted small">for <strong id="gr-username"></strong> — a user can be in any number of them.</p>
        <div class="check-list" id="gr-list">
            <?php foreach ($groups as $g): ?>
            <label class="check">
                <input type="checkbox" value="<?= (int)$g['id'] ?>">
                <?= group_badge($g) ?>
                <?php if ($g['description'] !== ''): ?>
                    <span class="muted small"><?= e($g['description']) ?></span>
                <?php endif; ?>
            </label>
            <?php endforeach; ?>
        </div>
        <p class="msg error" id="gr-error" hidden></p>
        <menu>
            <button class="btn" value="cancel" type="submit">Cancel</button>
            <button class="btn primary" id="gr-save" value="save" type="button">Save groups</button>
        </menu>
    </form>
</dialog>
<?php endif; ?>

<script src="assets/admin.js"></script>
</body>
</html>
