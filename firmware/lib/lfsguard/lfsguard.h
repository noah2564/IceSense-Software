// Guard against a LittleFS image that is bigger than its partition (left behind when the partition table
// shrinks a partition). esp_littlefs can grow a filesystem but asserts when it would have to shrink one
// (lfs_fs_grow_: block_count >= lfs->block_count), which reboots the device in a loop.
// Pure functions on the raw metadata blocks 0 and 1, so they can be tested on the PC.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lfsguard {

struct Superblock { bool found; uint32_t rev, version, blockSize, blockCount; };

// Walks the metadata tags of one LittleFS metadata block (littlefs v2 on-disk format: revision count,
// then big-endian tags XORed with the previous tag) and returns the last superblock struct
// (LFS_TYPE_INLINESTRUCT 0x201, id 0) of the "littlefs" superblock entry.
inline Superblock parseBlock(const uint8_t* blk, size_t n) {
  Superblock sb{false, 0, 0, 0, 0};
  if (n < 32) return sb;
  memcpy(&sb.rev, blk, 4);                                   // little-endian, like the ESP32
  bool magic = false;
  uint32_t ptag = 0xffffffffu;
  size_t off = 4;
  while (off + 4 <= n) {
    uint32_t be = (uint32_t)blk[off] << 24 | (uint32_t)blk[off + 1] << 16 | (uint32_t)blk[off + 2] << 8 | blk[off + 3];
    uint32_t tag = be ^ ptag;
    if (tag & 0x80000000u) break;                            // erased flash or end of the valid commits
    const uint32_t type = (tag >> 20) & 0x7ff, id = (tag >> 10) & 0x3ff, size = tag & 0x3ff;
    const size_t dsize = size == 0x3ff ? 0 : size;
    if (off + 4 + dsize > n) break;
    const uint8_t* data = blk + off + 4;
    if (type == 0x0ff && id == 0 && dsize == 8 && !memcmp(data, "littlefs", 8)) magic = true;
    if (type == 0x201 && id == 0 && dsize >= 12 && magic) {
      memcpy(&sb.version, data, 4); memcpy(&sb.blockSize, data + 4, 4); memcpy(&sb.blockCount, data + 8, 4);
      sb.found = (sb.version >> 16) == 2;                    // littlefs v2.x only
    }
    ptag = tag;
    if ((type & 0x780) == 0x500) ptag ^= ((tag >> 20) & 1u) << 31;   // commit CRC (not FCRC 0x5ff): valid bit flips
    off += 4 + dsize;
  }
  return sb;
}

// Block count of the filesystem on a partition, from whichever of the two metadata blocks is newer;
// 0 when there is no recognisable LittleFS superblock.
inline uint32_t blockCount(const uint8_t* b0, const uint8_t* b1, size_t blockSize) {
  Superblock a = parseBlock(b0, blockSize), b = parseBlock(b1, blockSize);
  if (a.found && b.found) return (int32_t)(a.rev - b.rev) >= 0 ? a.blockCount : b.blockCount;
  return a.found ? a.blockCount : b.found ? b.blockCount : 0;
}

}  // namespace lfsguard
