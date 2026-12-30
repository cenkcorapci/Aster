#pragma once

// Whether sealed data is read from mapped files or copied to the heap. An
// option of aster::Db; the SSTable reader and the loading of index files follow
// it. See docs/vector-encoding.md, "Residency", and docs/ram-efficiency.md.

#include <cstddef>
#include <cstdint>

namespace aster {

// Placement of sealed immutable data. Independent of its encoding.
enum class Residency : uint8_t {
  kPinned = 0,  // materialised on the heap; never reclaimed
  kCached = 1,  // mmap, read into the page cache when opened
  kCold = 2,    // mmap / demand-paged (lowest steady-state RAM)
};

// Only `vectors` and `graph_base` have an effect. The upper layers of a graph
// are on the heap whatever is chosen here.
struct StoragePolicy {
  // Vector blocks. kPinned copies ids, metadata and columns as well.
  Residency vectors = Residency::kCold;
  // Layer 0 of graphs, and IVF files. kCached is the same as kCold here.
  Residency graph_base = Residency::kCold;
  Residency graph_upper = Residency::kPinned;
  Residency approx_codes = Residency::kCached;
  // Not used.
  size_t cache_budget_bytes = 256ull << 20;
};

inline constexpr const char* ToString(Residency r) {
  switch (r) {
    case Residency::kPinned:
      return "pinned";
    case Residency::kCached:
      return "cached";
    case Residency::kCold:
      return "cold";
  }
  return "cold";
}

}  // namespace aster
