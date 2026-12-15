"""Unit test of the raw-capture encoder/decoder (firmware/lib/rawcapture, schema/rawcapture-format.md).
The C++ side checks itself (incl. the spec's worked example byte for byte) and writes a sample file; that file is
read here independently with zlib/struct, the way the server and lab/rawcapture.py read it. When the golden file of
the Python reference exists (tests/data/rawcapture_golden.*), the C++ decoder must read it to the same CSV."""
import csv
import os
import shutil
import struct
import subprocess
import zlib

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "firmware", "lib", "rawcapture")
TEST_CPP = os.path.join(ROOT, "tests", "cpp", "test_rawcapture.cpp")
GOLDEN_BIN = os.path.join(ROOT, "tests", "data", "rawcapture_golden.bin")
GOLDEN_CSV = os.path.join(ROOT, "tests", "data", "rawcapture_golden.csv")


def unzigzag(u):
    return (u >> 1) ^ -(u & 1)


def records(data):
    """(type, payload) per record; stops at a truncated record or a bad CRC."""
    at = 0
    while at + 8 <= len(data):
        typ, ver, n = struct.unpack_from("<BBH", data, at)
        if at + 8 + n > len(data):
            break
        body = data[at:at + 4 + n]
        if zlib.crc32(body) != struct.unpack_from("<I", data, at + 4 + n)[0]:
            break
        yield typ, ver, data[at + 4:at + 4 + n]
        at += 8 + n


def decode_block(p):
    session, seq, boot, up, utc, period, n = struct.unpack_from("<IIIIQHH", p, 0)
    at = 28
    flags, cap, r0, r1, t0, t1 = struct.unpack_from("<BIhhhh", p, at)
    at += 13
    out = [(flags, cap, r0, r1, t0, t1)]
    for _ in range(n - 1):
        flags = p[at]
        at += 1
        vals = []
        for _ in range(5):
            u = shift = 0
            while True:
                b = p[at]
                at += 1
                u |= (b & 0x7F) << shift
                shift += 7
                if not b & 0x80:
                    break
            vals.append(unzigzag(u))
        prev = out[-1]
        out.append((flags,) + tuple(prev[k + 1] + vals[k] for k in range(5)))
    assert at == len(p)
    return dict(session=session, seq=seq, boot=boot, uptime_ms=up, utc_ms=utc, period_ms=period, n=n), out


def build(tmp_path):
    if shutil.which("g++") is None:
        pytest.skip("g++ not installed")
    exe = str(tmp_path / "test_rawcapture")
    # -std=c++11 for the library: the ESP32 toolchain's language level
    subprocess.run(["g++", "-std=c++11", "-O1", "-Wall", "-Wextra", "-Werror", f"-I{LIB}", TEST_CPP,
                    os.path.join(LIB, "rawcapture.cpp"), "-o", exe], check=True)
    return exe


def test_rawcapture(tmp_path):
    exe = build(tmp_path)
    out = tmp_path / "sample.bin"
    res = subprocess.run([exe, str(out)], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    assert res.stdout.strip().endswith("0 failures")

    recs = list(records(out.read_bytes()))
    assert [r[0] for r in recs] == [ord("S"), ord("B"), ord("B"), ord("B")] and all(r[1] == 1 for r in recs)
    assert b'"session":"0badcafe"' in recs[0][2]
    blocks = [decode_block(p) for _, _, p in recs[1:]]
    assert [(h["seq"], h["n"], h["uptime_ms"], h["session"]) for h, _ in blocks] == [
        (0, 60, 5000, 0x0BADCAFE), (1, 60, 65000, 0x0BADCAFE), (2, 25, 125000, 0x0BADCAFE)]
    samples = [s for _, b in blocks for s in b]
    # same generator as writeSample() in the C++ test; invalid values repeat the previous stored one
    prev = None
    for i, (flags, cap, r0, r1, t0, t1) in enumerate(samples):
        cap_ok, t1_ok = i % 13 != 5, i % 17 != 3
        assert bool(flags & 0x01) == cap_ok and bool(flags & 0x20) == t1_ok and bool(flags & 0x40) == (i % 7 == 0)
        want_cap = 12000000 + i * 3 - (i % 5) * 7
        if cap_ok:
            assert cap == want_cap
        elif i % 60:            # not a keyframe: previous stored value
            assert cap == prev[1]
        assert (r0, r1, t0) == (-1200 + i % 11, 3400 - i, 5376 + i % 3)
        if t1_ok:
            assert t1 == 1280 - i
        prev = (flags, cap, r0, r1, t0, t1)
    # the C++ CSV export agrees with this decoder
    rows = list(csv.DictReader(open(str(out) + ".csv")))
    assert len(rows) == len(samples) == 145
    assert rows[5]["cap_code"] == "" and rows[6]["cap_code"] == str(samples[6][1]) and rows[60]["uptime_ms"] == "65000"
    assert rows[0]["utc_ms"] == rows[0]["time_utc"] == "" and rows[61]["utc_ms"] == str(1765800000000 + 60000 + 1000)
    assert rows[61]["time_utc"] == "2025-12-15T12:01:01.000Z" and rows[0]["t0_c"] == "21" and rows[1]["t0_c"] == "21.0039"


@pytest.mark.skipif(not os.path.exists(GOLDEN_BIN) or not os.path.exists(GOLDEN_CSV),
                    reason="golden files of lab/rawcapture.py not there yet")
def test_golden_file_decodes_like_the_python_reference(tmp_path):
    exe = build(tmp_path)
    out = tmp_path / "golden.csv"
    res = subprocess.run([exe, str(tmp_path / "sample.bin"), GOLDEN_BIN, str(out)], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    assert out.read_text() == open(GOLDEN_CSV).read()
