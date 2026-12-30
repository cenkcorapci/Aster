#pragma once

// Search of a bare graph over vectors in memory, for tests and tools. Segments
// search through the index that LoadHnswIndexFromGraph() makes
// (vector_index.h); both are in hnsw_search.cc and share the walk of
// hnsw_search_layer.h.

#include "aster/core/features.h"

#if ASTER_ENABLE_HNSW

#include <cstdint>
#include <utility>
#include <vector>

#include "aster/core/types.h"
#include "aster/index/hnsw_graph.h"

namespace aster {

// HNSW query over an immutable graph + in-memory vectors (docs/indexing.md
// §2.1). `vectors[i]` is the vector for graph node i (builder default).
// Returns up to top_k (node_id, score) pairs, best score first; none when the
// number of vectors is not that of the nodes.
//
// ef_search is the beam width at layer 0 (per-query recall/latency knob).
// 0 means graph.params().ef_search_default. Always clamped to ≥ top_k.
std::vector<std::pair<uint32_t, float>> HnswSearch(
    Metric metric, const HnswGraph& graph,
    const std::vector<std::vector<float>>& vectors, VectorView query,
    uint32_t top_k, uint32_t ef_search);

// The same with norms[i] = |vectors[i]|, which only cosine needs. Without them
// every call computes all of them.
std::vector<std::pair<uint32_t, float>> HnswSearch(
    Metric metric, const HnswGraph& graph,
    const std::vector<std::vector<float>>& vectors,
    const std::vector<float>& norms, VectorView query, uint32_t top_k,
    uint32_t ef_search);

}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
