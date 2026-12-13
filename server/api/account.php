<?php
/** JSON endpoint for the signed-in user's own account settings. */

require_once __DIR__ . '/../lib/auth.php';

$auth = require_login(['user'], true);
if ($_SERVER['REQUEST_METHOD'] !== 'POST') json_out(['ok' => false, 'error' => 'POST only.'], 405);
csrf_check();

/**
 * Anything that could weaken this account — moving where the sign-in codes go,
 * switching the second step off — asks for the password again, so a borrowed
 * session alone is not enough.
 */
function confirm_own_password(array $auth, string $event): void
{
    $st = db()->prepare('SELECT password_hash FROM users WHERE id = ?');
    $st->execute([$auth['id']]);
    $hash = $st->fetchColumn();

    if (!$hash || !password_verify($_POST['current_password'] ?? '', $hash)) {
        log_event($event, 'user', $auth['username'], 'wrong password');
        json_out(['ok' => false, 'error' => 'Your password is not correct.'], 403);
    }
}

switch ($_POST['action'] ?? '') {

    case 'change_password':
        $current = $_POST['current_password'] ?? '';
        $new     = $_POST['new_password'] ?? '';
        $repeat  = $_POST['new_password2'] ?? '';

        $st = db()->prepare('SELECT password_hash FROM users WHERE id = ?');
        $st->execute([$auth['id']]);
        $hash = $st->fetchColumn();

        if (!$hash || !password_verify($current, $hash)) {
            log_event('password_change_fail', 'user', $auth['username'], 'wrong current password');
            json_out(['ok' => false, 'error' => 'Your current password is not correct.'], 403);
        }
        if ($err = validate_password($new)) json_out(['ok' => false, 'error' => $err], 422);
        if ($new !== $repeat)               json_out(['ok' => false, 'error' => 'The new passwords do not match.'], 422);
        if (password_verify($new, $hash))   json_out(['ok' => false, 'error' => 'That is already your current password.'], 422);

        $signOutOthers = ($_POST['sign_out_others'] ?? '') === '1';
        set_password((int)$auth['id'], $new, $signOutOthers);

        // Keep *this* session alive when the epoch was bumped for the others.
        if ($signOutOthers) {
            $st = db()->prepare('SELECT session_epoch FROM users WHERE id = ?');
            $st->execute([$auth['id']]);
            $_SESSION['auth']['epoch'] = (int)$st->fetchColumn();
        }
        $_SESSION['auth']['must_change_password'] = false;

        log_event('password_change', 'user', $auth['username'],
                  $signOutOthers ? 'other devices signed out' : '');
        json_out(['ok' => true, 'message' => 'Password changed.']);

    case 'change_display_name':
        $name = trim($_POST['display_name'] ?? '');
        if (mb_strlen($name) > 60) json_out(['ok' => false, 'error' => 'Display name must be 60 characters or fewer.'], 422);
        db()->prepare('UPDATE users SET display_name = ? WHERE id = ?')
            ->execute([sql_fit($name, 190), $auth['id']]);
        log_event('display_name_change', 'user', $auth['username'], $name !== '' ? "now '$name'" : 'cleared');
        json_out(['ok' => true, 'message' => 'Display name saved.', 'reload' => true]);

    /* ---------------- email address ---------------- */

    case 'set_email':
        if (!mail_enabled()) json_out(['ok' => false, 'error' => 'Email is switched off for this app.'], 422);

        $email = trim($_POST['email'] ?? '');
        if ($err = validate_email($email)) json_out(['ok' => false, 'error' => $err], 422);
        confirm_own_password($auth, 'email_change_fail');

        $me = user_by_id((int)$auth['id']);
        if (strcasecmp($email, (string)$me['email']) === 0 && $me['email_verified_at'] !== null) {
            json_out(['ok' => false, 'error' => 'That is already your confirmed address.'], 422);
        }

        // The address only moves once a code from it comes back — see verify_email.
        $code = twofa_code_new((int)$auth['id'], 'email_verify', $email);
        [$sent, $err] = send_verify_mail($me, $email, $code);
        if (!$sent) {
            db()->prepare("DELETE FROM email_codes WHERE user_id = ? AND purpose = 'email_verify'")
                ->execute([(int)$auth['id']]);
            json_out(['ok' => false, 'error' => "We could not send to that address ($err)."], 502);
        }
        log_event('email_change_start', 'user', $auth['username'], 'code sent to ' . mask_email($email));
        json_out(['ok' => true, 'message' => 'Code sent — enter it to confirm the address.', 'reload' => true]);

    case 'verify_email':
        $pending = email_verify_pending((int)$auth['id']);
        if (!$pending) json_out(['ok' => false, 'error' => 'Nothing to confirm — ask for a new code.'], 422);

        [$ok, $err] = twofa_code_check((int)$auth['id'], 'email_verify', $_POST['code'] ?? '');
        if (!$ok) {
            log_event('email_verify_fail', 'user', $auth['username'], (string)$err);
            json_out(['ok' => false, 'error' => $err], 422);
        }

        $me  = user_by_id((int)$auth['id']);
        $old = (string)$me['email'];
        user_set_email((int)$auth['id'], (string)$pending['email'], true);

        // The old mailbox is the only place the real owner would notice a takeover.
        if ($old !== '' && strcasecmp($old, (string)$pending['email']) !== 0) {
            send_email_changed_notice($me, $old, (string)$pending['email']);
        }
        log_event('email_verified', 'user', $auth['username'], mask_email((string)$pending['email']));
        json_out(['ok' => true, 'message' => 'Address confirmed.', 'reload' => true]);

    case 'cancel_email_change':
        db()->prepare("DELETE FROM email_codes WHERE user_id = ? AND purpose = 'email_verify'")
            ->execute([(int)$auth['id']]);
        json_out(['ok' => true, 'message' => 'Address change cancelled.', 'reload' => true]);

    /* ---------------- two-step sign-in ---------------- */

    case 'twofa_enable':
        if (!twofa_optional()) json_out(['ok' => false, 'error' => 'This is not yours to switch.'], 422);
        $me = user_by_id((int)$auth['id']);
        if ($me['email_verified_at'] === null) {
            json_out(['ok' => false, 'error' => 'Confirm an email address first.'], 422);
        }
        twofa_set_enabled((int)$auth['id'], true);
        log_event('twofa_enable', 'user', $auth['username'], 'by the account owner');
        json_out(['ok' => true, 'message' => 'Two-step sign-in is on.', 'reload' => true]);

    case 'twofa_disable':
        if (!twofa_optional()) json_out(['ok' => false, 'error' => 'This is not yours to switch.'], 422);
        confirm_own_password($auth, 'twofa_disable_fail');
        twofa_set_enabled((int)$auth['id'], false);
        log_event('twofa_disable', 'user', $auth['username'], 'by the account owner');
        json_out(['ok' => true, 'message' => 'Two-step sign-in is off.', 'reload' => true]);

    case 'forget_devices':
        $n = twofa_forget_devices((int)$auth['id']);
        log_event('twofa_devices_forgotten', 'user', $auth['username'], "$n device(s)");
        json_out(['ok' => true, 'message' => 'Every device will be asked for a code again.', 'reload' => true]);

    default:
        json_out(['ok' => false, 'error' => 'Unknown action.'], 400);
}
