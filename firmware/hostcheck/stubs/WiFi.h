#pragma once
#include "Arduino.h"
#include "IPAddress.h"
typedef int wl_status_t;
#define WL_NO_SSID_AVAIL 1
#define WL_CONNECT_FAILED 4
#define WIFI_STA 1
#define WIFI_AP_STA 3
struct WiFiClient {};
struct WiFiStub {
  wl_status_t status() { return WL_CONNECTED; }
  IPAddress localIP() { return IPAddress(192, 168, 1, 50); }
  int RSSI() { return -61; }
  void mode(int) {}
  void setAutoReconnect(bool) {}
  void begin(const char*, const char*) {}
  void softAP(const char*, const char*) {}
  void disconnect() {}
};
extern WiFiStub WiFi;
