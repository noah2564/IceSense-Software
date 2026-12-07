#pragma once
#include <cstdint>
#include <string>
#include "IPAddress.h"

struct DNSServer {
  bool started = false;
  uint16_t port = 0;
  std::string domain;
  IPAddress address{0, 0, 0, 0};
  uint32_t processCalls = 0;

  bool start(uint16_t p, const char* d, IPAddress ip) {
    port = p;
    domain = d;
    address = ip;
    started = true;
    return true;
  }
  void processNextRequest() { if (started) processCalls++; }
};
