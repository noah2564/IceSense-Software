<?php
/** JSON endpoint for the login page: the password step, the kiosk token, and
 *  the two-factor code that finishes a user login. */

require_once __DIR__ . '/../lib/auth.php';

if ($_SERVER['REQUEST_METHOD'] !== 'POST') json_out(['ok' => false, 'error' => 'POST only.'], 405);
csrf_check();

/** The code step, with everything the form needs to show itself. */
function twofa_response(): never
{
    $pending = twofa_pending();
    json_out([
        'ok'         => true,
        'twofa'      => true,
        'email'      => $pending['email'] ?? '',
        'expires_in' => twofa_seconds_left($pending),
        'resend_in'  => TWOFA_RESEND_COOLDOWN,
    ]);
}

switch ($_POST['action'] ?? '') {

    case 'user_login':
        // Also reachable with AUTH_ENABLE_USERS = false: login_user() then
        // accepts admins only, so kiosk-only projects keep an admin door.
        [$ok, $err, $stage] = login_user(
            $_POST['username'] ?? '',
            $_POST['password'] ?? '',
            ($_POST['remember'] ?? '') === '1'
        );
        // Password right, but the account wants a code first.
        if ($stage === 'twofa') twofa_response();
        $redirect = REDIRECT_USER;
        break;

    case 'kiosk_login':
        if (!AUTH_ENABLE_KIOSKS) json_out(['ok' => false, 'error' => 'Kiosk logins are disabled.'], 403);
        [$ok, $err] = login_kiosk($_POST['token'] ?? '');
        $redirect = REDIRECT_KIOSK;
        break;

    case 'twofa_verify':
        [$ok, $err] = twofa_verify($_POST['code'] ?? '', ($_POST['trust_device'] ?? '') === '1');
        $redirect = REDIRECT_USER;
        break;

    case 'twofa_resend':
        [$ok, $message] = twofa_resend();
        if (!$ok) json_out(['ok' => false, 'error' => $message], 429);
        json_out(['ok' => true, 'twofa' => true, 'message' => $message,
                  'expires_in' => twofa_seconds_left(), 'resend_in' => TWOFA_RESEND_COOLDOWN]);

    case 'twofa_cancel':
        twofa_cancel();
        json_out(['ok' => true, 'cancelled' => true]);

    default:
        json_out(['ok' => false, 'error' => 'Unknown action.'], 400);
}

$ok ? json_out(['ok' => true, 'redirect' => $redirect])
    : json_out(['ok' => false, 'error' => $err], 401);
