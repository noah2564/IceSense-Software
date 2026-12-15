<?php
/**
 * Raw captures in the data database: upload (api/raw.php), listing (raw.php),
 * export (api/raw_export.php), delete and retention. Tables raw_sessions and
 * raw_blocks are created in rdb_schema() (readings.php); the format is in
 * schema/rawcapture-format.md and lib/rawcapture.php.
 */

require_once __DIR__ . '/readings.php';
require_once __DIR__ . '/rawcapture.php';

/**
 * Stores one upload body: one session record, then 1..N block records of that
 * session. Everything is checked before the database is touched, so a bad body
 * stores nothing.
 *
 * Time of a block (sample 0): its own utc_ms if 2024 or later and at most a day
 * ahead ('device'); else, for a block of the request's boot, arrival minus its
 * age by uptime ('server'); else from the nearest block of the same session and
 * boot that has one of those times ('session', also filled in later for blocks
 * stored without a time); else none.
 *
 * @param ?int $reqBoot    X-Ice-Boot: the board's boot counter when sending
 * @param ?int $reqUptime  X-Ice-Uptime-Ms: the board's millis() when sending
 * @return array{session: string, stored: int, duplicates: int}
 * @throws RawFormatError (400)  IngestError (403)  PDOException (503)
 */
function raw_ingest(string $body, int $tokenId, ?int $reqBoot, ?int $reqUptime, string $ip = ''): array
{
    $ses = null;
    $sesPayload = null;
    $blocks = [];
    foreach (raw_records($body, true) as $r) {
        $t = $r['type'];
        if ($t !== RAW_TYPE_SESSION && $t !== RAW_TYPE_BLOCK) {
            if ($ses === null) throw new RawFormatError('The body must start with the session record.');
            continue;                                           // unknown record type: skipped
        }
        if ($r['version'] !== RAW_RECORD_VERSION) {
            throw new RawFormatError("Record version {$r['version']} at byte {$r['offset']} is not supported.");
        }
        if ($t === RAW_TYPE_SESSION) {
            if ($ses === null) {
                $ses = raw_session_parse($r['payload']);
                $sesPayload = $r['payload'];
            } elseif ($r['payload'] !== $sesPayload) {
                throw new RawFormatError('A second, different session record: one session per upload.');
            }
            continue;
        }
        if ($ses === null) throw new RawFormatError('The body must start with the session record.');
        $h = raw_block_check($r['payload']);
        if ($h['session'] !== $ses['session']) {
            throw new RawFormatError("Block seq {$h['seq']} belongs to session " . raw_session_hex($h['session'])
                                     . ', not ' . $ses['session_hex'] . '.');
        }
        if ($ses['block_samples'] !== null && $ses['block_samples'] > 0 && $h['n'] > $ses['block_samples']) {
            throw new RawFormatError("Block seq {$h['seq']} has {$h['n']} samples, more than block_samples.");
        }
        $blocks[] = [$h, $r['bytes']];
    }
    if ($ses === null) throw new RawFormatError('Empty body: no session record.');
    if (!$blocks) throw new RawFormatError('No block records after the session record.');

    $now = now_ms();
    $dev = $ses['device_id'];
    $sid = $ses['session'];

    $pdo = rdb();
    $pdo->exec('BEGIN IMMEDIATE');              // write lock up front, like ingest_batch()
    try {
        device_claim($dev, $tokenId, $now);

        $pdo->prepare('INSERT OR IGNORE INTO raw_sessions (device_id, session, boot, rate_hz, period_ms, meta,
                              created, updated) VALUES (?,?,?,?,?,?,?,?)')
            ->execute([$dev, $sid, $ses['boot'] ?? $blocks[0][0]['boot'], $ses['rate_hz'],
                       $ses['period_ms'] ?? $blocks[0][0]['period_ms'], $sesPayload, $now, $now]);

        $ins = $pdo->prepare('INSERT OR IGNORE INTO raw_blocks (device_id, session, seq, boot, uptime_ms, period_ms,
                                     n, utc_ms, time_source, received_at, data) VALUES (?,?,?,?,?,?,?,?,?,?,?)');
        $stored = $dup = 0;
        foreach ($blocks as [$h, $bytes]) {
            [$utc, $src] = raw_block_time($h, $now, $reqBoot, $reqUptime);
            $ins->bindValue(1, $dev);
            foreach ([$sid, $h['seq'], $h['boot'], $h['uptime_ms'], $h['period_ms'], $h['n']] as $k => $v) {
                $ins->bindValue($k + 2, $v, PDO::PARAM_INT);
            }
            $ins->bindValue(8, $utc, $utc === null ? PDO::PARAM_NULL : PDO::PARAM_INT);
            $ins->bindValue(9, $src, $src === null ? PDO::PARAM_NULL : PDO::PARAM_STR);
            $ins->bindValue(10, $now, PDO::PARAM_INT);
            $ins->bindValue(11, $bytes, PDO::PARAM_LOB);
            $ins->execute();
            $ins->rowCount() ? $stored++ : $dup++;
        }

        if ($stored) {
            raw_fill_session_times($dev, $sid);
            raw_session_refresh($dev, $sid, $now);
        }
        $pdo->prepare('UPDATE devices SET last_seen = ?, last_live = ?, last_ip = ?, last_boot = COALESCE(?, last_boot)
                        WHERE device_id = ?')
            ->execute([$now, $now, mb_substr($ip, 0, 64), $reqBoot, $dev]);
        $pdo->exec('COMMIT');
    } catch (Throwable $e) {
        try { $pdo->exec('ROLLBACK'); } catch (Throwable) { /* no transaction left to undo */ }
        throw $e;
    }

    raw_purge();
    return ['session' => $ses['session_hex'], 'stored' => $stored, 'duplicates' => $dup];
}

/** @return array{0: ?int, 1: ?string} [ms UTC of sample 0, 'device' | 'server' | null] */
function raw_block_time(array $h, int $now, ?int $reqBoot, ?int $reqUptime): array
{
    if ($h['utc_ms'] >= TIME_MIN_MS && $h['utc_ms'] <= $now + 86400000) return [$h['utc_ms'], 'device'];
    if ($reqBoot !== null && $reqUptime !== null && $h['boot'] === $reqBoot && $h['uptime_ms'] <= $reqUptime) {
        return [$now - ($reqUptime - $h['uptime_ms']), 'server'];
    }
    return [null, null];
}

/**
 * Blocks of a session without a time get one from the nearest block (by
 * uptime) of the same session and boot that has a device or server time.
 */
function raw_fill_session_times(string $dev, int $sid): void
{
    // SQLite cannot ORDER BY an outer column in a correlated subquery, hence the derived table.
    rdb()->prepare(
        "UPDATE raw_blocks SET
                utc_ms = (SELECT t FROM (SELECT r.utc_ms + (raw_blocks.uptime_ms - r.uptime_ms) AS t,
                                                ABS(r.uptime_ms - raw_blocks.uptime_ms) AS d
                                           FROM raw_blocks r
                                          WHERE r.device_id = raw_blocks.device_id AND r.session = raw_blocks.session
                                            AND r.boot = raw_blocks.boot AND r.time_source IN ('device', 'server'))
                           ORDER BY d LIMIT 1),
                time_source = 'session'
          WHERE device_id = ? AND session = ? AND utc_ms IS NULL
            AND EXISTS (SELECT 1 FROM raw_blocks r
                         WHERE r.device_id = raw_blocks.device_id AND r.session = raw_blocks.session
                           AND r.boot = raw_blocks.boot AND r.time_source IN ('device', 'server'))")
        ->execute([$dev, $sid]);
}

/** Recounts a session's totals and time span from its blocks. */
function raw_session_refresh(string $dev, int $sid, int $now): void
{
    $st = rdb()->prepare('SELECT COUNT(*) AS blocks, COALESCE(SUM(n), 0) AS samples,
                                 COALESCE(SUM(LENGTH(data)), 0) AS bytes, MAX(seq) AS max_seq,
                                 MIN(utc_ms) AS first_ms, MAX(utc_ms + (n - 1) * period_ms) AS last_ms
                            FROM raw_blocks WHERE device_id = ? AND session = ?');
    $st->execute([$dev, $sid]);
    $a = $st->fetch();
    rdb()->prepare('UPDATE raw_sessions SET blocks = ?, samples = ?, bytes = ?, max_seq = ?, first_ms = ?,
                           last_ms = ?, updated = ? WHERE device_id = ? AND session = ?')
        ->execute([$a['blocks'], $a['samples'], $a['bytes'], $a['max_seq'], $a['first_ms'], $a['last_ms'],
                   $now, $dev, $sid]);
}

/* ---------------- reading ---------------- */

function raw_session_get(string $dev, int $sid): ?array
{
    $st = rdb()->prepare('SELECT * FROM raw_sessions WHERE device_id = ? AND session = ?');
    $st->execute([$dev, $sid]);
    return $st->fetch() ?: null;
}

/** "1a2b3c4d" -> 439041101, null if not 8 lower-case hex digits. */
function raw_session_from_hex(mixed $hex): ?int
{
    return is_string($hex) && preg_match('/^[0-9a-f]{8}$/', $hex) ? (int)hexdec($hex) : null;
}

/** All sessions, grouped by device: device_id => [session rows, newest first]. */
function raw_sessions_by_device(): array
{
    $out = [];
    foreach (rdb()->query('SELECT * FROM raw_sessions ORDER BY device_id, COALESCE(first_ms, created) DESC') as $r) {
        $out[$r['device_id']][] = $r;
    }
    return $out;
}

/**
 * Missing block numbers of a session as [[from, to], …] (inclusive), counted
 * from seq 0 up to the highest stored. Blocks after the last one received are
 * not known to be missing.
 */
function raw_session_gaps(array $s, int $limit = 20): array
{
    if ($s['max_seq'] === null || (int)$s['blocks'] === (int)$s['max_seq'] + 1) return [];
    $st = rdb()->prepare('SELECT prev + 1 AS a, seq - 1 AS b FROM (
                              SELECT seq, LAG(seq, 1, -1) OVER (ORDER BY seq) AS prev
                                FROM raw_blocks WHERE device_id = ? AND session = ?)
                           WHERE seq > prev + 1 ORDER BY seq LIMIT ?');
    $st->bindValue(1, $s['device_id']);
    $st->bindValue(2, (int)$s['session'], PDO::PARAM_INT);
    $st->bindValue(3, $limit, PDO::PARAM_INT);
    $st->execute();
    return array_map(fn($r) => [(int)$r['a'], (int)$r['b']], $st->fetchAll());
}

/** The session's blocks in seq order: rows with seq, utc_ms, data. */
function raw_blocks_of(string $dev, int $sid): PDOStatement
{
    $st = rdb()->prepare('SELECT seq, utc_ms, data FROM raw_blocks WHERE device_id = ? AND session = ? ORDER BY seq');
    $st->execute([$dev, $sid]);
    return $st;
}

/** The session as a capture file: its session record, then every block record in seq order. */
function raw_export_bin(array $s): Generator
{
    yield raw_record(RAW_TYPE_SESSION, $s['meta']);
    foreach (raw_blocks_of($s['device_id'], (int)$s['session']) as $b) yield $b['data'];
}

/** The session as CSV rows (RAW_CSV_COLUMNS), one per sample, times as placed by the server. */
function raw_export_csv(array $s): Generator
{
    foreach (raw_blocks_of($s['device_id'], (int)$s['session']) as $b) {
        yield from raw_block_csv(raw_record_payload($b['data']), $b['utc_ms'] === null ? null : (int)$b['utc_ms']);
    }
}

/* ---------------- delete, retention ---------------- */

/** Deletes one session or (null) all of a device's. Returns the number of blocks deleted. */
function raw_delete(string $dev, ?int $sid = null): int
{
    $pdo = rdb();
    $where = 'device_id = ?' . ($sid === null ? '' : ' AND session = ?');
    $args = $sid === null ? [$dev] : [$dev, $sid];
    $pdo->exec('BEGIN IMMEDIATE');
    try {
        $st = $pdo->prepare("DELETE FROM raw_blocks WHERE $where");
        $st->execute($args);
        $n = $st->rowCount();
        $pdo->prepare("DELETE FROM raw_sessions WHERE $where")->execute($args);
        $pdo->exec('COMMIT');
    } catch (Throwable $e) {
        try { $pdo->exec('ROLLBACK'); } catch (Throwable) { /* nothing to undo */ }
        throw $e;
    }
    return $n;
}

/**
 * Retention (RAW_RETENTION_DAYS): whole sessions whose last upload that added
 * a block is older than that are deleted, at most once an hour, from an upload.
 * Returns the number of sessions deleted.
 */
function raw_purge(int $days = RAW_RETENTION_DAYS, bool $force = false): int
{
    if ($days <= 0) return 0;
    $now = now_ms();
    if (!$force && (int)(meta_get('raw_purged_at') ?? 0) > $now - 3600 * 1000) return 0;
    meta_set('raw_purged_at', (string)$now);

    $st = rdb()->prepare('SELECT device_id, session FROM raw_sessions WHERE updated < ? LIMIT 50');
    $st->execute([$now - $days * 86400 * 1000]);
    $n = 0;
    foreach ($st->fetchAll() as $s) {
        raw_delete($s['device_id'], (int)$s['session']);
        $n++;
    }
    return $n;
}
