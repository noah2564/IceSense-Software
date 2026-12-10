"""On-device data log (firmware/lib/datalog) against the in-memory filesystem stub."""
import os
import shutil
import subprocess

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIRMWARE = os.path.join(ROOT, "firmware")

TEST = r'''
#include <cstdio>
#include <string>
#include "FS.h"
#include "datalog.h"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static fs::FS fsys;
static size_t freeBytes() { return fsys.totalBytes() - fsys.usedBytes(); }
static std::string line(int i) { char b[32]; snprintf(b, sizeof b, "rec,%06d\n", i); return b; }
static std::string dump(DataLog& log) { std::string s; log.stream([&](const char* b, size_t n) { s.append(b, n); }); return s; }
static size_t countLines(const std::string& s) { size_t n = 0; for (char c : s) n += c == '\n'; return n; }

int main() {
  // retention 1 h at 2 s = 1800 records, segments of 1800/8 = 225 lines
  DataLog log(fsys, "/log", 1000, freeBytes);
  CHECK(log.begin({true, 2, 1}));
  CHECK(log.maxRecords() == 1800);
  for (int i = 0; i < 1000; i++) CHECK(log.append(line(i).c_str()));
  CHECK(log.records() == 1000);
  CHECK(log.segments() == 5);                                  // 4 closed x 225 + 100 open
  CHECK(fsys.exists("/log/00000001-0225.csv"));
  CHECK(fsys.exists("/log/00000005.csv"));
  std::string all = dump(log);
  CHECK(countLines(all) == 1000 && all.rfind(line(0), 0) == 0 && all.find(line(999)) == all.size() - line(999).size());

  // retention: never fewer than 1800 records, at most one segment more
  for (int i = 1000; i < 5000; i++) log.append(line(i).c_str());
  CHECK(log.records() >= 1800 && log.records() < 1800 + 225);
  all = dump(log);
  CHECK(all.find(line(4999)) != std::string::npos && all.find(line(0)) == std::string::npos);
  CHECK(countLines(all) == log.records());

  // reboot: a new DataLog on the same flash finds everything again
  const uint32_t before = log.records();
  DataLog again(fsys, "/log", 1000, freeBytes);
  CHECK(again.begin({true, 2, 1}));
  CHECK(again.records() == before && again.bytes() == log.bytes() && again.segments() == log.segments());
  CHECK(dump(again) == all);

  // power loss in the middle of a line: begin() terminates it, the next record starts on its own line
  std::string openSeg;
  for (auto& kv : fsys.files) if (kv.first.find('-') == std::string::npos) openSeg = kv.first;
  fsys.files[openSeg] += "rec,cut";
  DataLog repaired(fsys, "/log", 1000, freeBytes);
  CHECK(repaired.begin({true, 2, 1}));
  CHECK(repaired.append("after\n"));
  CHECK(dump(repaired).find("rec,cut\nafter\n") != std::string::npos);

  // shorter retention applies immediately
  repaired.setConfig({true, 60, 1});                            // 60 records
  CHECK(repaired.records() >= 60 && repaired.records() <= 60 + 225 + 2);

  // flash nearly full: oldest segments go first so free space stays above the reserve
  fs::FS small;
  small.capacity = 20000;
  DataLog tight(small, "/log", 4000, [&] { return small.totalBytes() - small.usedBytes(); });
  CHECK(tight.begin({true, 2, 8760}));                         // retention far beyond the space
  small.mkdir("/web");
  for (int i = 0; i < 3000; i++) tight.append(line(i).c_str());
  CHECK(small.totalBytes() - small.usedBytes() >= 4000 - 600);  // within one segment of the reserve
  CHECK(dump(tight).find(line(2999)) != std::string::npos);
  CHECK(tight.writeErrors() == 0);
  CHECK(tight.capacityRecords() >= tight.records());

  // write failure is counted, nothing is lost silently
  small.failWrites = true;
  CHECK(!tight.append("x\n"));
  CHECK(tight.writeErrors() == 1);
  small.failWrites = false;

  // short write (flash full mid-line): trim() frees an older segment, the next record in the same
  // session must still be a line of its own, and the counters must match the flash content
  fs::FS sw;
  DataLog shortLog(sw, "/log", 1000, [&] { return sw.totalBytes() - sw.usedBytes(); });
  CHECK(shortLog.begin({true, 2, 1}));
  for (int i = 0; i < 500; i++) shortLog.append(line(i).c_str());   // 3 segments
  CHECK(shortLog.segments() == 3);
  sw.capacity = sw.usedBytes() + 3;                             // only "rec" of the next line fits
  CHECK(!shortLog.append(line(500).c_str()));
  CHECK(shortLog.writeErrors() == 1);
  CHECK(shortLog.segments() < 3);                               // trim() dropped an older one
  CHECK(shortLog.append(line(501).c_str()));
  std::string got = dump(shortLog);
  CHECK(got.find("rec\n" + line(501)) != std::string::npos);
  CHECK(got.size() >= line(501).size() && got.compare(got.size() - line(501).size(), std::string::npos, line(501)) == 0);
  CHECK(countLines(got) == shortLog.records() && got.size() == shortLog.bytes());
  DataLog shortAgain(sw, "/log", 1000, [&] { return sw.totalBytes() - sw.usedBytes(); });
  CHECK(shortAgain.begin({true, 2, 1}));
  CHECK(shortAgain.records() == shortLog.records() && shortAgain.bytes() == shortLog.bytes() && dump(shortAgain) == got);

  // periodic timing
  DataLog t(fsys, "/t", 0, freeBytes);
  CHECK(t.begin({true, 10, 1}));
  CHECK(t.periodicDue(0));
  t.markPeriodic(1000);
  CHECK(!t.periodicDue(10999) && t.periodicDue(11000));
  t.setConfig({false, 10, 1});
  CHECK(!t.periodicDue(50000));

  // validation and clear
  CHECK(DataLog::validConfig({true, 2, 1}) && !DataLog::validConfig({true, 1, 1}) && !DataLog::validConfig({true, 60, 0}));
  log.clear();
  CHECK(log.records() == 0 && log.segments() == 0 && dump(log).empty());
  CHECK(log.append(line(1).c_str()) && log.records() == 1);

  printf("%d failures\n", fails);
  return fails ? 1 : 0;
}
'''


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ not installed")
def test_datalog(tmp_path):
    src = tmp_path / "datalog_test.cpp"
    src.write_text(TEST, encoding="utf-8")
    exe = str(tmp_path / "datalog_test")
    subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra",
                    "-I" + os.path.join(FIRMWARE, "hostcheck", "stubs"),
                    "-I" + os.path.join(FIRMWARE, "lib", "datalog"),
                    str(src), os.path.join(FIRMWARE, "lib", "datalog", "datalog.cpp"), "-o", exe], check=True)
    res = subprocess.run([exe], capture_output=True, text=True)
    assert res.returncode == 0 and "0 failures" in res.stdout, res.stdout + res.stderr
