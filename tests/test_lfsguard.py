"""LittleFS guard (firmware/lib/lfsguard): spots a filesystem bigger than its partition before mounting.

esp_littlefs asserts (endless reboots) when a partition table change shrinks a partition under an existing
filesystem; the firmware then erases the superblock so the partition is formatted instead.
"""
import os
import shutil
import subprocess

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GUARD = os.path.join(ROOT, "firmware", "lib", "lfsguard")
MKLITTLEFS = os.path.expanduser("~/.platformio/packages/tool-mklittlefs/mklittlefs")

# Metadata blocks 0 and 1 read from a real board (old layout: one 0x4E0000 filesystem with the web pages).
# Block 0 holds several commits (rev 3), block 1 the original one (rev 2); the rest of each block is erased.
BOARD_B0 = bytes.fromhex(
    "03000000f00ffff76c6974746c6566730fe008056c6f67696e2e68746d6c2e677a203000051201000083040000176000"
    "0c3efa166b017000003efa166b36200c09696e6465782e68746d6c2e677a20300005140100007a1500001760000c3efa"
    "166b017000003efa166b0170040c40fa166b000000000170000040fa166b00000000162000100100020000100000e004"
    "000020000000ffffff7ffe0300007feffc1080000000b3abd29a0ff0005a4c8f"
)
BOARD_B1 = bytes.fromhex(
    "02000000f00ffff76c6974746c6566732fe000100000020000100000e004000020000000ffffff7ffe030000700ffc08"
)

MAIN = r'''
#include <cstdio>
#include <vector>
#include "lfsguard.h"
int main(int argc, char** argv) {
  FILE* f = fopen(argv[1], "rb");
  std::vector<uint8_t> b(8192, 0xff);
  size_t n = fread(b.data(), 1, b.size(), f);
  (void)n;
  printf("%u\n", lfsguard::blockCount(b.data(), b.data() + 4096, 4096));
}
'''


@pytest.fixture(scope="module")
def guard(tmp_path_factory):
    if shutil.which("g++") is None:
        pytest.skip("g++ not installed")
    d = tmp_path_factory.mktemp("lfsguard")
    (d / "main.cpp").write_text(MAIN, encoding="utf-8")
    exe = str(d / "guard")
    subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-I" + GUARD, str(d / "main.cpp"), "-o", exe], check=True)

    def count(image: bytes) -> int:
        img = d / "img.bin"
        img.write_bytes(image)
        return int(subprocess.run([exe, str(img)], capture_output=True, text=True, check=True).stdout)
    return count


def pad(b: bytes) -> bytes:
    return b + b"\xff" * (4096 - len(b))


def test_board_image_from_old_layout_is_too_big(guard):
    assert guard(pad(BOARD_B0) + pad(BOARD_B1)) == 1248 > 0x4A0000 // 4096   # new "logfs" holds 1184 blocks
    assert guard(pad(BOARD_B0) + pad(b"")) == 1248                            # one valid copy is enough
    assert guard(pad(b"") + pad(BOARD_B1)) == 1248


def test_no_filesystem_reads_as_zero(guard):
    assert guard(b"\xff" * 8192) == 0                                       # erased flash
    assert guard(bytes(range(256)) * 32) == 0                                 # random data
    broken = bytearray(BOARD_B1)
    broken[8:16] = b"notlfs!!"                                                # no "littlefs" magic
    assert guard(pad(b"") + pad(bytes(broken))) == 0


@pytest.mark.skipif(not os.path.exists(MKLITTLEFS), reason="PlatformIO mklittlefs not installed")
@pytest.mark.parametrize("size", [0x40000, 0x4A0000, 0x4E0000])
def test_mklittlefs_images(guard, tmp_path, size):
    (tmp_path / "data").mkdir()
    (tmp_path / "data" / "index.html.gz").write_bytes(b"x" * 3000)
    img = tmp_path / "fs.bin"
    subprocess.run([MKLITTLEFS, "-c", str(tmp_path / "data"), "-b", "4096", "-p", "256", "-s", str(size), str(img)],
                   check=True, capture_output=True)
    assert guard(img.read_bytes()[:8192]) == size // 4096
