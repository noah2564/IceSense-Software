<?php
/**
 * Outgoing email.
 *
 * Three transports, picked with MAIL_TRANSPORT in config.php: a real SMTP
 * conversation, PHP's mail(), or a "log" mode that writes .eml files to disk
 * and sends nothing (the default, and what you want on a dev machine).
 * No dependencies — the SMTP client below is ~80 lines of sockets.
 *
 *   [$ok, $err] = mail_send('a@b.com', 'Subject', $html, $text);
 *
 * The template's own messages are the send_*_mail() functions at the bottom;
 * they are the place to change wording or add your own branding.
 *
 * Loaded by lib/auth.php, which is where log_event() comes from.
 */

require_once __DIR__ . '/auth.php';

/** False when MAIL_TRANSPORT is 'none' — 2FA and welcome mail switch off with it. */
function mail_enabled(): bool
{
    return MAIL_TRANSPORT !== 'none';
}

/** Syntactically usable address. Also rejects header injection via CR/LF. */
function valid_email(string $email): bool
{
    $email = trim($email);
    return $email !== ''
        && strlen($email) <= 254
        && strpbrk($email, "\r\n\0") === false
        && filter_var($email, FILTER_VALIDATE_EMAIL) !== false;
}

function validate_email(string $email): ?string
{
    return valid_email($email) ? null : 'That does not look like an email address.';
}

/** j***@example.com — for screens that must not show the whole address. */
function mask_email(string $email): string
{
    $at = strrpos($email, '@');
    if ($at === false || $at === 0) return $email;
    $local = substr($email, 0, $at);
    $keep  = mb_substr($local, 0, 1);
    return $keep . str_repeat('*', max(3, mb_strlen($local) - 1)) . substr($email, $at);
}

/**
 * Absolute URL of this app, for links inside emails. Uses APP_URL when set,
 * otherwise works it out from the current request (and returns '' on the CLI,
 * where there is nothing to work it out from — set APP_URL for cron jobs).
 */
function app_url(string $path = ''): string
{
    $base = rtrim(APP_URL, '/');

    if ($base === '' && PHP_SAPI !== 'cli' && ($_SERVER['HTTP_HOST'] ?? '') !== '') {
        $slash      = fn(string $s) => str_replace('\\', '/', $s);
        $projectDir = $slash(dirname(__DIR__));                                  // lib/.. = project root
        $scriptDir  = $slash(dirname((string)($_SERVER['SCRIPT_FILENAME'] ?? '')));
        $urlDir     = rtrim($slash(dirname((string)($_SERVER['SCRIPT_NAME'] ?? '/'))), '/');

        // Scripts in sub-folders (api/…) sit that many levels below the root.
        if ($scriptDir !== $projectDir && str_starts_with($scriptDir, $projectDir . '/')) {
            $down = substr_count(trim(substr($scriptDir, strlen($projectDir)), '/'), '/') + 1;
            for ($i = 0; $i < $down; $i++) $urlDir = rtrim(dirname($urlDir), '/');
        }
        $base = (is_https() ? 'https' : 'http') . '://' . $_SERVER['HTTP_HOST'] . $urlDir;
    }

    if ($base === '') return '';
    return $path === '' ? $base : $base . '/' . ltrim($path, '/');
}

/* ---------------- sending ---------------- */

/**
 * Sends one message. $text is the plain-text alternative; leave it out and it
 * is derived from the HTML.
 *
 * $logLabel is what the audit log records this send as. Pass one for anything
 * whose subject line carries a secret — a sign-in code goes in the subject so
 * it shows up in a phone notification, and the log must not repeat it.
 *
 * @return array{0: bool, 1: ?string}  [sent, error message]
 */
function mail_send(string $to, string $subject, string $html, string $text = '', string $logLabel = ''): array
{
    $to = trim($to);
    if (!mail_enabled())  return [false, 'Email is switched off in config.php (MAIL_TRANSPORT = none).'];
    if (!valid_email($to)) return [false, 'No usable email address.'];
    if (!valid_email(MAIL_FROM)) return [false, 'MAIL_FROM in config.php is not a valid address.'];

    $subject = trim(str_replace(["\r", "\n"], ' ', $subject));
    if ($text === '') $text = mail_html_to_text($html);

    [$headers, $body] = mail_compose($to, $subject, $html, $text);

    [$ok, $err] = match (MAIL_TRANSPORT) {
        'smtp'  => mail_via_smtp($to, $headers, $body),
        'php'   => mail_via_php($to, $subject, $headers, $body),
        'log'   => mail_via_log($to, $headers, $body),
        default => [false, 'Unknown MAIL_TRANSPORT: ' . MAIL_TRANSPORT],
    };

    // Never $subject: see $logLabel above.
    log_event($ok ? 'email_sent' : 'email_fail', 'system',
              $logLabel !== '' ? $logLabel : $subject,
              $to . ' [' . MAIL_TRANSPORT . ']' . ($ok ? '' : ' — ' . $err));

    return [$ok, $err];
}

/** Builds the headers and the multipart/alternative body. */
function mail_compose(string $to, string $subject, string $html, string $text): array
{
    $boundary = 'b' . bin2hex(random_bytes(12));
    $domain   = substr(strrchr(MAIL_FROM, '@') ?: '@localhost', 1);

    $headers = [
        'Date'         => gmdate('D, d M Y H:i:s') . ' +0000',
        'From'         => mail_address(MAIL_FROM, MAIL_FROM_NAME),
        'To'           => $to,
        'Subject'      => mail_encode_header($subject),
        'Message-ID'   => '<' . bin2hex(random_bytes(16)) . '@' . $domain . '>',
        'MIME-Version' => '1.0',
        'Content-Type' => 'multipart/alternative; boundary="' . $boundary . '"',
        'Auto-Submitted' => 'auto-generated',   // stops out-of-office replies bouncing back
    ];
    if (MAIL_REPLY_TO !== '' && valid_email(MAIL_REPLY_TO)) {
        $headers['Reply-To'] = MAIL_REPLY_TO;
    }

    $part = fn(string $type, string $content) =>
        "--$boundary\r\n"
        . "Content-Type: text/$type; charset=UTF-8\r\n"
        . "Content-Transfer-Encoding: base64\r\n\r\n"
        . chunk_split(base64_encode($content), 76, "\r\n");

    $body = "This is a message in MIME format.\r\n\r\n"
          . $part('plain', $text)
          . $part('html', $html)
          . "--$boundary--\r\n";

    return [$headers, $body];
}

/** "Name <addr@example.com>", with the name MIME-encoded when it needs it. */
function mail_address(string $address, string $name = ''): string
{
    $name = trim(str_replace(["\r", "\n", '"'], '', $name));
    return $name === '' ? $address : mail_encode_header($name, true) . ' <' . $address . '>';
}

/** RFC 2047 encoding, used only when the text is not plain ASCII. */
function mail_encode_header(string $value, bool $quote = false): string
{
    if (preg_match('/^[\x20-\x7E]*$/', $value)) {
        return $quote && strpbrk($value, '(),:;<>@[]') !== false ? '"' . $value . '"' : $value;
    }
    return '=?UTF-8?B?' . base64_encode($value) . '?=';
}

function mail_headers_raw(array $headers): string
{
    $out = '';
    foreach ($headers as $k => $v) $out .= "$k: $v\r\n";
    return $out;
}

/* ---------------- transports ---------------- */

/** Writes the message to MAIL_LOG_DIR instead of sending it. */
function mail_via_log(string $to, array $headers, string $body): array
{
    $dir = MAIL_LOG_DIR;
    if (!is_dir($dir) && !@mkdir($dir, 0775, true) && !is_dir($dir)) {
        return [false, "cannot create MAIL_LOG_DIR ($dir)"];
    }
    // Milliseconds in the name, so the newest message is always the last one
    // in the folder however fast they are written.
    $name = gmdate('Ymd-His') . sprintf('.%03d', (int)(fmod(microtime(true), 1) * 1000))
          . '-' . substr(preg_replace('/[^A-Za-z0-9._-]/', '_', $to), 0, 40)
          . '-' . bin2hex(random_bytes(3)) . '.eml';

    $written = @file_put_contents($dir . '/' . $name, mail_headers_raw($headers) . "\r\n" . $body);
    return $written === false ? [false, "cannot write into $dir"] : [true, null];
}

/** Hands the message to PHP's mail() / the local sendmail. */
function mail_via_php(string $to, string $subject, array $headers, string $body): array
{
    unset($headers['To'], $headers['Subject'], $headers['Date']);   // mail() adds these itself
    $lines = [];
    foreach ($headers as $k => $v) $lines[] = "$k: $v";

    $ok = @mail($to, mail_encode_header($subject), $body, $lines, '-f' . MAIL_FROM);
    return $ok ? [true, null] : [false, 'PHP mail() refused the message (no local MTA?)'];
}

/**
 * Speaks SMTP directly: connect, EHLO, optional STARTTLS, optional AUTH,
 * MAIL FROM / RCPT TO / DATA. Every step is checked, and any unexpected
 * reply is returned as a readable error.
 */
function mail_via_smtp(string $to, array $headers, string $body): array
{
    $host    = SMTP_HOST;
    $secure  = SMTP_SECURITY;
    $address = ($secure === 'ssl' ? 'ssl://' : 'tcp://') . $host . ':' . SMTP_PORT;

    $context = stream_context_create(['ssl' => [
        'verify_peer'       => SMTP_VERIFY_TLS,
        'verify_peer_name'  => SMTP_VERIFY_TLS,
        'allow_self_signed' => !SMTP_VERIFY_TLS,
        'SNI_enabled'       => true,
        'peer_name'         => $host,
    ]]);

    $socket = @stream_socket_client($address, $errno, $errstr, SMTP_TIMEOUT,
                                    STREAM_CLIENT_CONNECT, $context);
    if (!$socket) return [false, "cannot connect to $address ($errstr)"];
    stream_set_timeout($socket, SMTP_TIMEOUT);

    // Reads one reply, following multi-line continuations ("250-…" then "250 …").
    $read = function () use ($socket): array {
        $text = '';
        do {
            $line = fgets($socket, 1024);
            if ($line === false) return [0, trim($text) ?: 'no reply (timeout?)'];
            $text .= $line;
        } while (strlen($line) >= 4 && $line[3] === '-');
        return [(int)substr($text, 0, 3), rtrim($text)];
    };
    $send = function (string $line) use ($socket, $read): array {
        fwrite($socket, $line . "\r\n");
        return $read();
    };
    $quit = function (?string $error) use ($socket): array {
        @fwrite($socket, "QUIT\r\n");
        @fclose($socket);
        return [$error === null, $error];
    };

    [$code, $reply] = $read();
    if ($code !== 220) return $quit("server did not greet us: $reply");

    $ehlo = gethostname() ?: 'localhost';
    [$code, $reply] = $send("EHLO $ehlo");
    if ($code !== 250) return $quit("EHLO refused: $reply");

    if ($secure === 'tls') {
        [$code, $starttls] = $send('STARTTLS');
        if ($code !== 220) return $quit("STARTTLS refused: $starttls");
        $crypto = STREAM_CRYPTO_METHOD_TLS_CLIENT
                | STREAM_CRYPTO_METHOD_TLSv1_1_CLIENT | STREAM_CRYPTO_METHOD_TLSv1_2_CLIENT;
        if (@stream_socket_enable_crypto($socket, true, $crypto) !== true) {
            return $quit('TLS handshake failed (certificate not trusted? see SMTP_VERIFY_TLS)');
        }
        [$code, $reply] = $send("EHLO $ehlo");   // capabilities are re-read inside TLS
        if ($code !== 250) return $quit("EHLO after STARTTLS refused: $reply");
    }

    if (SMTP_USER !== '') {
        $mechanisms = strtoupper($reply);
        if (str_contains($mechanisms, 'AUTH') && str_contains($mechanisms, 'PLAIN')) {
            [$code, $auth] = $send('AUTH PLAIN ' . base64_encode("\0" . SMTP_USER . "\0" . SMTP_PASS));
        } else {
            [$code, $auth] = $send('AUTH LOGIN');
            if ($code === 334) [$code, $auth] = $send(base64_encode(SMTP_USER));
            if ($code === 334) [$code, $auth] = $send(base64_encode(SMTP_PASS));
        }
        if ($code !== 235) return $quit('authentication failed: ' . $auth);
    }

    [$code, $reply] = $send('MAIL FROM:<' . MAIL_FROM . '>');
    if ($code !== 250) return $quit("sender rejected: $reply");

    [$code, $reply] = $send('RCPT TO:<' . $to . '>');
    if ($code !== 250 && $code !== 251) return $quit("recipient rejected: $reply");

    [$code, $reply] = $send('DATA');
    if ($code !== 354) return $quit("DATA refused: $reply");

    // Dot-stuffing: a line that is just "." would end the message early.
    $message = mail_headers_raw($headers) . "\r\n" . $body;
    $message = preg_replace('/^\./m', '..', str_replace("\n", "\r\n", str_replace("\r\n", "\n", $message)));

    fwrite($socket, $message . "\r\n.\r\n");
    [$code, $reply] = $read();
    if ($code !== 250) return $quit("server would not accept the message: $reply");

    return $quit(null);
}

/* ---------------- the messages themselves ---------------- */

/** Wraps content in the plain, client-safe HTML shell every message uses. */
function mail_layout(string $heading, string $bodyHtml, string $footer = ''): string
{
    $app  = e(APP_NAME);
    $foot = $footer !== '' ? $footer : 'Sent automatically by ' . $app . '. Nobody reads replies to this address.';

    return <<<HTML
    <!doctype html>
    <html lang="en"><head><meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1"></head>
    <body style="margin:0;padding:24px 12px;background:#f3f5f9;
                 font-family:system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;color:#1c2433;">
      <table role="presentation" cellpadding="0" cellspacing="0" border="0"
             style="max-width:540px;margin:0 auto;width:100%;">
        <tr><td style="padding:0 0 16px;font-weight:600;font-size:15px;color:#64748b;">$app</td></tr>
        <tr><td style="background:#ffffff;border:1px solid #e2e8f0;border-radius:10px;padding:28px 28px 24px;">
          <h1 style="margin:0 0 16px;font-size:20px;line-height:1.3;">$heading</h1>
          $bodyHtml
        </td></tr>
        <tr><td style="padding:16px 4px 0;font-size:12px;line-height:1.5;color:#94a3b8;">$foot</td></tr>
      </table>
    </body></html>
    HTML;
}

/** Good-enough plain-text fallback, so no client ever shows an empty message. */
function mail_html_to_text(string $html): string
{
    $text = preg_replace('#<(script|style)\b[^>]*>.*?</\1>#is', '', $html);
    $text = preg_replace('#<(br|/p|/div|/h[1-6]|/tr)\s*/?>#i', "\n", $text);
    $text = html_entity_decode(strip_tags($text), ENT_QUOTES, 'UTF-8');
    $text = preg_replace("/[ \t]+/", ' ', $text);
    $text = preg_replace("/\n{3,}/", "\n\n", $text);
    return trim(implode("\n", array_map('trim', explode("\n", $text))));
}

/** Sign-in link for the emails, or '' when APP_URL is unset on the CLI. */
function mail_login_link(): string
{
    $url = app_url('index.php');
    return $url === '' ? '' : '<p style="margin:20px 0 0;"><a href="' . e($url) . '"
        style="display:inline-block;background:#4f46e5;color:#ffffff;text-decoration:none;
               padding:10px 18px;border-radius:6px;font-weight:500;">Open ' . e(APP_NAME) . '</a></p>';
}

/**
 * The two-factor code. Deliberately says nothing about which account it is
 * for beyond the username the person just typed.
 */
function send_twofa_mail(array $user, string $code): array
{
    $minutes = max(1, (int)round(TWOFA_CODE_TTL / 60));
    $name    = e($user['display_name'] !== '' ? $user['display_name'] : $user['username']);

    $html = mail_layout('Your sign-in code', <<<HTML
        <p style="margin:0 0 8px;">Hello $name,</p>
        <p style="margin:0 0 20px;">Use this code to finish signing in:</p>
        <p style="margin:0 0 20px;font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;
                  font-size:32px;font-weight:600;letter-spacing:6px;color:#1c2433;
                  background:#f3f5f9;border:1px solid #e2e8f0;border-radius:8px;
                  padding:14px 18px;text-align:center;">$code</p>
        <p style="margin:0 0 4px;color:#64748b;font-size:14px;">
          It expires in $minutes minutes and works once.</p>
        <p style="margin:0;color:#64748b;font-size:14px;">
          If you did not just try to sign in, someone knows this account's password —
          change it, and tell whoever runs this app.</p>
        HTML);

    $text = "Hello $name,\n\nYour sign-in code is: $code\n\n"
          . "It expires in $minutes minutes and works once.\n\n"
          . "If you did not just try to sign in, someone knows this account's password — "
          . "change it, and tell whoever runs this app.";

    // The code is in the subject on purpose — it shows up in the phone
    // notification without opening the mail. Hence the explicit log label.
    return mail_send($user['email'], 'Your ' . APP_NAME . ' sign-in code: ' . $code,
                     $html, $text, 'sign-in code for ' . $user['username']);
}

/** Welcome mail for a freshly created account. */
function send_welcome_mail(array $user, ?string $password = null): array
{
    $name     = e($user['display_name'] !== '' ? $user['display_name'] : $user['username']);
    $username = e($user['username']);
    $level    = e(role_label($user['role'] ?? ''));
    $link     = mail_login_link();
    $url      = app_url('index.php');

    $credentials = '<table role="presentation" cellpadding="0" cellspacing="0" border="0"
        style="margin:0 0 4px;font-size:15px;"><tr>
        <td style="padding:2px 14px 2px 0;color:#64748b;">Username</td>
        <td style="padding:2px 0;font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;
                   font-weight:600;">' . $username . '</td></tr>';
    $credentials .= '<tr><td style="padding:2px 14px 2px 0;color:#64748b;">Access level</td>
        <td style="padding:2px 0;">' . $level . '</td></tr>';

    if ($password !== null) {
        $credentials .= '<tr><td style="padding:2px 14px 2px 0;color:#64748b;">Password</td>
            <td style="padding:2px 0;font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;
                       font-weight:600;">' . e($password) . '</td></tr>';
    }
    $credentials .= '</table>';

    $passwordNote = $password !== null
        ? '<p style="margin:16px 0 0;color:#64748b;font-size:14px;">
             Please change that password after your first sign-in, on the
             <strong>My account</strong> page.</p>'
        : '<p style="margin:16px 0 0;color:#64748b;font-size:14px;">
             Whoever set this up will give you your password separately — it is
             deliberately not in this email.</p>';

    $html = mail_layout('Welcome to ' . e(APP_NAME), <<<HTML
        <p style="margin:0 0 8px;">Hello $name,</p>
        <p style="margin:0 0 20px;">An account has been created for you. Here are the details:</p>
        $credentials
        $passwordNote
        $link
        HTML);

    $text = "Hello $name,\n\nAn account has been created for you on " . APP_NAME . ".\n\n"
          . "Username: {$user['username']}\n"
          . 'Access level: ' . role_label($user['role'] ?? '') . "\n"
          . ($password !== null
                ? "Password: $password\n\nPlease change that password after your first sign-in.\n"
                : "\nWhoever set this up will give you your password separately.\n")
          . ($url !== '' ? "\nSign in: $url\n" : '');

    return mail_send($user['email'], 'Your ' . APP_NAME . ' account', $html, $text,
                     'welcome mail for ' . $user['username']);
}

/**
 * Sends the welcome mail for an account, if the project wants one and the
 * account has an address. Callers pass $password only when the admin asked
 * for it to be included (WELCOME_EMAIL_INCLUDE_PASSWORD).
 *
 * @return array{0: bool, 1: ?string}  [sent, reason it was not]
 */
function welcome_user(int $userId, ?string $password = null): array
{
    if (!WELCOME_EMAIL)  return [false, 'Welcome emails are off in config.php.'];
    if (!mail_enabled()) return [false, 'Email is off in config.php.'];

    $user = user_by_id($userId);
    if (!$user) return [false, 'No such user.'];
    if (!valid_email((string)$user['email'])) return [false, 'That account has no email address.'];

    return send_welcome_mail($user, WELCOME_EMAIL_INCLUDE_PASSWORD ? $password : null);
}

/** Confirms an address a user typed on their own account page. */
function send_verify_mail(array $user, string $address, string $code): array
{
    $minutes = max(1, (int)round(TWOFA_CODE_TTL / 60));
    $name    = e($user['display_name'] !== '' ? $user['display_name'] : $user['username']);

    $html = mail_layout('Confirm this address', <<<HTML
        <p style="margin:0 0 8px;">Hello $name,</p>
        <p style="margin:0 0 20px;">Type this code back into
           <strong>My account</strong> to attach this address to your account:</p>
        <p style="margin:0 0 20px;font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;
                  font-size:32px;font-weight:600;letter-spacing:6px;color:#1c2433;
                  background:#f3f5f9;border:1px solid #e2e8f0;border-radius:8px;
                  padding:14px 18px;text-align:center;">$code</p>
        <p style="margin:0;color:#64748b;font-size:14px;">
          It expires in $minutes minutes. If you did not ask for this, ignore this email —
          nothing changes until the code is entered.</p>
        HTML);

    $text = "Hello $name,\n\nYour confirmation code is: $code\n\n"
          . "Type it back into My account to attach this address to your account.\n"
          . "It expires in $minutes minutes. If you did not ask for this, ignore this email.";

    return mail_send($address, 'Confirm your address for ' . APP_NAME, $html, $text,
                     'address confirmation for ' . $user['username']);
}

/**
 * Goes to the OLD address after a successful change. It is the only warning
 * the real owner gets if someone else moved the account's sign-in codes to
 * an address of their own.
 */
function send_email_changed_notice(array $user, string $oldAddress, string $newAddress): array
{
    if (!valid_email($oldAddress)) return [false, 'no previous address'];
    $name = e($user['display_name'] !== '' ? $user['display_name'] : $user['username']);
    $new  = e(mask_email($newAddress));

    $html = mail_layout('Your address was changed', <<<HTML
        <p style="margin:0 0 8px;">Hello $name,</p>
        <p style="margin:0 0 16px;">The email address on your account has just been changed to
           <strong>$new</strong>. Sign-in codes now go there instead of here.</p>
        <p style="margin:0;color:#64748b;font-size:14px;">
          Did you not do this? Someone else is in your account: change your password and
          tell whoever runs this app, straight away.</p>
        HTML);

    return mail_send($oldAddress, 'Your ' . APP_NAME . ' address was changed', $html, '',
                     'address-change notice for ' . $user['username']);
}

/** "Does mail work at all?" — sent from the admin panel and the CLI. */
function send_test_mail(string $address, string $by = ''): array
{
    $when = gmdate('Y-m-d H:i') . ' UTC';
    $how  = e(MAIL_TRANSPORT === 'smtp' ? 'SMTP via ' . SMTP_HOST . ':' . SMTP_PORT : MAIL_TRANSPORT);
    $who  = $by !== '' ? ' by ' . e($by) : '';

    $html = mail_layout('Email works 🎉', <<<HTML
        <p style="margin:0 0 16px;">If you are reading this, {$how} delivery is configured correctly
           and sign-in codes will reach their recipients.</p>
        <p style="margin:0;color:#64748b;font-size:14px;">Sent$who at $when.</p>
        HTML);

    return mail_send($address, APP_NAME . ' test email', $html, '', 'test mail');
}
