#pragma once

#include <cstdint>
#include <string_view>

namespace aster {

// 64-bit hash used for ring placement and bloom filters.
// FNV-1a with a finalizer. Bloom filters on disk, the placement of rows
// in virtual nodes and digests that cluster nodes compare depend on it, so its
// results must never change.
uint64_t Hash64(std::string_view data, uint64_t seed = 0);

}  // namespace aster
