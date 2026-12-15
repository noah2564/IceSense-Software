"""Raw capture files (schema/rawcapture-format.md, format 1): Python reference encoder and decoder.

The board records single, un-averaged sensor samples on demand (Diagnostics > Raw capture); this module reads
those files (a download from /api/rawcap/download, a part file /raw/<session>-<part>.bin, or a data-server upload
body: all the same record stream) and writes them as CSV. lab/replay_raw.py replays them through the detector.

    python lab/rawcapture.py capture.bin [more.bin ...] -o samples.csv     # CSV (stdout without -o)
    python lab/rawcapture.py capture.bin --info                             # sessions, blocks, where it stopped
    python -m lab.rawcapture --make-golden                                  # rewrite tests/data/rawcapture_golden.*

Reading stops at the first truncated record, bad CRC or malformed block (a file cut by a power loss ends like
that); everything before it is used and the reason is printed on stderr. Unknown record types (and records of
an unknown version) with a valid CRC are skipped. A block (session, seq) seen twice (overlapping files) is used
once.

CSV columns (one row per sample; the server's PHP export writes the same columns and formats):

    session,seq,i,boot,uptime_ms,utc_ms,time_utc,flags,cap_ok,cap_amplitude_warning,cap_code,res0_ok,res0_code,
    res1_ok,res1_code,t0_ok,t0_c,t1_ok,t1_c,heater_on,res_saturated

    session        8 lower-case hex digits
    seq, i, boot   block number, index of the sample in the block, boot counter (decimal)
    uptime_ms      block uptime_ms + i * period_ms
    utc_ms         block utc_ms + i * period_ms; empty when the block's utc_ms is 0 (board clock not set)
    time_utc       utc_ms as ISO 8601 with milliseconds, e.g. 2025-12-15T12:00:00.000Z; empty with utc_ms
    flags          the flag byte, decimal 0..255
    *_ok, cap_amplitude_warning, heater_on, res_saturated   0 or 1 (the flag bits, printed as they are)
    cap_code, res0_code, res1_code   raw codes, decimal; empty when the field's *_ok is 0
    t0_c, t1_c     stored value / 256 in degrees C, rounded to 4 decimals with trailing zeros (and a trailing
                   ".") removed: "21", "20.5", "-5.0625"; empty when *_ok is 0. LM75A values (0.5 C steps)
                   are exact.
"""
from __future__ import annotations

import argparse
import csv
import datetime as _dt
import io
import json
import os
import random
import struct
import sys
import zlib
from dataclasses import dataclass, field
from typing import Iterable, Iterator

FORMAT = 1
VERSION = 1
TYPE_SESSION = 0x53     # 'S'
TYPE_BLOCK = 0x42       # 'B'
SESSION_MAX_BYTES = 4096

FLAG_CAP_OK = 0x01
FLAG_CAP_AMPLITUDE_WARNING = 0x02
FLAG_RES0_OK = 0x04
FLAG_RES1_OK = 0x08
FLAG_T0_OK = 0x10
FLAG_T1_OK = 0x20
FLAG_HEATER_ON = 0x40
FLAG_RES_SATURATED = 0x80
FLAGS_ALL_OK = FLAG_CAP_OK | FLAG_RES0_OK | FLAG_RES1_OK | FLAG_T0_OK | FLAG_T1_OK

FIELDS = ("cap", "res0", "res1", "t0", "t1")
FIELD_OK = (FLAG_CAP_OK, FLAG_RES0_OK, FLAG_RES1_OK, FLAG_T0_OK, FLAG_T1_OK)
FIELD_RANGE = ((0, 0xFFFFFFFF), (-32768, 32767), (-32768, 32767), (-32768, 32767), (-32768, 32767))
KEYFRAME = struct.Struct("<BIhhhh")             # 13 bytes
BLOCK_HEAD = struct.Struct("<IIIIQHH")          # session, seq, boot, uptime_ms, utc_ms, period_ms, n (28 bytes)
RECORD_HEAD = struct.Struct("<BBH")

CSV_COLUMNS = ["session", "seq", "i", "boot", "uptime_ms", "utc_ms", "time_utc", "flags", "cap_ok",
               "cap_amplitude_warning", "cap_code", "res0_ok", "res0_code", "res1_ok", "res1_code", "t0_ok", "t0_c",
               "t1_ok", "t1_c", "heater_on", "res_saturated"]

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GOLDEN_BIN = os.path.join(ROOT, "tests", "data", "rawcapture_golden.bin")
GOLDEN_CSV = os.path.join(ROOT, "tests", "data", "rawcapture_golden.csv")


class FormatError(ValueError):
    pass


@dataclass
class Sample:
    """One sample as stored: flags + the five values. A value whose *_ok flag is clear is not valid
    (the encoder stores the previous sample's value there, 0 in a keyframe)."""
    flags: int
    cap: int = 0
    res0: int = 0
    res1: int = 0
    t0: int = 0
    t1: int = 0

    def values(self) -> tuple:
        return self.cap, self.res0, self.res1, self.t0, self.t1

    def valid(self, name: str):
        """The field's value, or None when its *_ok flag is clear."""
        k = FIELDS.index(name)
        return self.values()[k] if self.flags & FIELD_OK[k] else None


@dataclass
class Block:
    session: int
    seq: int
    boot: int
    uptime_ms: int
    utc_ms: int
    period_ms: int
    samples: list = field(default_factory=list)

    def sample_uptime_ms(self, i: int) -> int:
        return self.uptime_ms + i * self.period_ms

    def sample_utc_ms(self, i: int) -> int | None:
        return self.utc_ms + i * self.period_ms if self.utc_ms else None


@dataclass
class Capture:
    sessions: dict = field(default_factory=dict)    # session number -> metadata dict (the session record)
    blocks: list = field(default_factory=list)      # Block, in file order
    error: str | None = None                        # why reading stopped early (None = read to the end)
    used_bytes: int = 0                             # bytes of good records (where reading stopped)
    skipped: int = 0                                # unknown records skipped


# ---------------------------------------------------------------- low level
def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def zigzag(v: int) -> int:
    return 2 * v if v >= 0 else -2 * v - 1


def unzigzag(u: int) -> int:
    return u >> 1 if not u & 1 else -((u + 1) >> 1)


def put_varint(out: bytearray, v: int) -> None:
    u = zigzag(v)
    while True:
        b = u & 0x7F
        u >>= 7
        if u:
            out.append(b | 0x80)
        else:
            out.append(b)
            return


def get_varint(buf: bytes, pos: int) -> tuple[int, int]:
    u = shift = 0
    for k in range(10):                          # 64-bit difference: at most 10 bytes
        if pos >= len(buf):
            raise FormatError("varint runs past the end of the block")
        b = buf[pos]
        pos += 1
        u |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return unzigzag(u), pos
    raise FormatError("varint longer than 10 bytes")


def session_hex(session: int) -> str:
    return "%08x" % session


def record(rtype: int, payload: bytes, version: int = VERSION) -> bytes:
    if len(payload) > 0xFFFF:
        raise FormatError("payload longer than 65535 bytes")
    head = RECORD_HEAD.pack(rtype, version, len(payload))
    return head + payload + struct.pack("<I", crc32(head + payload))


# ---------------------------------------------------------------- encoder
def encode_session(meta: dict) -> bytes:
    """Session record from the metadata dict ("session" = 8 hex digits). Compact JSON, UTF-8, no newline."""
    s = meta.get("session")
    if not isinstance(s, str) or len(s) != 8 or int(s, 16) == 0 or s != s.lower():
        raise FormatError("'session' must be 8 lower-case hex digits, not 00000000")
    payload = json.dumps(meta, separators=(",", ":"), ensure_ascii=False).encode()
    if len(payload) > SESSION_MAX_BYTES:
        raise FormatError("session JSON longer than %d bytes" % SESSION_MAX_BYTES)
    return record(TYPE_SESSION, payload)


def normalize(samples: Iterable[Sample]) -> list:
    """Copy of the samples with every invalid field set to the stored value the format prescribes
    (the previous sample's value, 0 in the keyframe)."""
    out, prev = [], (0, 0, 0, 0, 0)
    for s in samples:
        vals = tuple(v if s.flags & ok else p for v, p, ok in zip(s.values(), prev, FIELD_OK))
        out.append(Sample(s.flags & 0xFF, *vals))
        prev = vals
    return out


def encode_block(block: Block) -> bytes:
    """Block record. Invalid fields are stored as the format says, whatever the Sample holds there."""
    samples = normalize(block.samples)
    if not 1 <= len(samples) <= 0xFFFF:
        raise FormatError("a block holds 1..65535 samples")
    if not 1 <= block.period_ms <= 0xFFFF:
        raise FormatError("period_ms must be 1..65535")
    out = bytearray(BLOCK_HEAD.pack(block.session, block.seq, block.boot, block.uptime_ms, block.utc_ms,
                                    block.period_ms, len(samples)))
    prev = None
    for s in samples:
        for v, (lo, hi), name in zip(s.values(), FIELD_RANGE, FIELDS):
            if not lo <= v <= hi:
                raise FormatError(f"{name} {v} out of range")
        if prev is None:
            out += KEYFRAME.pack(s.flags, *s.values())
        else:
            out.append(s.flags)
            for v, p in zip(s.values(), prev.values()):
                put_varint(out, v - p)
        prev = s
    return record(TYPE_BLOCK, bytes(out))


def encode(meta: dict, blocks: Iterable[Block]) -> bytes:
    return encode_session(meta) + b"".join(encode_block(b) for b in blocks)


# ---------------------------------------------------------------- decoder
def decode_block(payload: bytes) -> Block:
    if len(payload) < BLOCK_HEAD.size + KEYFRAME.size:
        raise FormatError("block shorter than its header and keyframe")
    session, seq, boot, uptime, utc, period, n = BLOCK_HEAD.unpack_from(payload, 0)
    if n < 1:
        raise FormatError("block with 0 samples")
    if period < 1:
        raise FormatError("block with period_ms 0")
    pos = BLOCK_HEAD.size
    s = Sample(*KEYFRAME.unpack_from(payload, pos))
    pos += KEYFRAME.size
    samples = [s]
    for _ in range(n - 1):
        if pos >= len(payload):
            raise FormatError("block ends before its %d samples" % n)
        flags = payload[pos]
        pos += 1
        vals = []
        for v, (lo, hi), name in zip(samples[-1].values(), FIELD_RANGE, FIELDS):
            d, pos = get_varint(payload, pos)
            v += d
            if not lo <= v <= hi:
                raise FormatError(f"{name} {v} out of range")
            vals.append(v)
        samples.append(Sample(flags, *vals))
    if pos != len(payload):
        raise FormatError("%d bytes after the last sample" % (len(payload) - pos))
    return Block(session, seq, boot, uptime, utc, period, samples)


def decode_session(payload: bytes) -> tuple[int, dict]:
    if len(payload) > SESSION_MAX_BYTES:
        raise FormatError("session JSON longer than %d bytes" % SESSION_MAX_BYTES)
    try:
        meta = json.loads(payload.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as e:
        raise FormatError(f"session JSON invalid: {e}") from None
    s = meta.get("session") if isinstance(meta, dict) else None
    try:
        num = int(s, 16) if isinstance(s, str) and len(s) == 8 else 0
    except ValueError:
        num = 0
    if not num:
        raise FormatError("session record without a valid 'session' (8 hex digits)")
    return num, meta


def records(data: bytes) -> Iterator[tuple[int, int, int, bytes]]:
    """(offset, type, version, payload) of every record with a good CRC. Stops at a truncated record or a
    bad CRC by raising FormatError (the records before it have been yielded)."""
    pos = 0
    while pos < len(data):
        if len(data) - pos < RECORD_HEAD.size + 4:
            raise FormatError(f"truncated record at byte {pos}")
        rtype, version, length = RECORD_HEAD.unpack_from(data, pos)
        end = pos + RECORD_HEAD.size + length
        if end + 4 > len(data):
            raise FormatError(f"truncated record at byte {pos}")
        if crc32(data[pos:end]) != struct.unpack_from("<I", data, end)[0]:
            raise FormatError(f"bad CRC in the record at byte {pos}")
        yield pos, rtype, version, bytes(data[pos + RECORD_HEAD.size:end])
        pos = end + 4


def decode(data: bytes) -> Capture:
    """Read a file or upload body. Never raises for bad data: see Capture.error."""
    cap = Capture()
    pos = 0
    try:
        for pos, rtype, version, payload in records(data):
            if version != VERSION or rtype not in (TYPE_SESSION, TYPE_BLOCK):
                cap.skipped += 1
            elif rtype == TYPE_SESSION:
                num, meta = decode_session(payload)
                cap.sessions.setdefault(num, meta)
            else:
                cap.blocks.append(decode_block(payload))
            cap.used_bytes = pos + RECORD_HEAD.size + len(payload) + 4
    except FormatError as e:
        cap.error = str(e) if str(e).startswith(("truncated", "bad CRC")) else f"record at byte {pos}: {e}"
    return cap


def read(path: str) -> Capture:
    with open(path, "rb") as fh:
        return decode(fh.read())


# ---------------------------------------------------------------- samples / CSV
def iso_ms(utc_ms: int) -> str:
    t = _dt.datetime(1970, 1, 1, tzinfo=_dt.timezone.utc) + _dt.timedelta(milliseconds=utc_ms)
    return t.strftime("%Y-%m-%dT%H:%M:%S") + ".%03dZ" % (utc_ms % 1000)


def temp_c(stored: int) -> float:
    return stored / 256.0


def fmt_temp(stored: int) -> str:
    return ("%.4f" % (stored / 256.0)).rstrip("0").rstrip(".")


def unique_blocks(captures: Iterable[Capture]) -> list:
    seen, out = set(), []
    for c in captures:
        for b in c.blocks:
            if (b.session, b.seq) not in seen:
                seen.add((b.session, b.seq))
                out.append(b)
    return out


def iter_samples(blocks: Iterable[Block]) -> Iterator[dict]:
    """One dict per sample: session (int), seq, i, boot, uptime_ms, utc_ms (None = clock not set), flags, and
    cap/res0/res1/t0/t1 = the valid value or None (t0/t1 in 1/256 C), plus the flag bits as booleans."""
    for b in blocks:
        for i, s in enumerate(b.samples):
            d = {"session": b.session, "seq": b.seq, "i": i, "boot": b.boot, "uptime_ms": b.sample_uptime_ms(i),
                 "utc_ms": b.sample_utc_ms(i), "period_ms": b.period_ms, "flags": s.flags,
                 "amplitude_warning": bool(s.flags & FLAG_CAP_AMPLITUDE_WARNING),
                 "heater_on": bool(s.flags & FLAG_HEATER_ON), "res_saturated": bool(s.flags & FLAG_RES_SATURATED)}
            for name in FIELDS:
                d[name] = s.valid(name)
            yield d


def csv_row(d: dict) -> list:
    f = d["flags"]
    bit = lambda m: "1" if f & m else "0"
    val = lambda v: "" if v is None else str(v)
    tval = lambda v: "" if v is None else fmt_temp(v)
    return [session_hex(d["session"]), d["seq"], d["i"], d["boot"], d["uptime_ms"],
            val(d["utc_ms"]), "" if d["utc_ms"] is None else iso_ms(d["utc_ms"]), f,
            bit(FLAG_CAP_OK), bit(FLAG_CAP_AMPLITUDE_WARNING), val(d["cap"]),
            bit(FLAG_RES0_OK), val(d["res0"]), bit(FLAG_RES1_OK), val(d["res1"]),
            bit(FLAG_T0_OK), tval(d["t0"]), bit(FLAG_T1_OK), tval(d["t1"]),
            bit(FLAG_HEATER_ON), bit(FLAG_RES_SATURATED)]


def to_csv(captures, out=None) -> str | None:
    """CSV of one Capture or a list of them (blocks seen twice are written once). Writes to `out` (a text
    file object) or returns the text. Lines end with \\n."""
    if isinstance(captures, Capture):
        captures = [captures]
    fh = out or io.StringIO()
    w = csv.writer(fh, lineterminator="\n")
    w.writerow(CSV_COLUMNS)
    for d in iter_samples(unique_blocks(captures)):
        w.writerow(csv_row(d))
    return None if out else fh.getvalue()


def read_csv_samples(path_or_text: str) -> list:
    """The inverse of to_csv() (also reads the server's CSV export): sample dicts like iter_samples(), without
    session metadata. period_ms is not in the CSV and is left None."""
    text = path_or_text
    if "\n" not in path_or_text and os.path.exists(path_or_text):
        with open(path_or_text, encoding="utf-8") as fh:
            text = fh.read()
    out = []
    for r in csv.DictReader(io.StringIO(text)):
        num = lambda k: int(r[k]) if r.get(k, "") != "" else None
        tnum = lambda k: round(float(r[k]) * 256) if r.get(k, "") != "" else None
        flags = int(r["flags"])
        out.append({"session": int(r["session"], 16), "seq": int(r["seq"]), "i": int(r["i"]), "boot": int(r["boot"]),
                    "uptime_ms": int(r["uptime_ms"]), "utc_ms": num("utc_ms"), "period_ms": None, "flags": flags,
                    "amplitude_warning": bool(flags & FLAG_CAP_AMPLITUDE_WARNING),
                    "heater_on": bool(flags & FLAG_HEATER_ON), "res_saturated": bool(flags & FLAG_RES_SATURATED),
                    "cap": num("cap_code") if flags & FLAG_CAP_OK else None,
                    "res0": num("res0_code") if flags & FLAG_RES0_OK else None,
                    "res1": num("res1_code") if flags & FLAG_RES1_OK else None,
                    "t0": tnum("t0_c") if flags & FLAG_T0_OK else None,
                    "t1": tnum("t1_c") if flags & FLAG_T1_OK else None})
    return out


# ---------------------------------------------------------------- examples and golden files
def worked_example() -> tuple[Block, bytes]:
    """The worked example of schema/rawcapture-format.md and its 63 bytes."""
    b = Block(0x1a2b3c4d, 0, 17, 123000, 1765800000000, 1000, [
        Sample(0x7d, 12345678, -1200, 3456, 5376, 5504),
        Sample(0x7d, 12345601, -1198, 3456, 5376, 5504),
        Sample(0x7c, 0, -1198, 3460, 5248, 5504)])          # cap failed: stored as the previous value
    raw = bytes.fromhex(
        "42 01 37 00 4d 3c 2b 1a 00 00 00 00 11 00 00 00 78 e0 01 00 00 ba e1 21 9b 01 00 00 e8 03 03 00"
        "7d 4e 61 bc 00 50 fb 80 0d 00 15 80 15 7d 99 01 04 00 00 00 7c 00 00 08 ff 01 00 48 35 e3 86")
    return b, raw


def golden_meta() -> dict:
    return {"format": 1, "device_id": "esp32-00aabbccddee", "session": "1a2b3c4d", "fw": "0.11.0", "boot": 17,
            "start_uptime_ms": 123000, "start_utc": "2025-12-15T12:00:00Z", "clock": "ntp",
            "rate_hz": 1, "period_ms": 1000, "block_samples": 60, "window_s": 2,
            "cap": {"chip": "FDC2214", "rcount": 24748, "settlecount": 10, "clock_dividers": 4097,
                    "fref_hz": 43400000, "tank_l_uh": 18.5, "tank_c_pf": 39.0, "baseline_counts": 63450000.0},
            "res": {"board": "autorange", "res0": "mv", "res1": "range", "pullup_ohm": [10000, 100000, 1000000], "series_ohm": 10, "vdd_v": 3.3, "offset_v": 0, "open_v": 3.05, "short_v": 0.05},
            "temp": {"chip": "LM75A", "lsb_c": 0.00390625},
            "params": {"deposit_pct": 5.0, "ice_pct": 20.0, "liquid_log10": 5.5, "mm_per_pct": 0.1, "max_mm": 15.0,
                       "confirm_windows": 2, "defrost_on_mm": 2.0, "defrost_on_windows": 3, "defrost_off_mm": 0.5,
                       "defrost_off_windows": 2}}


def golden_blocks() -> list:
    """3 blocks: a plain full block, a full block with every special case, a short last block.
    Temperatures are multiples of 1/16 C so their 4-decimal CSV form is exact in every language."""
    rng = random.Random(20261215)
    sid, boot, up, utc, per = 0x1a2b3c4d, 17, 123000, 1765800000000, 1000
    cap, r0, r1, t0, t1 = 63450000, -1200, 3456, 21 * 256, 22 * 256

    def walk():
        nonlocal cap, r0, r1, t0, t1
        cap += round(rng.gauss(0, 60))
        r0 += rng.randint(-3, 3)
        r1 += rng.randint(-3, 3)
        if rng.random() < 0.2:
            t0 += 16 * rng.choice((-1, 1))
        if rng.random() < 0.1:
            t1 += 128 * rng.choice((-1, 1))
        return cap, r0, r1, t0, t1

    b0 = Block(sid, 0, boot, up, utc, per,
               [Sample(FLAGS_ALL_OK | (FLAG_HEATER_ON if 20 <= i < 35 else 0), *walk()) for i in range(60)])

    special = {   # i -> (flags, cap, res0, res1, t0, t1); None = failed read (any stored value is replaced)
        0: (FLAGS_ALL_OK & ~FLAG_CAP_OK & ~FLAG_T1_OK, None, -1190, 3450, -1296, None),   # keyframe with failures
        1: (FLAGS_ALL_OK & ~FLAG_T1_OK | FLAG_CAP_AMPLITUDE_WARNING, 63449000, -1188, 3450, -1296, None),
        2: (FLAGS_ALL_OK | FLAG_CAP_AMPLITUDE_WARNING, 0x0FFFFFFF, -1188, 3451, -1280, 5600),  # 28-bit maximum
        3: (FLAGS_ALL_OK, 0x0FFFFFFF - (1 << 21) - 12345, -1187, 3451, -1280, 5600),          # -(2^21 + 12345)
        4: (FLAGS_ALL_OK, 1000, -1187, 3452, -1264, 5600),                                     # huge drop
        5: (FLAGS_ALL_OK, 63451000, 8191, 3452, -1264, 5600),
        6: (FLAGS_ALL_OK | FLAG_RES_SATURATED, 63451010, 8191, -8192, -1264, 5600),           # both rails
        7: (FLAGS_ALL_OK | FLAG_RES_SATURATED, 63451020, -8192, 8191, -1264, 5600),
        8: (FLAGS_ALL_OK & ~FLAG_RES0_OK, 63451030, None, 3452, -1264, 5600),
        9: (FLAGS_ALL_OK & ~FLAG_RES0_OK & ~FLAG_RES1_OK, 63451040, None, None, -1264, 5600),
        10: (FLAGS_ALL_OK & ~FLAG_T0_OK, 63451050, -1186, 3453, None, 5600),
        11: (0, None, None, None, None, None),                                                # everything failed
        12: (FLAG_HEATER_ON, None, None, None, None, None),
        13: (FLAGS_ALL_OK | FLAG_HEATER_ON, 63451060, -1186, 3453, -1248, 5584),
    }
    cap, r0, r1, t0, t1 = 63451060, -1186, 3453, -1248, 5584
    s1 = []
    for i in range(60):
        if i in special:
            f, *vals = special[i]
            s1.append(Sample(f, *[0 if v is None else v for v in vals]))
        else:
            s1.append(Sample(FLAGS_ALL_OK | (FLAG_CAP_AMPLITUDE_WARNING if i % 17 == 0 else 0), *walk()))
    b1 = Block(sid, 1, boot, up + 60 * per, utc + 60 * per, per, s1)
    b2 = Block(sid, 2, boot, up + 120 * per, utc + 120 * per, per, [Sample(FLAGS_ALL_OK, *walk()) for _ in range(7)])
    return normalize_blocks([b0, b1, b2])


def normalize_blocks(blocks: list) -> list:
    return [Block(b.session, b.seq, b.boot, b.uptime_ms, b.utc_ms, b.period_ms, normalize(b.samples)) for b in blocks]


def make_golden(bin_path: str = GOLDEN_BIN, csv_path: str = GOLDEN_CSV) -> None:
    data = encode(golden_meta(), golden_blocks())
    os.makedirs(os.path.dirname(bin_path), exist_ok=True)
    with open(bin_path, "wb") as fh:
        fh.write(data)
    with open(csv_path, "w", encoding="utf-8", newline="") as fh:
        to_csv(decode(data), fh)


# ---------------------------------------------------------------- CLI
def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*", help="capture .bin files (download, part files or upload bodies)")
    ap.add_argument("-o", "--output", help="CSV file to write (default: stdout)")
    ap.add_argument("--info", action="store_true", help="print sessions, blocks and samples instead of the CSV")
    ap.add_argument("--make-golden", action="store_true", help="rewrite tests/data/rawcapture_golden.bin/.csv")
    a = ap.parse_args(argv)
    if a.make_golden:
        make_golden()
        print(f"wrote {GOLDEN_BIN} and {GOLDEN_CSV}")
        return 0
    if not a.files:
        ap.error("give at least one capture file")
    caps = []
    for path in a.files:
        c = read(path)
        caps.append(c)
        if c.error:
            print(f"{path}: stopped after {c.used_bytes} bytes: {c.error}", file=sys.stderr)
        if a.info:
            n = sum(len(b.samples) for b in c.blocks)
            for num, meta in c.sessions.items():
                bl = [b for b in c.blocks if b.session == num]
                print(f"{path}: session {session_hex(num)} device {meta.get('device_id')} boot {meta.get('boot')} "
                      f"start {meta.get('start_utc')} rate {meta.get('rate_hz')} Hz: {len(bl)} blocks")
            print(f"{path}: {len(c.blocks)} blocks, {n} samples, {c.skipped} unknown records skipped")
    if a.info:
        return 0
    if a.output:
        with open(a.output, "w", encoding="utf-8", newline="") as fh:
            to_csv(caps, fh)
    else:
        to_csv(caps, sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
