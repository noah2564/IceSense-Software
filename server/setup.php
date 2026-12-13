<?php
/** First-run wizard: creates the initial admin account, then signs it in.
 *  Only reachable while the users table is empty. With a SETUP_KEY in
 *  config.php it also asks for that key, so a public install cannot be
 *  claimed by whoever finds it first. */

require_once __DIR__ . '/lib/auth.php';

if (user_count() > 0) redirect('index.php');

$error = null;
if ($_SERVER['REQUEST_METHOD'] === 'POST') {
    if (!hash_equals(csrf_token(), $_POST['csrf'] ?? '')) {
        $error = 'Session expired — try again.';
    } elseif ($block = rate_limit_blocked()) {
        $error = $block;
    } elseif (!setup_key_ok((string)($_POST['setup_key'] ?? ''))) {
        log_event('login_fail', 'system', 'setup', 'wrong setup key');
        $error = 'Wrong setup key.';
    } else {
        $u  = trim($_POST['username'] ?? '');
        $p  = $_POST['password'] ?? '';
        $p2 = $_POST['password2'] ?? '';
        $email = trim($_POST['email'] ?? '');
        $error = validate_username($u) ?? validate_password($p);
        if ($error === null && $email !== '') $error = validate_email($email);
        if ($error === null && $p !== $p2) $error = 'Passwords do not match.';
        if ($error === null) {
            create_user($u, $p, trim($_POST['display_name'] ?? ''), role_top(), [], $email);
            log_event('setup', 'system', $u, 'admin account created via setup wizard');
            // With two-factor on, this signs in only as far as the code step,
            // which index.php then shows.
            [$ok, ] = login_user($u, $p);
            redirect($ok ? 'admin.php' : 'index.php');
        }
    }
}
?>
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Setup — <?= e(APP_NAME) ?></title>
<link rel="stylesheet" href="assets/style.css">
<script src="assets/theme.js"></script>
</head>
<body class="centered">
<button type="button" class="theme-toggle floating" aria-label="Switch theme"></button>
<main class="auth-card">
    <h1><?= e(APP_NAME) ?></h1>
    <p class="muted">First run — create the <?= e(role_label(role_top())) ?> account</p>

    <form method="post" class="auth-form">
        <input type="hidden" name="csrf" value="<?= e(csrf_token()) ?>">
        <?php if (SETUP_KEY !== ''): ?>
        <label>Setup key <span class="muted">(SETUP_KEY in the server's config)</span>
            <input type="password" name="setup_key" autocomplete="off" required>
        </label>
        <?php endif; ?>
        <label>Username
            <input name="username" value="<?= e($_POST['username'] ?? '') ?>" autocomplete="username" required autofocus>
        </label>
        <label>Display name <span class="muted">(optional)</span>
            <input name="display_name" value="<?= e($_POST['display_name'] ?? '') ?>">
        </label>
        <?php if (mail_enabled()): ?>
        <label>Email <span class="muted">(optional<?= TWOFA_MODE === 'required' ? ', and this app signs in with emailed codes' : '' ?>)</span>
            <input type="email" name="email" value="<?= e($_POST['email'] ?? '') ?>"
                   autocomplete="email" maxlength="254">
        </label>
        <?php endif; ?>
        <label>Password <span class="muted">(min 8 characters)</span>
            <input type="password" name="password" autocomplete="new-password" required>
        </label>
        <label>Repeat password
            <input type="password" name="password2" autocomplete="new-password" required>
        </label>
        <button class="btn primary" type="submit">Create admin &amp; sign in</button>
    </form>

    <p class="msg error" <?= $error === null ? 'hidden' : '' ?>><?= e((string)$error) ?></p>
</main>
</body>
</html>
