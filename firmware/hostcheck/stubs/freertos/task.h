#pragma once
#include "FreeRTOS.h"
inline TickType_t xTaskGetTickCount() { return 0; }
inline void vTaskDelayUntil(TickType_t*, TickType_t) {}
inline int xTaskCreatePinnedToCore(void (*)(void*), const char*, int, void*, int, void*, int) { return 1; }
#define pdPASS 1
inline void vTaskDelay(TickType_t) {}
inline unsigned uxTaskGetStackHighWaterMark(void*) { return 4321; }   // bytes on ESP-IDF
