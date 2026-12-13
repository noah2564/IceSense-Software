"""Unit test of the status LED logic (firmware/lib/statusled): patterns, health-code turns, modes."""
import os
import shutil
import subprocess

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(ROOT, "firmware", "lib", "statusled")
TEST_CPP = os.path.join(ROOT, "tests", "cpp", "statusled_test.cpp")


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ not installed")
def test_status_led_patterns_and_modes(tmp_path):
    exe = str(tmp_path / "statusled_test")
    subprocess.run(["g++", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror", f"-I{LIB}", TEST_CPP,
                    os.path.join(LIB, "statusled.cpp"), "-o", exe], check=True)
    res = subprocess.run([exe], capture_output=True, text=True)
    assert res.returncode == 0, res.stdout + res.stderr
    assert res.stdout.strip().endswith("0 failures")
