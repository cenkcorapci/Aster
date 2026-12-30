#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "aster/core/features.h"
#include "aster/core/row_mask.h"
#include "aster/core/types.h"
#include "aster/index/row_table.h"
#include "aster/vector/vector_encoding.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_graph.h"  // HnswParams, HnswGraph
#endif

namespace aster {

// Immutable per-segment vector index. Built once when a memtable is flushed
// or when segments are compacted, then never mutated (see docs/indexing.md,
// "Segmented HNSW"). Implementations must be safe for concurrent Search().
class VectorIndex {
 public:
  virtual ~VectorIndex() = default;

  virtual size_t size() const = 0;

  // Returns up to top_k hits with scores where higher is better.
  // ef_search trades recall for latency; exact implementations ignore it.
  virtual std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                        uint32_t ef_search) const = 0;

  // Same search and order, but names rows by ordinal so the caller can reach
  // the row without copying or looking up its id. Rows in `hidden` are not
  // returned and do not count towards top_k.
  virtual std::vector<RowHit> SearchRows(
      VectorView query, uint32_t top_k, uint32_t ef_search,
      const RowMask* hidden = nullptr) const = 0;

  // Best top_k of the rows that `admit` accepts, found by exploring the
  // `beam` closest rows of any kind. Nothing when fewer than `enough` of those
  // are accepted, as then others may be missing, and for indexes that cannot
  // do this.
  virtual std::optional<std::vector<RowHit>> SearchAdmitted(
      VectorView /*query*/, uint32_t /*top_k*/, uint32_t /*beam*/,
      uint32_t /*enough*/,
      const std::function<bool(uint32_t row)>& /*admit*/) const {
    return std::nullopt;
  }

#if ASTER_ENABLE_HNSW
  // The graph behind an HNSW index; null for other kinds.
  virtual const HnswGraph* graph() const { return nullptr; }
#endif
};

// Entry describing one vector to index at build time.
struct IndexEntry {
  RowId id;
  VectorView vector;
};

// Exact (brute-force) index. The correctness baseline: HNSW recall is
// always measured against this. Also the search path for the Tiny profile
// (Arduino/ESP32) and for small unmerged segments.
std::unique_ptr<VectorIndex> BuildExactIndex(Metric metric,
                                             std::vector<IndexEntry> entries);

// Zero-copy build over rows that hold their own vectors.
std::unique_ptr<VectorIndex> BuildExactIndex(
    Metric metric, std::shared_ptr<const RowTable> rows);

// Exact index over packed codes: `live_slots[row_ordinal]` is the store slot
// for live rows (UINT32_MAX if tombstone / empty). Scores codes directly;
// large scans are split across ThreadPool::Shared() on the Server profile.
std::unique_ptr<VectorIndex> BuildExactIndex(
    Metric metric, std::shared_ptr<const RowTable> rows,
    std::shared_ptr<const CompactVectorStore> packed,
    std::shared_ptr<const std::vector<uint32_t>> live_slots);

// Exact top_k over the given rows only (sorted ordinals, e.g. a tag filter's
// matches). Rows without a vector and rows in `hidden` are skipped.
std::vector<RowHit> ExactSearchOrdinals(Metric metric, const RowTable& rows,
                                        const CompactVectorStore* packed,
                                        const std::vector<uint32_t>* live_slots,
                                        std::span<const uint32_t> ordinals,
                                        VectorView query, uint32_t top_k,
                                        const RowMask* hidden = nullptr);

#if ASTER_ENABLE_HNSW
// Segmented HNSW: build via HnswBuilder (hnsw_build.h); query via HnswSearch /
// BuildHnswIndex (hnsw_search.h). Graph: HnswGraph (docs/hnsw-format.md).
std::unique_ptr<VectorIndex> BuildHnswIndex(Metric metric, HnswParams params,
                                            std::vector<IndexEntry> entries,
                                            uint64_t rng_seed = 1);

// Index over an existing graph (built or loaded) and the rows it covers:
// graph.RowOrdinal(node) indexes `rows`. With `packed` the stored codes are
// scored in place; otherwise the rows' vectors are copied into a dense store.
// Null when the graph does not fit the rows.
std::unique_ptr<VectorIndex> LoadHnswIndexFromGraph(
    Metric metric, HnswGraph graph, std::shared_ptr<const RowTable> rows,
    std::shared_ptr<const CompactVectorStore> packed = nullptr,
    std::shared_ptr<const std::vector<uint32_t>> live_slots = nullptr);
std::unique_ptr<VectorIndex> LoadHnswIndexFromGraph(
    Metric metric, HnswGraph graph, const std::vector<Row>& rows);

// Compaction rebuild strategy (docs/indexing.md §6.2): fresh graph over
// live (non-tombstone, non-empty) rows only — never merge input graphs.
std::unique_ptr<VectorIndex> RebuildHnswFromLiveRows(
    Metric metric, HnswParams params, const std::vector<Row>& rows,
    uint64_t rng_seed = 1);
#endif

}  // namespace aster
