<?php
/** Small shared helpers: escaping, JSON responses, CSRF, client info, headers. */

function e(?string $s): string
{
    return htmlspecialchars((string)$s, ENT_QUOTES, 'UTF-8');
}

function json_out(array $data, int $status = 200): never
{
    http_response_code($status);
    header('Content-Type: application/json; charset=utf-8');
    echo json_encode($data);
    exit;
}

function redirect(string $to): never
{
    header('Location: ' . $to);
    exit;
}

function is_https(): bool
{
    if (TRUST_PROXY && ($_SERVER['HTTP_X_FORWARDED_PROTO'] ?? '') !== '') {
        return strtolower(explode(',', $_SERVER['HTTP_X_FORWARDED_PROTO'])[0]) === 'https';
    }
    return (!empty($_SERVER['HTTPS']) && $_SERVER['HTTPS'] !== 'off')
        || ($_SERVER['SERVER_PORT'] ?? null) == 443;
}

function client_ip(): string
{
    // X-Forwarded-For is client-controlled unless a proxy rewrites it, so it
    // is only trusted when the project explicitly opts in.
    if (TRUST_PROXY && ($_SERVER['HTTP_X_FORWARDED_FOR'] ?? '') !== '') {
        return trim(explode(',', $_SERVER['HTTP_X_FORWARDED_FOR'])[0]);
    }
    return $_SERVER['REMOTE_ADDR'] ?? '';
}

function client_agent(): string
{
    return substr($_SERVER['HTTP_USER_AGENT'] ?? '', 0, 250);
}

/** Sends security headers and, if configured, forces HTTPS. */
function send_security_headers(): void
{
    if (PHP_SAPI === 'cli' || headers_sent()) return;

    if (FORCE_HTTPS && !is_https()) {
        $host = $_SERVER['HTTP_HOST'] ?? 'localhost';
        $uri  = $_SERVER['REQUEST_URI'] ?? '/';
        header('Location: https://' . $host . $uri, true, 301);
        exit;
    }
    if (!SECURITY_HEADERS) return;

    header('X-Content-Type-Options: nosniff');
    header('X-Frame-Options: DENY');
    header('Referrer-Policy: same-origin');
    // Everything this template loads is same-origin, so a strict policy fits.
    // Widen it here if your app pulls in fonts, images or scripts elsewhere.
    header("Content-Security-Policy: default-src 'self'; img-src 'self' data:; "
         . "base-uri 'self'; form-action 'self'; frame-ancestors 'none'");
    if (is_https()) {
        header('Strict-Transport-Security: max-age=31536000; includeSubDomains');
    }
}

/* ---- time -------------------------------------------------- */

/** Formats a UTC timestamp from the DB. Everything stored is UTC. */
function fmt_utc(?string $sqlTime): string
{
    return $sqlTime ? substr($sqlTime, 0, 16) : 'never';
}

/** Formats a unix timestamp as UTC, so it matches the DB timestamps. */
function fmt_utc_ts(int $ts): string
{
    return gmdate('Y-m-d H:i', $ts);
}

/* ---- CSRF -------------------------------------------------- */

function csrf_token(): string
{
    if (empty($_SESSION['csrf'])) $_SESSION['csrf'] = bin2hex(random_bytes(16));
    return $_SESSION['csrf'];
}

/** For JSON endpoints: rejects the request unless a valid CSRF token was sent. */
function csrf_check(): void
{
    $sent = $_POST['csrf'] ?? $_SERVER['HTTP_X_CSRF_TOKEN'] ?? '';
    if ($sent === '' || !hash_equals($_SESSION['csrf'] ?? '', $sent)) {
        json_out(['ok' => false, 'error' => 'Session expired — reload the page and try again.'], 400);
    }
}
