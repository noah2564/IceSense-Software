#pragma once
// Host: records what the firmware asks of the ESP-IDF task watchdog. No real tasks and no resets here: the harness
// checks the timeout, that loop() is watched and the longest gap between its check-ins.
#include <cstdint>
typedef int esp_err_t;
#define ESP_OK 0
extern uint32_t g_millis;
struct WdtStub { uint32_t timeoutS = 0; bool panic = false; int added = 0; uint32_t lastReset = 0, maxGap = 0, resets = 0; };
inline WdtStub g_wdt;
inline esp_err_t esp_task_wdt_init(uint32_t timeout_s, bool panic) { g_wdt.timeoutS = timeout_s; g_wdt.panic = panic; return ESP_OK; }
inline esp_err_t esp_task_wdt_add(void*) { g_wdt.added++; g_wdt.lastReset = g_millis; return ESP_OK; }
inline esp_err_t esp_task_wdt_reset() {
  if (!g_wdt.added) return -1;                  // ESP_ERR_NOT_FOUND: the calling task is not watched
  if (g_millis - g_wdt.lastReset > g_wdt.maxGap) g_wdt.maxGap = g_millis - g_wdt.lastReset;
  g_wdt.lastReset = g_millis; g_wdt.resets++;
  return ESP_OK;
}
