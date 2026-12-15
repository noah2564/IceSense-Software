# Prompt for the firmware thread: upload to the IceSense data server + phone relay

> **Status: implemented** in firmware 0.10.0 (branch `feat/server-upload`): `firmware/lib/serverlink/`, the
> "data server upload" section of `main.cpp`, Settings cards *Data server* and *Phone relay*. Differences from this
> text: the relay position is NVS `rly_boot` + `rly_up`; the status LED does not show upload errors. Kept as the spec.
>
> Raw captures (on-demand single-sample recordings) upload to `api/raw.php` in the same upload round; that contract
> is in [`schema/rawcapture-format.md`](../schema/rawcapture-format.md) ("Data server upload"), not here.

Everything below the line is the prompt. Start it from the IceSense repo root on `main` (`cbg` is defined in your
global CLAUDE.md):

```sh
cbg "$(sed '1,/^---$/d' server/FIRMWARE_PROMPT.md)"
```

---

Implement the board side of the IceSense **data server** in the ESP32 firmware: (A) live upload of every detection
window to the server over HTTPS, and (B) a **phone relay** for boards without internet, where the board's own page
downloads signed batches from the board and posts them to the server once the phone is online.

## Git and project rules (read first)

- The server is already on `main`. Work on a normal feature branch from `main`, e.g. `feat/server-upload`
  (the user's CLAUDE.md rules: commit as you go, never push or merge yourself; the user ships with `/shp`).
- Put the new code in **`firmware/lib/serverlink/`** behind **`#if SERVER_UPLOAD_ENABLED`** (in
  `config_advanced.h`), the way MQTT sits behind `MQTT_ENABLED`, so a build without it is unchanged. Keep the
  `main.cpp` hooks few and short; bump `FW_VERSION` in `config.h` as usual when done.
- Follow CLAUDE.md:
  - All prints go through `Console`, never `Serial`.
  - Keep `simulator/device.py` and `tests/test_simulator.py` in step with the firmware API.
  - When `main.cpp` needs a new Arduino API, extend the host-check stubs instead of `#ifdef`-ing `main.cpp`.
  - **Watchdog** (`WDT_TIMEOUT_S` 60 s): any long work in `loop()` or a web handler (the relay download streams
    MBs) calls `wdtLoopAlive()` per chunk, like `/api/log.csv` does. A new task is not watched unless you add it;
    do not block `loop()` on the network. `heapCheck()` restarts the board when free heap stays below
    `WDT_MIN_FREE_HEAP` (20 kB) for a minute: measure the heap during a TLS handshake.
  - `scheduleReboot(why)` always takes a reason.
  - MQTT already has a TLS client (`WiFiClientSecure netClient` + `setCACert(MQTT_CA_CERT)`, under
    `MQTT_ENABLED`): reuse its pattern, but give the upload its own client (both can be on at once).
  - The status LED (`lib/statusled`) has a "net" health tick: decide with the user whether a failing upload
    should show there (default: no).
  - The one-page manuals `docs/manual/technician.html` and `lab.html` must be updated for user-visible changes
    (new Settings cards, API) and stay ONE A4 page each (`docs/manual/build.sh`, check the page count).
  - Update CLAUDE.md (the "Data server" block) and the README when done.

## The server contract (already implemented; don't change it from the firmware side)

Read these first:
- `server/README.md`, section "Device API";
- `schema/upload.schema.json`: the upload body, also used as the JSON part of relay lines;
- `schema/relay-format.md`: relay lines and the HMAC;
- `server/tools/send_sample.py`: a working Python client for both paths;
- `tests/test_server.py`: the server's behaviour, executable.

In short:
- `POST <url>/api/ingest.php`
  - Headers: `Authorization: Bearer AT-…` **and** `X-Api-Token: AT-…`, plus `Content-Type: application/json`.
  - Body `{schema:1, device_id, fw, boot, uptime_ms, time_utc|null, clock, window_s, status:{rssi_dbm, free_heap},
    rows:[…]}`, at most 500 rows / 512 KB.
  - Each row carries the `CSV_ROW_HEADER` values (without `state_name`), plus `uptime_ms` (= `Hist.ms`),
    `time_utc` (null if the clock is not set) and `trigger` (`boot` | `change` | `periodic`).
  - Replies: 200 `{stored, duplicates, rejected, rejected_reasons, server_time}`, 400, 401, 403, 413, 429.
- Rows are keyed on `(device_id, boot, uptime_ms floored to 100 ms)`, so resending is always safe, and a live row
  and the relayed data-log row of the same window collapse into one.
- `GET <url>/api/ping.php` with the token returns `{ok, token:<label>, server_time}`. Use it for a *Test* button.
- Relay line: `<hex HMAC-SHA256(key = SHA-256(token) raw 32 bytes, msg = batch-json bytes)> <batch-json>\n`.
  - `batch-json` = the upload body plus `"source":"relay"` and a non-null `time_utc` (the board clock when the line
    was made).
  - Rows of earlier boots need their own `time_utc` and `boot`.
  - The server endpoint is `POST <url>/api/relay.php`: text/plain, no credentials, CORS `*`; `GET ?ping=1` checks
    reachability.
- Run a local server for testing (needs PHP 8.1+; on this Mac:
  `export PATH="$HOME/.config/herd-lite/bin:$PATH"`):
  ```sh
  cd server && cp config.local.example.php config.local.php   # set SETUP_KEY, add define('FORCE_HTTPS', false);
  php -S 0.0.0.0:8080   # then http://<mac-ip>:8080 → setup.php; php manage.php create-token "Board 1" api
  ```

## A. Live upload

1. **Settings** in NVS (keys ≤ 15 chars):
   - `srv_en` (0/1, default 0); `srv_url` (base URL, e.g. `https://example.com/icesense`, no trailing slash);
     `srv_tok` (token); `srv_int` (upload interval s, default 30, range 10–300); `srv_ins` (allow insecure TLS,
     default 0).
   - API: `GET /api/server` returns `{enabled, url, token_set, interval_s, insecure, status:{…}}` and **never the
     token**. `POST /api/server` takes a partial update; an empty `token` keeps the stored one.
   - Never print the token to the Console.
2. **Source rows:** the existing `hist` ring (`HISTORY_LEN` = 900 windows = 30 min at 2 s).
   - Remember the `ms` of the last row the server accepted. Each interval, send all newer rows, at most
     `SERVER_BATCH_ROWS` (150) per POST.
   - `hist` is written by `processWindow()` in `loop()` and has no lock today. Add one (a small mutex or a critical
     section around `histPush()` and the copy), and copy rows out before doing any network I/O.
   - Rows that leave the ring before they are sent are lost. Count them (`lost_rows`) and show the count. No
     backfill from the data log (the relay covers that by hand).
   - `time_utc` per row = now − (millis() − row.ms) when `timeSynced()`, else null.
   - `trigger`: `boot` for the first window after power-up, `change` when state or defrost request differs from
     the previous row, else `periodic`.
3. **Upload task:** its own FreeRTOS task with low priority on core 0 (the sensor task is on core 1).
   - It must never block `loop()` or the web server.
   - Use `HTTPClient` + `WiFiClientSecure`, timeouts of about 5 s, keep-alive between batches of one round, and only
     while `WiFi.status() == WL_CONNECTED` (station mode).
   - Serialise with ArduinoJson (pinned 7.4.3) into a buffer sized from the row count. Measure the stack (start at
     8–10 KB for TLS) and the free heap during the handshake: PSRAM is disabled on this board.
4. **TLS:** verify the server with the Mozilla CA bundle.
   - Arduino-ESP32 2.0.x: `WiFiClientSecure::setCACertBundle()` + `board_build.embed_files`, with the bundle built
     by the core's `gen_crt_bundle.py`. Check the installed core version under `~/.platformio/packages/` first.
   - `srv_ins` = 1 → `setInsecure()` (page shows a warning).
   - Check what happens while the clock is not set (cert date checks).
   - When `clock.source` is none, set the clock from the reply's `server_time` and report the source as
     `"server"` (the schema already allows it).
5. **Retry policy:**
   - Network error or 5xx: exponential back-off 30 s → 5 min.
   - 401/403: stop, show the server's error text, retry every 5 min (a token or claim fix on the server side
     needs no reboot).
   - 400: drop that batch, log the reason once, continue.
   - 413: halve the batch size (minimum 10) and retry.
   - 429: wait 5 min.
   - The board must never retry faster than this, even after a reboot loop.
6. **Status:**
   - A `server{enabled, state ("off"|"ok"|"error"|"waiting_wifi"), last_ok_utc, last_error, last_http,
     queued_rows, lost_rows, sent_rows}` block in `/api/state` and on the card.
   - Console lines only when the state changes, never per batch.
7. **Page:** a Settings card "Data server": enable, URL, token (write-only field that shows "set" / "not set"),
   interval, insecure switch, *Test* button (`ping.php`, result shown on the card's `.msg` line), and the status.
   The Overview header can show a small "server ok / error" hint.

## B. Phone relay (board without internet → phone → server)

Browsers allow no background sync on a plain-http page, so uploading works only while the board's page stays open
on the phone. Hence the page keeps the data in IndexedDB and retries.

1. **`GET /api/phone-relay?since=last|all`** (logged in): streams signed relay lines built from the flash data log
   (`dataLog.stream()`), oldest first, chunked like `/api/log.csv`. It answers 409 if `!timeSynced()`; the page
   syncs the clock from the phone first (`syncClock()` already exists).
   - Parse each log line (`LOG_CSV_HEADER`: `boot,uptime_s,time_utc,trigger,` + `CSV_ROW_HEADER`; rows written
     before the chip/cap temp columns existed have fewer columns, so take missing ones as null):
     - `uptime_ms` = `uptime_s` × 1000 (one decimal: exact);
     - an empty `time_utc` becomes null;
     - empty fields become null;
     - `state_name` is dropped.
   - Group rows into lines of at most `RELAY_ROWS_PER_LINE` (60; keep each line's JSON small enough for the heap)
     and never mix boots in a line.
     - Batch `boot` = current `bootCount`, `uptime_ms` = millis(), `time_utc` = now.
     - Rows of earlier boots carry their `boot`.
   - Sign with mbedtls: `mbedtls_sha256` of the token → key, then `mbedtls_md_hmac` (SHA-256) over the exact
     serialised bytes.
   - Put the HMAC into a small portable C++ helper in `lib/serverlink/` (with its own SHA-256 for the host build)
     and test it against Python `hmac` in pytest.
   - Response headers: `X-Relay-Rows`, `X-Relay-Lines`, and `X-Relay-Last: <boot>:<uptime_ms>`.
2. **`POST /api/phone-relay/ack {boot, uptime_ms}`**: the page calls it after it has stored the lines (IndexedDB or file).
   The board saves it in NVS `rly_pos` (a 12-byte blob or two keys). `since=last` starts after it. "Everything"
   resends the whole log; the server drops the duplicates.
3. **Page card "Phone relay"** (Settings, next to Data server; shown when `srv_url` and a token are set):
   - Explain it in one sentence: "No internet here? Download the log to this phone; it is sent to the data server as
     soon as the phone is online — keep this page open."
   - **Send via this phone**:
     - fetch `/api/phone-relay?since=last`, store the lines in IndexedDB (database per origin: note that
       `http://icesense.local` and `http://192.168.4.1` are different origins), then ack;
     - then try `POST {srv_url}/api/relay.php` in groups of ≤ 50 lines / ≤ 1 MB (like `server/assets/import.js`);
     - delete lines from IndexedDB once their reply is `ok` or a non-retryable 400;
     - retry every 10 s, on the `online` event and on page load;
     - first `GET {srv_url}/api/relay.php?ping=1` with a 3 s timeout (the phone may still be on the board's AP).
   - **Stop on 401/403**: don't retry and don't delete. Show "the board's token was changed or the device belongs to
     another token — download again". Each bad signature counts as a failed login for the phone's address on the
     server (5 per 15 min → 429).
   - Status line: "N rows waiting — connect to the internet and keep this page open" → "Uploaded N (M already
     there)".
   - **Save file**: the same lines as `<deviceId>-relay-<utc>.txt` (`Blob` + `a[download]`), imported later on the
     server's Import page.
   - Option "Everything" (instead of "since last"), with a note that it may take a while.
   - Resolution is the data log's interval (default 60 s + every change). For finer offline data, lower
     `log_int` (at 2 s the flash holds about one day). The card says so.

## Simulator, host check, tests

- `simulator/device.py`:
  - mirror `GET/POST /api/server` and the status block;
  - add `GET /api/phone-relay` + `POST /api/phone-relay/ack`, signing with `--token`;
  - add optional `--server-url URL --token AT-…` that really POSTs the simulated windows to a server, so the cards
    can be tried end to end against `php -S` without a board.
  - `tests/test_simulator.py`: cover them.
- `firmware/hostcheck`:
  - stub `HTTPClient` / `WiFiClientSecure` (record each request; scripted replies 200 / 401 / 413 / 500 /
    timeout); validate every recorded body against `schema/upload.schema.json` in `check_out.py`;
  - check the retry policy (no request storm; 413 halves; 401 stops), that rows are not lost across a 500, and that
    the token never appears in Console output or `/api/state`;
  - check relay lines: signature verifies with Python `hmac`, rows parse back to the log values, no mixed boots.
- `tests/`: an end-to-end test that runs the simulator against `php -S` (reuse the fixture idea from
  `tests/test_server.py`; skip without `php`) and checks rows arrive with the right times, via live and via
  relay, without duplicates.
- Build `pio run` (and `-t uploadfs` for the page); check flash use (3 MB app slot) and the free heap with AP + STA
  + TLS.

## Acceptance

- With the board on the factory WiFi and a token set, the dashboard shows it online within one interval, with
  every 2 s window, through server restarts and WiFi drops shorter than 30 min (no gaps, no duplicates).
- A wrong token shows the server's message on the card within one interval and causes at most one request per
  5 min.
- With the board offline, "Send via this phone" + walking to a network uploads the log. "Save file" + the server's
  Import page gives the same result. Sending twice adds nothing.
- `python -m pytest tests` and `firmware/hostcheck/run.sh` pass. The CLAUDE.md "Data server" block describes the
  firmware side (NVS keys, task, lock, retry policy, relay endpoints).
