#!/usr/bin/env bash
# Compiles the REAL firmware/src/main.cpp on your PC against fake hardware (no ESP32, no PlatformIO),
# replays one synthetic frost/defrost cycle, issues HTTP requests and MQTT commands, then checks the
# outcome and validates every MQTT message against the JSON schema.
# Needs: g++ (C++17), git, python3 with `pip install jsonschema`. Uses stubs/secrets.h, not include/secrets.h.
set -euo pipefail
cd "$(dirname "$0")"
AJ=v7.4.3   # same ArduinoJson as the device (lib_deps in platformio.ini): string storage differs between versions
[ -d .deps/ArduinoJson-$AJ ] || git clone -q --depth 1 --branch $AJ https://github.com/bblanchon/ArduinoJson.git .deps/ArduinoJson-$AJ
python3 trace.py
build() {   # build <output> <extra -D flags...>
  local out=$1; shift
  g++ -std=c++17 -O1 -Wall -Wextra -Wno-unused-parameter \
    -DARDUINOJSON_USE_LONG_LONG=1 -DARDUINOJSON_ENABLE_ARDUINO_STRING=1 -DCONFIG_IDF_TARGET_ESP32S3=1 \
    -DRES_SETTLE_MS=0 -DRES_TEST_MS=3000 "$@" \
    -Istubs -I.deps/ArduinoJson-$AJ/src -I../src -I../include -I../lib/icedetect \
    -I../lib/lm75a -I../lib/resrange -I../lib/fdc2214 -I../lib/heater -I../lib/datalog -I../lib/lfsguard -I../lib/console -I../lib/statusled -I../lib/serverlink -I../lib/rawcapture \
    harness.cpp ../lib/icedetect/icedetect.cpp ../lib/lm75a/lm75a.cpp \
    ../lib/fdc2214/fdc2214.cpp ../lib/datalog/datalog.cpp ../lib/statusled/statusled.cpp ../lib/serverlink/serverlink.cpp ../lib/rawcapture/rawcapture.cpp -o "$out"
}
pids=()
# .harness1 (checked by check_out.py) has heater pins so the thermostats, pins and on-time can be checked (config.h's
# 17/18, active-low, with fake powers); .harness0 builds with no heater and no relay fitted (-1) and checks that by itself.
# The frost/defrost scenario and check_out.py are timed in 2 s windows, so these two keep the former window.
build .harness1 -DMQTT_ENABLED=1 -DSERVER_UPLOAD_ENABLED=1 -DDEFAULT_WINDOW_S=2 -DPIN_HEATER_MAIN=17 -DPIN_HEATER_CAP=18 -DHEATER_FORCE_OFF=0 -DHEATER_MAIN_POWER_W=0.25 -DHEATER_CAP_POWER_W=0.5 & pids+=($!)
build .harness0 -DMQTT_ENABLED=0 -DSERVER_UPLOAD_ENABLED=0 -DDEFAULT_WINDOW_S=2 -DPIN_HEATER_MAIN=-1 -DPIN_HEATER_CAP=-1 & pids+=($!)
# data-server defaults (and the real 5 s default window, old NVS "winms" ignored) from secrets.h: upload on from boot, the page's saved settings win afterwards (short run)
build .harness2 -DMQTT_ENABLED=1 -DSERVER_UPLOAD_ENABLED=1 -DHC_SRV_DEFAULTS -DSERVER_UPLOAD_ON=1 \
  '-DSERVER_URL="https://data.example.com/icesense/"' '-DSERVER_TOKEN="AT-defaults0123456789abcdef"' & pids+=($!)
for p in "${pids[@]}"; do wait "$p"; done
# same firmware with MQTT and the server upload compiled out must also build and run; no heater / relay pins fitted
if ./.harness0 > /dev/null 2> err0.log; then echo "ok   MQTT and upload compiled out; no heater or relay fitted: no pin touched, output test 409, empty columns"
else tail -3 err0.log; echo "FAIL build without MQTT / upload / heater pins"; exit 1; fi
if ./.harness2 > /dev/null 2> err2.log; then echo "ok   data server settings from secrets.h: upload on from boot, page settings win, \"Use firmware defaults\" restores them"
  echo "ok   default window 5 s, old NVS winms (2 s) ignored"
  grep -q "define HEATER_FORCE_OFF          1" ../include/config.h && echo "ok   HEATER_FORCE_OFF (config.h): both heater pins held at the off level (HIGH), output test 'on' refused (409)"
else grep "^defaults" err2.log; echo "FAIL data server settings from secrets.h"; exit 1; fi
./.harness1 > out.tsv 2> err.log         # last: its http.tsv, upload.jsonl and relay.txt are the ones checked
python3 check_out.py
