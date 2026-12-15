<?php
/**
 * IceSense readings: the data database (DATA_DB_PATH), uploads from boards
 * (live and phone relay), chart series, state changes, export and retention.
 *
 * Kept apart from the auth database on purpose: the auth tables stay pure
 * template, and the readings file can be backed up, moved or reset on its own.
 * All times are integer milliseconds since the epoch, UTC.
 */

/** State codes from the firmware (docs/outputs.md: stable, never renumbered). */
const STATE_NAMES = [0 => 'unknown', 1 => 'clear', 2 => 'condensation', 3 => 'frost', 4 => 'ice', 5 => 'melting'];

/** Value columns of a reading, as named in the device CSV: name => 'int' | 'float'. */
const READING_VALUES = [
    'state'           => 'int',
    'thickness_mm'    => 'float',
    'defrost_request' => 'int',
    'heater_on'       => 'int',
    'cap_delta_pct'   => 'float',
    'cap_counts'      => 'float',
    'res_log10'       => 'float',
    'temp_c'          => 'float',
    'chip_temp_c'     => 'float',
    'cap_temp_c'      => 'float',
    // fw 0.11.0: capacitive PCB heater and relay state (heater_on = main PCB heater), and each heater's total
    // on-time since boot in ms (exact; the difference of two readings of one boot = on-time between them).
    'cap_heater_on'         => 'int',
    'relay_on'              => 'int',
    'heater_on_time_ms'     => 'int',
    'cap_heater_on_time_ms' => 'int',
    // fw 0.12.1, live rows only: the resistive board's scan (each pull-up's log10 ohm, null at a rail) and the
    // pull-up behind res_log10 (10000 / 100000 / 1000000 ohm).
    'res_10k_log10'  => 'float',
    'res_100k_log10' => 'float',
    'res_1m_log10'   => 'float',
    'res_pullup_ohm' => 'int',
];

/**
 * Columns added after the first schema (user_version 2), for rdb_schema(). The power columns come from the batch
 * (heater_power_w, cap_heater_power_w: W while on), stored with each of its readings: energy = on-time x power.
 */
const READING_COLUMNS_V2 = ['cap_heater_on' => 'INTEGER', 'relay_on' => 'INTEGER', 'heater_on_time_ms' => 'INTEGER',
    'cap_heater_on_time_ms' => 'INTEGER', 'heater_power_w' => 'REAL', 'cap_heater_power_w' => 'REAL'];

/** Columns added in user_version 4 (fw 0.12.1): the resistive scan and the chosen pull-up. */
const READING_COLUMNS_V4 = ['res_10k_log10' => 'REAL', 'res_100k_log10' => 'REAL', 'res_1m_log10' => 'REAL',
    'res_pullup_ohm' => 'INTEGER'];
const RES_PULLUPS_OHM = [10000, 100000, 1000000];

/** Batch fields with each heater's power (W), stored per reading. */
const BATCH_POWER = ['heater_power_w', 'cap_heater_power_w'];
const POWER_MAX_W = 10000;

/** Device times before this are an unset clock (the board starts at 1970). */
const TIME_MIN_MS = 1704067200000;   // 2024-01-01T00:00:00Z

/** An upload that cannot be accepted; the HTTP status goes back to the board. */
final class IngestError extends RuntimeException
{
    public function __construct(string $message, public readonly int $status = 400)
    {
        parent::__construct($message);
    }
}

function now_ms(): int
{
    return (int)floor(microtime(true) * 1000);
}

function iso_utc(int $ms): string
{
    return gmdate('Y-m-d\TH:i:s\Z', intdiv($ms, 1000));
}

/* ---------------- database ---------------- */

function rdb(): PDO
{
    static $pdo = null;
    if ($pdo) return $pdo;

    $dir = dirname(DATA_DB_PATH);
    if (!is_dir($dir)) mkdir($dir, 0775, true);
    // SQLite creates the -wal and -shm files with the database file's mode. If the database was read-only at that
    // moment (a permission slip, a backup or FTP tool), they stay read-only and every later write fails with
    // "attempt to write a readonly database", even after the database is writable again. Give them its mode back.
    if (is_file(DATA_DB_PATH) && is_writable(DATA_DB_PATH)) {
        foreach (['-shm', '-wal'] as $sfx) {
            $f = DATA_DB_PATH . $sfx;
            if (is_file($f) && !is_writable($f)) @chmod($f, fileperms(DATA_DB_PATH) & 0777);
        }
    }
    $pdo = new PDO('sqlite:' . DATA_DB_PATH, null, null, [
        PDO::ATTR_ERRMODE            => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
    ]);
    $pdo->exec('PRAGMA busy_timeout = 5000');
    // WAL lets the dashboard read while a board writes. Hosts whose disks
    // cannot do WAL just stay in the default mode; nothing else changes.
    $pdo->query('PRAGMA journal_mode = WAL')->fetchAll();
    $pdo->exec('PRAGMA synchronous = NORMAL');
    rdb_schema($pdo);
    return $pdo;
}

/**
 * Creates or upgrades the tables; PRAGMA user_version is the schema version.
 * Every step is CREATE … IF NOT EXISTS, so two requests upgrading at once are harmless.
 */
function rdb_schema(PDO $pdo): void
{
    $version = (int)$pdo->query('PRAGMA user_version')->fetchColumn();
    if ($version >= 4) return;
    if ($version < 1) $pdo->exec(<<<'SQL'
CREATE TABLE IF NOT EXISTS devices (
    device_id  TEXT PRIMARY KEY,          -- e.g. esp32-1a2b3c4d5e6f (from the board)
    label      TEXT NOT NULL DEFAULT '',  -- name given on the Devices page
    token_id   INTEGER,                   -- auth DB kiosk_tokens.id allowed to write for it
    fw         TEXT NOT NULL DEFAULT '',
    first_seen INTEGER NOT NULL,          -- ms UTC
    last_seen  INTEGER NOT NULL,          -- ms UTC, last accepted upload (live or relay)
    last_live  INTEGER,                   -- ms UTC, last upload straight from the board
    last_relay INTEGER,                   -- ms UTC, last upload through a phone / file
    last_ip    TEXT NOT NULL DEFAULT '',  -- board's address at its last live upload
    last_boot  INTEGER,
    last_rssi  INTEGER,
    last_heap  INTEGER,
    window_s   REAL
);
CREATE TABLE IF NOT EXISTS readings (
    id              INTEGER PRIMARY KEY,
    device_id       TEXT NOT NULL,
    boot            INTEGER NOT NULL,     -- board boot counter
    uptime_ms       INTEGER NOT NULL,     -- board uptime at the end of the window
    ts              INTEGER NOT NULL,     -- ms UTC
    ts_source       TEXT NOT NULL,        -- 'device' (board clock) | 'server' (receive time - age) | 'relay' (export time - age)
    received_at     INTEGER NOT NULL,     -- ms UTC
    trig            TEXT,                 -- 'boot' | 'periodic' | 'change' (CSV column "trigger")
    state           INTEGER,
    thickness_mm    REAL,
    defrost_request INTEGER,
    heater_on       INTEGER,
    cap_delta_pct   REAL,
    cap_counts      REAL,
    res_log10       REAL,
    temp_c          REAL,
    chip_temp_c     REAL,
    cap_temp_c      REAL,
    UNIQUE (device_id, boot, uptime_ms)   -- a retried or re-relayed batch only adds duplicates
);
CREATE INDEX IF NOT EXISTS idx_readings_dev_ts ON readings (device_id, ts);
CREATE TABLE IF NOT EXISTS meta (k TEXT PRIMARY KEY, v TEXT NOT NULL);
PRAGMA user_version = 1;
SQL);

    // 2 (fw 0.11.0): READING_COLUMNS_V2 on readings. Existing rows keep NULL there. Under the write lock and
    // checked again, so two first requests after an update do not both add the columns.
    $pdo->exec('BEGIN IMMEDIATE');
    try {
        if ((int)$pdo->query('PRAGMA user_version')->fetchColumn() < 2) {
            $have = array_column($pdo->query('PRAGMA table_info(readings)')->fetchAll(), 'name');
            foreach (READING_COLUMNS_V2 as $c => $type) {
                if (!in_array($c, $have, true)) $pdo->exec("ALTER TABLE readings ADD COLUMN $c $type");
            }
            $pdo->exec('PRAGMA user_version = 2');
        }
        $pdo->exec('COMMIT');
    } catch (Throwable $e) {
        $pdo->exec('ROLLBACK');
        throw $e;
    }

    // 3: raw captures (api/raw.php, lib/rawstore.php, schema/rawcapture-format.md)
    $pdo->exec(<<<'SQL'
CREATE TABLE IF NOT EXISTS raw_sessions (
    device_id  TEXT NOT NULL,
    session    INTEGER NOT NULL,          -- the session record's "session" (8 hex digits) as a number
    boot       INTEGER,                   -- from the session JSON
    rate_hz    REAL,
    period_ms  INTEGER,
    meta       TEXT NOT NULL,             -- the session JSON, exact bytes (rebuilds the 'S' record for .bin)
    first_ms   INTEGER,                   -- ms UTC of the first sample that has a time
    last_ms    INTEGER,                   -- ms UTC of the last sample that has a time
    blocks     INTEGER NOT NULL DEFAULT 0,
    samples    INTEGER NOT NULL DEFAULT 0,
    bytes      INTEGER NOT NULL DEFAULT 0,  -- block records as stored
    max_seq    INTEGER,                   -- blocks < max_seq + 1 means gaps
    created    INTEGER NOT NULL,          -- ms UTC, first upload
    updated    INTEGER NOT NULL,          -- ms UTC, last upload that added a block
    PRIMARY KEY (device_id, session)
);
CREATE TABLE IF NOT EXISTS raw_blocks (
    device_id   TEXT NOT NULL,
    session     INTEGER NOT NULL,
    seq         INTEGER NOT NULL,
    boot        INTEGER NOT NULL,
    uptime_ms   INTEGER NOT NULL,         -- sample 0
    period_ms   INTEGER NOT NULL,
    n           INTEGER NOT NULL,         -- samples
    utc_ms      INTEGER,                  -- ms UTC of sample 0 as placed by the server, NULL = no time
    time_source TEXT,                     -- 'device' | 'server' | 'session' | NULL
    received_at INTEGER NOT NULL,
    data        BLOB NOT NULL,            -- the whole block record (header, payload, CRC) as uploaded
    PRIMARY KEY (device_id, session, seq)
);
SQL);
    // Never lowers the version: a database at 4 that comes back through here stays at 4.
    if ((int)$pdo->query('PRAGMA user_version')->fetchColumn() < 3) $pdo->exec('PRAGMA user_version = 3');

    // 4 (fw 0.12.1): READING_COLUMNS_V4 on readings, like step 2 (under the write lock, checked again).
    $pdo->exec('BEGIN IMMEDIATE');
    try {
        if ((int)$pdo->query('PRAGMA user_version')->fetchColumn() < 4) {
            $have = array_column($pdo->query('PRAGMA table_info(readings)')->fetchAll(), 'name');
            foreach (READING_COLUMNS_V4 as $c => $type) {
                if (!in_array($c, $have, true)) $pdo->exec("ALTER TABLE readings ADD COLUMN $c $type");
            }
            $pdo->exec('PRAGMA user_version = 4');
        }
        $pdo->exec('COMMIT');
    } catch (Throwable $e) {
        $pdo->exec('ROLLBACK');
        throw $e;
    }
}

function meta_get(string $k): ?string
{
    $st = rdb()->prepare('SELECT v FROM meta WHERE k = ?');
    $st->execute([$k]);
    $v = $st->fetchColumn();
    return $v === false ? null : (string)$v;
}

function meta_set(string $k, string $v): void
{
    rdb()->prepare('INSERT INTO meta (k, v) VALUES (?, ?) ON CONFLICT(k) DO UPDATE SET v = excluded.v')
        ->execute([$k, $v]);
}

/* ---------------- uploads ---------------- */

/** The raw request body, refused with 413 above $max bytes (checked before and while reading). */
function read_body(int $max): string
{
    if ((int)($_SERVER['CONTENT_LENGTH'] ?? 0) > $max) {
        throw new IngestError("Request body too large (max $max bytes).", 413);
    }
    $body = (string)file_get_contents('php://input', false, null, 0, $max + 1);
    if (strlen($body) > $max) throw new IngestError("Request body too large (max $max bytes).", 413);
    return $body;
}

/** "2026-12-13T10:15:30Z" (or with an offset / fraction) -> ms, null if absent or implausible. */
function parse_utc(mixed $v): ?int
{
    if (!is_string($v)
        || !preg_match('/^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d{1,6})?(Z|[+-]\d\d:?\d\d)$/', $v)) return null;
    try {
        $ms = (int)(new DateTimeImmutable($v))->format('Uv');
    } catch (Exception) {
        return null;
    }
    return ($ms >= TIME_MIN_MS && $ms <= now_ms() + 86400000) ? $ms : null;
}

/** Non-negative integer from JSON (12 or 12.0), else null. */
function json_uint(mixed $v): ?int
{
    if (is_int($v)) return $v >= 0 ? $v : null;
    if (is_float($v) && is_finite($v) && floor($v) === $v && $v >= 0 && $v < 9.0e15) return (int)$v;
    return null;
}

/**
 * Stores one batch from a board. $source is 'live' (api/ingest.php, the board
 * itself) or 'relay' (api/relay.php, signed data carried by a phone).
 *
 * @return array{stored: int, duplicates: int, rejected: int, rejected_reasons: object}  reason => count
 * @throws IngestError  (a PDOException means the database is busy or broken: answer 503)
 */
function ingest_batch(mixed $b, int $tokenId, string $source, string $ip = ''): array
{
    if (!is_array($b) || ($b !== [] && array_is_list($b))) throw new IngestError('Body must be a JSON object.');

    $dev = $b['device_id'] ?? null;
    if (!is_string($dev) || !preg_match('/^[A-Za-z0-9._:-]{1,64}$/', $dev)) {
        throw new IngestError('device_id is missing or invalid (1-64 characters: letters, digits, . _ : -).');
    }
    if (array_key_exists('schema', $b) && $b['schema'] !== 1) {
        throw new IngestError('Unsupported schema version (this server speaks schema 1).');
    }
    $rows = $b['rows'] ?? null;
    if (!is_array($rows) || !array_is_list($rows) || !$rows) throw new IngestError('rows must be a non-empty array.');
    if (count($rows) > INGEST_MAX_ROWS) {
        throw new IngestError('Too many rows: at most ' . INGEST_MAX_ROWS . ' per request.', 413);
    }
    $boot   = json_uint($b['boot'] ?? null);
    $uptime = json_uint($b['uptime_ms'] ?? null);
    if ($boot === null || $uptime === null) throw new IngestError('boot and uptime_ms (integers) are required.');

    $power = [];
    foreach (BATCH_POWER as $k) {
        $v = $b[$k] ?? null;
        if ($v !== null && (!(is_int($v) || is_float($v)) || !is_finite((float)$v) || $v < 0 || $v > POWER_MAX_W)) {
            throw new IngestError("$k must be the heater power in W (0-" . POWER_MAX_W . ') or null.');
        }
        $power[] = $v === null ? null : (float)$v;
    }

    $now = now_ms();
    // The moment the batch's uptime_ms refers to: the board's own clock for a
    // relay (export time, possibly days ago), the arrival time for a live upload.
    if ($source === 'relay') {
        $refMs = parse_utc($b['time_utc'] ?? null);
        if ($refMs === null) throw new IngestError('A relay batch needs time_utc (the board clock at export).');
    } else {
        $refMs = $now;
    }

    $pdo = rdb();
    // IMMEDIATE takes the write lock up front, waiting up to busy_timeout. A plain
    // (deferred) BEGIN reads devices first and then fails at once with "database is
    // locked" when another upload writes at the same moment (SQLite skips the busy
    // timeout when a reader upgrades to a writer).
    $pdo->exec('BEGIN IMMEDIATE');
    try {
        device_claim($dev, $tokenId, $now);

        $cols = array_keys(READING_VALUES);
        $ins  = $pdo->prepare('INSERT OR IGNORE INTO readings (device_id, boot, uptime_ms, ts, ts_source, received_at, trig, '
              . implode(', ', [...$cols, ...BATCH_POWER]) . ') VALUES ('
              . implode(',', array_fill(0, 7 + count($cols) + count(BATCH_POWER), '?')) . ')');

        $stored = $dup = 0;
        $rejected = [];
        foreach ($rows as $r) {
            [$row, $why] = reading_from_row($r, $boot, $uptime, $refMs, $source);
            if ($why !== null) { $rejected[$why] = ($rejected[$why] ?? 0) + 1; continue; }
            $ins->execute([$dev, $row['boot'], $row['uptime_ms'], $row['ts'], $row['ts_source'], $now, $row['trig'],
                           ...array_map(fn($c) => $row[$c], $cols), ...$power]);
            $ins->rowCount() ? $stored++ : $dup++;
        }

        $status = is_array($b['status'] ?? null) ? $b['status'] : [];
        $fw     = is_string($b['fw'] ?? null) ? mb_substr($b['fw'], 0, 32) : null;
        $win    = is_int($b['window_s'] ?? null) || is_float($b['window_s'] ?? null) ? (float)$b['window_s'] : null;
        if ($source === 'relay') {
            $pdo->prepare('UPDATE devices SET last_seen = ?, last_relay = ?, fw = COALESCE(?, fw),
                                  window_s = COALESCE(?, window_s) WHERE device_id = ?')
                ->execute([$now, $now, $fw, $win, $dev]);
        } else {
            $rssi = is_int($status['rssi_dbm'] ?? null) ? $status['rssi_dbm'] : null;
            $heap = is_int($status['free_heap'] ?? null) ? $status['free_heap'] : null;
            $pdo->prepare('UPDATE devices SET last_seen = ?, last_live = ?, last_ip = ?, last_boot = ?,
                                  fw = COALESCE(?, fw), window_s = COALESCE(?, window_s),
                                  last_rssi = ?, last_heap = ? WHERE device_id = ?')
                ->execute([$now, $now, mb_substr($ip, 0, 64), $boot, $fw, $win, $rssi, $heap, $dev]);
        }
        $pdo->exec('COMMIT');
    } catch (Throwable $e) {
        try { $pdo->exec('ROLLBACK'); } catch (Throwable) { /* no transaction left to undo */ }
        throw $e;
    }

    purge_old_readings();
    return ['stored' => $stored, 'duplicates' => $dup, 'rejected' => array_sum($rejected),
            'rejected_reasons' => (object)$rejected];   // {} when empty, never []
}

/**
 * The first token that writes for a device claims it; another token gets 403
 * until an admin releases the device. Keyed on the token id, so rotating the
 * token keeps the claim.
 */
function device_claim(string $dev, int $tokenId, int $now): void
{
    $st = rdb()->prepare('SELECT token_id FROM devices WHERE device_id = ?');
    $st->execute([$dev]);
    $row = $st->fetch();
    if (!$row) {
        rdb()->prepare('INSERT INTO devices (device_id, token_id, first_seen, last_seen) VALUES (?,?,?,?)')
            ->execute([$dev, $tokenId, $now, $now]);
    } elseif ($row['token_id'] === null) {
        rdb()->prepare('UPDATE devices SET token_id = ? WHERE device_id = ?')->execute([$tokenId, $dev]);
    } elseif ((int)$row['token_id'] !== $tokenId) {
        throw new IngestError("Device $dev belongs to another token. An admin can release it on the Devices page.", 403);
    }
}

/**
 * Validates one row and works out its time.
 * @return array{0: ?array, 1: ?string}  [row for the insert, rejection reason]
 */
function reading_from_row(mixed $r, int $batchBoot, int $batchUptime, int $refMs, string $source): array
{
    if (!is_array($r) || ($r !== [] && array_is_list($r))) return [null, 'not_an_object'];

    $up = json_uint($r['uptime_ms'] ?? null);
    if ($up === null) return [null, 'bad_uptime'];
    // Whole tenths, like the board's data log (uptime_s with one decimal): a live
    // upload and a relayed log row of the same window then share one key.
    $up -= $up % 100;
    $boot = array_key_exists('boot', $r) && $r['boot'] !== null ? json_uint($r['boot']) : $batchBoot;
    if ($boot === null) return [null, 'bad_boot'];

    // Time: the board's clock when it had one; otherwise its age within the
    // batch's boot, counted back from the batch's reference moment. Rows of an
    // earlier boot without a clock cannot be placed in time.
    $ts = parse_utc($r['time_utc'] ?? null);
    if ($ts !== null) {
        $src = 'device';
    } elseif ($boot === $batchBoot && $up <= $batchUptime) {
        $ts  = $refMs - ($batchUptime - $up);
        $src = $source === 'relay' ? 'relay' : 'server';
    } else {
        return [null, 'no_time'];
    }

    $row = ['boot' => $boot, 'uptime_ms' => $up, 'ts' => $ts, 'ts_source' => $src, 'trig' => null];
    $trig = $r['trigger'] ?? null;
    if (is_string($trig) && preg_match('/^[a-z_]{1,16}$/', $trig)) $row['trig'] = $trig;

    foreach (READING_VALUES as $k => $type) {
        $v = $r[$k] ?? null;
        if (is_bool($v)) $v = (int)$v;
        if ($v === null) { $row[$k] = null; continue; }
        if ($type === 'int') {
            $v = json_uint($v);
            if ($v === null) return [null, 'bad_value'];
        } else {
            if (!(is_int($v) || is_float($v)) || !is_finite((float)$v)) return [null, 'bad_value'];
            $v = (float)$v;
        }
        $row[$k] = $v;
    }
    if ($row['state'] !== null && !isset(STATE_NAMES[$row['state']])) return [null, 'bad_value'];
    foreach (['defrost_request', 'heater_on', 'cap_heater_on', 'relay_on'] as $k) {
        if ($row[$k] !== null && $row[$k] > 1) return [null, 'bad_value'];
    }
    if ($row['res_pullup_ohm'] !== null && !in_array($row['res_pullup_ohm'], RES_PULLUPS_OHM, true)) return [null, 'bad_value'];
    return [$row, null];
}

/** Retention: at most once an hour, from an upload, in chunks. */
function purge_old_readings(): void
{
    if (DATA_RETENTION_DAYS <= 0) return;
    $now = now_ms();
    if ((int)(meta_get('purged_at') ?? 0) > $now - 3600 * 1000) return;
    meta_set('purged_at', (string)$now);

    $cutoff = $now - DATA_RETENTION_DAYS * 86400 * 1000;
    $del = rdb()->prepare('DELETE FROM readings WHERE id IN
                             (SELECT id FROM readings WHERE device_id = ? AND ts < ? LIMIT 20000)');
    foreach (rdb()->query('SELECT device_id FROM devices')->fetchAll(PDO::FETCH_COLUMN) as $dev) {
        for ($i = 0; $i < 10; $i++) {
            $del->execute([$dev, $cutoff]);
            if ($del->rowCount() < 20000) break;
        }
    }
}

/* ---------------- devices ---------------- */

function device_get(string $dev): ?array
{
    $st = rdb()->prepare('SELECT * FROM devices WHERE device_id = ?');
    $st->execute([$dev]);
    return $st->fetch() ?: null;
}

/** All devices, most recently seen first. */
function device_list(): array
{
    return rdb()->query('SELECT * FROM devices ORDER BY last_seen DESC')->fetchAll();
}

/** Row counts and data range per device (a full index scan: admin page only). */
function device_stats(): array
{
    $out = [];
    foreach (rdb()->query('SELECT device_id, COUNT(*) AS n, MIN(ts) AS first_ts, MAX(ts) AS last_ts
                           FROM readings GROUP BY device_id') as $r) {
        $out[$r['device_id']] = $r;
    }
    return $out;
}

function device_title(array $d): string
{
    return $d['label'] !== '' ? $d['label'] : $d['device_id'];
}

/** The newest reading of a device, or null. */
function latest_reading(string $dev): ?array
{
    $st = rdb()->prepare('SELECT * FROM readings WHERE device_id = ? ORDER BY ts DESC LIMIT 1');
    $st->execute([$dev]);
    return $st->fetch() ?: null;
}

function data_db_bytes(): int
{
    $n = 0;
    foreach (['', '-wal', '-shm'] as $ext) {
        if (is_file(DATA_DB_PATH . $ext)) $n += (int)filesize(DATA_DB_PATH . $ext);
    }
    return $n;
}

/* ---------------- charts ---------------- */

/**
 * Bucketed averages for the charts: at most $points buckets in [from, to).
 * Heaters, relay and defrost take the bucket's MAX so a short pulse still shows.
 * A null row is put into gaps longer than 3 buckets (and 3 min), so lines
 * break where the board sent nothing.
 *
 * @return array column arrays, x in seconds (uPlot's time unit); 'gaps' = [[from_ms, to_ms], …]
 */
function chart_series(string $dev, int $from, int $to, int $points = CHART_MAX_POINTS): array
{
    $bucket = max(1000, (int)ceil(max(1, $to - $from) / max(10, $points)));
    // dh/dc: each heater's on-time since the previous reading of the same boot (the boards count it since boot,
    // exact to the ms). A boot's first reading in the range has no previous one, so on-time before it is left out
    // (at most one row interval). Energy = that raw on-time x the device's NEWEST reported power (heater_power()),
    // never the power stored with each old reading: a corrected wattage in config.h recalculates all data (user).
    $st = rdb()->prepare(
        'WITH r AS (
             SELECT ts, thickness_mm, cap_delta_pct, cap_counts, res_log10, temp_c, chip_temp_c, cap_temp_c,
                    res_10k_log10, res_100k_log10, res_1m_log10,
                    heater_on, cap_heater_on, relay_on, defrost_request, heater_on_time_ms, cap_heater_on_time_ms,
                    MAX(0, heater_on_time_ms - LAG(heater_on_time_ms) OVER w) AS dh,
                    MAX(0, cap_heater_on_time_ms - LAG(cap_heater_on_time_ms) OVER w) AS dc
               FROM readings WHERE device_id = :d AND ts >= :f2 AND ts < :t
             WINDOW w AS (PARTITION BY boot ORDER BY uptime_ms))
         SELECT (ts - :f1) / :b AS k, CAST(AVG(ts) AS INTEGER) AS t,
                AVG(thickness_mm) AS thickness, AVG(cap_delta_pct) AS cap, AVG(cap_counts) AS counts,
                AVG(res_log10) AS res, AVG(res_10k_log10) AS res10k, AVG(res_100k_log10) AS res100k,
                AVG(res_1m_log10) AS res1m, AVG(temp_c) AS temp, AVG(chip_temp_c) AS chip, AVG(cap_temp_c) AS captemp,
                MAX(heater_on) AS heater, MAX(cap_heater_on) AS capheater, MAX(relay_on) AS relay,
                MAX(defrost_request) AS defrost, COUNT(*) AS n,
                SUM(dh) AS dh, SUM(dc) AS dc,
                COUNT(heater_on_time_ms) AS nh, COUNT(cap_heater_on_time_ms) AS nc
           FROM r GROUP BY k ORDER BY k');
    $st->bindValue(':f1', $from, PDO::PARAM_INT);
    $st->bindValue(':f2', $from, PDO::PARAM_INT);
    $st->bindValue(':t', $to, PDO::PARAM_INT);
    $st->bindValue(':b', $bucket, PDO::PARAM_INT);
    $st->bindValue(':d', $dev);
    $st->execute();

    $keys = ['thickness', 'cap', 'counts', 'res', 'res10k', 'res100k', 'res1m', 'temp', 'chip', 'captemp', 'heater', 'capheater', 'relay', 'defrost'];
    $out  = ['t' => []] + array_fill_keys($keys, []) + ['energy' => [], 'gaps' => []];
    $gap  = max(3 * $bucket, 180000);
    $prev = null;
    $rows = 0;
    [$pm, $pc] = heater_power($dev);                       // W, null = never reported (not fitted)
    $sum  = ['dh' => 0, 'dc' => 0, 'nh' => 0, 'nc' => 0];
    $cum  = [];                                           // cumulative energy (mJ) after each bucket
    foreach ($st as $r) {
        $t = (int)$r['t'];
        if ($prev !== null && $t - $prev > $gap) {          // break the lines
            $out['t'][] = ($prev + 1) / 1000;
            foreach ($keys as $k) $out[$k][] = null;
            $cum[] = null;
            $out['gaps'][] = [$prev, $t];
        }
        $out['t'][] = $t / 1000;
        foreach ($keys as $k) $out[$k][] = $r[$k] === null ? null : round((float)$r[$k], 4);
        foreach ($sum as $k => $_) $sum[$k] += (float)($r[$k] ?? 0);
        $cum[] = $sum['dh'] * ($pm ?? 0) + $sum['dc'] * ($pc ?? 0);   // ms x W = mJ
        $prev = $t;
        $rows += (int)$r['n'];
    }
    // Energy line: Wh used by both heaters since the start of the range; none without any power and on-time.
    $haveE = ($pm !== null && $sum['nh'] > 0) || ($pc !== null && $sum['nc'] > 0);
    $out['energy'] = array_map(fn($v) => $haveE && $v !== null ? round($v / 3.6e6, 7) : null, $cum);
    $out['bucket_ms'] = $bucket;
    $out['rows'] = $rows;
    // Totals in the range: on-time (ms) and energy (Wh) per heater; null = no count / no power in the range.
    $eh = $pm !== null && $sum['nh'] ? round($sum['dh'] * $pm / 3.6e6, 7) : null;
    $ec = $pc !== null && $sum['nc'] ? round($sum['dc'] * $pc / 3.6e6, 7) : null;
    $out['power_w'] = ['heater' => $pm, 'cap_heater' => $pc];   // the powers used above
    $out['on_time'] = ['heater' => $sum['nh'] ? (int)$sum['dh'] : null, 'cap_heater' => $sum['nc'] ? (int)$sum['dc'] : null];
    $out['energy_wh'] = ['heater' => $eh, 'cap_heater' => $ec,
                         'total' => $eh === null && $ec === null ? null : round(($eh ?? 0) + ($ec ?? 0), 7)];
    return $out;
}

/** Each heater's newest reported power (W) for a device: [main, capacitive], null = never reported. */
function heater_power(string $dev): array
{
    $st = rdb()->prepare(
        'SELECT (SELECT heater_power_w FROM readings WHERE device_id = :a AND heater_power_w IS NOT NULL
                  ORDER BY ts DESC LIMIT 1),
                (SELECT cap_heater_power_w FROM readings WHERE device_id = :b AND cap_heater_power_w IS NOT NULL
                  ORDER BY ts DESC LIMIT 1)');
    $st->execute([':a' => $dev, ':b' => $dev]);
    $r = $st->fetch(PDO::FETCH_NUM) ?: [null, null];
    return [$r[0] === null ? null : (float)$r[0], $r[1] === null ? null : (float)$r[1]];
}

/**
 * Exact state changes in [from, to): the first reading, then every reading
 * whose state differs from the one before it. [[ts_ms, state], ...]
 */
function state_changes(string $dev, int $from, int $to, int $limit = STATE_CHANGES_MAX): array
{
    $st = rdb()->prepare(
        'SELECT ts, state FROM (
             SELECT ts, state, LAG(state) OVER w AS prev, LAG(ts) OVER w AS prev_ts
               FROM readings WHERE device_id = ? AND ts >= ? AND ts < ?
             WINDOW w AS (ORDER BY ts))
          WHERE prev_ts IS NULL OR state IS NOT prev
          ORDER BY ts LIMIT ?');
    $st->bindValue(1, $dev);
    $st->bindValue(2, $from, PDO::PARAM_INT);
    $st->bindValue(3, $to, PDO::PARAM_INT);
    $st->bindValue(4, $limit + 1, PDO::PARAM_INT);
    $st->execute();
    return array_map(fn($r) => [(int)$r['ts'], $r['state'] === null ? null : (int)$r['state']],
                     $st->fetchAll());
}

/** Time of the last reading in [from, to), or null. */
function last_ts_in(string $dev, int $from, int $to): ?int
{
    $st = rdb()->prepare('SELECT MAX(ts) FROM readings WHERE device_id = ? AND ts >= ? AND ts < ?');
    $st->execute([$dev, $from, $to]);
    $v = $st->fetchColumn();
    return $v === null || $v === false ? null : (int)$v;
}

/* ---------------- export ---------------- */

/** CSV columns: the device data log's (LOG_CSV_HEADER) + where each row came from. */
const EXPORT_COLUMNS = ['boot', 'uptime_s', 'time_utc', 'trigger', 'state', 'state_name', 'thickness_mm',
    'defrost_request', 'heater_on', 'cap_delta_pct', 'cap_counts', 'res_log10', 'temp_c', 'chip_temp_c',
    'cap_temp_c', 'cap_heater_on', 'relay_on', 'heater_on_time_ms', 'cap_heater_on_time_ms', 'device_id', 'time_source',
    'heater_power_w', 'cap_heater_power_w'];

/** Rows of a device in [from, to), oldest first, formatted like the board's CSV. */
function export_rows(string $dev, int $from, int $to): Generator
{
    $st = rdb()->prepare('SELECT * FROM readings WHERE device_id = ? AND ts >= ? AND ts < ? ORDER BY ts');
    $st->execute([$dev, $from, $to]);
    $f = fn($v, int $dec) => $v === null ? '' : number_format((float)$v, $dec, '.', '');
    foreach ($st as $r) {
        yield [
            $r['boot'],
            intdiv((int)$r['uptime_ms'], 1000) . '.' . intdiv((int)$r['uptime_ms'] % 1000, 100),
            iso_utc((int)$r['ts']),
            $r['trig'] ?? '',
            $r['state'] ?? '',
            $r['state'] === null ? '' : (STATE_NAMES[(int)$r['state']] ?? ''),
            $f($r['thickness_mm'], 3),
            $r['defrost_request'] ?? '',
            $r['heater_on'] ?? '',
            $f($r['cap_delta_pct'], 3),
            $f($r['cap_counts'], 1),
            $f($r['res_log10'], 4),
            $f($r['temp_c'], 2),
            $f($r['chip_temp_c'], 1),
            $f($r['cap_temp_c'], 2),
            $r['cap_heater_on'] ?? '',
            $r['relay_on'] ?? '',
            $r['heater_on_time_ms'] ?? '',
            $r['cap_heater_on_time_ms'] ?? '',
            $r['device_id'],
            $r['ts_source'],
            $r['heater_power_w'] === null ? '' : (string)(float)$r['heater_power_w'],
            $r['cap_heater_power_w'] === null ? '' : (string)(float)$r['cap_heater_power_w'],
        ];
    }
}

/* ---------------- phone relay (signed batches) ---------------- */

/**
 * Checks one relay line "<64 hex HMAC> <batch-json>" and returns the id of the
 * API token that signed it. Key = SHA-256(token) as 32 raw bytes, which is what
 * the auth DB stores (hex), so the server never needs the token itself.
 * A claimed device only accepts its own token; an unclaimed one tries every
 * active API token.
 *
 * @return array{0: ?int, 1: ?array, 2: ?string, 3: int}  [token id, batch, error, http status]
 */
function relay_verify_line(string $line): array
{
    if (!preg_match('/^([0-9a-f]{64}) (\{.*\})$/s', $line, $m)) {
        return [null, null, 'Line is not "<64 hex signature> <JSON object>".', 400];
    }
    [, $sig, $json] = $m;
    $batch = json_decode($json, true);
    if (!is_array($batch)) return [null, null, 'Invalid JSON.', 400];
    $dev = is_string($batch['device_id'] ?? null) ? $batch['device_id'] : '';

    $now = gmdate('Y-m-d H:i:s');
    $sql = "SELECT id, token_hash FROM kiosk_tokens
             WHERE kind = 'api' AND is_active = 1 AND (expires_at IS NULL OR expires_at > ?)";
    $args = [$now];
    $device = $dev !== '' ? device_get($dev) : null;
    if ($device && $device['token_id'] !== null) {
        $sql .= ' AND id = ?';
        $args[] = (int)$device['token_id'];
    }
    $st = db()->prepare($sql);
    $st->execute($args);
    foreach ($st as $t) {
        if (hash_equals(hash_hmac('sha256', $json, hex2bin($t['token_hash'])), $sig)) {
            return [(int)$t['id'], $batch, null, 200];
        }
    }
    return [null, null, 'Signature does not match this device\'s token (wrong, revoked or expired token).', 401];
}
