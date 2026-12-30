// The same checksum in three ways: with the CRC32 instructions of ARM where the
// build has them, else through 8 tables, 8 bytes at a time, and on bare metal
// through a single table.

#include "aster/core/crc32.h"

#include <array>
#include <cstring>

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#define ASTER_CRC32_ARM 1
#include <arm_acle.h>
#endif

namespace aster {
namespace {

#if !defined(ASTER_CRC32_ARM)
#if defined(ASTER_BAREMETAL)
constexpr size_t kSlices = 1;  // 1 KiB of tables instead of 8
#else
constexpr size_t kSlices = 8;
#endif

using Tables = std::array<std::array<uint32_t, 256>, kSlices>;

// t[0][i] is the CRC step for byte i, t[s][i] that for byte i with s zero bytes
// behind it.
constexpr Tables MakeTables() {
  Tables t{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    t[0][i] = c;
  }
  for (size_t s = 1; s < kSlices; ++s) {
    for (uint32_t i = 0; i < 256; ++i) {
      t[s][i] = t[0][t[s - 1][i] & 0xFF] ^ (t[s - 1][i] >> 8);
    }
  }
  return t;
}

constexpr Tables kTables = MakeTables();
#endif  // !ASTER_CRC32_ARM

}  // namespace

uint32_t Crc32Extend(uint32_t crc, const void* data, size_t size) {
  uint32_t c = ~crc;
  const auto* p = static_cast<const unsigned char*>(data);
#if defined(ASTER_CRC32_ARM)
  for (; size >= 8; p += 8, size -= 8) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    c = __crc32d(c, v);
  }
  for (; size > 0; ++p, --size) c = __crc32b(c, *p);
#else
  if constexpr (kSlices == 8) {
    for (; size >= 8; p += 8, size -= 8) {
      // The checksum so far goes into the first 4 bytes. Then every byte is
      // looked up in the table for the number of bytes behind it.
      const uint32_t lo =
          c ^ (static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 |
               static_cast<uint32_t>(p[2]) << 16 |
               static_cast<uint32_t>(p[3]) << 24);
      c = kTables[kSlices - 1][lo & 0xFF] ^
          kTables[kSlices - 2][(lo >> 8) & 0xFF] ^
          kTables[kSlices - 3][(lo >> 16) & 0xFF] ^
          kTables[kSlices - 4][lo >> 24] ^ kTables[kSlices - 5][p[4]] ^
          kTables[kSlices - 6][p[5]] ^ kTables[kSlices - 7][p[6]] ^
          kTables[kSlices - 8][p[7]];
    }
  }
  for (; size > 0; ++p, --size) c = kTables[0][(c ^ *p) & 0xFF] ^ (c >> 8);
#endif
  return ~c;
}

uint32_t Crc32(const void* data, size_t size) {
  return Crc32Extend(0, data, size);
}

}  // namespace aster
