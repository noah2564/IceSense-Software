<?php
/**
 * CLI management tool — everything the admin panel does, from the terminal.
 * Useful for kiosk-only projects, API tokens, or before the first admin exists.
 *
 *   php manage.php help
 */

if (PHP_SAPI !== 'cli') { http_response_code(404); exit; }

require_once __DIR__ . '/lib/auth.php';

function fail(string $msg): never { fwrite(STDERR, "Error: $msg\n"); exit(1); }

function prompt_secret(string $label): string
{
    fwrite(STDOUT, $label);
    $tty = function_exists('shell_exec') && stream_isatty(STDIN);
    if ($tty) shell_exec('stty -echo');
    $value = rtrim((string)fgets(STDIN), "\r\n");
    if ($tty) { shell_exec('stty echo'); fwrite(STDOUT, "\n"); }
    return $value;
}

function ask_new_password(): string
{
    $p = prompt_secret('Password (min 8 chars): ');
    if ($err = validate_password($p)) fail($err);
    if ($p !== prompt_secret('Repeat password: ')) fail('Passwords do not match.');
    return $p;
}

function print_table(array $rows, array $cols): void
{
    if (!$rows) { echo "(none)\n"; return; }
    $w = [];
    foreach ($cols as $c) $w[$c] = strlen($c);
    foreach ($rows as $r) foreach ($cols as $c) $w[$c] = max($w[$c], strlen((string)($r[$c] ?? '')));
    $line = fn(array $r) => implode('  ', array_map(fn($c) => str_pad((string)($r[$c] ?? ''), $w[$c]), $cols)) . "\n";
    echo $line(array_combine($cols, $cols));
    echo str_repeat('-', array_sum($w) + 2 * (count($cols) - 1)) . "\n";
    foreach ($rows as $r) echo $line($r);
}

function find_user(string $username): array
{
    $st = db()->prepare('SELECT * FROM users WHERE username = ?');
    $st->execute([$username]);
    return $st->fetch() ?: fail("no user named '$username'");
}

function need_group(string $name): array
{
    if (!AUTH_ENABLE_GROUPS) fail('groups are disabled — set AUTH_ENABLE_GROUPS = true in config.php');
    return group_get($name) ?: fail("no group named '$name'");
}

/** Accepted role keys, for usage messages. */
function role_keys_hint(): string
{
    return implode('|', array_keys(roles()));
}

$cmd  = $argv[1] ?? 'help';
$arg1 = $argv[2] ?? null;
$arg2 = $argv[3] ?? null;

switch ($cmd) {

    /* ---------------- users ---------------- */

    case 'create-user':
        $u = $arg1 ?? fail('usage: create-user <username> [' . role_keys_hint() . '] [email]');
        if ($err = validate_username($u)) fail($err);

        // The level and the address are both optional, so tell them apart by
        // the @: create-user bea editor bea@x.com, or create-user bea bea@x.com.
        $rest  = array_slice($argv, 3);
        $email = '';
        $role  = null;
        foreach ($rest as $value) {
            if (str_contains($value, '@')) $email = $value;
            elseif ($role === null)        $role  = $value;
        }
        if ($role !== null && !role_exists($role)) fail('level must be one of: ' . role_keys_hint());
        if ($email !== '' && ($err = validate_email($email))) fail($err);
        $role ??= role_default();

        $password = ask_new_password();
        $newId = create_user($u, $password, '', $role, [], $email);
        log_event('user_create', 'system', $u, "level $role, via CLI"
                  . ($email !== '' ? ', email ' . mask_email($email) : ''));
        echo "Created '$u' at level " . role_label($role) . ".\n";

        if ($email !== '' && WELCOME_EMAIL && mail_enabled()) {
            [$sent, $why] = welcome_user($newId, $password);
            echo $sent ? "Welcome email sent to $email.\n"
                       : "Welcome email NOT sent: $why\n";
        }
        break;

    case 'passwd':
        $user = find_user($arg1 ?? fail('usage: passwd <username>'));
        set_password((int)$user['id'], ask_new_password(), true);
        log_event('password_reset', 'system', $user['username'], 'via CLI');
        echo "Password updated for '{$user['username']}' (signed out everywhere).\n";
        break;

    case 'set-role':
    case 'set-level':
        $user = find_user($arg1 ?? fail("usage: $cmd <username> <" . role_keys_hint() . '>'));
        $role = role_exists($arg2) ? $arg2 : fail('level must be one of: ' . role_keys_hint());
        // Only losing admin rank can lock everyone out of the admin panel.
        if (role_is_admin($user['role']) && !role_is_admin($role)
            && other_active_admins((int)$user['id']) === 0) {
            fail("'{$user['username']}' is the only active admin — promote someone else first");
        }
        db()->prepare('UPDATE users SET role = ? WHERE id = ?')->execute([$role, $user['id']]);
        log_event('user_set_role', 'system', $user['username'], "level {$user['role']} → $role, via CLI");
        echo "'{$user['username']}' is now " . role_label($role) . ".\n";
        break;

    case 'list-roles':
    case 'list-levels':
        print_table(
            array_map(fn($key, $r) => [
                'key'     => $key,
                'rank'    => $r['rank'],
                'label'   => $r['label'],
                'admin'   => $r['rank'] >= AUTH_ADMIN_MIN_RANK ? 'yes' : '',
                'default' => $key === role_default() ? 'yes' : '',
            ], array_keys(roles()), roles()),
            ['key', 'rank', 'label', 'admin', 'default']
        );
        echo "\nEdit AUTH_ROLES in config.php to change these. Admin panel needs rank >= "
           . AUTH_ADMIN_MIN_RANK . ".\n";
        break;

    case 'logout-everywhere':
        $user = find_user($arg1 ?? fail('usage: logout-everywhere <username>'));
        logout_everywhere((int)$user['id']);
        log_event('user_logout_all', 'system', $user['username'], 'via CLI');
        echo "Signed '{$user['username']}' out of every device.\n";
        break;

    case 'enable-user':
    case 'disable-user':
        $user = find_user($arg1 ?? fail("usage: $cmd <username>"));
        $active = $cmd === 'enable-user' ? 1 : 0;
        if (!$active && role_is_admin($user['role']) && (int)$user['is_active'] === 1
            && other_active_admins((int)$user['id']) === 0) {
            fail("'{$user['username']}' is the only active admin — create another admin first");
        }
        db()->prepare('UPDATE users SET is_active = ? WHERE id = ?')->execute([$active, $user['id']]);
        if (!$active) logout_everywhere((int)$user['id']);
        log_event($active ? 'user_enable' : 'user_disable', 'system', $user['username'], 'via CLI');
        echo ($active ? 'Enabled' : 'Disabled') . " '{$user['username']}'.\n";
        break;

    case 'delete-user':
        $user = find_user($arg1 ?? fail('usage: delete-user <username>'));
        if (role_is_admin($user['role']) && (int)$user['is_active'] === 1
            && other_active_admins((int)$user['id']) === 0) {
            fail("'{$user['username']}' is the only active admin — create another admin first");
        }
        db()->prepare('DELETE FROM users WHERE id = ?')->execute([$user['id']]);
        log_event('user_delete', 'system', $user['username'], 'via CLI');
        echo "Deleted '{$user['username']}'.\n";
        break;

    case 'list-users':
        $rows   = db()->query('SELECT id, username, display_name, role, email, email_verified_at,
                                      twofa_enabled, is_active, last_login_at
                               FROM users ORDER BY username')->fetchAll();
        $byUser = groups_by_user();
        foreach ($rows as $i => $r) {
            $rows[$i]['level']  = role_label($r['role']);
            $rows[$i]['groups'] = implode(',', array_column($byUser[(int)$r['id']] ?? [], 'name'));
            $rows[$i]['email']  = $r['email'] . ($r['email'] !== '' && $r['email_verified_at'] === null ? ' (unconfirmed)' : '');
            $rows[$i]['2fa']    = twofa_enabled_for($r) ? 'on' : '-';
        }
        $cols = ['id', 'username', 'display_name', 'level', 'is_active', 'last_login_at'];
        if (AUTH_ENABLE_GROUPS) $cols[] = 'groups';
        if (mail_enabled())     array_push($cols, 'email', '2fa');
        print_table($rows, $cols);
        break;

    /* ---------------- email & two-step sign-in ---------------- */

    case 'set-email':
        $user  = find_user($arg1 ?? fail('usage: set-email <username> <address|->   ("-" removes it)'));
        $email = $arg2 ?? fail('usage: set-email <username> <address|->   ("-" removes it)');
        if ($email === '-') $email = '';
        if ($email !== '' && ($err = validate_email($email))) fail($err);

        user_set_email((int)$user['id'], $email, false);
        log_event($email === '' ? 'email_removed' : 'email_set', 'system', $user['username'],
                  ($email === '' ? 'address removed' : 'now ' . mask_email($email)) . ', via CLI');
        echo $email === ''
            ? "Removed the address from '{$user['username']}' (two-step sign-in off with it).\n"
            : "'{$user['username']}' → $email (unconfirmed until they confirm it themselves).\n";
        break;

    case 'welcome':
        $user = find_user($arg1 ?? fail('usage: welcome <username>'));
        [$sent, $why] = welcome_user((int)$user['id']);
        $sent ? print("Welcome email sent to {$user['email']}.\n") : fail((string)$why);
        break;

    case 'twofa':
        $user = find_user($arg1 ?? fail('usage: twofa <username> <on|off>'));
        $on   = match ($arg2) { 'on' => true, 'off' => false,
                                default => fail('usage: twofa <username> <on|off>') };
        if ($on && !valid_email((string)$user['email'])) fail("'{$user['username']}' has no email address — set one first");

        twofa_set_enabled((int)$user['id'], $on);
        log_event($on ? 'twofa_enable' : 'twofa_disable', 'system', $user['username'], 'via CLI');
        echo "Two-step sign-in is " . ($on ? 'on' : 'off') . " for '{$user['username']}'.\n";

        if (!$on && TWOFA_MODE === 'required' && valid_email((string)$user['email'])) {
            echo "Note: TWOFA_MODE is 'required' in config.php, so they will still be asked for a\n"
               . "code. Remove their address (set-email {$user['username']} -) to let them in without one.\n";
        }
        if ($on && TWOFA_MODE === 'off') {
            echo "Note: TWOFA_MODE is 'off' in config.php, so nobody is asked for a code yet.\n";
        }
        break;

    case 'forget-devices':
        $user = find_user($arg1 ?? fail('usage: forget-devices <username>'));
        $n = twofa_forget_devices((int)$user['id']);
        log_event('twofa_devices_forgotten', 'system', $user['username'], "$n device(s), via CLI");
        echo "Forgot $n trusted device(s) — '{$user['username']}' needs a code on every device again.\n";
        break;

    case 'mail-test':
        $to = $arg1 ?? fail('usage: mail-test <address>');
        if ($err = validate_email($to)) fail($err);
        if (APP_URL === '') echo "Note: APP_URL is empty in config.php, so links are left out of CLI mail.\n";
        [$sent, $why] = send_test_mail($to, 'CLI');
        $sent ? print('Sent via ' . MAIL_TRANSPORT . " to $to.\n"
                      . (MAIL_TRANSPORT === 'log' ? 'Look in ' . MAIL_LOG_DIR . "\n" : ''))
              : fail((string)$why);
        break;

    /* ---------------- groups ---------------- */

    case 'list-groups':
        $rows = array_map(fn(array $g) => $g + ['members' => $g['member_count']], group_list());
        print_table($rows, ['id', 'name', 'label', 'description', 'color', 'members', 'created_at']);
        break;

    case 'group':
        $g = need_group($arg1 ?? fail('usage: group <name>   (shows its details and members)'));
        echo "Group '{$g['name']}'" . ($g['label'] !== '' ? " — {$g['label']}" : '') . "\n";
        if ($g['description'] !== '') echo "  {$g['description']}\n";
        echo "  colour: {$g['color']}, created: {$g['created_at']}, members: {$g['member_count']}\n\n";
        print_table(group_members($g), ['id', 'username', 'display_name', 'role', 'is_active', 'joined_at']);
        break;

    case 'create-group':
        $name = $arg1 ?? fail('usage: create-group <name> [description]');
        if (!AUTH_ENABLE_GROUPS) fail('groups are disabled — set AUTH_ENABLE_GROUPS = true in config.php');
        if ($err = validate_group_name($name)) fail($err);
        if (group_name_taken($name)) fail("a group named '$name' already exists");
        create_group($name, '', (string)($arg2 ?? ''));
        log_event('group_create', 'system', $name, 'via CLI');
        echo "Created group '$name'.\n";
        break;

    case 'delete-group':
        $g = need_group($arg1 ?? fail('usage: delete-group <name>'));
        delete_group((int)$g['id']);
        log_event('group_delete', 'system', $g['name'], "had {$g['member_count']} member(s), via CLI");
        echo "Deleted group '{$g['name']}' ({$g['member_count']} membership(s) removed; the accounts stay).\n";
        break;

    case 'add-to-group':
    case 'remove-from-group':
        $user = find_user($arg1 ?? fail("usage: $cmd <username> <group>"));
        $g    = need_group($arg2 ?? fail("usage: $cmd <username> <group>"));
        if ($cmd === 'add-to-group') {
            add_user_to_group((int)$user['id'], (int)$g['id']);
            log_event('user_set_groups', 'system', $user['username'], "+{$g['name']}, via CLI");
            echo "'{$user['username']}' is now in '{$g['name']}'.\n";
        } else {
            remove_user_from_group((int)$user['id'], (int)$g['id']);
            log_event('user_set_groups', 'system', $user['username'], "-{$g['name']}, via CLI");
            echo "'{$user['username']}' is no longer in '{$g['name']}'.\n";
        }
        break;

    case 'user-groups':
        $user = find_user($arg1 ?? fail('usage: user-groups <username>'));
        print_table(user_groups((int)$user['id']), ['id', 'name', 'label', 'description', 'joined_at']);
        break;

    /* ---------------- kiosk tokens ---------------- */

    case 'create-token':
        // create-token <label> [days] [api|kiosk] — the optional words in any order.
        $label = $arg1 ?? fail('usage: create-token <label> [expires-in-days] [api|kiosk]');
        $days  = null;
        $kind  = AUTH_ENABLE_KIOSKS || !AUTH_ENABLE_API_TOKENS ? 'kiosk' : 'api';
        foreach (array_slice($argv, 3) as $opt) {
            if (ctype_digit($opt))                  $days = max(1, (int)$opt);
            elseif (in_array($opt, ['api', 'kiosk'], true)) $kind = $opt;
            else fail("unknown option '$opt' — usage: create-token <label> [expires-in-days] [api|kiosk]");
        }
        if ($kind === 'api' && !AUTH_ENABLE_API_TOKENS) fail('API tokens are disabled — set AUTH_ENABLE_API_TOKENS = true in config.php');
        [$tid, $token] = create_kiosk_token($label, $days, $kind);
        log_event('token_create', 'system', $label, 'via CLI' . ($kind === 'api' ? ', API token' : '')
                  . ($days ? ", expires in $days days" : ''));
        echo ($kind === 'api' ? 'API token' : 'Token') . " #$tid '$label' created" . ($days ? " (expires in $days days)" : '') . ".\n";
        echo "Copy it now — it is not stored in plaintext:\n\n  $token\n\n";
        if ($kind === 'kiosk' && KIOSK_ALLOW_URL_LOGIN) echo "Kiosk URL login: index.php?token=$token\n";
        if ($kind === 'api') echo "Send it as:  Authorization: Bearer $token   (test: api/ping.php)\n";
        break;

    case 'list-tokens':
        print_table(
            db()->query('SELECT id, label, kind, is_active, expires_at, last_used_at, last_used_ip, created_at, rotated_at FROM kiosk_tokens ORDER BY label')->fetchAll(),
            ['id', 'label', 'kind', 'is_active', 'expires_at', 'last_used_at', 'last_used_ip', 'created_at', 'rotated_at']
        );
        break;

    case 'rotate-token':
        $id  = (int)($arg1 ?? fail("usage: rotate-token <id> [keep-sessions]   (see list-tokens)"));
        $st  = db()->prepare('SELECT * FROM kiosk_tokens WHERE id = ?');
        $st->execute([$id]);
        $tok = $st->fetch() ?: fail("no token with id $id");
        // Rotation signs the devices out by default; 'keep-sessions' leaves them
        // running on the session they already have.
        $signOut = strtolower((string)($arg2 ?? '')) !== 'keep-sessions';
        $token   = rotate_kiosk_token($id, $signOut);
        log_event('token_rotate', 'system', $tok['label'],
                  'via CLI' . ($signOut ? ', devices signed out' : ', sessions kept'));
        echo "Rotated token #$id '{$tok['label']}'"
           . ($signOut ? ' — devices using the old token are signed out.' : ' — existing sessions kept.') . "\n";
        echo "Copy the new token now — it is not stored in plaintext:\n\n  $token\n\n";
        if ($tok['kind'] === 'kiosk' && KIOSK_ALLOW_URL_LOGIN) echo "Kiosk URL login: index.php?token=$token\n";
        break;

    case 'revoke-token':
    case 'enable-token':
    case 'delete-token':
        $id = (int)($arg1 ?? fail("usage: $cmd <id>   (see list-tokens)"));
        $st = db()->prepare('SELECT * FROM kiosk_tokens WHERE id = ?');
        $st->execute([$id]);
        $tok = $st->fetch() ?: fail("no token with id $id");
        if ($cmd === 'delete-token') {
            db()->prepare('DELETE FROM kiosk_tokens WHERE id = ?')->execute([$id]);
            log_event('token_delete', 'system', $tok['label'], 'via CLI');
            echo "Deleted token '{$tok['label']}'.\n";
        } else {
            $active = $cmd === 'enable-token' ? 1 : 0;
            db()->prepare('UPDATE kiosk_tokens SET is_active = ? WHERE id = ?')->execute([$active, $id]);
            log_event($active ? 'token_enable' : 'token_revoke', 'system', $tok['label'], 'via CLI');
            echo ($active ? 'Enabled' : 'Revoked') . " token '{$tok['label']}'.\n";
        }
        break;

    /* ---------------- log ---------------- */

    case 'log':
        $n = max(1, (int)($arg1 ?? 50));
        $st = db()->prepare('SELECT created_at, event, auth_type, subject, ip, details FROM auth_log ORDER BY id DESC LIMIT ?');
        // Bound as an integer on purpose: MySQL rejects LIMIT '50'.
        $st->bindValue(1, $n, PDO::PARAM_INT);
        $st->execute();
        print_table(array_reverse($st->fetchAll()), ['created_at', 'event', 'auth_type', 'subject', 'ip', 'details']);
        break;

    case 'help':
    default:
        echo <<<TXT
Auth template CLI

  Users
    create-user <username> [level]   create a user (prompts for password)
    passwd <username>                set a new password (signs them out everywhere)
    set-role <username> <level>      move an account between levels
    logout-everywhere <username>     end all of that user's sessions now
    enable-user | disable-user <username>
    delete-user <username>
    list-users                       with level, groups and email

  Email & two-step sign-in
    set-email <username> <address>   set it ("-" removes it)
    welcome <username>               send the welcome email again
    twofa <username> <on|off>        the rescue switch when codes cannot arrive
    forget-devices <username>        ask for a code on their devices again
    mail-test <address>              prove the mail settings work

  Levels
    list-roles                       the levels from AUTH_ROLES in config.php

  Groups
    list-groups                      every group with its member count
    group <name>                     one group's details and its members
    create-group <name> [description]
    delete-group <name>              memberships go, accounts stay
    add-to-group <username> <group>
    remove-from-group <username> <group>
    user-groups <username>           the groups one user is in

  Kiosk + API tokens
    create-token <label> [days] [api|kiosk]   create a token (prints it once)
    rotate-token <id> [keep-sessions]  new secret, same label/expiry (prints it once)
    revoke-token | enable-token | delete-token <id>
    list-tokens

  Log
    log [n]                          show the last n entries (default 50)

TXT;
        break;
}
