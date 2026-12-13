<?php
/**
 * Connection test for API tokens, and the smallest example of an API endpoint:
 *
 *   curl -H "Authorization: Bearer AT-…" https://example.com/app/api/ping.php
 *
 * Answers {"ok":true,"token":"<label>","server_time":"…Z"} for a valid token,
 * or a JSON 401/403/429 explaining what is wrong.
 */

define('AUTH_NO_SESSION', true);   // no session, no cookie: devices don't need one
require_once __DIR__ . '/../lib/auth.php';

$api = require_api_token();

json_out([
    'ok'          => true,
    'token'       => $api['label'],
    'server_time' => gmdate('Y-m-d\TH:i:s\Z'),
]);
