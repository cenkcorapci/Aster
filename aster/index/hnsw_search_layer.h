#pragma once

#include "aster/core/features.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include "aster/core/disk_reads.h"
#include "aster/index/hnsw_graph.h"
#include "aster/vector/distance.h"
#include "aster/vector/packed_scorer.h"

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
    for (size_t i = 0; i < touched_count_; ++i) words_[touched_[i]] = 0;
    touched_count_ = 0;
    const size_t words = (static_cast<size_t>(node_count) + 63) / 64;
    if (words_.size() < words) {
      words_.resize(words);
      touched_.resize(words + 1);  // one more, see Insert()
    }
  }

  // False when `id` was inserted before. Free of branches: whether a neighbor
  // is new is a coin toss that the processor cannot predict.
  [[nodiscard]] bool Insert(uint32_t id) {
    uint64_t& word = words_[id >> 6];
    const uint64_t before = word;
    word = before | (uint64_t{1} << (id & 63));
    // Always written, but it counts only if the word was 0 before.
    touched_[touched_count_] = id >> 6;
    touched_count_ += before == 0;
    return ((before >> (id & 63)) & 1) == 0;
  }

 private:
  std::vector<uint64_t> words_;
  std::vector<uint32_t> touched_;  // indices of the words that are not 0
  size_t touched_count_ = 0;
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

  static constexpr uint32_t kNone = 0xFFFFFFFFu;

  size_t size() const { return size_; }

  // Each id at most once between two calls of Reset().
  void Insert(float score, uint32_t id) {
    const uint64_t entry = Pack(score, id);
    if (size_ == capacity_) {
      if (size_ == 0 || entry < entries_[size_ - 1]) return;
      --size_;
    }
    // Number of entries before the new one, by a binary search without
    // branches.
    uint64_t* const begin = entries_.data();
    const uint64_t* at = begin;
    for (size_t n = size_; n > 0;) {
      const size_t half = (n + 1) / 2;
      at += at[half - 1] > entry ? half : 0;
      n -= half;
    }
    const auto lo = static_cast<size_t>(at - begin);
    std::memmove(begin + lo + 1, begin + lo, (size_ - lo) * sizeof(uint64_t));
    begin[lo] = entry;
    ++size_;
    next_ = std::min(next_, lo);
  }

  // The node that TakeNext() would return, if that is cheap to tell.
  // Otherwise kNone; only a hint for prefetching.
  uint32_t PeekNext() const {
    if (next_ >= size_ || (entries_[next_] & kExplored) != 0) return kNone;
    return IdOf(entries_[next_]);
  }

  // Calls fn with the first unexplored nodes, up to `count`, best first.
  template <typename Fn>
  void ForUnexplored(size_t count, Fn&& fn) const {
    for (size_t i = next_; i < size_ && count > 0; ++i) {
      if ((entries_[i] & kExplored) != 0) continue;
      fn(IdOf(entries_[i]));
      --count;
    }
  }

  // Marks the best unexplored node explored and returns it; kNone when every
  // entry has been explored.
  uint32_t TakeNext() {
    for (; next_ < size_; ++next_) {
      uint64_t& entry = entries_[next_];
      if ((entry & kExplored) == 0) {
        entry |= kExplored;
        ++next_;
        return IdOf(entry);
      }
    }
    return kNone;
  }

  ScoredNode operator[](size_t i) const {
    const auto bits = static_cast<uint32_t>(entries_[i] >> 32);
    return {std::bit_cast<float>((bits & kSign) != 0 ? bits ^ kSign : ~bits),
            IdOf(entries_[i])};
  }

 private:
  // An entry is one number that is greater for the better node: the score with
  // its bits changed to sort as an integer, then the inverted id, which
  // HnswGraph keeps far below 2^31, then the flag.
  static constexpr uint64_t kExplored = 1;
  static constexpr uint32_t kSign = 0x80000000u;
  static constexpr uint32_t kIdMask = 0x7FFFFFFFu;

  static uint64_t Pack(float score, uint32_t id) {
    if (score != score) score = -std::numeric_limits<float>::infinity();
    score += 0.0f;  // -0 is as good as 0
    const auto bits = std::bit_cast<uint32_t>(score);
    // Floats are sign and magnitude: inverting the negative ones and setting
    // the top bit of the others makes the bits ascend with the value.
    const uint32_t ordered = (bits & kSign) != 0 ? ~bits : bits | kSign;
    return (uint64_t{ordered} << 32) | (uint64_t{~id & kIdMask} << 1);
  }
  static uint32_t IdOf(uint64_t entry) {
    return ~static_cast<uint32_t>(entry >> 1) & kIdMask;
  }

  std::vector<uint64_t> entries_;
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

// Asks for the vectors of all `ids` at once if this thread has been waiting for
// the disk.
template <typename Scorer>
void ReadAheadEach(const Scorer& scorer, const uint32_t* ids, size_t count) {
  if constexpr (requires { scorer.ReadAhead(uint32_t{0}); }) {
    if (!DiskReads::OfThread().active()) return;
    for (size_t i = 0; i < count; ++i) scorer.ReadAhead(ids[i]);
  }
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

// Best-first search of one layer from `entry`, and from `second` if it is
// another node, leaving the best `ef` nodes found in scratch.pool.
template <typename Scorer, typename NeighborFn>
void SearchLayer(const Scorer& scorer, const NeighborFn& neighbors,
                 uint32_t node_count, ScoredNode entry, ScoredNode second,
                 uint32_t ef, SearchScratch& scratch) {
  constexpr size_t kPrefetchAhead = 4;
  scratch.visited.Reset(node_count);
  scratch.pool.Reset(ef);
  (void)scratch.visited.Insert(entry.id);
  scratch.pool.Insert(entry.score, entry.id);
  if (scratch.visited.Insert(second.id)) {
    scratch.pool.Insert(second.score, second.id);
  }

  DiskReads& reads = DiskReads::OfThread();
  // Ends when every node in the pool is explored. A node that dropped out of it
  // is worse than `ef` others, which is where the algorithm in the paper stops
  // too.
  for (uint32_t node = scratch.pool.TakeNext(); node != CandidatePool::kNone;
       node = scratch.pool.TakeNext()) {
    const auto& list = neighbors(node);
    if (scratch.fresh.size() <= list.size()) {
      scratch.fresh.resize(list.size() + 1);
    }
    uint32_t* const fresh = scratch.fresh.data();
    size_t count = 0;
    for (uint32_t id : list) {
      fresh[count] = id;
      count += scratch.visited.Insert(id);
    }
    reads.Step();
    if (reads.active()) {
      ReadAheadEach(scorer, fresh, count);
      // Some of these are explored next.
      if constexpr (requires { neighbors.ReadAhead(node); }) {
        scratch.pool.ForUnexplored(
            4, [&](uint32_t next) { neighbors.ReadAhead(next); });
      }
    }
    for (size_t i = 0; i < std::min(count, kPrefetchAhead); ++i) {
      scorer.Prefetch(fresh[i]);
    }
    // Most often the next node to explore is known by now.
    if constexpr (requires { neighbors.Prefetch(node); }) {
      const uint32_t next = scratch.pool.PeekNext();
      if (next != CandidatePool::kNone) neighbors.Prefetch(next);
    }
    packed_internal::ScoreEach(
        scorer,
        [&](size_t i) {
          if (i + kPrefetchAhead < count) {
            scorer.Prefetch(fresh[i + kPrefetchAhead]);
          }
          return fresh[i];
        },
        0, count,
        [&](size_t i, float score) { scratch.pool.Insert(score, fresh[i]); });
  }
}

// Layer 0 of neighbors(node, layer).
template <typename NeighborFn>
struct BaseLayer {
  const NeighborFn& neighbors;
  auto operator()(uint32_t node) const { return neighbors(node, uint16_t{0}); }
  void Prefetch(uint32_t node) const
    requires requires(const NeighborFn& fn) { fn.Prefetch(node); }
  {
    neighbors.Prefetch(node);
  }
  void ReadAhead(uint32_t node) const
    requires requires(const NeighborFn& fn) { fn.ReadAhead(node); }
  {
    neighbors.ReadAhead(node);
  }
};

// Full search: greedy through the upper layers, then `ef` wide on layer 0.
// neighbors(node, layer). Results are left in scratch.pool.
template <typename Scorer, typename NeighborFn>
void SearchLayers(const Scorer& scorer, const NeighborFn& neighbors,
                  uint32_t node_count, uint32_t entry_point, uint16_t max_level,
                  uint32_t ef, SearchScratch& scratch) {
  const ScoredNode top{Ordered(scorer(entry_point)), entry_point};
  ScoredNode entry = top;
  for (uint16_t layer = max_level; layer > 0; --layer) {
    entry = GreedyDescent(
        scorer, [&](uint32_t node) { return neighbors(node, layer); }, entry);
  }
  // The builder makes sure that every node can be reached from the entry point,
  // which is not so for the node that the descent ended at.
  SearchLayer(scorer, BaseLayer<NeighborFn>{neighbors}, node_count, entry, top,
              ef, scratch);
}

// Neighbor diversity heuristic (HNSW paper, algorithm 4): walks `candidates`
// best first and keeps one only if it is closer to the base node than to every
// node kept so far. Writes at most `max_keep` ids to `out`; returns how many.
// `self` is the score of the base node with itself. Nodes that score the same
// are most likely copies of it and get a quarter of the places: a group of
// copies that only link to each other is a trap no search gets out of.
template <typename PairScore>
uint32_t SelectDiverse(const ScoredNode* candidates, size_t count,
                       uint32_t max_keep, const PairScore& pair_score,
                       float self, uint32_t* out) {
  uint32_t kept = 0;
  uint32_t copies = 0;
  const uint32_t max_copies = std::max(1u, max_keep / 4);
  for (size_t i = 0; i < count && kept < max_keep; ++i) {
    const ScoredNode& c = candidates[i];
    if (c.score == self && copies == max_copies) continue;
    bool diverse = true;
    uint32_t j = 0;
    if constexpr (requires(float* f) { pair_score.Four(c.id, out, f); }) {
      for (; diverse && j + 4 <= kept; j += 4) {
        float scores[4];
        pair_score.Four(c.id, out + j, scores);
        diverse = !(scores[0] > c.score || scores[1] > c.score ||
                    scores[2] > c.score || scores[3] > c.score);
      }
    }
    for (; diverse && j < kept; ++j) {
      diverse = !(pair_score(c.id, out[j]) > c.score);
    }
    if (!diverse) continue;
    out[kept++] = c.id;
    copies += c.score == self;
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
