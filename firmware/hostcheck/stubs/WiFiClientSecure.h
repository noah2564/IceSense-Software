// Host stand-in for WiFiClientSecure: records how the firmware set up TLS (g_http.tls*), no real TLS.
#pragma once
#include "HTTPClient.h"
struct WiFiClientSecure : WiFiClient {
  void setInsecure() { g_http.tlsInsecure = true; g_http.tlsBundle = nullptr; }
  void setCACertBundle(const uint8_t* b) { g_http.tlsBundle = b; g_http.tlsInsecure = false; }
  void setCACert(const char*) {}
  void setHandshakeTimeout(unsigned long s) { g_http.tlsHandshakeS = s; }
  int setTimeout(uint32_t s) { g_http.tlsTimeoutS = s; return 0; }
};
