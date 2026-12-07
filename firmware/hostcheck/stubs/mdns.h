#pragma once
// Host stand-in for ESP-IDF mdns.h: records delegate hostnames (name -> IPv4, network byte order).
#include <cstdint>
#include <map>
#include <string>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_IPADDR_TYPE_V4 0U
typedef struct { uint32_t addr; } esp_ip4_addr_t;
typedef struct { union { esp_ip4_addr_t ip4; } u_addr; uint8_t type; } esp_ip_addr_t;
typedef struct mdns_ip_addr_s { esp_ip_addr_t addr; struct mdns_ip_addr_s* next; } mdns_ip_addr_t;
inline std::map<std::string, uint32_t>& g_mdns_delegates() { static std::map<std::string, uint32_t> m; return m; }
inline esp_err_t mdns_delegate_hostname_add(const char* h, const mdns_ip_addr_t* a) {
  if (g_mdns_delegates().count(h)) return -1;          // like ESP-IDF: remove first
  g_mdns_delegates()[h] = a->addr.u_addr.ip4.addr;
  return ESP_OK;
}
inline esp_err_t mdns_delegate_hostname_remove(const char* h) { return g_mdns_delegates().erase(h) ? ESP_OK : -1; }
