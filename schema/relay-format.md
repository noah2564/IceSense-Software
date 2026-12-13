# Phone relay format (IceSense data server)

How a board without internet gets its data log to the data server: the board's page (open on a phone
connected to the board's Wi-Fi) downloads signed batches from the board, keeps them, and posts them to the
server once the phone is online. The same text can be saved as a file and imported on the server's
**Import** page. The phone never holds the board's API token.

## Lines

UTF-8 text, one batch per line, `\n` line ends (a trailing `\r` is tolerated):

```
<signature> <batch-json>\n
```

- `<signature>`: 64 lower-case hex characters, `HMAC-SHA256(key, msg)` where
  - `key` = `SHA-256(token)` as the **raw 32 bytes** (the token is the board's `AT-…` API token, as ASCII),
  - `msg` = the `<batch-json>` bytes **exactly as sent** (no re-serialising on either side).
- One space, then `<batch-json>`: one JSON object on one line, valid against
  [`upload.schema.json`](upload.schema.json) with `"source": "relay"` and a non-null `time_utc` (the board
  clock when the line was made). At most 500 rows per line.

The server stores only `SHA-256(token)` (hex) for each token, so it can check the signature without
knowing the token. A changed or revoked token makes old files unverifiable: save a new file then.

### Example (Python, as `server/tools/send_sample.py` does it)

```python
import hashlib, hmac, json
key  = hashlib.sha256(token.encode()).digest()
body = json.dumps(batch, separators=(",", ":")).encode()
line = hmac.new(key, body, hashlib.sha256).hexdigest().encode() + b" " + body + b"\n"
```

On the board (mbedtls): `mbedtls_sha256(token, len, key, 0)`, then
`mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, 32, body, len, mac)`.

## Times

- A row's own `time_utc` is used when plausible (2024 or later, at most a day ahead of the server).
- Otherwise, a row of the batch's boot is placed at `batch.time_utc − (batch.uptime_ms − row.uptime_ms)`.
- A row of an earlier boot (`row.boot` < `batch.boot`) without `time_utc` cannot be placed and is rejected
  (`no_time`). The board's page sets the board clock from the phone before downloading, so this only
  happens for log records written before the clock was ever set.

## Duplicates

Rows are keyed on `(device_id, boot, uptime_ms floored to 100 ms)`. Re-sending a file, sending
"everything" again, or relaying rows that were also uploaded live only adds the missing ones.

## Endpoint: `<server>/api/relay.php`

- `POST`, body = one or more lines (`Content-Type: text/plain`, no credentials, at most 2 MB).
  CORS allows any origin, because the page that sends it is the board's own page (`http://icesense.local`
  or the AP address).
- `GET ?ping=1` → `{"ok":true,"server_time":"…"}`: reachability check before sending.
- Per line, the signature is checked against the token that owns the device. A device the server has not
  seen yet is claimed by the active API token whose key matches.
- Reply (200 if at least one line was accepted, else the worst line status: 401 signature, 403 device owned
  by another token, 400 malformed, 413 too large, 429 rate-limited, 503 database busy: send that line again
  later):

```json
{"ok": true, "stored": 1380, "duplicates": 60, "rejected": 0,
 "lines": [{"line": 1, "ok": true, "stored": 60, "duplicates": 0, "rejected": 0, "rejected_reasons": {}},
           {"line": 2, "ok": false, "status": 401, "error": "Signature does not match …"}],
 "server_time": "2026-12-13T10:15:00Z"}
```

- Wrong signatures count as one failed login per request for the sender's address (the server's login
  rate limit). A sender must stop on a 401 line instead of retrying the same data.
