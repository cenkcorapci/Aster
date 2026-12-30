#pragma once

// The interface that all indexes over the vectors of a segment share, and the
// functions that make them: exact (exact_index.cc), HNSW (hnsw_search.cc) and
// IVF (ivf.h). Segment::SearchRows chooses between them. Kinds and their costs:
// docs/indexing.md section 1.2.

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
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

class HnswGraph;

// The score that a row needs to be among the best of a search: enough rows are
// known that are as good. It only rises, so whoever reads an old value does
// more work than needed but misses nothing. Rows with the same score are still
// wanted, as ties are decided when lists are merged.
class SharedCut {
 public:
  float value() const { return value_.load(std::memory_order_relaxed); }
  void Raise(float score) {
    float now = value();
    while (score > now && !value_.compare_exchange_weak(
                              now, score, std::memory_order_relaxed)) {
    }
  }

 private:
  std::atomic<float> value_{-std::numeric_limits<float>::infinity()};
};

// For the scan of one of several sources (segments and memtables) whose results
// are merged. The scan then returns the best `top_k` rows that `counts` accepts
// and that are not below the cut, instead of as many as it is asked for.
struct JointScan {
  uint32_t top_k = 0;
  // Whether the merged result may contain the row: it is the newest version and
  // has not expired. Called from several threads. Not set = all may.
  std::function<bool(uint32_t row)> counts;
  SharedCut* cut = nullptr;
};

// Immutable per-segment vector index. Built once when a memtable is flushed
// or when segments are compacted, then never mutated (see docs/indexing.md,
// "Segmented HNSW"). Implementations must be safe for concurrent Search().
class VectorIndex {
 public:
  virtual ~VectorIndex() = default;

  virtual size_t size() const = 0;

  // Returns up to top_k hits, best first, with scores where higher is better.
  // ef_search trades recall for latency: the beam width of a graph, the number
  // of lists to read of an IVF index, 0 for the default of the index. Exact
  // implementations ignore it.
  virtual std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                        uint32_t ef_search) const = 0;

  // Same search and order, but names rows by ordinal so the caller can reach
  // the row without copying or looking up its id. Rows in `hidden` are not
  // returned and do not count towards top_k. Only exact indexes use `joint`.
  virtual std::vector<RowHit> SearchRows(
      VectorView query, uint32_t top_k, uint32_t ef_search,
      const RowMask* hidden = nullptr,
      const JointScan* joint = nullptr) const = 0;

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

  // The graph behind an HNSW index; null for other kinds, and always in builds
  // without HNSW.
  virtual const HnswGraph* graph() const { return nullptr; }
};

// Entry describing one vector to index at build time.
struct IndexEntry {
  RowId id;
  VectorView vector;
};

// Exact (brute-force) index. The correctness baseline: HNSW recall is
// always measured against this. Also the search path for the Tiny profile
// (Arduino/ESP32), for segments whose index is not ready, and wherever a scan
// is faster than the index. Copies the vectors. Null when ids are too long.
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
// matches). Rows without a vector and rows in `hidden` are skipped. With
// `packed` and `live_slots`, scores the codes; else the vectors in `rows`.
std::vector<RowHit> ExactSearchOrdinals(Metric metric, const RowTable& rows,
                                        const CompactVectorStore* packed,
                                        const std::vector<uint32_t>* live_slots,
                                        std::span<const uint32_t> ordinals,
                                        VectorView query, uint32_t top_k,
                                        const RowMask* hidden = nullptr,
                                        const JointScan* joint = nullptr);

#if ASTER_ENABLE_HNSW
// Builds a graph over the entries and an index that holds a copy of them. For
// tests and benchmarks: segments build with HnswBuilder (hnsw_build.h) and get
// their index from LoadHnswIndexFromGraph(). Null when it cannot be built, for
// example with vectors of different dimensions.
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

// Like BuildHnswIndex, over the rows that are not tombstones and have a vector;
// hits name positions in `rows`. For tests: compactions use
// SegmentMerge::BuildGraph (docs/indexing.md §6.2).
std::unique_ptr<VectorIndex> RebuildHnswFromLiveRows(
    Metric metric, HnswParams params, const std::vector<Row>& rows,
    uint64_t rng_seed = 1);
#endif

}  // namespace aster
