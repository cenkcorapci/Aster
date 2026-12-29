#pragma once

#include "aster/core/features.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include "aster/index/distance.h"
#include "aster/index/hnsw_graph.h"

// Building blocks shared by HNSW search (hnsw_search.cc), construction
// (hnsw_build.cc) and the S3-pinned search (hnsw_pin.cc). A "scorer" is any
// type with `float operator()(uint32_t node)` (higher is better) and
// `void Prefetch(uint32_t node)`; a neighbor function returns an iterable list
// of node ids.
namespace aster {
namespace hnsw_internal {

// Infinite values, which older releases stored, can give NaN. It would break
// the order below; rank it last.
inline float Ordered(float score) noexcept {
  return score == score ? score : -std::numeric_limits<float>::infinity();
}

struct ScoredNode {
  float score = 0.0f;  // higher is better
  uint32_t id = 0;
};

// Total order used everywhere: higher score first, then lower id.
inline bool Better(const ScoredNode& a, const ScoredNode& b) noexcept {
  return a.score != b.score ? a.score > b.score : a.id < b.id;
}

// Nodes already scored by the current search, one bit each. Reset() clears
// only the words the last search touched, so its cost follows the nodes
// visited and not the size of the graph.
class VisitedSet {
 public:
  void Reset(uint32_t node_count) {
    for (uint32_t w : touched_) words_[w] = 0;
    touched_.clear();
    const size_t words = (static_cast<size_t>(node_count) + 63) / 64;
    if (words_.size() < words) words_.resize(words);
  }

  // False when `id` was inserted before.
  [[nodiscard]] bool Insert(uint32_t id) {
    uint64_t& word = words_[id >> 6];
    const uint64_t mask = 1ull << (id & 63);
    if (word & mask) return false;
    if (word == 0) touched_.push_back(id >> 6);
    word |= mask;
    return true;
  }

 private:
  std::vector<uint64_t> words_;
  std::vector<uint32_t> touched_;
};

// The best `capacity` nodes scored so far, best first, each flagged once its
// neighbors have been explored. One sorted array serves as both the result
// list and the queue of nodes left to explore: nearly every scored node is
// dismissed by comparing it with the last entry.
class CandidatePool {
 public:
  void Reset(uint32_t capacity) {
    if (entries_.size() < capacity) entries_.resize(capacity);
    capacity_ = capacity;
    size_ = 0;
    next_ = 0;
  }

  size_t size() const { return size_; }

  void Insert(float score, uint32_t id) {
    if (score != score) score = -std::numeric_limits<float>::infinity();
    const ScoredNode node{score, id};
    if (size_ == capacity_ && !Precedes(node, entries_[size_ - 1])) return;
    size_t lo = 0;
    size_t hi = size_;
    while (lo < hi) {
      const size_t mid = (lo + hi) / 2;
      if (Precedes(node, entries_[mid])) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    if (size_ < capacity_) ++size_;
    std::memmove(entries_.data() + lo + 1, entries_.data() + lo,
                 (size_ - 1 - lo) * sizeof(ScoredNode));
    entries_[lo] = node;
    if (lo < next_) next_ = lo;
  }

  // Marks the best unexplored node explored and returns it; kNone when every
  // entry has been explored.
  static constexpr uint32_t kNone = 0xFFFFFFFFu;
  uint32_t TakeNext() {
    for (; next_ < size_; ++next_) {
      const uint32_t id = entries_[next_].id;
      if ((id & kExplored) == 0) {
        entries_[next_++].id = id | kExplored;
        return id;
      }
    }
    return kNone;
  }

  ScoredNode operator[](size_t i) const {
    return {entries_[i].score, entries_[i].id & ~kExplored};
  }

 private:
  // HnswGraph caps node ids far below this bit.
  static constexpr uint32_t kExplored = 0x80000000u;

  static bool Precedes(const ScoredNode& node, const ScoredNode& entry) {
    return node.score != entry.score ? node.score > entry.score
                                     : node.id < (entry.id & ~kExplored);
  }

  std::vector<ScoredNode> entries_;
  size_t capacity_ = 0;
  size_t size_ = 0;
  size_t next_ = 0;  // everything before it is explored
};

// Buffers one search needs. Reused across searches of a thread.
struct SearchScratch {
  VisitedSet visited;
  CandidatePool pool;
  std::vector<uint32_t> fresh;
};

inline SearchScratch& ThreadScratch() {
  thread_local SearchScratch scratch;
  return scratch;
}

// Moves to the best neighbor until none is better than the current node.
template <typename Scorer, typename NeighborFn>
ScoredNode GreedyDescent(const Scorer& scorer, const NeighborFn& neighbors,
                         ScoredNode current) {
  for (;;) {
    ScoredNode best = current;
    for (uint32_t id : neighbors(current.id)) {
      const ScoredNode node{Ordered(scorer(id)), id};
      if (Better(node, best)) best = node;
    }
    if (best.id == current.id) return current;
    current = best;
  }
}

// Best-first search of one layer from `entry`, leaving the best `ef` nodes
// found in scratch.pool.
template <typename Scorer, typename NeighborFn>
void SearchLayer(const Scorer& scorer, const NeighborFn& neighbors,
                 uint32_t node_count, ScoredNode entry, uint32_t ef,
                 SearchScratch& scratch) {
  constexpr size_t kPrefetchAhead = 4;
  scratch.visited.Reset(node_count);
  scratch.pool.Reset(ef);
  (void)scratch.visited.Insert(entry.id);
  scratch.pool.Insert(entry.score, entry.id);

  std::vector<uint32_t>& fresh = scratch.fresh;
  for (uint32_t node = scratch.pool.TakeNext(); node != CandidatePool::kNone;
       node = scratch.pool.TakeNext()) {
    fresh.clear();
    for (uint32_t id : neighbors(node)) {
      if (!scratch.visited.Insert(id)) continue;
      if (fresh.size() < kPrefetchAhead) scorer.Prefetch(id);
      fresh.push_back(id);
    }
    for (size_t i = 0; i < fresh.size(); ++i) {
      if (i + kPrefetchAhead < fresh.size()) {
        scorer.Prefetch(fresh[i + kPrefetchAhead]);
      }
      scratch.pool.Insert(Ordered(scorer(fresh[i])), fresh[i]);
    }
  }
}

// Full search: greedy through the upper layers, then `ef` wide on layer 0.
// neighbors(node, layer). Results are left in scratch.pool.
template <typename Scorer, typename NeighborFn>
void SearchLayers(const Scorer& scorer, const NeighborFn& neighbors,
                  uint32_t node_count, uint32_t entry_point, uint16_t max_level,
                  uint32_t ef, SearchScratch& scratch) {
  ScoredNode entry{Ordered(scorer(entry_point)), entry_point};
  for (uint16_t layer = max_level; layer > 0; --layer) {
    entry = GreedyDescent(
        scorer, [&](uint32_t node) { return neighbors(node, layer); }, entry);
  }
  SearchLayer(
      scorer, [&](uint32_t node) { return neighbors(node, uint16_t{0}); },
      node_count, entry, ef, scratch);
}

// Neighbor diversity heuristic (HNSW paper, algorithm 4): walks `candidates`
// best first and keeps one only if it is closer to the base node than to every
// node kept so far. Writes at most `max_keep` ids to `out`; returns how many.
template <typename PairScore>
uint32_t SelectDiverse(const ScoredNode* candidates, size_t count,
                       uint32_t max_keep, const PairScore& pair_score,
                       uint32_t* out) {
  uint32_t kept = 0;
  for (size_t i = 0; i < count && kept < max_keep; ++i) {
    const ScoredNode& c = candidates[i];
    bool diverse = true;
    for (uint32_t j = 0; j < kept; ++j) {
      if (pair_score(c.id, out[j]) > c.score) {
        diverse = false;
        break;
      }
    }
    if (diverse) out[kept++] = c.id;
  }
  return kept;
}

// Graphs up to this size are scanned: cheaper than walking the graph, exact.
inline constexpr uint32_t kBruteForceThreshold = 128;

inline float QueryNorm(Metric metric, VectorView query) {
  return metric == Metric::kCosine ? std::sqrt(Dot(query, query)) : 0.0f;
}

inline std::vector<float> BuildNormCache(
    Metric metric, const std::vector<std::vector<float>>& vectors) {
  std::vector<float> norms;
  if (metric != Metric::kCosine) return norms;
  norms.reserve(vectors.size());
  for (const auto& v : vectors) norms.push_back(std::sqrt(Dot(v, v)));
  return norms;
}

// Scorer over one heap vector per node.
struct RowVectorScorer {
  Metric metric;
  const std::vector<std::vector<float>>& vectors;
  const std::vector<float>& norms;  // parallel to vectors for cosine
  VectorView query;
  float query_norm;

  float operator()(uint32_t node) const {
    const VectorView vec{vectors[node]};
    if (vec.size() != query.size()) {
      return -std::numeric_limits<float>::infinity();
    }
    if (metric == Metric::kCosine) {
      return CosineSimilarityPreNorm(query, query_norm, vec, norms[node]);
    }
    return Score(metric, query, vec);
  }
  void Prefetch(uint32_t node) const {
    __builtin_prefetch(vectors[node].data());
  }
};

}  // namespace hnsw_internal
}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
