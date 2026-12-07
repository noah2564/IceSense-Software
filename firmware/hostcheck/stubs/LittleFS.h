#pragma once
#include "FS.h"
// Host LittleFS: the in-memory fs::FS with the LittleFS-specific begin(). Each instance is its own
// partition, like on the device (web pages in LittleFS, data log in a second instance).
namespace fs {
struct LittleFSFS : public FS {
  bool begin(bool = false, const char* = "/littlefs", uint8_t = 10, const char* = "spiffs") { return true; }
};
}  // namespace fs
using LittleFSStub = fs::LittleFSFS;
extern LittleFSStub LittleFS;
