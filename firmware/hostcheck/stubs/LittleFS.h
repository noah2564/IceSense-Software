#pragma once
#include "FS.h"
// Host LittleFS: the in-memory fs::FS with the LittleFS-specific begin().
struct LittleFSStub : public fs::FS {
  bool begin(bool = false) { return true; }
};
extern LittleFSStub LittleFS;
