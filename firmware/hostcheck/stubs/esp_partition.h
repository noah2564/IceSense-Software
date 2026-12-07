#pragma once
// Host stand-in for esp_partition: no raw partitions on the PC (the LittleFS guard is unit-tested
// separately on raw images, tests/test_lfsguard.py).
#include <cstddef>
#include <cstdint>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_ANY 0xff
struct esp_partition_t { uint32_t address, size; };
inline const esp_partition_t* esp_partition_find_first(int, int, const char*) { return nullptr; }
inline esp_err_t esp_partition_read(const esp_partition_t*, size_t, void*, size_t) { return -1; }
inline esp_err_t esp_partition_erase_range(const esp_partition_t*, size_t, size_t) { return -1; }
