// Host-check credentials. Found before ../include/secrets.h (-Istubs comes first), so the harness
// never depends on a developer's private secrets file and also runs in CI, where none exists.
#pragma once
#define UI_USER   "service"
#define UI_PASS   "host-test-pass"
#define AP_PASS   "icesense-setup"
#define WIFI_SSID ""
#define WIFI_PASS ""
#ifndef MQTT_ENABLED          // run.sh builds once with -DMQTT_ENABLED=1 and once with 0
#define MQTT_ENABLED 1
#endif
#define MQTT_HOST    "127.0.0.1"
#define MQTT_PORT    1883
#define MQTT_USER    ""
#define MQTT_PASS    ""
