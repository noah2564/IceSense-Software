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
for MQ in 1 0; do
  g++ -std=c++17 -O1 -Wall -Wextra -Wno-unused-parameter \
    -DARDUINOJSON_USE_LONG_LONG=1 -DARDUINOJSON_ENABLE_ARDUINO_STRING=1 -DCONFIG_IDF_TARGET_ESP32S3=1 -DMQTT_ENABLED=$MQ -DSERVER_UPLOAD_ENABLED=$MQ \
    -Istubs -I.deps/ArduinoJson-$AJ/src -I../src -I../include -I../lib/icedetect \
    -I../lib/lm75a -I../lib/mcp3426 -I../lib/fdc2214 -I../lib/heater -I../lib/datalog -I../lib/lfsguard -I../lib/console -I../lib/statusled -I../lib/serverlink \
    harness.cpp ../lib/icedetect/icedetect.cpp ../lib/lm75a/lm75a.cpp \
    ../lib/mcp3426/mcp3426.cpp ../lib/fdc2214/fdc2214.cpp ../lib/datalog/datalog.cpp ../lib/statusled/statusled.cpp ../lib/serverlink/serverlink.cpp -o .harness$MQ
done
./.harness0 > /dev/null 2> err0.log      # same firmware with MQTT and the server upload compiled out must also build and run
./.harness1 > out.tsv 2> err.log         # last: its http.tsv, upload.jsonl and relay.txt are the ones checked
python3 check_out.py
