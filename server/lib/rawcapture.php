<?php
/**
 * Raw capture format 1 (schema/rawcapture-format.md): records, the session
 * JSON and the difference-coded sample blocks.
 *
 * Pure PHP 8.1, no extensions and no database: api/raw.php validates uploads
 * with it, api/raw_export.php turns stored blocks into CSV. Keep it in step
 * with firmware/lib/rawcapture/ and lab/rawcapture.py.
 *
 * PHP integers are 64-bit on every host this runs on; a u64 with bit 63 set
 * would read as negative and is refused.
 */

const RAW_TYPE_SESSION      = 0x53;   // 'S'
const RAW_TYPE_BLOCK        = 0x42;   // 'B'
const RAW_RECORD_VERSION    = 1;
const RAW_FORMAT            = 1;      // session JSON "format"
const RAW_SESSION_JSON_MAX  = 4096;
const RAW_BLOCK_HEAD_BYTES  = 28;     // session, seq, boot, uptime_ms (u32) + utc_ms (u64) + period_ms, n (u16)
const RAW_KEYFRAME_BYTES    = 13;     // u8 flags, u32 cap, 4 x i16

/** Sample flag bits. */
const RAW_F_CAP_OK   = 0x01;
const RAW_F_CAP_AW   = 0x02;
const RAW_F_RES0_OK  = 0x04;
const RAW_F_RES1_OK  = 0x08;
const RAW_F_T0_OK    = 0x10;
const RAW_F_T1_OK    = 0x20;
const RAW_F_HEATER   = 0x40;
const RAW_F_RES_SAT  = 0x80;

/** CSV columns of a decoded capture (same as lab/rawcapture.py). */
const RAW_CSV_COLUMNS = ['session', 'seq', 'i', 'boot', 'uptime_ms', 'utc_ms', 'time_utc', 'flags',
    'cap_ok', 'cap_amplitude_warning', 'cap_code', 'res0_ok', 'res0_code', 'res1_ok', 'res1_code',
    't0_ok', 't0_c', 't1_ok', 't1_c', 'heater_on', 'res_saturated'];

/** Bytes that do not follow the format. The message says what and where. */
final class RawFormatError extends RuntimeException
{
}

/* ---------------- records ---------------- */

/** One record: type, version, u16 length, payload, CRC-32 over all of it. */
function raw_record(int $type, string $payload, int $version = RAW_RECORD_VERSION): string
{
    if (strlen($payload) > 0xFFFF) throw new RawFormatError('Record payload longer than 65535 bytes.');
    $head = pack('CCv', $type, $version, strlen($payload));
    return $head . $payload . pack('V', crc32($head . $payload));
}

/**
 * Splits bytes into records, in order.
 *
 * $strict (uploads): a truncated record or a bad CRC is a RawFormatError.
 * Otherwise (files) reading stops there quietly: the end of a file written
 * during a power cut.
 *
 * @return Generator<int, array{type: int, version: int, payload: string, offset: int, bytes: string}>
 */
function raw_records(string $buf, bool $strict = true): Generator
{
    $len = strlen($buf);
    $pos = 0;
    while ($pos < $len) {
        if ($len - $pos < 8) {
            if ($strict) throw new RawFormatError("Truncated record at byte $pos.");
            return;
        }
        $h = unpack('Ctype/Cversion/vlength', $buf, $pos);
        $total = 8 + $h['length'];
        if ($len - $pos < $total) {
            if ($strict) throw new RawFormatError("Truncated record at byte $pos (needs $total bytes, "
                                                  . ($len - $pos) . ' left).');
            return;
        }
        $crc = unpack('V', $buf, $pos + 4 + $h['length'])[1];
        if (crc32(substr($buf, $pos, 4 + $h['length'])) !== $crc) {
            if ($strict) throw new RawFormatError("Bad CRC in the record at byte $pos.");
            return;
        }
        yield ['type' => $h['type'], 'version' => $h['version'], 'payload' => substr($buf, $pos + 4, $h['length']),
               'offset' => $pos, 'bytes' => substr($buf, $pos, $total)];
        $pos += $total;
    }
}

/** Payload of one whole record (as stored: header, payload, CRC). */
function raw_record_payload(string $record): string
{
    return substr($record, 4, strlen($record) - 8);
}

/* ---------------- session record ---------------- */

/**
 * Validates a session record's JSON. Unknown keys are kept and ignored.
 *
 * @return array{device_id: string, session: int, session_hex: string, boot: ?int, rate_hz: int|float|null,
 *               period_ms: ?int, block_samples: ?int, start_utc: ?string, json: array}
 */
function raw_session_parse(string $payload): array
{
    if (strlen($payload) > RAW_SESSION_JSON_MAX) {
        throw new RawFormatError('Session JSON longer than ' . RAW_SESSION_JSON_MAX . ' bytes.');
    }
    $j = json_decode($payload, true, 32);
    if (!is_array($j) || ($j !== [] && array_is_list($j))) {
        throw new RawFormatError('Session record is not a JSON object.');
    }
    if (($j['format'] ?? null) !== RAW_FORMAT) {
        throw new RawFormatError('Unsupported capture format (this server reads format ' . RAW_FORMAT . ').');
    }
    $dev = $j['device_id'] ?? null;
    if (!is_string($dev) || !preg_match('/^[A-Za-z0-9._:-]{1,64}$/', $dev)) {
        throw new RawFormatError('Session device_id is missing or invalid (1-64 characters: letters, digits, . _ : -).');
    }
    $ses = $j['session'] ?? null;
    if (!is_string($ses) || !preg_match('/^[0-9a-f]{8}$/', $ses) || $ses === '00000000') {
        throw new RawFormatError('Session "session" must be 8 lower-case hex digits, not 00000000.');
    }
    $rate = $j['rate_hz'] ?? null;
    $rate = (is_int($rate) || is_float($rate)) && $rate > 0 ? $rate : null;
    return [
        'device_id'     => $dev,
        'session'       => (int)hexdec($ses),
        'session_hex'   => $ses,
        'boot'          => raw_uint($j['boot'] ?? null),
        'rate_hz'       => $rate,
        'period_ms'     => raw_uint($j['period_ms'] ?? null),
        'block_samples' => raw_uint($j['block_samples'] ?? null),
        'start_utc'     => is_string($j['start_utc'] ?? null) ? $j['start_utc'] : null,
        'json'          => $j,
    ];
}

/** Non-negative integer from JSON (12 or 12.0), else null. */
function raw_uint(mixed $v): ?int
{
    if (is_int($v)) return $v >= 0 ? $v : null;
    if (is_float($v) && is_finite($v) && floor($v) === $v && $v >= 0 && $v < 9.0e15) return (int)$v;
    return null;
}

function raw_session_hex(int $session): string
{
    return sprintf('%08x', $session);
}

/* ---------------- block record ---------------- */

/**
 * The fixed part of a block payload.
 * @return array{session: int, seq: int, boot: int, uptime_ms: int, utc_ms: int, period_ms: int, n: int}
 */
function raw_block_header(string $payload): array
{
    if (strlen($payload) < RAW_BLOCK_HEAD_BYTES + RAW_KEYFRAME_BYTES) {
        throw new RawFormatError('Block shorter than its header and keyframe.');
    }
    $h = unpack('Vsession/Vseq/Vboot/Vuptime_ms/Putc_ms/vperiod_ms/vn', $payload);
    if ($h['utc_ms'] < 0) throw new RawFormatError('Block utc_ms out of range.');
    if ($h['period_ms'] < 1) throw new RawFormatError('Block period_ms is 0.');
    if ($h['n'] < 1) throw new RawFormatError('Block with no samples.');
    return $h;
}

function raw_i16(int $u): int
{
    return $u >= 0x8000 ? $u - 0x10000 : $u;
}

/**
 * Decodes a block's samples: [flags, cap, res0, res1, t0, t1] per sample, i => sample.
 * Throws RawFormatError for a broken varint, a value out of its type's range,
 * too few bytes or bytes left over (checked once all n samples are read).
 *
 * @return Generator<int, array{0: int, 1: int, 2: int, 3: int, 4: int, 5: int}>
 */
function raw_block_samples(string $payload, ?array $head = null): Generator
{
    $head ??= raw_block_header($payload);
    $len = strlen($payload);
    $pos = RAW_BLOCK_HEAD_BYTES;
    $k = unpack('Cf/Vc/va/vb/vt/vu', $payload, $pos);
    $pos += RAW_KEYFRAME_BYTES;
    $v = [$k['f'], $k['c'], raw_i16($k['a']), raw_i16($k['b']), raw_i16($k['t']), raw_i16($k['u'])];
    yield 0 => $v;

    // Allowed range per field: cap u32, the rest i16.
    static $lo = [1 => 0, 2 => -32768, 3 => -32768, 4 => -32768, 5 => -32768];
    static $hi = [1 => 0xFFFFFFFF, 2 => 32767, 3 => 32767, 4 => 32767, 5 => 32767];
    $n = $head['n'];
    for ($i = 1; $i < $n; $i++) {
        if ($pos >= $len) throw new RawFormatError("Block seq {$head['seq']}: truncated at sample $i.");
        $v[0] = ord($payload[$pos++]);
        for ($f = 1; $f <= 5; $f++) {
            $u = 0;
            $shift = 0;
            do {
                if ($pos >= $len) throw new RawFormatError("Block seq {$head['seq']}: truncated at sample $i.");
                if ($shift > 56) throw new RawFormatError("Block seq {$head['seq']}: varint too long at sample $i.");
                $b = ord($payload[$pos++]);
                $u |= ($b & 0x7F) << $shift;
                $shift += 7;
            } while ($b & 0x80);
            $x = $v[$f] + (($u >> 1) ^ -($u & 1));        // zigzag back to a signed difference
            if ($x < $lo[$f] || $x > $hi[$f]) {
                throw new RawFormatError("Block seq {$head['seq']}: value out of range at sample $i.");
            }
            $v[$f] = $x;
        }
        yield $i => $v;
    }
    if ($pos !== $len) {
        throw new RawFormatError("Block seq {$head['seq']}: " . ($len - $pos) . ' bytes after the last sample.');
    }
}

/** Reads a whole block (validation): its header, or a RawFormatError. */
function raw_block_check(string $payload): array
{
    $head = raw_block_header($payload);
    foreach (raw_block_samples($payload, $head) as $_) {
        // decoding is the check
    }
    return $head;
}

/* ---------------- CSV ---------------- */

/** 1/256 C -> "21", "21.5", "21.0039": 4 decimals, round half to even (like Python's format), zeros trimmed. */
function raw_temp_c(int $v): string
{
    $num = abs($v) * 625;                 // |v| / 256 * 10^4 = |v| * 625 / 16
    $q = intdiv($num, 16);
    $r = $num % 16;
    if ($r > 8 || ($r === 8 && ($q & 1))) $q++;
    $s = (string)intdiv($q, 10000);
    $frac = rtrim(sprintf('%04d', $q % 10000), '0');
    if ($frac !== '') $s .= '.' . $frac;
    return ($v < 0 && $q > 0 ? '-' : '') . $s;
}

/** ms UTC -> 2026-12-15T12:00:00.000Z */
function raw_iso_ms(int $ms): string
{
    $s = intdiv($ms, 1000);
    $f = $ms % 1000;
    if ($f < 0) { $s--; $f += 1000; }
    return gmdate('Y-m-d\TH:i:s', $s) . sprintf('.%03dZ', $f);
}

/**
 * CSV rows (RAW_CSV_COLUMNS) of one block. $utcMs = the block's placed time
 * (the server's, or the board's), null = no time: the time columns stay empty.
 *
 * @return Generator<int, string[]>
 */
function raw_block_csv(string $payload, ?int $utcMs): Generator
{
    $h = raw_block_header($payload);
    $ses = raw_session_hex($h['session']);
    $p = $h['period_ms'];
    foreach (raw_block_samples($payload, $h) as $i => [$fl, $cap, $r0, $r1, $t0, $t1]) {
        $t = $utcMs === null ? null : $utcMs + $i * $p;
        yield [
            $ses, $h['seq'], $i, $h['boot'], $h['uptime_ms'] + $i * $p,
            $t === null ? '' : $t, $t === null ? '' : raw_iso_ms($t),
            $fl,
            $fl & RAW_F_CAP_OK ? 1 : 0, $fl & RAW_F_CAP_AW ? 1 : 0, $fl & RAW_F_CAP_OK ? $cap : '',
            $fl & RAW_F_RES0_OK ? 1 : 0, $fl & RAW_F_RES0_OK ? $r0 : '',
            $fl & RAW_F_RES1_OK ? 1 : 0, $fl & RAW_F_RES1_OK ? $r1 : '',
            $fl & RAW_F_T0_OK ? 1 : 0, $fl & RAW_F_T0_OK ? raw_temp_c($t0) : '',
            $fl & RAW_F_T1_OK ? 1 : 0, $fl & RAW_F_T1_OK ? raw_temp_c($t1) : '',
            $fl & RAW_F_HEATER ? 1 : 0, $fl & RAW_F_RES_SAT ? 1 : 0,
        ];
    }
}
