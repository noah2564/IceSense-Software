#pragma once
#include <cstdio>
typedef void (*rom_putc_t)(char);
inline rom_putc_t& g_rom_putc2() { static rom_putc_t f = nullptr; return f; }
inline void esp_rom_install_channel_putc(int channel, rom_putc_t f) { if (channel == 2) g_rom_putc2() = f; }
// Host helper: what ets_printf (Arduino log_e/log_w) does: UART + channel 2.
inline void stub_ets_print(const char* s) { fputs(s, stderr); if (g_rom_putc2()) for (; *s; s++) g_rom_putc2()(*s); }
