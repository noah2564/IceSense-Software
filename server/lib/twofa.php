<?php
/**
 * Two-factor login by email.
 *
 * A correct password is only step one: login_user() hands over to
 * twofa_start(), which mails a numeric code and parks the attempt in
 * $_SESSION['twofa']. No session exists until twofa_verify() accepts the
 * code, so a stolen password on its own opens nothing.
 *
 * Codes are stored as hashes, expire after TWOFA_CODE_TTL, are replaced (not
 * added to) whenever a new one is sent, and die after TWOFA_MAX_ATTEMPTS
 * wrong guesses. The same machinery confirms an address a user types on their
 * own account page — purpose 'email_verify' instead of 'twofa'.
 *
 * "Don't ask again on this device" stores a random token in its own cookie
 * and the hash in trusted_devices; signing out everywhere drops those too.
 *
 * Part of the auth core — lib/auth.php loads it, and login_finish() (which
 * actually builds the session) lives there.
 */

require_once __DIR__ . '/mail.php';

/** Own cookie, named after the session so two apps on one host don't clash. */
const TWOFA_DEVICE_COOKIE = SESSION_NAME . '_device';

/* ---------------- is it on? ---------------- */

/** Two-factor is possible at all: switched on in config, and mail can leave. */
function twofa_available(): bool
{
    return TWOFA_MODE !== 'off' && mail_enabled();
}

/** True when users decide for themselves (the account page shows a switch). */
function twofa_optional(): bool
{
    return twofa_available() && TWOFA_MODE !== 'required';
}

/**
 * Does this account have to pass a code? 'required' covers everyone who has
 * an address on file — an account without one can still sign in, otherwise
 * the seeded admin would be locked out of a fresh install.
 */
function twofa_enabled_for(array $user): bool
{
    if (!twofa_available() || !valid_email((string)($user['email'] ?? ''))) return false;
    return TWOFA_MODE === 'required' || (int)($user['twofa_enabled'] ?? 0) === 1;
}

/** Drives the "add an address" nag in 'required' mode. */
function twofa_setup_needed(?array $auth): bool
{
    return $auth !== null
        && ($auth['type'] ?? '') === 'user'
        && TWOFA_MODE === 'required'
        && mail_enabled()
        && !valid_email((string)($auth['email'] ?? ''));
}

/* ---------------- codes ---------------- */

/**
 * Replaces any code this user still has for $purpose with a fresh one.
 * @return string the plaintext code — mail it, never store it
 */
function twofa_code_new(int $userId, string $purpose, string $email): string
{
    $length = min(10, max(4, TWOFA_CODE_LENGTH));
    $code   = str_pad((string)random_int(0, 10 ** $length - 1), $length, '0', STR_PAD_LEFT);

    db()->prepare('DELETE FROM email_codes WHERE user_id = ? AND purpose = ?')
        ->execute([$userId, $purpose]);
    db()->prepare('INSERT INTO email_codes (user_id, purpose, code_hash, email, expires_at)
                   VALUES (?,?,?,?,?)')
        ->execute([$userId, $purpose, password_hash($code, PASSWORD_DEFAULT), $email,
                   gmdate('Y-m-d H:i:s', time() + TWOFA_CODE_TTL)]);

    twofa_purge_expired();
    return $code;
}

/**
 * Checks a typed code and burns it on success. Wrong guesses are counted on
 * the row itself, so the code dies whether or not the attacker keeps the
 * session — no lockout of the account, just of that code.
 *
 * @return array{0: bool, 1: ?string, 2: ?array}  [ok, error, the code row]
 */
function twofa_code_check(int $userId, string $purpose, string $code): array
{
    $code = trim($code);
    if ($code === '') return [false, 'Enter the code from the email.', null];

    $st = db()->prepare("SELECT * FROM email_codes
                         WHERE user_id = ? AND purpose = ? AND consumed_at IS NULL
                           AND expires_at > ?
                         ORDER BY id DESC LIMIT 1");
    $st->execute([$userId, $purpose, gmdate('Y-m-d H:i:s')]);
    $row = $st->fetch();

    if (!$row) return [false, 'That code has expired. Ask for a new one.', null];

    if ((int)$row['attempts'] >= TWOFA_MAX_ATTEMPTS) {
        twofa_code_consume((int)$row['id']);
        return [false, 'Too many wrong codes — ask for a new one.', null];
    }

    if (!password_verify($code, $row['code_hash'])) {
        db()->prepare('UPDATE email_codes SET attempts = attempts + 1 WHERE id = ?')
            ->execute([$row['id']]);
        $left = TWOFA_MAX_ATTEMPTS - (int)$row['attempts'] - 1;
        return [false, $left > 0
            ? "That code is not right — $left " . ($left === 1 ? 'try' : 'tries') . ' left.'
            : 'That code is not right, and it has now expired. Ask for a new one.', null];
    }

    twofa_code_consume((int)$row['id']);
    return [true, null, $row];
}

function twofa_code_consume(int $id): void
{
    db()->prepare('UPDATE email_codes SET consumed_at = ' . sql_now() . ' WHERE id = ?')->execute([$id]);
}

/** Housekeeping: used and long-expired codes are of no interest. */
function twofa_purge_expired(): void
{
    // Cutoffs come from PHP, so the same two queries run on either driver.
    db()->prepare('DELETE FROM email_codes WHERE expires_at < ?')
        ->execute([gmdate('Y-m-d H:i:s', time() - 86400)]);
    db()->prepare('DELETE FROM trusted_devices WHERE expires_at < ?')
        ->execute([gmdate('Y-m-d H:i:s')]);
}

/* ---------------- the pending login ---------------- */

/**
 * Called by login_user() once the password checks out. Mails a code and parks
 * the attempt; the caller shows the code form.
 *
 * @return array{0: bool, 1: ?string}  [code sent, error message]
 */
function twofa_start(array $user, bool $remember): array
{
    $code = twofa_code_new((int)$user['id'], 'twofa', (string)$user['email']);
    [$sent, $err] = send_twofa_mail($user, $code);

    if (!$sent) {
        // Fail closed: no code delivered, no session. Rescue is in config.php.
        db()->prepare("DELETE FROM email_codes WHERE user_id = ? AND purpose = 'twofa'")
            ->execute([(int)$user['id']]);
        log_event('twofa_send_fail', 'user', $user['username'], (string)$err);
        return [false, "We could not send your sign-in code ($err). "
                     . 'Please tell whoever runs this app.'];
    }

    $_SESSION['twofa'] = [
        'user_id'    => (int)$user['id'],
        'username'   => $user['username'],
        'remember'   => $remember,
        'email'      => mask_email((string)$user['email']),
        'expires_at' => time() + TWOFA_CODE_TTL,
        'sent_at'    => time(),
    ];
    log_event('twofa_sent', 'user', $user['username'], 'code mailed to ' . mask_email((string)$user['email']));
    return [true, null];
}

/** The parked login attempt, or null when there is none (or it timed out). */
function twofa_pending(): ?array
{
    $p = $_SESSION['twofa'] ?? null;
    if (!$p) return null;
    if (time() > ($p['expires_at'] ?? 0)) { unset($_SESSION['twofa']); return null; }
    return $p;
}

/** How long the person still has, for the "expires in …" line. */
function twofa_seconds_left(?array $pending = null): int
{
    $pending ??= twofa_pending();
    return $pending === null ? 0 : max(0, (int)$pending['expires_at'] - time());
}

function twofa_cancel(): void
{
    if (isset($_SESSION['twofa'])) unset($_SESSION['twofa']);
}

/**
 * Second step of the login. On success the real session is created here, so
 * the caller can redirect exactly as it would after a one-step login.
 *
 * @return array{0: bool, 1: ?string}  [signed in, error message]
 */
function twofa_verify(string $code, bool $trustDevice = false): array
{
    $pending = twofa_pending();
    if (!$pending) return [false, 'This took too long — sign in again.'];
    if ($block = rate_limit_blocked()) return [false, $block];

    $st = db()->prepare('SELECT * FROM users WHERE id = ?');
    $st->execute([$pending['user_id']]);
    $user = $st->fetch();

    // The account can have been disabled or deleted since the password step.
    if (!$user || (int)$user['is_active'] !== 1) {
        twofa_cancel();
        log_event('login_fail', 'user', (string)$pending['username'], 'account gone or disabled mid-login');
        return [false, 'That account can no longer sign in.'];
    }

    [$ok, $err] = twofa_code_check((int)$user['id'], 'twofa', $code);
    if (!$ok) {
        log_event('twofa_fail', 'user', $user['username'], (string)$err);
        return [false, $err];
    }

    twofa_cancel();
    if ($trustDevice) twofa_trust_device((int)$user['id']);

    login_finish($user, (bool)$pending['remember'], $trustDevice ? '2FA, device trusted' : '2FA');
    return [true, null];
}

/** "Send it again", with a cooldown so the inbox cannot be flooded. */
function twofa_resend(): array
{
    $pending = twofa_pending();
    if (!$pending) return [false, 'This took too long — sign in again.'];

    $wait = TWOFA_RESEND_COOLDOWN - (time() - (int)$pending['sent_at']);
    if ($wait > 0) return [false, "Please wait $wait more second" . ($wait === 1 ? '' : 's') . '.'];

    $st = db()->prepare('SELECT * FROM users WHERE id = ?');
    $st->execute([$pending['user_id']]);
    $user = $st->fetch();
    if (!$user || (int)$user['is_active'] !== 1) {
        twofa_cancel();
        return [false, 'That account can no longer sign in.'];
    }

    [$ok, $err] = twofa_start($user, (bool)$pending['remember']);
    return $ok ? [true, 'A new code is on its way.'] : [false, $err];
}

/**
 * An address the user typed but has not confirmed yet — the row carries the
 * pending address, so users.email keeps the old one until the code arrives.
 */
function email_verify_pending(int $userId): ?array
{
    $st = db()->prepare("SELECT * FROM email_codes
                         WHERE user_id = ? AND purpose = 'email_verify'
                           AND consumed_at IS NULL AND expires_at > ?
                         ORDER BY id DESC LIMIT 1");
    $st->execute([$userId, gmdate('Y-m-d H:i:s')]);
    return $st->fetch() ?: null;
}

/* ---------------- trusted devices ---------------- */

/** Is this browser one the user told us to stop asking about? */
function twofa_device_trusted(int $userId): bool
{
    if (TWOFA_TRUST_DEVICE_DAYS <= 0) return false;
    $token = $_COOKIE[TWOFA_DEVICE_COOKIE] ?? '';
    if ($token === '') return false;

    $st = db()->prepare('SELECT id FROM trusted_devices
                         WHERE user_id = ? AND token_hash = ? AND expires_at > ?');
    $st->execute([$userId, hash('sha256', $token), gmdate('Y-m-d H:i:s')]);
    $id = $st->fetchColumn();
    if (!$id) return false;

    db()->prepare('UPDATE trusted_devices SET last_used_at = ' . sql_now() . ' WHERE id = ?')
        ->execute([$id]);
    return true;
}

/** Remembers this browser for TWOFA_TRUST_DEVICE_DAYS. */
function twofa_trust_device(int $userId): void
{
    if (TWOFA_TRUST_DEVICE_DAYS <= 0) return;

    $token   = bin2hex(random_bytes(32));
    $expires = time() + TWOFA_TRUST_DEVICE_DAYS * 86400;

    db()->prepare('INSERT INTO trusted_devices (user_id, token_hash, label, expires_at) VALUES (?,?,?,?)')
        ->execute([$userId, hash('sha256', $token), sql_fit(device_label(), 190),
                   gmdate('Y-m-d H:i:s', $expires)]);

    setcookie(TWOFA_DEVICE_COOKIE, $token, [
        'expires'  => $expires,
        'path'     => '/',
        'httponly' => true,
        'samesite' => 'Lax',
        'secure'   => is_https(),
    ]);
}

/** Devices this user has trusted, newest first. */
function twofa_devices(int $userId): array
{
    $st = db()->prepare('SELECT * FROM trusted_devices WHERE user_id = ? AND expires_at > ?
                         ORDER BY id DESC');
    $st->execute([$userId, gmdate('Y-m-d H:i:s')]);
    return $st->fetchAll();
}

/** Drops every trusted device of a user — the next login asks for a code again. */
function twofa_forget_devices(int $userId): int
{
    $st = db()->prepare('DELETE FROM trusted_devices WHERE user_id = ?');
    $st->execute([$userId]);
    return $st->rowCount();
}

/** Rough "Chrome on Windows", just so the list means something to a person. */
function device_label(): string
{
    $ua = client_agent();
    if ($ua === '') return 'Unknown device';

    $browser = 'Browser';
    foreach (['Edg' => 'Edge', 'OPR' => 'Opera', 'Chrome' => 'Chrome', 'Firefox' => 'Firefox',
              'Safari' => 'Safari'] as $needle => $name) {
        if (str_contains($ua, $needle)) { $browser = $name; break; }
    }
    $os = 'device';
    foreach (['Windows' => 'Windows', 'iPhone' => 'iPhone', 'iPad' => 'iPad', 'Android' => 'Android',
              'Mac OS X' => 'macOS', 'Macintosh' => 'macOS', 'Linux' => 'Linux'] as $needle => $name) {
        if (str_contains($ua, $needle)) { $os = $name; break; }
    }
    return "$browser on $os";
}

/* ---------------- account settings ---------------- */

/** Turns the second step on or off for one account. */
function twofa_set_enabled(int $userId, bool $on): void
{
    db()->prepare('UPDATE users SET twofa_enabled = ? WHERE id = ?')->execute([$on ? 1 : 0, $userId]);
    if (!$on) twofa_forget_devices($userId);
}

/**
 * Stores an address. $verified says whether we know it works: true after the
 * owner typed a code from it, false when an admin simply filled it in.
 */
function user_set_email(int $userId, string $email, bool $verified = false): void
{
    $email = trim($email);
    db()->prepare('UPDATE users SET email = ?, email_verified_at = ' . ($verified ? sql_now() : 'NULL')
                  . ' WHERE id = ?')
        ->execute([sql_fit($email, 255), $userId]);

    // An address nobody has confirmed is no basis for a second factor.
    if ($email === '') twofa_set_enabled($userId, false);
}

function user_by_id(int $userId): ?array
{
    $st = db()->prepare('SELECT * FROM users WHERE id = ?');
    $st->execute([$userId]);
    return $st->fetch() ?: null;
}
