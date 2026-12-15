"""Unit test of the auto-ranging resistance logic (firmware/lib/resrange): divider, range choice, hysteresis."""
import os
import shutil
import subprocess

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "firmware", "lib", "resrange")
TEST_CPP = os.path.join(ROOT, "tests", "cpp", "resrange_test.cpp")


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ not installed")
@pytest.mark.parametrize("std", ["c++11", "c++17"])   # c++11: what the ESP32 toolchain accepts
def test_resrange(tmp_path, std):
    exe = str(tmp_path / "resrange_test")
    subprocess.run(["g++", f"-std={std}", "-O1", "-Wall", "-Wextra", "-Werror", f"-I{LIB}", TEST_CPP, "-o", exe],
                   check=True)
    res = subprocess.run([exe], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    assert res.stdout.strip().endswith("0 failures")
