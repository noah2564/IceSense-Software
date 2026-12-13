<?php
/**
 * Auth core. Including this file connects the DB and starts the session.
 *
 * Protect any page of your app with:
 *   require_once __DIR__ . '/lib/auth.php';
 *   $auth = require_login();               // any logged-in session (user or kiosk)
 *   $auth = require_login(['user']);       // password users only
 *   $auth = require_login(['kiosk']);      // kiosk sessions only
 *   $auth = require_role('editor');        // that level in AUTH_ROLES and above
 *   $auth = require_admin();               // rank >= AUTH_ADMIN_MIN_RANK
 *   $auth = require_group('warehouse');    // member of that group
 *   $auth = require_group(['a', 'b']);     // member of at least one of them
 *
 * …or branch on it without redirecting: has_role('manager'), is_admin(),
 * in_group('beta'), in_any_group([…]), in_all_groups([…]).
 *
 * $auth for users:  ['type' => 'user', 'id', 'username', 'display_name',
 *                    'role', 'rank', 'groups' => ['warehouse', …], 'email',
 *                    'twofa_enabled', 'expires_at']
 * $auth for kiosks: ['type' => 'kiosk', 'id', 'label', 'role' (KIOSK_ROLE),
 *                    'rank', 'groups' => [], 'expires_at']
 *
 * 'groups' holds names for fast checks; current_groups() returns the full rows
 * (label, colour, description) when you want to display them.
 *
 * Every request revalidates the session against the database, so disabling a
 * user, revoking a token, changing a role or moving someone between groups
 * takes effect immediately rather than whenever the session happens to expire.
 *
 * API endpoints for devices and scripts (AUTH_ENABLE_API_TOKENS) skip the
 * session entirely:
 *   define('AUTH_NO_SESSION', true);
 *   require_once __DIR__ . '/../lib/auth.php';
 *   $api = require_api_token();            // ['type' => 'api', 'id', 'label']
 */

require_once __DIR__ . '/../config.php';
require_once __DIR__ . '/db.php';
require_once __DIR__ . '/helpers.php';
require_once __DIR__ . '/roles.php';
require_once __DIR__ . '/groups.php';
require_once __DIR__ . '/mail.php';
require_once __DIR__ . '/twofa.php';

/* ---------------- session ---------------- */

function auth_boot(): void
{
    if (PHP_SAPI === 'cli' || session_status() === PHP_SESSION_ACTIVE) return;

    send_security_headers();

    // Session files are garbage-collected after gc_maxlifetime (24 min by
    // default), which would drop long kiosk / "stay signed in" sessions long
    // before their own expiry. Keep GC at least as long as the longest one.
    $longest = max(SESSION_LIFETIME, KIOSK_SESSION_LIFETIME,
                   REMEMBER_ME_ENABLED ? REMEMBER_ME_LIFETIME : 0);
    ini_set('session.gc_maxlifetime', (string)$longest);
    ini_set('session.use_strict_mode', '1');

    session_name(SESSION_NAME);
    session_set_cookie_params([
        'lifetime' => 0,        // browser-session cookie; long sessions get their own below
        'path'     => '/',
        'httponly' => true,
        'samesite' => 'Lax',
        'secure'   => is_https(),
    ]);
    session_start();
}

/** Cache for the current request only, so one page load hits the DB once. */
function auth_cache(?array $set = null, bool $clear = false): ?array
{
    static $cached = null;
    static $loaded = false;
    if ($clear)        { $cached = null; $loaded = false; return null; }
    if ($set !== null) { $cached = $set; $loaded = true;  return $cached; }
    if ($loaded)       return $cached;
    $loaded = true;
    $cached = auth_revalidate();
    return $cached;
}

/**
 * Reloads the session's account from the DB and drops the session if the
 * account can no longer sign in. Returns the refreshed $auth array or null.
 */
function auth_revalidate(): ?array
{
    $auth = $_SESSION['auth'] ?? null;
    if (!$auth) return null;

    $kill = function (string $why) use ($auth): null {
        log_event('session_revoked', $auth['type'] ?? 'system',
                  $auth['username'] ?? $auth['label'] ?? '', $why);
        unset($_SESSION['auth']);
        return null;
    };

    if (time() > ($auth['expires_at'] ?? 0)) { unset($_SESSION['auth']); return null; }

    if ($auth['type'] === 'user') {
        $st = db()->prepare('SELECT username, display_name, role, is_active, session_epoch,
                                    must_change_password, email, email_verified_at, twofa_enabled
                             FROM users WHERE id = ?');
        $st->execute([$auth['id']]);
        $u = $st->fetch();

        if (!$u)                                                return $kill('account deleted');
        if ((int)$u['is_active'] !== 1)                          return $kill('account disabled');
        if ((int)$u['session_epoch'] !== (int)($auth['epoch'] ?? -1)) return $kill('signed out everywhere');
        if (!AUTH_ENABLE_USERS && !role_is_admin($u['role']))    return $kill('password logins disabled');

        // Refresh live fields so a role, name or group change applies at once.
        $auth['username']     = $u['username'];
        $auth['display_name'] = $u['display_name'] !== '' ? $u['display_name'] : $u['username'];
        $auth['role']         = $u['role'];
        $auth['rank']         = role_rank($u['role']);
        $auth['groups']       = user_group_names((int)$auth['id']);
        $auth['email']          = (string)$u['email'];
        $auth['email_verified'] = $u['email_verified_at'] !== null;
        $auth['twofa_enabled']  = (int)$u['twofa_enabled'] === 1;
        $auth['must_change_password'] = (int)$u['must_change_password'] === 1;
    } else {
        if (!AUTH_ENABLE_KIOSKS) return $kill('kiosk logins disabled');

        $st = db()->prepare('SELECT label, is_active, session_epoch, expires_at, kind FROM kiosk_tokens WHERE id = ?');
        $st->execute([$auth['id']]);
        $t = $st->fetch();

        if (!$t)                       return $kill('token deleted');
        if ($t['kind'] !== 'kiosk')    return $kill('API tokens cannot hold a session');
        if ((int)$t['is_active'] !== 1) return $kill('token revoked');
        if ((int)$t['session_epoch'] !== (int)($auth['epoch'] ?? 0)) return $kill('token rotated');
        if ($t['expires_at'] !== null && $t['expires_at'] <= gmdate('Y-m-d H:i:s')) {
            return $kill('token expired');
        }
        $auth['label']  = $t['label'];
        $auth['role']   = kiosk_role();
        $auth['rank']   = role_rank($auth['role']);
        $auth['groups'] = [];
    }

    $_SESSION['auth'] = $auth;
    return $auth;
}

function current_auth(): ?array
{
    return auth_cache();
}

function require_login(?array $types = null, bool $json = false): array
{
    $auth = current_auth();
    if ($auth && ($types === null || in_array($auth['type'], $types, true))) return $auth;
    if ($json) json_out(['ok' => false, 'error' => 'Not logged in.'], 401);
    redirect('index.php');
}

/* ---------------- levels & groups ---------------- */

/** Rank of the current (or given) session. Kiosks rank as KIOSK_ROLE. */
function auth_rank(?array $auth = null): int
{
    $auth ??= current_auth();
    return $auth === null ? 0 : (int)($auth['rank'] ?? role_rank($auth['role'] ?? ''));
}

/** True when the session is at least $minRole — compares rank, not names. */
function has_role(string $minRole, ?array $auth = null): bool
{
    return auth_rank($auth) >= role_rank($minRole);
}

/** Admin panel access: a *user* account at or above AUTH_ADMIN_MIN_RANK. */
function is_admin(?array $auth = null): bool
{
    $auth ??= current_auth();
    return $auth !== null && ($auth['type'] ?? '') === 'user' && role_is_admin($auth['role'] ?? '');
}

function in_group(string $group, ?array $auth = null): bool
{
    $auth ??= current_auth();
    if (!AUTH_ENABLE_GROUPS || $auth === null) return false;
    return in_array(strtolower($group), array_map('strtolower', $auth['groups'] ?? []), true);
}

/** Member of at least one of them. */
function in_any_group(array $groups, ?array $auth = null): bool
{
    foreach ($groups as $g) if (in_group((string)$g, $auth)) return true;
    return false;
}

/** Member of every one of them. */
function in_all_groups(array $groups, ?array $auth = null): bool
{
    foreach ($groups as $g) if (!in_group((string)$g, $auth)) return false;
    return $groups !== [];
}

/** Full group rows of the signed-in user — label, colour, description. */
function current_groups(): array
{
    $auth = current_auth();
    if (!$auth || ($auth['type'] ?? '') !== 'user') return [];
    return user_groups((int)$auth['id']);
}

/* ---------------- page guards ---------------- */

function deny(string $message, bool $json): never
{
    if ($json) json_out(['ok' => false, 'error' => $message], 403);
    http_response_code(403);
    exit('403 — ' . $message);
}

/** Requires a session of at least $minRole (any login type). */
function require_role(string $minRole, bool $json = false): array
{
    $auth = require_login(null, $json);
    if (!has_role($minRole, $auth)) {
        deny('this page needs the ' . role_label($minRole) . ' level or higher.', $json);
    }
    return $auth;
}

/** Requires membership of one group, or of at least one out of several. */
function require_group(string|array $groups, bool $json = false): array
{
    $groups = (array)$groups;
    $auth   = require_login(['user'], $json);
    if (!in_any_group($groups, $auth)) {
        deny('this page is limited to the group: ' . implode(', ', $groups) . '.', $json);
    }
    return $auth;
}

function require_admin(bool $json = false): array
{
    $auth = require_login(['user'], $json);
    if (!is_admin($auth)) deny('this page needs an admin account.', $json);
    return $auth;
}

/* ---------------- logins ---------------- */

/**
 * Step one of a password login. When two-factor is on for the account this
 * does NOT sign anyone in: it mails a code, parks the attempt, and reports
 * back 'twofa' so the caller can ask for that code (see twofa_verify()).
 *
 * @return array{0: bool, 1: ?string, 2: ?string}  [signed in, error, 'twofa' when a code was sent]
 */
function login_user(string $username, string $password, bool $remember = false): array
{
    $username = trim($username);
    if ($username === '' || $password === '') return [false, 'Enter a username and password.', null];
    if ($block = rate_limit_blocked()) return [false, $block, null];

    $st = db()->prepare('SELECT * FROM users WHERE username = ?');
    $st->execute([$username]);
    $user = $st->fetch();

    $valid = $user && (int)$user['is_active'] === 1
          && password_verify($password, $user['password_hash']);

    // Only admins may sign in with a password when user logins are disabled,
    // so a kiosk-only project still has a way into the admin panel.
    if ($valid && !AUTH_ENABLE_USERS && !role_is_admin($user['role'])) {
        log_event('login_fail', 'user', $username, 'password logins disabled');
        return [false, 'Password logins are disabled for this app.', null];
    }
    if (!$valid) {
        log_event('login_fail', 'user', $username);
        rate_limit_delay($username);
        return [false, 'Wrong username or password.', null];
    }

    if (password_needs_rehash($user['password_hash'], PASSWORD_DEFAULT)) {
        db()->prepare('UPDATE users SET password_hash = ? WHERE id = ?')
            ->execute([password_hash($password, PASSWORD_DEFAULT), $user['id']]);
    }

    // The password was right — which, with two-factor on, only earns a code.
    // Nothing is signed in here; twofa_verify() finishes the job.
    if (twofa_enabled_for($user) && !twofa_device_trusted((int)$user['id'])) {
        [$sent, $err] = twofa_start($user, $remember);
        return $sent ? [false, null, 'twofa'] : [false, $err, null];
    }

    login_finish($user, $remember);
    return [true, null, null];
}

/**
 * Creates the signed-in session for a user row. Both routes end here — the
 * plain password login and the two-factor second step — so a session looks
 * exactly the same however it was earned.
 *
 * @param string $how extra wording for the log line ('2FA', …)
 */
function login_finish(array $user, bool $remember, string $how = ''): array
{
    twofa_cancel();   // supersedes any half-finished attempt in this browser
    db()->prepare('UPDATE users SET last_login_at = ' . sql_now() . ' WHERE id = ?')
        ->execute([$user['id']]);

    $lifetime = ($remember && REMEMBER_ME_ENABLED) ? REMEMBER_ME_LIFETIME : SESSION_LIFETIME;

    session_regenerate_id(true);
    $auth = [
        'type'         => 'user',
        'id'           => (int)$user['id'],
        'username'     => $user['username'],
        'display_name' => $user['display_name'] !== '' ? $user['display_name'] : $user['username'],
        'role'         => $user['role'],
        'rank'         => role_rank($user['role']),
        'groups'       => user_group_names((int)$user['id']),
        'email'          => (string)($user['email'] ?? ''),
        'email_verified' => ($user['email_verified_at'] ?? null) !== null,
        'twofa_enabled'  => (int)($user['twofa_enabled'] ?? 0) === 1,
        'epoch'        => (int)$user['session_epoch'],
        'must_change_password' => (int)$user['must_change_password'] === 1,
        'expires_at'   => time() + $lifetime,
    ];
    $_SESSION['auth'] = $auth;
    auth_cache($auth);

    if ($remember && REMEMBER_ME_ENABLED) persist_session_cookie(REMEMBER_ME_LIFETIME);

    $details = implode(', ', array_filter([$remember ? 'stay signed in' : '', $how]));
    log_event('login_ok', 'user', $user['username'], $details);
    log_purge_old();
    return $auth;
}

/** @return array{0: bool, 1: ?string}  [success, error message] */
function login_kiosk(string $token): array
{
    $token = trim($token);
    if ($token === '') return [false, 'Enter a token.'];
    if ($block = rate_limit_blocked()) return [false, $block];

    $st = db()->prepare('SELECT * FROM kiosk_tokens WHERE token_hash = ?');
    $st->execute([hash('sha256', $token)]);
    $row = $st->fetch();

    // An API token is a device credential for endpoints only: it never opens
    // the UI, so one read out of a device cannot be used to browse the app.
    $valid = $row && $row['kind'] === 'kiosk' && (int)$row['is_active'] === 1
          && ($row['expires_at'] === null || $row['expires_at'] > gmdate('Y-m-d H:i:s'));

    if (!$valid) {
        $why = !$row ? 'unknown token'
             : ($row['kind'] !== 'kiosk' ? 'API token used on the login form: ' : 'token inactive/expired: ') . $row['label'];
        log_event('login_fail', 'kiosk', '', $why);
        return [false, 'Invalid or expired token.'];
    }

    db()->prepare('UPDATE kiosk_tokens SET last_used_at = ' . sql_now() . ', last_used_ip = ? WHERE id = ?')
        ->execute([sql_fit(client_ip(), 64), $row['id']]);

    twofa_cancel();   // a token login supersedes a half-finished password login
    session_regenerate_id(true);
    $auth = [
        'type'       => 'kiosk',
        'id'         => (int)$row['id'],
        'label'      => $row['label'],
        'epoch'      => (int)$row['session_epoch'],
        'role'       => kiosk_role(),
        'rank'       => role_rank(kiosk_role()),
        'groups'     => [],
        'expires_at' => time() + KIOSK_SESSION_LIFETIME,
    ];
    $_SESSION['auth'] = $auth;
    auth_cache($auth);

    // Kiosks get a persistent cookie so the session survives device restarts.
    persist_session_cookie(KIOSK_SESSION_LIFETIME);

    log_event('login_ok', 'kiosk', $row['label']);
    log_purge_old();
    return [true, null];
}

/** Turns the browser-session cookie into one that survives a restart. */
function persist_session_cookie(int $lifetime): void
{
    setcookie(session_name(), session_id(), [
        'expires'  => time() + $lifetime,
        'path'     => '/',
        'httponly' => true,
        'samesite' => 'Lax',
        'secure'   => is_https(),
    ]);
}

function logout(): void
{
    $auth = current_auth();
    if ($auth) {
        log_event('logout', $auth['type'], $auth['type'] === 'user' ? $auth['username'] : $auth['label']);
    }
    $_SESSION = [];
    if (ini_get('session.use_cookies')) {
        setcookie(session_name(), '', time() - 3600, '/');
    }
    session_destroy();
    auth_cache(null, true);
}

/**
 * Invalidates every session of a user, on every device, immediately — and
 * makes those devices pass two-factor again, which is the whole point of
 * pressing this after a scare.
 */
function logout_everywhere(int $userId): void
{
    db()->prepare('UPDATE users SET session_epoch = session_epoch + 1 WHERE id = ?')
        ->execute([$userId]);
    twofa_forget_devices($userId);
}

/* ---------------- brute-force protection ---------------- */

/**
 * Failures are counted per IP only, and only those since that IP's last
 * successful login — see the rationale in config.php.
 */
function rate_limit_fail_count(string $column, string $value): int
{
    $col = $column === 'subject' ? 'subject' : 'ip';
    $st  = db()->prepare(
        "SELECT COUNT(*) FROM auth_log
         WHERE event = 'login_fail' AND $col = ? AND created_at > ?
           AND id > COALESCE((SELECT MAX(id) FROM auth_log
                              WHERE event = 'login_ok' AND $col = ?), 0)"
    );
    $st->execute([$value, gmdate('Y-m-d H:i:s', time() - RATE_LIMIT_WINDOW), $value]);
    return (int)$st->fetchColumn();
}

/** Returns a block message, or null if the attempt may proceed. */
function rate_limit_blocked(): ?string
{
    if (rate_limit_fail_count('ip', client_ip()) >= RATE_LIMIT_MAX_FAILS) {
        return 'Too many failed attempts from this device. Please wait a few minutes and try again.';
    }
    return null;
}

/**
 * Slows down repeated failures against one username. A delay (unlike a
 * lockout) can never stop the real owner from signing in.
 */
function rate_limit_delay(string $username): void
{
    if (!RATE_LIMIT_USER_DELAY || $username === '') return;
    $fails = rate_limit_fail_count('subject', $username);
    $delay = min(RATE_LIMIT_DELAY_MAX, 0.25 * $fails);
    if ($delay > 0) usleep((int)($delay * 1_000_000));
}

/* ---------------- audit log ---------------- */

function log_event(string $event, string $authType = 'system', string $subject = '', string $details = ''): void
{
    // Trimmed to the column widths in db.php: MySQL refuses an over-long
    // value outright, and a truncated log line is better than a failed login.
    db()->prepare('INSERT INTO auth_log (event, auth_type, subject, ip, user_agent, details) VALUES (?,?,?,?,?,?)')
        ->execute([$event, $authType, sql_fit($subject, 190), client_ip(),
                   client_agent(), sql_fit($details, 500)]);
}

function log_purge_old(): void
{
    if (LOG_RETENTION_DAYS > 0) {
        // The cutoff is worked out in PHP so the query says the same thing to
        // both drivers — SQLite and MySQL spell date arithmetic differently.
        db()->prepare('DELETE FROM auth_log WHERE created_at < ?')
            ->execute([gmdate('Y-m-d H:i:s', time() - LOG_RETENTION_DAYS * 86400)]);
    }
}

/* ---------------- accounts & tokens ---------------- */

function user_count(): int
{
    return (int)db()->query('SELECT COUNT(*) FROM users')->fetchColumn();
}

/**
 * Active accounts other than $exceptId that can still reach the admin panel —
 * any role at or above AUTH_ADMIN_MIN_RANK, not just one called 'admin'.
 */
function other_active_admins(int $exceptId): int
{
    $keys = admin_role_keys();
    if (!$keys) return 0;
    $in = implode(',', array_fill(0, count($keys), '?'));
    $st = db()->prepare("SELECT COUNT(*) FROM users WHERE role IN ($in) AND is_active = 1 AND id != ?");
    $st->execute([...$keys, $exceptId]);
    return (int)$st->fetchColumn();
}

/**
 * Creates a user. An unknown $role falls back to AUTH_DEFAULT_ROLE. An $email
 * is stored unconfirmed — welcome_user() mails them, the owner confirms it on
 * their own account page.
 */
function create_user(string $username, string $password, string $displayName = '',
                     ?string $role = null, array $groupIds = [], string $email = ''): int
{
    $role = role_exists($role) ? $role : role_default();
    db()->prepare('INSERT INTO users (username, display_name, password_hash, role, email) VALUES (?,?,?,?,?)')
        ->execute([trim($username), sql_fit(trim($displayName), 190), password_hash($password, PASSWORD_DEFAULT),
                   $role, sql_fit(trim($email), 255)]);
    $id = (int)db()->lastInsertId();
    if ($groupIds) set_user_groups($id, $groupIds);
    return $id;
}

/**
 * Sets a new password. Signs the account out of other devices by default,
 * which is what you want after a reset or a suspected leak.
 */
function set_password(int $userId, string $password, bool $signOutOthers = true): void
{
    db()->prepare('UPDATE users SET password_hash = ?, must_change_password = 0 WHERE id = ?')
        ->execute([password_hash($password, PASSWORD_DEFAULT), $userId]);
    if ($signOutOthers) logout_everywhere($userId);
}

/** Token kinds this project has switched on: key => label for the UI. */
function token_kinds(): array
{
    return array_filter(['kiosk' => 'Kiosk login', 'api' => 'API'],
        fn($k) => $k === 'kiosk' ? AUTH_ENABLE_KIOSKS : AUTH_ENABLE_API_TOKENS, ARRAY_FILTER_USE_KEY);
}

/** A new plaintext token: KT-… for kiosks, AT-… for API tokens. */
function new_token_secret(string $kind): string
{
    return ($kind === 'api' ? 'AT-' : 'KT-') . bin2hex(random_bytes(20));
}

/**
 * @param string $kind 'kiosk' (signs a screen into the UI) or 'api' (request header only)
 * @return array{0: int, 1: string}  [id, plaintext token — shown only once]
 */
function create_kiosk_token(string $label, ?int $expiresDays = null, string $kind = 'kiosk'): array
{
    $kind  = $kind === 'api' ? 'api' : 'kiosk';
    $token = new_token_secret($kind);
    $expiresAt = $expiresDays ? gmdate('Y-m-d H:i:s', time() + $expiresDays * 86400) : null;
    db()->prepare('INSERT INTO kiosk_tokens (label, token_hash, expires_at, kind) VALUES (?,?,?,?)')
        ->execute([sql_fit(trim($label), 190), hash('sha256', $token), $expiresAt, $kind]);
    return [(int)db()->lastInsertId(), $token];
}

/**
 * Replaces a token's secret, keeping its label, expiry and status. The old
 * token stops working at once; the new one is returned in plaintext and, like
 * a freshly created token, is never stored or shown again.
 *
 * $signOutDevices (the default) also ends the sessions that were opened with
 * the old secret, so a leaked token is gone everywhere. Pass false to swap the
 * secret while the screens keep running on their current session — handy when
 * you rotate first and walk round the devices afterwards.
 *
 * @return ?string  the new plaintext token, or null if there is no such token
 */
function rotate_kiosk_token(int $id, bool $signOutDevices = true): ?string
{
    $st = db()->prepare('SELECT id, kind FROM kiosk_tokens WHERE id = ?');
    $st->execute([$id]);
    $row = $st->fetch();
    if (!$row) return null;

    $token = new_token_secret($row['kind']);
    db()->prepare('UPDATE kiosk_tokens
                      SET token_hash = ?, rotated_at = ' . sql_now() . ',
                          session_epoch = session_epoch + ?
                    WHERE id = ?')
        ->execute([hash('sha256', $token), $signOutDevices ? 1 : 0, $id]);
    return $token;
}

/* ---------------- API tokens (no session) ---------------- */

/**
 * The token a client sent: "Authorization: Bearer …", or the API_TOKEN_HEADER
 * fallback for hosts that strip Authorization before PHP sees it.
 */
function api_token_from_request(): string
{
    $h = $_SERVER['HTTP_AUTHORIZATION'] ?? $_SERVER['REDIRECT_HTTP_AUTHORIZATION'] ?? '';
    if ($h === '' && function_exists('getallheaders')) {
        foreach ((array)getallheaders() as $k => $v) {
            if (strcasecmp((string)$k, 'Authorization') === 0) { $h = (string)$v; break; }
        }
    }
    if (preg_match('/^\s*Bearer\s+(\S+)\s*$/i', $h, $m)) return $m[1];

    if (API_TOKEN_HEADER !== '') {
        $key = 'HTTP_' . strtoupper(str_replace('-', '_', API_TOKEN_HEADER));
        $v = trim((string)($_SERVER[$key] ?? ''));
        if ($v !== '') return $v;
    }
    return '';
}

/**
 * Looks an API token up. Returns its row when it is an active, unexpired
 * token of kind 'api', else null with the reason in $why (for the log).
 */
function api_token_check(string $token, ?string &$why = null): ?array
{
    $st = db()->prepare('SELECT * FROM kiosk_tokens WHERE token_hash = ?');
    $st->execute([hash('sha256', trim($token))]);
    $row = $st->fetch();

    if (!$row)                          { $why = 'unknown token'; return null; }
    if ($row['kind'] !== 'api')         { $why = 'kiosk token sent to an API endpoint: ' . $row['label']; return null; }
    if ((int)$row['is_active'] !== 1)   { $why = 'token revoked: ' . $row['label']; return null; }
    if ($row['expires_at'] !== null && $row['expires_at'] <= gmdate('Y-m-d H:i:s')) {
        $why = 'token expired: ' . $row['label'];
        return null;
    }

    // A device may call every few seconds: write "last used" at most once a
    // minute (or when the address changes) instead of on every request.
    $ip = sql_fit(client_ip(), 64);
    if ($row['last_used_at'] === null || $row['last_used_at'] < gmdate('Y-m-d H:i:s', time() - 60)
        || $row['last_used_ip'] !== $ip) {
        db()->prepare('UPDATE kiosk_tokens SET last_used_at = ' . sql_now() . ', last_used_ip = ? WHERE id = ?')
            ->execute([$ip, $row['id']]);
    }
    return $row;
}

/** JSON error for API clients; 401s carry the WWW-Authenticate hint. */
function api_deny(string $message, int $status): never
{
    if ($status === 401 && !headers_sent()) header('WWW-Authenticate: Bearer realm="api"');
    json_out(['ok' => false, 'error' => $message], $status);
}

/**
 * Guard for API endpoints. Returns ['type' => 'api', 'id', 'label'] or answers
 * with a JSON error. Failures count towards the per-IP rate limit like failed
 * logins; successes are not logged (a device calling every 30 s would bury the
 * log) — the token list shows when and from where each token was last used.
 */
function require_api_token(): array
{
    if (!AUTH_ENABLE_API_TOKENS) api_deny('API tokens are disabled.', 403);
    // A redirect would turn a device's POST into a GET; say what is wrong instead.
    if (FORCE_HTTPS && !is_https()) api_deny('This endpoint needs https://.', 403);

    // A valid token always gets in, even from an address that is rate-limited:
    // devices behind one NAT must not be locked out by a neighbour's wrong token
    // or someone's mistyped password. Tokens are 160-bit random, so the limit is
    // not what protects them; it only slows down repeated failures.
    $token = api_token_from_request();
    $row   = $token !== '' ? api_token_check($token, $why) : null;
    if ($row) return ['type' => 'api', 'id' => (int)$row['id'], 'label' => $row['label']];
    if ($block = rate_limit_blocked()) api_deny($block, 429);

    if ($token === '') {
        log_event('login_fail', 'api', '', 'no token in request');
        api_deny('No API token received. Send "Authorization: Bearer <token>"'
            . (API_TOKEN_HEADER !== '' ? ' or the ' . API_TOKEN_HEADER . ' header' : '')
            . '. If you did, the web server dropped it (see README: API tokens).', 401);
    }

    log_event('login_fail', 'api', '', (string)$why);
    api_deny('Invalid, revoked or expired API token.', 401);
}

/** True while the signed-in user still has the seeded default password. */
function using_default_password(array $auth): bool
{
    return ($auth['type'] ?? '') === 'user' && !empty($auth['must_change_password']);
}

function validate_username(string $u): ?string
{
    if (!preg_match('/^[A-Za-z0-9._-]{3,32}$/', $u)) {
        return 'Username must be 3–32 characters: letters, digits, dot, dash, underscore.';
    }
    return null;
}

function validate_password(string $p): ?string
{
    if (strlen($p) < 8)  return 'Password must be at least 8 characters.';
    if (strlen($p) > 200) return 'Password must be at most 200 characters.';
    foreach (['password', '12345678', 'qwertyui', 'adminadmin'] as $weak) {
        if (strcasecmp($p, $weak) === 0) return 'That password is too easy to guess.';
    }
    return null;
}

/** Validates the first-run setup key (see SETUP_KEY in config.php). */
function setup_key_ok(string $sent): bool
{
    return SETUP_KEY === '' || hash_equals(SETUP_KEY, $sent);
}

// API endpoints define AUTH_NO_SESSION before including this file: no session
// file, no cookie, no security headers meant for HTML pages.
if (!defined('AUTH_NO_SESSION')) auth_boot();
