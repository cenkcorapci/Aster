#pragma once

#include <cstddef>
#include <cstdint>

namespace aster {

// CRC-32 (IEEE 802.3, reflected 0xEDB88320), the checksum of WAL records,
// SSTables and `.hnsw` files.
uint32_t Crc32(const void* data, size_t size);

// Checksum of a buffer that arrives in pieces: start from 0 and feed the
// previous result back in. Crc32(ab) == Crc32Extend(Crc32(a), b).
uint32_t Crc32Extend(uint32_t crc, const void* data, size_t size);

}  // namespace aster
