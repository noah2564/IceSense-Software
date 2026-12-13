<?php
/** Self-service account page: any signed-in user can change their own
 *  password and display name here, without an admin. */

require_once __DIR__ . '/lib/auth.php';
$auth = require_login(['user']);

$st = db()->prepare('SELECT username, display_name, role, email, email_verified_at, twofa_enabled,
                            created_at, last_login_at
                     FROM users WHERE id = ?');
$st->execute([$auth['id']]);
$me = $st->fetch();

$myGroups = user_groups((int)$auth['id']);   // full rows, ready to display

$verified     = $me['email_verified_at'] !== null;
$pendingEmail = email_verify_pending((int)$auth['id']);   // address typed, code not entered yet
$devices      = twofa_available() ? twofa_devices((int)$auth['id']) : [];
$twofaOn      = twofa_enabled_for($me);
?>
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="csrf" content="<?= e(csrf_token()) ?>">
<title>My account — <?= e(APP_NAME) ?></title>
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
        <a href="admin.php">Users &amp; tokens</a><?php endif; ?>
        <a href="account.php" class="active" aria-current="page">Account</a>
        <span class="muted"><?= e($auth['display_name']) ?></span>
        <a class="btn small" href="logout.php">Log out</a>
        <button type="button" class="theme-toggle" aria-label="Switch theme"></button>
    </nav>
</header>

<main class="container narrow">

    <?php if (using_default_password($auth)): ?>
    <p class="msg warn">You're still using the default password — change it below.</p>
    <?php endif; ?>

    <?php if (twofa_setup_needed($auth)): ?>
    <p class="msg warn">This app signs everyone in with an emailed code. Add your email
        address below — until you do, your password is the only thing protecting this account.</p>
    <?php endif; ?>

    <section class="panel">
        <h2>My account</h2>
        <table class="kv">
            <tr><th>Username</th><td><?= e($me['username']) ?></td></tr>
            <tr><th>Level</th>
                <td><span class="badge role"><?= e(role_label($me['role'])) ?></span></td></tr>
            <?php if (AUTH_ENABLE_GROUPS): ?>
            <tr><th>Groups</th>
                <td>
                    <?= group_badges($myGroups, 'not in any group') ?>
                    <?php foreach ($myGroups as $g): ?>
                        <?php if ($g['description'] !== ''): ?>
                            <div class="small muted"><?= e(group_title($g)) ?> — <?= e($g['description']) ?></div>
                        <?php endif; ?>
                    <?php endforeach; ?>
                </td></tr>
            <?php endif; ?>
            <tr><th>Email</th>
                <td>
                    <?php if ($me['email'] === ''): ?>
                        <span class="muted">none</span>
                    <?php else: ?>
                        <?= e($me['email']) ?>
                        <span class="badge <?= $verified ? 'ok' : 'off' ?>">
                            <?= $verified ? 'confirmed' : 'not confirmed' ?></span>
                    <?php endif; ?>
                </td></tr>
            <tr><th>Member since</th><td class="muted"><?= e(fmt_utc($me['created_at'])) ?> UTC</td></tr>
            <tr><th>Last login</th><td class="muted"><?= e(fmt_utc($me['last_login_at'])) ?> UTC</td></tr>
        </table>
    </section>

    <section class="panel">
        <h2>Change password</h2>
        <form class="js-account auth-form" data-action="change_password" autocomplete="off">
            <input type="hidden" name="username" value="<?= e($me['username']) ?>" autocomplete="username">
            <label>Current password
                <input type="password" name="current_password" autocomplete="current-password" required>
            </label>
            <label>New password <span class="muted">(min 8 characters)</span>
                <input type="password" name="new_password" autocomplete="new-password" required>
            </label>
            <label>Repeat new password
                <input type="password" name="new_password2" autocomplete="new-password" required>
            </label>
            <label class="check">
                <input type="checkbox" name="sign_out_others" value="1" checked>
                Sign out my other devices
            </label>
            <button class="btn primary" type="submit">Change password</button>
        </form>
    </section>

    <section class="panel">
        <h2>Display name</h2>
        <form class="js-account row-form" data-action="change_display_name">
            <input name="display_name" value="<?= e($me['display_name']) ?>" placeholder="shown in the top bar" maxlength="60">
            <button class="btn primary" type="submit">Save</button>
        </form>
    </section>

    <?php if (mail_enabled()): ?>
    <section class="panel">
        <h2>Email address</h2>
        <p class="muted small">
            <?= twofa_available()
                ? 'Where your sign-in codes are sent. Changing it needs your password, and the new address has to be confirmed before it takes over.'
                : 'Used for messages from this app. Changing it needs your password, and the new address has to be confirmed.' ?>
        </p>

        <?php if ($pendingEmail): ?>
        <p class="msg warn">We emailed a code to <strong><?= e($pendingEmail['email']) ?></strong>.
            Enter it here to switch to that address — nothing changes until you do.</p>
        <form class="js-account row-form" data-action="verify_email">
            <input name="code" class="mono" inputmode="numeric" pattern="[0-9]*" spellcheck="false"
                   maxlength="<?= (int)TWOFA_CODE_LENGTH ?>" placeholder="code from the email" required autofocus>
            <button class="btn primary" type="submit">Confirm address</button>
            <button class="btn" type="button" data-account-action="cancel_email_change">Cancel</button>
        </form>
        <?php endif; ?>

        <form class="js-account auth-form" data-action="set_email" autocomplete="off">
            <input type="hidden" name="username" value="<?= e($me['username']) ?>" autocomplete="username">
            <label><?= $me['email'] === '' ? 'Email address' : 'New email address' ?>
                <input type="email" name="email" placeholder="you@example.com"
                       maxlength="254" required <?= $me['email'] !== '' && !$verified ? 'value="' . e($me['email']) . '"' : '' ?>>
            </label>
            <label>Your password <span class="muted">(so nobody else can move your codes)</span>
                <input type="password" name="current_password" autocomplete="current-password" required>
            </label>
            <button class="btn primary" type="submit">Send a confirmation code</button>
        </form>
        <?php if ($me['email'] !== '' && !$verified): ?>
        <p class="small muted">Not confirmed yet? Enter the same address again to get a fresh code.</p>
        <?php endif; ?>
    </section>
    <?php endif; ?>

    <?php if (twofa_available()): ?>
    <section class="panel">
        <div class="panel-head">
            <h2>Two-step sign-in</h2>
            <span class="badge <?= $twofaOn ? 'ok' : 'off' ?>"><?= $twofaOn ? 'on' : 'off' ?></span>
        </div>
        <p class="muted small">After your password, we email you a
            <?= (int)TWOFA_CODE_LENGTH ?>-digit code and ask for it. A stolen password
            is then not enough to get in.</p>

        <?php if (TWOFA_MODE === 'required'): ?>
            <p class="small">This app requires it for every account with a confirmed email address,
                so there is nothing to switch here.</p>
        <?php elseif (!$verified): ?>
            <p class="small">Confirm an email address above first — codes have to have somewhere to go.</p>
        <?php elseif ((int)$me['twofa_enabled'] === 1): ?>
            <form class="js-account row-form" data-action="twofa_disable" autocomplete="off">
                <input type="password" name="current_password" placeholder="your password"
                       autocomplete="current-password" required>
                <button class="btn" type="submit">Turn off</button>
            </form>
        <?php else: ?>
            <p><button class="btn primary" type="button" data-account-action="twofa_enable">Turn on</button></p>
        <?php endif; ?>

        <?php if (TWOFA_TRUST_DEVICE_DAYS > 0 && $devices): ?>
        <h3>Devices that skip the code</h3>
        <div class="table-wrap">
        <table>
            <thead><tr><th>Device</th><th>Trusted (UTC)</th><th>Last used (UTC)</th><th>Until (UTC)</th></tr></thead>
            <tbody>
            <?php foreach ($devices as $d): ?>
                <tr>
                    <td><?= e($d['label']) ?></td>
                    <td class="muted"><?= e(fmt_utc($d['created_at'])) ?></td>
                    <td class="muted"><?= e(fmt_utc($d['last_used_at'])) ?></td>
                    <td class="muted"><?= e(fmt_utc($d['expires_at'])) ?></td>
                </tr>
            <?php endforeach; ?>
            </tbody>
        </table>
        </div>
        <p><button class="btn" type="button" data-account-action="forget_devices"
                data-confirm="Ask for a code on every device again?">Forget these devices</button></p>
        <?php endif; ?>
    </section>
    <?php endif; ?>

    <p id="msg" class="msg" hidden></p>
</main>
<script src="assets/account.js"></script>
</body>
</html>
