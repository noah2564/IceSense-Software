<?php
require_once __DIR__ . '/lib/auth.php';

// Already signed in → go to the app.
if ($auth = current_auth()) {
    redirect($auth['type'] === 'kiosk' ? REDIRECT_KIOSK : REDIRECT_USER);
}

// Kiosk auto-login via URL:  index.php?token=KT-...
$urlError = null;
if (AUTH_ENABLE_KIOSKS && KIOSK_ALLOW_URL_LOGIN && ($_GET['token'] ?? '') !== '') {
    [$ok, $err] = login_kiosk($_GET['token']);
    if ($ok) redirect(REDIRECT_KIOSK);
    $urlError = $err;
}

// First run: no users yet → setup wizard creates the initial admin.
if (user_count() === 0) redirect('setup.php');

// A login waiting for its emailed code. Rendered here as well as by login.js
// so that reloading the page — or arriving from setup.php — keeps the step.
$pending   = twofa_pending();
$resendIn  = $pending ? max(0, TWOFA_RESEND_COOLDOWN - (time() - (int)$pending['sent_at'])) : 0;

$tabs      = AUTH_ENABLE_USERS && AUTH_ENABLE_KIOSKS && !$pending;
$anyMethod = AUTH_ENABLE_USERS || AUTH_ENABLE_KIOSKS;

// The user form is rendered even in kiosk-only mode (hidden behind the
// "Admin sign-in" link) so admins can always reach the admin panel.
$userFormHidden  = !AUTH_ENABLE_USERS || (bool)$pending;
$kioskFormHidden = $tabs || (bool)$pending;   // with both methods on, the kiosk tab starts hidden
?>
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="csrf" content="<?= e(csrf_token()) ?>">
<title>Sign in — <?= e(APP_NAME) ?></title>
<link rel="stylesheet" href="assets/style.css">
<script src="assets/theme.js"></script>
</head>
<body class="centered">
<button type="button" class="theme-toggle floating" aria-label="Switch theme"></button>
<main class="auth-card">
    <h1><?= e(APP_NAME) ?></h1>
    <p class="muted"><?= $pending ? 'One more step' : 'Sign in to continue' ?></p>

    <?php if ($tabs): ?>
    <div class="tabs">
        <button type="button" class="tab active" data-target="form-user">User</button>
        <button type="button" class="tab" data-target="form-kiosk">Kiosk</button>
    </div>
    <?php endif; ?>

    <?php if ($anyMethod): ?>
    <form id="form-user" method="post" class="auth-form js-login" data-action="user_login" <?= $userFormHidden ? 'hidden' : '' ?>>
        <label>Username
            <input name="username" autocomplete="username" required <?= $userFormHidden ? '' : 'autofocus' ?>>
        </label>
        <label>Password
            <input type="password" name="password" autocomplete="current-password" required>
        </label>
        <?php if (REMEMBER_ME_ENABLED): ?>
        <label class="check">
            <input type="checkbox" name="remember" value="1">
            Stay signed in on this device
        </label>
        <?php endif; ?>
        <button class="btn primary" type="submit">Sign in</button>
    </form>
    <?php endif; ?>

    <?php if (AUTH_ENABLE_KIOSKS): ?>
    <form id="form-kiosk" method="post" class="auth-form js-login" data-action="kiosk_login" <?= $kioskFormHidden ? 'hidden' : '' ?>>
        <label>Kiosk token
            <input name="token" class="mono" placeholder="KT-…" autocomplete="off"
                   spellcheck="false" required <?= $kioskFormHidden || !$userFormHidden ? '' : 'autofocus' ?>>
        </label>
        <button class="btn primary" type="submit">Connect kiosk</button>
    </form>
    <?php endif; ?>

    <?php if (twofa_available()): ?>
    <form id="form-2fa" method="post" class="auth-form js-login" data-action="twofa_verify"
          data-resend-in="<?= (int)$resendIn ?>" <?= $pending ? '' : 'hidden' ?>>
        <p class="small muted">We emailed a <?= (int)TWOFA_CODE_LENGTH ?>-digit code to
            <strong class="twofa-email"><?= e($pending['email'] ?? '') ?></strong>.
            It expires in <?= max(1, (int)round(TWOFA_CODE_TTL / 60)) ?> minutes.</p>
        <label>Sign-in code
            <input name="code" class="mono code-input" inputmode="numeric" pattern="[0-9]*"
                   autocomplete="one-time-code" spellcheck="false"
                   maxlength="<?= (int)TWOFA_CODE_LENGTH ?>" required <?= $pending ? 'autofocus' : '' ?>>
        </label>
        <?php if (TWOFA_TRUST_DEVICE_DAYS > 0): ?>
        <label class="check">
            <input type="checkbox" name="trust_device" value="1">
            Don't ask on this device for <?= (int)TWOFA_TRUST_DEVICE_DAYS ?> days
        </label>
        <?php endif; ?>
        <button class="btn primary" type="submit">Confirm and sign in</button>
        <p class="small center muted">
            <a href="#" id="twofa-resend">Send a new code</a> ·
            <a href="#" id="twofa-cancel">Start over</a>
        </p>
    </form>
    <?php endif; ?>

    <p id="msg" class="msg error" <?= $urlError === null ? 'hidden' : '' ?>><?= e((string)$urlError) ?></p>

    <?php if (!AUTH_ENABLE_USERS && AUTH_ENABLE_KIOSKS && !$pending): ?>
    <p class="small muted center"><a href="#" id="admin-link">Admin sign-in</a></p>
    <?php endif; ?>

    <?php if (!$anyMethod): ?>
    <p class="msg error">No login methods are enabled — edit <code>config.php</code>.</p>
    <?php endif; ?>
</main>
<script src="assets/login.js"></script>
</body>
</html>
