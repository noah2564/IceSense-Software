#pragma once
#include <string>
#include "mdns.h"
struct MDNSStub {
  std::string host; int services = 0;
  bool begin(const char* h) { host = h; return true; }
  void end() { host.clear(); services = 0; g_mdns_delegates().clear(); }
  bool addService(const char*, const char*, uint16_t) { services++; return true; }
};
extern MDNSStub MDNS;
