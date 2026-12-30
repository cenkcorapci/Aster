#pragma once

// Builds HNSW graphs: from scratch for a new segment, or from the graph of an
// old one in a merge. Called from aster/db/db_maintenance.cc and SegmentMerge.

#include "aster/core/features.h"

#if ASTER_ENABLE_HNSW

#include <atomic>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/hnsw_graph.h"
#include "aster/vector/vector_encoding.h"

namespace aster {

// HNSW construction (docs/indexing.md §2.2); query: hnsw_search.h.
//
// Nodes are inserted in a seeded random order and in batches: all nodes of a
// batch search the graph as it was before the batch, in parallel, then their
// links are added. A batch never exceeds 2% of the nodes already inserted, so
// what its members miss of each other does not measurably affect recall. The
// result depends only on the vectors, the parameters and the seed, never on
// the number of threads.
class HnswBuilder {
 public:
  // `threads` counts the calling thread; 0 uses every hardware thread.
  explicit HnswBuilder(Metric metric, HnswParams params = {},
                       uint64_t rng_seed = 1, unsigned threads = 1);

  // Node i maps to row_ordinal i. Empty input yields an empty graph.
  Result<HnswGraph> Build(const std::vector<std::vector<float>>& vectors);

  // Same as Build, but RowOrdinal(i) = row_ordinals[i] (must match size).
  Result<HnswGraph> Build(const std::vector<std::vector<float>>& vectors,
                          const std::vector<uint32_t>& row_ordinals);

  // Builds over packed codes, compared as if decoded: node i is slot i or,
  // with `slots`, slot slots[i].
  Result<HnswGraph> Build(const CompactVectorStore& vectors,
                          std::vector<uint32_t> row_ordinals,
                          std::span<const uint32_t> slots = {});

  // Same kind of result as Build(vectors, row_ordinals), but starts from
  // `base`, a graph over some of these vectors: node b of `base` is node
  // base_nodes[b] of the new graph, or kRemoved when its vector is gone.
  // Removed nodes are unlinked and their neighbors reconnected; only nodes not
  // covered by `base` are inserted. Much cheaper than Build when `base` covers
  // most nodes. Falls back to Build when `base` was made with another M or none
  // of it is left.
  static constexpr uint32_t kRemoved = 0xFFFFFFFFu;
  Result<HnswGraph> Extend(const HnswGraph& base,
                           std::span<const uint32_t> base_nodes,
                           const CompactVectorStore& vectors,
                           std::vector<uint32_t> row_ordinals,
                           std::span<const uint32_t> slots = {});

  // Makes a running Build or Extend return kUnavailable soon after `*cancel`
  // becomes true. `cancel` must outlive the call.
  void set_cancel(const std::atomic<bool>* cancel) { cancel_ = cancel; }

  // Compares these vectors instead of those given to Build or Extend, which
  // they are a smaller copy of, in the same slots. Null: no longer.
  void set_compared(const CompactVectorStore* vectors) { compared_ = vectors; }

  // Diversity heuristic from the HNSW paper, using Score (higher = closer):
  // keep a candidate only if it is closer to `base` than to every neighbor
  // already selected. Returns at most `max_keep` node ids.
  static std::vector<uint32_t> SelectNeighborsHeuristic(
      Metric metric, VectorView base,
      const std::vector<std::pair<uint32_t, VectorView>>& candidates,
      uint32_t max_keep);

 private:
  Metric metric_;
  HnswParams params_;
  uint64_t seed_;
  unsigned threads_;
  const std::atomic<bool>* cancel_ = nullptr;
  const CompactVectorStore* compared_ = nullptr;
};

}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
