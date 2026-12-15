# Raw capture format (format 1)

On-demand recording of the single, un-averaged sensor samples, for replaying the detection with other algorithms,
window lengths and reaction times on a PC. Started and stopped from the device page (Diagnostics), default 1 Hz.
Stored on the board's log partition and uploaded to the data server in chunks of many blocks.

Implementations (keep them in step with this file):

| Where | What |
|---|---|
| `firmware/lib/rawcapture/` | C++11 encoder (+ decoder used by its PC test) |
| `lab/rawcapture.py` | Python reference encoder/decoder, CSV export, golden files `tests/data/rawcapture_golden.*` |
| `server/lib/rawcapture.php` | PHP decoder (validation on upload, CSV export) |

## What is recorded

Every `1000 / rate_hz` ms (rate 1, 2, 5 or 10 Hz; default 1) the sensor task stores ONE sample: the readings of
that sensor tick, not a mean. Fields per sample:

| Field | Type | Meaning |
|---|---|---|
| `flags` | u8 | bit field, below |
| `cap` | u32 | FDC2214 DATA_CH0 28-bit code (no error bits) |
| `res0`, `res1` | i16 | resistive board (fw 0.11.0): `res0` = ADC mV of the chosen pull-up range (mean of the final reads, before `offset_v`), `res1` = that range's index into `res.pullup_ohm`; the latest reading (measured every 2 s), both ok bits = it succeeded |
| `t0`, `t1` | i16 | LM75A temperature in 1/256 C (= `round(temp_c * 256)`): t0 main PCB (`temp_c`), t1 sensor board (`cap_temp_c`); latest reading |

CSV export (lab/rawcapture.py and the server, identical bytes; tests/data/rawcapture_golden.csv):
`session,seq,i,boot,uptime_ms,utc_ms,time_utc,flags,cap_ok,cap_amplitude_warning,cap_code,res0_ok,res0_code,res1_ok,res1_code,t0_ok,t0_c,t1_ok,t1_c,heater_on,res_saturated`.
uptime_ms / utc_ms include `i * period_ms`; time_utc `2026-12-15T12:00:00.000Z`; invalid values empty; t*_c =
value / 256 with 4 decimals, trailing zeros and "." removed (ties round half to even; real LM75A data is in 0.5 C
steps, so it never rounds).

Flags: bit0 `cap_ok`, bit1 `cap_amplitude_warning`, bit2 `res0_ok`, bit3 `res1_ok`, bit4 `t0_ok`, bit5 `t1_ok`,
bit6 `heater_on` (either heater driven: main PCB or capacitive PCB), bit7 `res_saturated` (resistance open or short).

A field whose `*_ok` flag is clear is NOT valid. Its stored value is then the previous sample's stored value
(delta 0); in a keyframe it is 0. Decoders print it as empty.

Sample time: `uptime_ms + i * period_ms` and, when `utc_ms != 0`, `utc_ms + i * period_ms` (i = index in the block).

## Records

A file and an upload body are the same thing: a sequence of records. All integers are little-endian.

```
u8   type      'S' (0x53) session, 'B' (0x42) block
u8   version   1
u16  length    payload bytes
...  payload
u32  crc32     IEEE CRC-32 (zlib.crc32, PHP crc32()) over type, version, length and payload
```

A reader stops at the first record that is truncated or has a bad CRC (end of a file written during a power cut),
and at a block that is malformed despite a valid CRC (n = 0 or > block_samples, period 0, a varint past the end or
over 10 bytes, a value out of the u32 / i16 range, bytes left after the last sample); it keeps what came before.
Unknown record types, or known types with another version, are skipped when their CRC is valid. The server answers
400 for any of these in an upload. A second session record in one upload must be byte-identical to the first.

### Session record ('S')

Payload = UTF-8 JSON object, no trailing newline, at most 4096 bytes:

```json
{"format":1,"device_id":"esp32-1a2b3c4d5e6f","session":"1a2b3c4d","fw":"0.11.0","boot":17,
 "start_uptime_ms":123000,"start_utc":"2026-12-15T12:00:00Z","clock":"ntp",
 "rate_hz":1,"period_ms":1000,"block_samples":60,"window_s":2,
 "cap":{"chip":"FDC2214","rcount":24748,"settlecount":10,"clock_dividers":4097,"fref_hz":43400000,
        "tank_l_uh":18.5,"tank_c_pf":39.0,"baseline_counts":12345678.0},
 "res":{"board":"autorange","res0":"mv","res1":"range","pullup_ohm":[10000,100000,1000000],"series_ohm":10,
        "vdd_v":3.3,"offset_v":0,"open_v":3.05,"short_v":0.05},
 "temp":{"chip":"LM75A","lsb_c":0.00390625},
 "params":{"ice_pct":20.0,"confirm_windows":3}}
```

`session` = 8 lower-case hex digits of a random u32 (never 0), unique per device. `start_utc` / `baseline_counts`
may be null. `params` = the detection parameters at start (all of them, the same names as `/api/config`).
Readers must ignore unknown keys. Every file and every upload starts with the session record of its blocks.

### Block record ('B')

```
u32  session      same number as the session record's "session"
u32  seq          block number in the session: 0, 1, 2 ... (no gaps when written)
u32  boot         boot counter
u32  uptime_ms    millis() of sample 0
u64  utc_ms       Unix epoch ms of sample 0; 0 = the board clock was not set
u16  period_ms    1000 / rate_hz
u16  n            samples in this block, 1..block_samples (only the last block of a session may be short)
     sample 0 (keyframe, full values, 13 bytes):
       u8 flags, u32 cap, i16 res0, i16 res1, i16 t0, i16 t1
     samples 1..n-1 (difference "compression"):
       u8 flags, then 5 varints: cap, res0, res1, t0, t1 each as (value - previous sample's value)
```

Varint = signed difference (computed in 64 bits) -> zigzag (`v >= 0 ? 2v : -2v - 1`) -> unsigned LEB128 (7 bits
per byte, low first, bit 7 = more). Every block starts with a keyframe, so one bad block never spoils the next
(`block_samples` = 60: one full value per minute at 1 Hz). Typical size: ~8 bytes per sample, ~520 bytes per block,
~0.75 MB per day at 1 Hz.

### Worked example

Session 0x1a2b3c4d, seq 0, boot 17, uptime 123000, utc 1765800000000, period 1000, 3 samples:

| i | flags | cap | res0 | res1 | t0 | t1 |
|---|---|---|---|---|---|---|
| 0 | 0x7d | 12345678 | -1200 | 3456 | 5376 | 5504 |
| 1 | 0x7d | 12345601 | -1198 | 3456 | 5376 | 5504 |
| 2 | 0x7c (cap failed) | (12345601 stored) | -1198 | 3460 | 5248 | 5504 |

Record (63 bytes):

```
42 01 37 00 4d 3c 2b 1a 00 00 00 00 11 00 00 00 78 e0 01 00 00 ba e1 21 9b 01 00 00 e8 03 03 00
7d 4e 61 bc 00 50 fb 80 0d 00 15 80 15 7d 99 01 04 00 00 00 7c 00 00 08 ff 01 00 48 35 e3 86
```

## On the board

- Files `/raw/<session>-<part>.bin` on the log partition (LittleFS `logfs`), `<part>` = 4-digit counter. Each part
  starts with the session record and holds up to `RAW_PART_BYTES` (64 kB). Total budget `RAW_MAX_BYTES`; over it
  the oldest part is deleted (blocks not uploaded yet are counted as lost).
- One session per start; a restart during a capture ends the session and, if the capture had no end time or its
  end lies in the future, starts a new session after boot (NVS `raw_on`, `raw_rate`, `raw_end` = UTC end s, 0 =
  until stopped; without a set clock a timed capture does not resume).
- Upload cursor (session + next seq) in NVS `rawup_ses`, `rawup_seq`; written after each accepted upload.

### Board web API

```
GET  /api/rawcap
  {"active":true,"session":"1a2b3c4d","rate_hz":1,"started_uptime_s":12.3,"ends_in_s":3540|null,
   "samples":60,"blocks":1,"bytes_used":1234,"bytes_max":1572864,
   "sessions":[{"session":"1a2b3c4d","boot":17,"start_utc":"…Z"|null,"rate_hz":1,"blocks":1,"bytes":600,"active":true}],
   "upload":{"enabled":true,"pending_blocks":1,"sent_blocks":0,"lost_blocks":0,"last_ok_utc":""|"…Z","last_error":""}}
POST /api/rawcap  {"action":"start","rate_hz":1,"duration_s":3600}     duration_s 0 = until stopped (max 30 days)
POST /api/rawcap  {"action":"stop"}
POST /api/rawcap  {"action":"delete","session":"1a2b3c4d"|"all"}       not the active session
GET  /api/rawcap/download?session=1a2b3c4d     application/octet-stream, all parts in order, one session record
```

`rate_hz` must be 1, 2, 5 or 10, else 400 (missing = 1); `duration_s` an integer 0..2592000 (missing = 0).
Starting while active = 409; stop while idle = 200, nothing done; deleting the active session = 409, an unknown one
404 (`all` skips the active session); download of an unknown session 404, without `session` 400. While idle, GET
gives `session`, `started_uptime_s`, `ends_in_s` = null, `samples` / `blocks` = 0 and the last used `rate_hz`.

## Data server upload

```
POST {url}/api/raw.php
Authorization: Bearer AT-…   (and X-Api-Token: AT-…)
Content-Type: application/octet-stream
X-Ice-Boot: 17               board's current boot counter
X-Ice-Uptime-Ms: 723000      board's millis() when sending
body = 1 session record + 1..N block records of THAT session (at most RAW_UPLOAD_MAX_BYTES = 32 kB from the board;
       the server accepts up to 1 MB)
```

The board uploads when at least `RAW_UPLOAD_MIN_BLOCKS` (10 = 10 min at 1 Hz) are waiting, or the session has
ended, as part of the normal upload round (same task, URL, token and retry policy as `/api/ingest.php`).

Replies (JSON, like ingest):

- 200 `{"ok":true,"session":"1a2b3c4d","stored":n,"duplicates":n,"server_time":"…Z"}`: blocks are idempotent
  (device, session, seq).
- 400 malformed (bad CRC, wrong order, block of another session, JSON invalid): the board drops these blocks.
- 401 / 403 (device claimed by another token) / 429: hold 5 min. 413: send fewer blocks. 503: retry later.

Server time of a block: its `utc_ms` if >= 2024 and <= now + 1 day; else, for a block of the request's boot,
`arrival - (X-Ice-Uptime-Ms - uptime_ms)`; else derived from another block of the same session that has a time
(same boot, so the uptime difference holds); else no time (kept, exported with an empty time).
