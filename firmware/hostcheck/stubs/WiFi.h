#pragma once
#include <functional>
#include <string>
#include "Arduino.h"
#include "IPAddress.h"
typedef int wl_status_t;
#define WL_NO_SSID_AVAIL 1
#define WL_CONNECT_FAILED 4
#define WL_DISCONNECTED 6
#define WIFI_STA 1
#define WIFI_AP_STA 3
#define WIFI_AUTH_OPEN 0
#define WIFI_SCAN_RUNNING (-1)
#define WIFI_SCAN_FAILED (-2)
struct WiFiClient {             // HTTPClient stub marks the connection open/closed (keep-alive check)
  bool open = false;
  virtual ~WiFiClient() {}
  virtual void stop() { open = false; }
};
enum arduino_event_id_t { ARDUINO_EVENT_WIFI_STA_DISCONNECTED = 5, ARDUINO_EVENT_MAX };
struct arduino_event_info_t { struct { uint8_t reason; } wifi_sta_disconnected; };
typedef arduino_event_id_t WiFiEvent_t;
typedef arduino_event_info_t WiFiEventInfo_t;
// Records what the firmware asked for (station credentials, hostname, scans) so the harness can check it.
struct WiFiStub {
  wl_status_t st = WL_CONNECTED;
  std::string staSsid, staPass, hostname;
  int begins = 0, disconnects = 0, scanState = WIFI_SCAN_FAILED;
  wl_status_t status() { return st; }
  IPAddress localIP() { return IPAddress(192, 168, 1, 50); }
  IPAddress softAPIP() { return IPAddress(192, 168, 4, 1); }
  int RSSI() { return -61; }
  int apClients = 0;
  uint8_t softAPgetStationNum() { return (uint8_t)apClients; }
  uint8_t channel() { return 6; }
  String SSID() { return String(staSsid); }
  void mode(int) {}
  void persistent(bool) {}
  bool setHostname(const char* h) { hostname = h; return true; }
  void setAutoReconnect(bool) {}
  void begin(const char* s, const char* p) { staSsid = s; staPass = p ? p : ""; begins++; }
  void softAP(const char*, const char*) {}
  bool disconnect(bool = false) { disconnects++; return true; }
  // scan: an async scan "finishes" on the second poll with three networks (one SSID twice, one open)
  int16_t scanNetworks(bool = false, bool = false) { scanState = WIFI_SCAN_RUNNING; return WIFI_SCAN_RUNNING; }
  int16_t scanComplete() { int r = scanState; if (scanState == WIFI_SCAN_RUNNING) scanState = 3; return (int16_t)r; }
  String SSID(uint8_t i) { static const char* n[] = {"FactoryNet", "Guest \"x\"", "FactoryNet"}; return String(n[i]); }
  int32_t RSSI(uint8_t i) { return -48 - 10 * i; }
  int encryptionType(uint8_t i) { return i == 1 ? WIFI_AUTH_OPEN : 3; }
  std::function<void(WiFiEvent_t, WiFiEventInfo_t)> onDisconnect;
  int onEvent(std::function<void(WiFiEvent_t, WiFiEventInfo_t)> f, WiFiEvent_t = ARDUINO_EVENT_MAX) { onDisconnect = f; return 1; }
  void scanDelete() { scanState = WIFI_SCAN_FAILED; }
};
extern WiFiStub WiFi;
