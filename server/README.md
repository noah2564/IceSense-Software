# IceSense data server

A small PHP + SQLite web app that collects data from IceSense boards, charts it and exports it.

- Boards upload their 5 s detection windows in batches (every 30 s by default), authenticated with a per-board
  **API token**.
- People sign in (username + password) to see the dashboard, export CSV and import relay files.
- A board without internet can still deliver its data log through a phone (**phone relay**) or a saved file.

It needs no build step, no Composer and no database server: upload the folder to any PHP host.
The login system is the reusable `loginpage` template; its own documentation is in [AUTH_README.md](AUTH_README.md).

> The board side is in the firmware since 0.10.0 (`firmware/lib/serverlink/`, spec: [FIRMWARE_PROMPT.md](FIRMWARE_PROMPT.md)).
> `tools/send_sample.py` and the simulator (`python -m simulator.device --upload`) still play a board for host tests.

## Requirements

- PHP **8.1 or newer** with `pdo_sqlite` (almost every host has it), Apache with `.htaccess` (`AllowOverride All`).
- HTTPS. The board's token travels in a header, and pages refuse plain http unless `FORCE_HTTPS` is turned off.
- About 3.5 MB of disk per board per day (5 s windows, ~200 bytes per reading; ~1.3 GB a year). The Devices page
  shows the database size; `DATA_RETENTION_DAYS` limits it.

## Deploy on shared hosting (cPanel, Plesk, any FTP host)

1. **Upload** the contents of `server/` to a folder of your site, e.g. `public_html/icesense/` (FTP/SFTP or the
   host's file manager). Do not upload `data/*.sqlite` from a local test.
2. **Data folder** (recommended): create a folder *outside* `public_html`, e.g. `/home/<you>/icesense-data`, writable
   by PHP (755 is usually enough; 775/777 only if PHP runs as another user). Without it, the app uses `data/`
   next to the code, which `data/.htaccess` blocks from the web.
3. **Configure**: copy `config.local.example.php` to `config.local.php` (same folder) and edit it:
   ```php
   define('SETUP_KEY', '<a long random string>');          // php -r 'echo bin2hex(random_bytes(16));'
   define('DATA_DIR', '/home/<you>/icesense-data');         // the folder from step 2 (optional)
   ```
   Until this file exists every page answers **503 "not configured"**, so a half-finished upload exposes nothing.
4. **First admin**: open `https://<your-site>/icesense/`. It redirects to `setup.php`. Enter the setup key and
   choose the admin's username and password. The page closes for good once a user exists.
   Nothing is seeded: there is no `admin/admin` on a public install.
5. **Token for a board**: **Users & tokens** → *Tokens* → type **API** → label it (e.g. "Cold room 2") →
   *Create*. Copy the `AT-…` token now (only a hash is stored).
6. **Board**: on the board's page, open **Settings → Data server**, then enter the address
   (`https://<your-site>/icesense`) and the token. Press *Test connection*, then set *Upload* to on and *Save*. The
   board shows up on the Dashboard after its first batch. Or set `SERVER_URL`, `SERVER_TOKEN` and
   `SERVER_UPLOAD_ON 1` in the firmware's `include/secrets.h` before flashing: the board then uploads from its first
   boot (until the page saves other settings; *Use firmware defaults* on the card goes back to them).
   Without internet on site: Settings → *Phone relay* →
   *Send via this phone* (the page uploads once the phone is online) or *Save file* for the Import page.

Test the host before any board exists, from the repo root (needs Python 3):

```bash
python server/tools/send_sample.py --url https://<your-site>/icesense --token AT-...            # 6 h of fake data
python server/tools/send_sample.py --url https://<your-site>/icesense --token AT-... --hours 1 --live   # keeps sending
```

### Updating

Upload the new files over the old ones. `config.local.php` and the data folder are not part of the upload, so
settings, users and data stay. Database tables upgrade themselves on first use.

### Backups

Copy the two files in the data folder: `icesense.sqlite` (readings) and `auth.sqlite` (users, tokens, log).
To copy them while the site is live, also take the `-wal` files, or run `sqlite3 icesense.sqlite ".backup b.sqlite"`
over SSH.

## Pages

| Page | Who | What |
|---|---|---|
| Dashboard | everyone signed in | Latest state and values, online dot, one time range for all charts (1 min, 5 min, 15 min, 1 h, 3 h, 6 h, 24 h, 7 d, 30 d or custom; remembered per browser), tiles grouped as Ice / Sensors (latest capacitance change and resistance + pull-up) / Temperatures / Outputs, charts (state / defrost / heater / relay lanes, ice thickness, capacitance Δ%, resistance with each pull-up's line, temperatures, heater energy: cumulative over the range with the heater-on spans shaded, plus on-time and energy per heater), a "Heater energy in range" tile, state-change table, CSV export. Drag across a chart to zoom in, *Back* to return. Refreshes while the range ends at "now": every 10 s up to 1 h, else every 30 s. |
| Raw captures | everyone signed in | Raw capture sessions per board: start time, rate, duration, samples, size, missing blocks; *CSV* / *.bin* download. Admins can delete a session. |
| Import | everyone signed in | Upload a relay file saved on a board's page. |
| Devices | admins | Boards, reading counts, owning token, rename, release a token claim, export, delete (readings and raw captures); database size. |
| Users & tokens | admins | Users, roles (viewer / admin), API tokens, auth log (template admin panel). |

Roles: **viewer** sees and exports everything; **admin** also manages devices, users and tokens.
CLI on hosts with SSH: `php manage.php help` (create users and tokens, reset passwords).

## Device API

### `POST api/ingest.php` (board → server)

```
Authorization: Bearer AT-…      (and X-Api-Token: AT-… : some hosts strip Authorization)
Content-Type: application/json
```

Body: one batch, described field by field in [`schema/upload.schema.json`](../schema/upload.schema.json):

```json
{"schema":1,"device_id":"esp32-3c84279f1a20","fw":"0.11.0","boot":12,"uptime_ms":7230500,
 "time_utc":"2026-12-13T10:15:00Z","clock":"ntp","window_s":2,"heater_power_w":0.25,"cap_heater_power_w":null,
 "status":{"rssi_dbm":-61,"free_heap":143000},
 "rows":[{"uptime_ms":7200000,"time_utc":"2026-12-13T10:14:30Z","trigger":"periodic","state":3,
          "thickness_mm":1.7,"defrost_request":0,"heater_on":1,"cap_delta_pct":17.1,"cap_counts":932709,
          "res_log10":6.4,"temp_c":21.7,"chip_temp_c":41.3,"cap_temp_c":-3.0,"cap_heater_on":0,
          "relay_on":null,"heater_on_time_ms":125400,"cap_heater_on_time_ms":0}, …]}
```

| Reply | Meaning | Board should |
|---|---|---|
| 200 `{ok, stored, duplicates, rejected, rejected_reasons, server_time}` | Batch processed (bad rows are counted, not fatal) | Move on. It may set its clock from `server_time` if it has none |
| 400 | Malformed body | Drop the batch, log why |
| 401 (`WWW-Authenticate: Bearer`) | Missing, wrong, revoked or expired token. "No token in request" means the host stripped the headers | Stop and show it, retry every 5 min |
| 403 | Device belongs to another token (an admin can *Release* it) | Same as 401 |
| 413 | More than 500 rows or 512 KB | Halve the batch |
| 429 | Wrong token and too many failed logins from this address (a valid token is never blocked) | Back off |
| 503 | Database busy or unavailable | Keep the rows, back off and retry |

Rules the server applies:
- **Duplicates**: rows are keyed on `(device_id, boot, uptime_ms floored to 100 ms)`, so resending is harmless.
  The 100 ms floor matches the data log's `uptime_s` (one decimal), so a live row and the relayed log row of the
  same window are one reading.
- **Time**: a row's `time_utc` is used if it is 2024 or later and at most a day ahead. Otherwise a row of the
  batch's boot is placed at `arrival − (batch.uptime_ms − row.uptime_ms)` (`time_source` = `server` in the export).
  A row of an earlier boot without a clock is rejected (`no_time`).
- **Device claim**: the first token that uploads for a `device_id` owns it, and other tokens get 403. Rotating
  the token keeps the claim, because it is stored by token id.

### `POST api/raw.php` (board → server: raw capture)

On-demand recordings of the single, un-averaged sensor samples (Diagnostics → Raw capture on the board). The binary
format and the upload contract are in [`schema/rawcapture-format.md`](../schema/rawcapture-format.md).

```
Authorization: Bearer AT-…      (and X-Api-Token: AT-…)
Content-Type: application/octet-stream
X-Ice-Boot: 17                  board's boot counter when sending
X-Ice-Uptime-Ms: 723000         board's millis() when sending
body = 1 session record ('S') + 1..N block records ('B') of that session, at most 1 MB (RAW_MAX_BYTES)
```

| Reply | Meaning |
|---|---|
| 200 `{ok, session:"1a2b3c4d", stored, duplicates, server_time}` | Blocks stored; a block already there (device, session, seq) counts as a duplicate |
| 400 | Malformed: bad CRC, truncated record, no session record first, a block of another session, bad session JSON, broken sample data. Nothing of the body is stored; the board drops these blocks |
| 401 / 403 / 429 | As for ingest (token, device claimed by another token, rate limit). The claim uses the session JSON's `device_id` |
| 413 | Body over 1 MB: send fewer blocks |
| 503 | Database busy: retry later |

Time of a block's first sample: its `utc_ms` if 2024 or later and at most a day ahead (`device`); otherwise, for a
block of the request's boot (`X-Ice-Boot`), `arrival − (X-Ice-Uptime-Ms − uptime_ms)` (`server`); otherwise taken
from the nearest block (by uptime) of the same session and boot that has one of those times (`session`; filled in
later too, when such a block arrives); otherwise none (kept, exported without a time). Stored in
`raw_sessions` / `raw_blocks` (the exact block records) in `icesense.sqlite`.

### `GET api/raw_export.php?device=<id>&session=<8 hex>&format=csv|bin` (signed in)

- `bin`: a capture file, the session record then every block record in seq order (what `lab/rawcapture.py` reads).
- `csv`: one row per sample, the same columns and formats as `lab/rawcapture.py`:
  `session,seq,i,boot,uptime_ms,utc_ms,time_utc,flags,cap_ok,cap_amplitude_warning,cap_code,res0_ok,res0_code,res1_ok,res1_code,t0_ok,t0_c,t1_ok,t1_c,heater_on,res_saturated`.
  `utc_ms` / `time_utc` are the server-placed times (empty when unknown), invalid values are empty.

Deleting a session (admins): `POST api/raw_sessions.php` `action=delete device=<id> session=<8 hex> csrf=…`.

### `api/relay.php` (phone or file → server)

Signed lines `<HMAC> <batch-json>`; no login and no token on the phone; CORS open. The full format, signature
and reply are in [`schema/relay-format.md`](../schema/relay-format.md).

### `GET api/ping.php`

With the token, it returns `{ok, token: "<label>", server_time}`. The board's *Test* button uses it.

## Export

Raw captures have their own download (CSV or .bin per session) on the **Raw captures** page; see `api/raw_export.php` above.

**Export CSV** on the dashboard (current range) or **Export all** on the Devices page. The columns are the
board's data-log columns plus `device_id,time_source`:

```
boot,uptime_s,time_utc,trigger,state,state_name,thickness_mm,defrost_request,heater_on,cap_delta_pct,
cap_counts,res_log10,temp_c,chip_temp_c,cap_temp_c,cap_heater_on,relay_on,heater_on_time_ms,
cap_heater_on_time_ms,device_id,time_source,heater_power_w,cap_heater_power_w
```

`heater_on` is the main PCB heater; `cap_heater_on`, `relay_on` and the two on-time columns come from firmware 0.11.0
(empty for older boards and for outputs whose pin is not defined). `*_on_time_ms` = ms the heater was on since the
board's boot, exact: newest minus oldest value of one boot = on-time in between; times the heater power = energy. The
dashboard adds that up per boot for the chosen range (time before a boot's first reading in the range is left out).
Energy = that raw on-time x the device's NEWEST reported power (W) (`heater_power_w`, `cap_heater_power_w` of its
latest batches), applied to all its data: a corrected wattage on the board recalculates old ranges too. The power is
still stored with each reading (last two export columns; 400 outside 0-10000 W), but only the newest is used.
`api/series.php` returns it as `power_w`. `api/series.php` returns `on_time` (ms), `energy_wh`
(`heater`, `cap_heater`, `total`) and `series.energy` (Wh used since the range start, per bucket). An existing
database gets the six new columns on the first request after the update (`PRAGMA user_version` 2).

Live rows from boards with the resistive auto-range board also carry `res_10k_log10`, `res_100k_log10`, `res_1m_log10`
(each pull-up's own reading, absent at a rail) and `res_pullup_ohm` (10000 / 100000 / 1000000, the range behind
`res_log10`; any other value = 400 `bad_value`). Stored per reading (`PRAGMA user_version` 4, columns added on the
first request), not in the CSV export. `api/series.php` returns `series.res10k/res100k/res1m` and `latest.cap_delta_pct`,
`latest.res_log10`, `latest.res_pullup_ohm`; the dashboard draws the three as solid lines over the chosen value (a
wide grey band) and shows the latest capacitance change and resistance (with the pull-up) in the Sensors tiles.

So `lab/` tools that read the device log read it too. State codes are in `docs/outputs.md`:
0 unknown, 1 clear, 2 condensation, 3 frost, 4 ice, 5 melting.

## Settings (config.php)

| Constant | Default | |
|---|---|---|
| `DATA_RETENTION_DAYS` | 0 | 0 = keep everything; otherwise older readings are deleted (at most hourly, during uploads) |
| `RAW_RETENTION_DAYS` | 0 | 0 = keep; otherwise raw capture sessions whose last new block arrived longer ago are deleted whole (at most hourly, during raw uploads) |
| `RAW_MAX_BYTES` | 1 MB | per raw capture upload (the board sends ≤ 32 kB) |
| `INGEST_MAX_ROWS` / `INGEST_MAX_BYTES` | 500 / 512 KB | per upload request |
| `RELAY_MAX_BYTES` | 2 MB | per relay request (the Import page sends ≤ 1 MB pieces) |
| `ONLINE_AFTER_S` | 120 | a board counts as online if it uploaded within this time |
| `CHART_MAX_POINTS` | 1500 | chart points per series; longer ranges are averaged per bucket |
| `FORCE_HTTPS` | true | override in `config.local.php` for local plain-http tests only |
| `TWOFA_MODE`, `MAIL_*` | off | e-mail codes need SMTP: see AUTH_README.md |

## Local test

```bash
cd server && cp config.local.example.php config.local.php   # set SETUP_KEY, add define('FORCE_HTTPS', false);
php -S 127.0.0.1:8080                                        # http://127.0.0.1:8080 → setup.php
php manage.php create-token "Board 1" api                    # prints AT-…
cd .. && python server/tools/send_sample.py --url http://127.0.0.1:8080 --token AT-...
python -m pytest tests/test_server.py                        # end-to-end tests (skipped without php)
```

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Every page says "not configured" | `config.local.php` missing or `SETUP_KEY` shorter than 12 characters |
| Board gets 401 "no token in request" | The host drops `Authorization`; the board also sends `X-Api-Token`, so check that `.htaccess` was uploaded (hidden file!) |
| Board gets 403 "belongs to another token" | The board got a new token (not a rotated one): Devices → *Release token* |
| 403 "needs https" | Use the `https://` address in the board's settings |
| Board: "cannot connect (server name, internet access or TLS certificate)" | Check the address and the factory network's internet access. The board trusts the public CAs built into the firmware (Mozilla list); a self-made certificate needs *Server certificate: not checked* |
| Board: "the reply is not from the IceSense data server" | The address points at another page (wrong folder): use the folder that contains `api/` |
| Board ignores a new `SERVER_URL`/`SERVER_TOKEN` after reflashing | Settings saved on its page win and survive flashing (also `uploadfs`): press *Use firmware defaults* on the Data server card |
| Board: windows "lost" | It was offline for more than 75 min (its buffer); the data log keeps them: send them with the phone relay |
| "Too many failed attempts" | 5 failures from one address in 15 min (wrong passwords, tokens or relay signatures). Wait, or delete the `login_fail` rows in `auth.sqlite` |
| Relay "signature does not match" | The token was revoked or replaced after the file was saved: save a new file on the board |
| Times are off by hours on the dashboard | Charts use the browser's time zone; the export uses UTC (`time_utc`) |
| `database is locked` | Very slow shared disk: rare with WAL; check the data folder is not on a network mount |
