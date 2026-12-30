#pragma once

// For graphs in an object store: which bytes of an .hnsw file to keep local,
// and a search that fetches only lists of layer 0. aster/db/db_files.cc pins
// the ranges of segments in the storage modes that ask for it. docs/indexing.md
// section 10.3.1.

#include "aster/core/features.h"

#if ASTER_ENABLE_HNSW

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/hnsw_graph.h"

namespace aster {

// Byte-range layout of a serialized `.hnsw` (docs/hnsw-format.md) so S3
// backends can pin upper layers without retaining layer 0 in RAM.
// Offsets are absolute file offsets; end values are exclusive.
struct HnswGraphLayout {
  size_t degree_bytes = 4;  // size of a list length; 2 in version 1
  size_t file_size = 0;
  size_t node_table_begin = HnswGraph::kHeaderBytes;
  size_t node_table_end = HnswGraph::kHeaderBytes;
  size_t layer0_begin = HnswGraph::kHeaderBytes;
  size_t layer0_end = HnswGraph::kHeaderBytes;
  size_t upper_begin = HnswGraph::kHeaderBytes;  // layers ≥ 1 adjacency
  size_t upper_end = HnswGraph::kHeaderBytes;
  size_t footer_begin = 0;

  // File offset of each layer-0 neighbor list (a degree of `degree_bytes`,
  // then u32[degree]), indexed by node id. Empty when node_count == 0.
  std::vector<size_t> layer0_offsets;
};

// Contiguous [start, end) ranges that must stay local for upper-layer search.
// Two ranges when max_level > 0 (header+nodes, then upper adjacency); one
// when the graph is flat (header+nodes only — no upper adjacency).
struct HnswPinRange {
  size_t start = 0;
  size_t end = 0;  // exclusive
};

// Local pin of entry point + node table + layers ≥ 1. Layer 0 is omitted so
// cold S3 search does not keep (or re-fetch) the bulk adjacency each query.
// See docs/indexing.md §10.3.1.
class HnswUpperLayerPin {
 public:
  HnswUpperLayerPin() = default;

  // From a whole file, which is not needed afterwards. Checks all of it.
  static Result<HnswUpperLayerPin> FromSerialized(std::string_view bytes);
  // Where the parts of a file are. Checks sizes, but neither CRCs nor links.
  static Result<HnswGraphLayout> ComputeLayout(std::string_view bytes);

  const HnswParams& params() const { return upper_.params(); }
  const HnswGraphLayout& layout() const { return layout_; }
  uint64_t segment_id() const { return upper_.segment_id(); }
  uint32_t entry_point() const { return upper_.entry_point(); }
  uint16_t max_level() const { return upper_.max_level(); }
  uint32_t node_count() const { return upper_.node_count(); }

  uint8_t NodeLevel(uint32_t node) const { return upper_.NodeLevel(node); }
  uint32_t RowOrdinal(uint32_t node) const { return upper_.RowOrdinal(node); }

  // Layers ≥ 1 only. Layer 0 always returns an empty list (not pinned).
  NeighborList Neighbors(uint32_t node, uint16_t layer) const;

  // Byte ranges to pin in an object-store cache (non-evictable).
  std::vector<HnswPinRange> PinRanges() const;

  // Size of the pinned data: node table plus the neighbor lists of layers ≥ 1.
  // Offsets and unused list slots are not counted.
  size_t pinned_bytes() const;

  // True when layers ≥ 1 are held locally (always true for a successful pin
  // of a non-empty multi-layer graph; also true for flat graphs).
  bool upper_layers_local() const { return true; }

 private:
  HnswGraphLayout layout_;
  HnswGraph upper_;  // layer 0 released
};

// Fetch one node's layer-0 neighbor list from a serialized `.hnsw` view
// using layout.layer0_offsets (no full-graph reparse).
Result<std::vector<uint32_t>> HnswReadLayer0Neighbors(
    std::string_view file_bytes, const HnswGraphLayout& layout, uint32_t node);

using HnswLayer0NeighborFn =
    std::function<Result<std::vector<uint32_t>>(uint32_t node)>;

// HNSW search that walks layers ≥ 1 exclusively from `pin` (no layer-0 I/O
// during descent) and resolves layer-0 neighbors via `layer0`.
// Same return contract as HnswSearch (node_id, score), best first. Lists that
// `layer0` fails to read count as empty, and ids beyond the graph are ignored.
std::vector<std::pair<uint32_t, float>> HnswSearchPinned(
    Metric metric, const HnswUpperLayerPin& pin, HnswLayer0NeighborFn layer0,
    const std::vector<std::vector<float>>& vectors, VectorView query,
    uint32_t top_k, uint32_t ef_search,
    const std::vector<float>* precomputed_norms = nullptr);

// Documented cold-search wall-clock bound for the FakeS3 fixture
// (loopback, pin resident, LRU cleared). See docs/indexing.md §10.3.1.
// Allows for per-neighbor Range GET RTT on FakeS3 while still excluding
// pathological full-object re-fetch on every query.
inline constexpr int kHnswS3ColdSearchBoundMs = 100;

}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
