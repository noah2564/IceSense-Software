#pragma once
#include <cstdarg>
#include <cstdio>
typedef int (*vprintf_like_t)(const char*, va_list);
inline int stub_uart_vprintf(const char* f, va_list a) { return vfprintf(stderr, f, a); }   // stdout carries MQTT
inline vprintf_like_t& g_esp_log_vprintf() { static vprintf_like_t f = stub_uart_vprintf; return f; }
inline vprintf_like_t esp_log_set_vprintf(vprintf_like_t f) { vprintf_like_t o = g_esp_log_vprintf(); g_esp_log_vprintf() = f; return o; }
// Host helper: what an ESP_LOGx line from an ESP-IDF component does.
inline void stub_esp_log(const char* fmt, ...) { va_list a; va_start(a, fmt); g_esp_log_vprintf()(fmt, a); va_end(a); }
