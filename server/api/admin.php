<?php
/** JSON endpoint for admin panel actions. Requires an admin session + CSRF token. */

require_once __DIR__ . '/../lib/auth.php';

$admin = require_admin(true);
if ($_SERVER['REQUEST_METHOD'] !== 'POST') json_out(['ok' => false, 'error' => 'POST only.'], 405);
csrf_check();

$id = (int)($_POST['id'] ?? 0);

function fetch_user(int $id): array
{
    $st = db()->prepare('SELECT * FROM users WHERE id = ?');
    $st->execute([$id]);
    return $st->fetch() ?: json_out(['ok' => false, 'error' => 'User not found.'], 404);
}

function fetch_token(int $id): array
{
    $st = db()->prepare('SELECT * FROM kiosk_tokens WHERE id = ?');
    $st->execute([$id]);
    return $st->fetch() ?: json_out(['ok' => false, 'error' => 'Token not found.'], 404);
}

/** Absolute index.php?token=… URL for a kiosk, or null when URL logins are off. */
function kiosk_login_url(string $token): ?string
{
    if (!KIOSK_ALLOW_URL_LOGIN) return null;
    $base = rtrim(dirname(dirname($_SERVER['SCRIPT_NAME'])), '/\\');
    return (is_https() ? 'https' : 'http') . '://'
        . ($_SERVER['HTTP_HOST'] ?? 'localhost') . $base . '/index.php?token=' . $token;
}

/** A ready-to-paste curl command that tests an API token against api/ping.php. */
function api_token_example(string $token): string
{
    $base = rtrim(dirname(dirname($_SERVER['SCRIPT_NAME'])), '/\\');
    return 'curl -H "Authorization: Bearer ' . $token . '" ' . (is_https() ? 'https' : 'http') . '://'
        . ($_SERVER['HTTP_HOST'] ?? 'localhost') . $base . '/api/ping.php';
}

/** The extra fields a revealed token needs: kiosk login URL or API test command. */
function token_reveal(string $kind, string $token, string $title): array
{
    return ['ok' => true, 'token' => $token, 'token_title' => $title,
            'login_url'   => $kind === 'kiosk' ? kiosk_login_url($token) : null,
            'api_example' => $kind === 'api' ? api_token_example($token) : null];
}

function fetch_group(int $id): array
{
    $g = group_get($id);
    return $g ?: json_out(['ok' => false, 'error' => 'Group not found.'], 404);
}

/** Stops the last way into the admin panel from being taken away. */
function guard_last_admin(array $user, string $what): void
{
    if (role_is_admin($user['role']) && (int)$user['is_active'] === 1
        && other_active_admins((int)$user['id']) === 0) {
        json_out(['ok' => false,
                  'error' => "This is the only active admin — $what would lock everyone out of the admin panel."], 422);
    }
}

/**
 * Nobody may act on an account that outranks them, or hand out a level above
 * their own. With AUTH_ADMIN_MIN_RANK at its default only administrators get
 * this far; lower it and this is what keeps a manager from promoting
 * themselves or editing an administrator.
 */
function guard_outranked(array $user, array $admin): void
{
    if (role_rank($user['role']) > role_rank($admin['role'])) {
        json_out(['ok' => false,
                  'error' => "'{$user['username']}' has a higher level than you — you cannot manage that account."], 403);
    }
}

/** Validates a submitted role key against AUTH_ROLES and the actor's own level. */
function guard_role(string $role, array $admin): string
{
    if (!role_exists($role)) json_out(['ok' => false, 'error' => 'Unknown level.'], 422);
    if (role_rank($role) > role_rank($admin['role'])) {
        json_out(['ok' => false, 'error' => 'You cannot grant a level above your own.'], 403);
    }
    return $role;
}

/** Accepts group_ids as "1,4,7" (dialog) or group_ids[] (checkboxes) → [1, 4, 7]. */
function posted_group_ids(): array
{
    $raw = $_POST['group_ids'] ?? '';
    $ids = is_array($raw) ? $raw : explode(',', (string)$raw);
    return array_values(array_filter(array_map('intval', $ids)));
}

switch ($_POST['action'] ?? '') {

    /* ---------------- users ---------------- */

    case 'user_create':
        $u    = trim($_POST['username'] ?? '');
        $p    = $_POST['password'] ?? '';
        $role = guard_role(trim($_POST['role'] ?? '') ?: role_default(), $admin);
        if ($err = validate_username($u) ?? validate_password($p)) {
            json_out(['ok' => false, 'error' => $err], 422);
        }
        $st = db()->prepare('SELECT 1 FROM users WHERE username = ?');
        $st->execute([$u]);
        if ($st->fetchColumn()) json_out(['ok' => false, 'error' => 'That username is already taken.'], 422);
        $email = trim($_POST['email'] ?? '');
        if ($email !== '' && ($err = validate_email($email))) json_out(['ok' => false, 'error' => $err], 422);

        $groupIds = AUTH_ENABLE_GROUPS ? posted_group_ids() : [];
        $newId = create_user($u, $p, trim($_POST['display_name'] ?? ''), $role, $groupIds, $email);
        log_event('user_create', 'system', $u, "level $role, by " . $admin['username']
                  . ($email !== '' ? ', email ' . mask_email($email) : ''));

        // The account exists either way — a mail problem is a notice, not a failure.
        $notice = null;
        if ($email !== '' && ($_POST['send_welcome'] ?? '') === '1') {
            [$sent, $why] = welcome_user($newId, $p);
            $notice = $sent ? "Welcome email sent to $email."
                            : "User created, but the welcome email could not be sent: $why";
        }
        json_out(['ok' => true, 'notice' => $notice]);

    case 'user_set_active':
        if ($id === (int)$admin['id']) json_out(['ok' => false, 'error' => 'You cannot disable your own account.'], 422);
        $user   = fetch_user($id);
        guard_outranked($user, $admin);
        $active = (int)($_POST['active'] ?? 0) ? 1 : 0;
        if (!$active) guard_last_admin($user, 'disabling it');
        db()->prepare('UPDATE users SET is_active = ? WHERE id = ?')->execute([$active, $id]);
        // Disabling ends their sessions right away (auth.php also revalidates).
        if (!$active) logout_everywhere($id);
        log_event($active ? 'user_enable' : 'user_disable', 'system', $user['username'], 'by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'user_set_role':
        $user = fetch_user($id);
        guard_outranked($user, $admin);
        $role = guard_role(trim($_POST['role'] ?? ''), $admin);
        if ($role === $user['role']) json_out(['ok' => true]);
        // Losing admin rank is the move that can lock people out.
        if (role_is_admin($user['role']) && !role_is_admin($role)) {
            if ($id === (int)$admin['id']) {
                json_out(['ok' => false, 'error' => 'You cannot remove your own admin rights.'], 422);
            }
            guard_last_admin($user, 'demoting it');
        }
        db()->prepare('UPDATE users SET role = ? WHERE id = ?')->execute([$role, $id]);
        log_event('user_set_role', 'system', $user['username'],
                  "level {$user['role']} → $role, by " . $admin['username']);
        json_out(['ok' => true]);

    case 'user_set_groups':
        if (!AUTH_ENABLE_GROUPS) json_out(['ok' => false, 'error' => 'Groups are disabled in config.php.'], 422);
        $user   = fetch_user($id);
        guard_outranked($user, $admin);
        $change = set_user_groups($id, posted_group_ids());
        if ($change['added'] || $change['removed']) {
            $parts = [];
            if ($change['added'])   $parts[] = '+' . implode(' +', $change['added']);
            if ($change['removed']) $parts[] = '-' . implode(' -', $change['removed']);
            log_event('user_set_groups', 'system', $user['username'],
                      implode(' ', $parts) . ', by ' . $admin['username']);
        }
        json_out(['ok' => true]);

    case 'user_set_password':
        $user = fetch_user($id);
        guard_outranked($user, $admin);
        $p    = $_POST['password'] ?? '';
        if ($err = validate_password($p)) json_out(['ok' => false, 'error' => $err], 422);
        // A reset signs that account out everywhere; if an admin resets their
        // own password, keep the session they are working in.
        set_password($id, $p, true);
        if ($id === (int)$admin['id']) {
            $st = db()->prepare('SELECT session_epoch FROM users WHERE id = ?');
            $st->execute([$id]);
            $_SESSION['auth']['epoch'] = (int)$st->fetchColumn();
            $_SESSION['auth']['must_change_password'] = false;
        }
        log_event('password_reset', 'system', $user['username'], 'by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'user_logout_everywhere':
        $user = fetch_user($id);
        guard_outranked($user, $admin);
        logout_everywhere($id);
        if ($id === (int)$admin['id']) {
            $st = db()->prepare('SELECT session_epoch FROM users WHERE id = ?');
            $st->execute([$id]);
            $_SESSION['auth']['epoch'] = (int)$st->fetchColumn();
        }
        log_event('user_logout_all', 'system', $user['username'], 'by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'user_delete':
        if ($id === (int)$admin['id']) json_out(['ok' => false, 'error' => 'You cannot delete your own account.'], 422);
        $user = fetch_user($id);
        guard_outranked($user, $admin);
        guard_last_admin($user, 'deleting it');
        db()->prepare('DELETE FROM users WHERE id = ?')->execute([$id]);
        log_event('user_delete', 'system', $user['username'], 'by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'user_set_email':
        $user = fetch_user($id);
        guard_outranked($user, $admin);
        $email = trim($_POST['email'] ?? '');
        if ($email !== '' && ($err = validate_email($email))) json_out(['ok' => false, 'error' => $err], 422);

        // Retyping the same address must not throw away a confirmation the
        // owner already gave; anything else starts out unconfirmed.
        if (strcasecmp($email, (string)$user['email']) !== 0) {
            user_set_email($id, $email, false);
            log_event($email === '' ? 'email_removed' : 'email_set', 'system', $user['username'],
                      ($email === '' ? 'address removed' : 'now ' . mask_email($email)) . ', by ' . $admin['username']);
        }

        $notice = null;
        if (($_POST['send_welcome'] ?? '') === '1') {
            [$sent, $why] = welcome_user($id);
            $notice = $sent ? 'Welcome email sent.' : "The welcome email could not be sent: $why";
        }
        json_out(['ok' => true, 'notice' => $notice]);

    case 'user_twofa_off':
        // The way back in when someone cannot receive their codes any more.
        $user = fetch_user($id);
        guard_outranked($user, $admin);
        twofa_set_enabled($id, false);
        log_event('twofa_disable', 'system', $user['username'], 'by ' . $admin['username']);
        json_out(['ok' => true, 'notice' => TWOFA_MODE === 'required'
            ? "Two-step sign-in is required by config.php, so {$user['username']} will be asked for a "
              . 'code again as long as they have an email address. Remove the address to let them in.'
            : null]);

    case 'mail_test':
        $to = trim($_POST['to'] ?? '');
        if ($err = validate_email($to)) json_out(['ok' => false, 'error' => $err], 422);
        [$sent, $why] = send_test_mail($to, $admin['username']);
        json_out($sent
            ? ['ok' => true, 'notice' => MAIL_TRANSPORT === 'log'
                ? 'Written to ' . MAIL_LOG_DIR . ' (transport "log" sends nothing).'
                : "Test email sent to $to."]
            : ['ok' => false, 'error' => "Could not send: $why"]);

    /* ---------------- groups ---------------- */

    case 'group_create':
        if (!AUTH_ENABLE_GROUPS) json_out(['ok' => false, 'error' => 'Groups are disabled in config.php.'], 422);
        $name = trim($_POST['name'] ?? '');
        if ($err = validate_group_name($name)) json_out(['ok' => false, 'error' => $err], 422);
        if (group_name_taken($name)) json_out(['ok' => false, 'error' => 'That group name already exists.'], 422);
        create_group($name, trim($_POST['label'] ?? ''), trim($_POST['description'] ?? ''),
                     $_POST['color'] ?? 'slate');
        log_event('group_create', 'system', $name, 'by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'group_update':
        if (!AUTH_ENABLE_GROUPS) json_out(['ok' => false, 'error' => 'Groups are disabled in config.php.'], 422);
        $group = fetch_group($id);
        $name  = trim($_POST['name'] ?? '');
        if ($err = validate_group_name($name)) json_out(['ok' => false, 'error' => $err], 422);
        if (group_name_taken($name, $id)) json_out(['ok' => false, 'error' => 'That group name already exists.'], 422);
        update_group($id, $name, trim($_POST['label'] ?? ''), trim($_POST['description'] ?? ''),
                     $_POST['color'] ?? 'slate');
        log_event('group_update', 'system', $name,
                  ($name !== $group['name'] ? "renamed from {$group['name']}, " : '') . 'by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'group_delete':
        if (!AUTH_ENABLE_GROUPS) json_out(['ok' => false, 'error' => 'Groups are disabled in config.php.'], 422);
        $group = fetch_group($id);
        delete_group($id);
        log_event('group_delete', 'system', $group['name'],
                  "had {$group['member_count']} member(s), by " . $admin['username']);
        json_out(['ok' => true]);

    /* ---------------- kiosk + API tokens ---------------- */

    case 'token_create':
        $label = trim($_POST['label'] ?? '');
        if ($label === '' || mb_strlen($label) > 60) {
            json_out(['ok' => false, 'error' => 'Enter a label (max 60 characters).'], 422);
        }
        $kinds = token_kinds();
        $kind  = (string)($_POST['kind'] ?? array_key_first($kinds) ?? '');
        if (!isset($kinds[$kind])) {
            json_out(['ok' => false, 'error' => 'That token type is disabled in config.php.'], 422);
        }
        $days = ($_POST['expires_days'] ?? '') !== '' ? max(1, (int)$_POST['expires_days']) : null;
        [, $token] = create_kiosk_token($label, $days, $kind);
        log_event('token_create', 'system', $label, 'by ' . $admin['username'] . ($kind === 'api' ? ', API token' : '')
                  . ($days ? ", expires in $days days" : ''));

        json_out(token_reveal($kind, $token, "Token created for '$label' — copy it now, it won't be shown again:"));

    case 'token_rotate':
        $tok     = fetch_token($id);
        $signOut = (int)($_POST['sign_out'] ?? 1) !== 0;
        $token   = rotate_kiosk_token($id, $signOut);
        log_event('token_rotate', 'system', $tok['label'],
                  'by ' . $admin['username'] . ($signOut ? ', devices signed out' : ', sessions kept'));

        json_out(token_reveal($tok['kind'], $token,
                  "New token for '{$tok['label']}' — copy it now, it won't be shown again:"));

    case 'token_set_active':
        $tok    = fetch_token($id);
        $active = (int)($_POST['active'] ?? 0) ? 1 : 0;
        db()->prepare('UPDATE kiosk_tokens SET is_active = ? WHERE id = ?')->execute([$active, $id]);
        log_event($active ? 'token_enable' : 'token_revoke', 'system', $tok['label'], 'by ' . $admin['username']);
        json_out(['ok' => true]);

    case 'token_delete':
        $tok = fetch_token($id);
        db()->prepare('DELETE FROM kiosk_tokens WHERE id = ?')->execute([$id]);
        log_event('token_delete', 'system', $tok['label'], 'by ' . $admin['username']);
        json_out(['ok' => true]);

    default:
        json_out(['ok' => false, 'error' => 'Unknown action.'], 400);
}
