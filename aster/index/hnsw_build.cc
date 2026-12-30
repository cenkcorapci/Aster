// GraphBuild does the work, for one type of vectors at a time. Its phases:
// adopt an old graph (Extend only), insert in batches, connect what cannot be
// reached, and link what a search does not find. docs/indexing.md section 2.2.

#include "aster/index/hnsw_build.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
#include <utility>

#include "aster/core/thread_pool.h"
#include "aster/index/hnsw_search_layer.h"
#include "aster/vector/distance.h"
#include "aster/vector/packed_scorer.h"

namespace aster {
namespace {

using hnsw_internal::Better;
using hnsw_internal::GreedyDescent;
using hnsw_internal::Ordered;
using hnsw_internal::ReadAheadEach;
using hnsw_internal::ScoredNode;
using hnsw_internal::SearchLayer;
using hnsw_internal::SearchLayers;
using hnsw_internal::SearchScratch;
using hnsw_internal::SelectDiverse;
using hnsw_internal::ThreadScratch;

// No node, or no edge.
constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr uint32_t kMaxBatch = 1024;
constexpr uint32_t kBatchFraction = 50;  // batch <= inserted / 50

// Top layer of a node: floor(-ln(U) / ln(M)). So each layer has about 1/M of
// the nodes of the one below.
uint8_t SampleLevel(const HnswParams& params, std::mt19937_64& rng) {
  if (params.m <= 1) return 0;
  std::uniform_real_distribution<double> uni(std::numeric_limits<double>::min(),
                                             1.0);
  const double ml = 1.0 / std::log(static_cast<double>(params.m));
  const double level = std::floor(-std::log(uni(rng)) * ml);
  return static_cast<uint8_t>(
      std::min(level, static_cast<double>(params.max_layers - 1)));
}

// Rows usually arrive sorted or clustered by id. Shuffling keeps close
// neighbors out of the same batch, where they could not link to each other.
void Shuffle(std::span<uint32_t> order, std::mt19937_64& rng) {
  for (size_t i = order.size(); i > 1; --i) {
    std::swap(order[i - 1], order[rng() % i]);
  }
}

// Order nodes are inserted in: the top-level node goes first and stays the
// entry point.
std::vector<uint32_t> InsertionOrder(const std::vector<uint8_t>& levels,
                                     std::mt19937_64& rng) {
  std::vector<uint32_t> order(levels.size());
  for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
  Shuffle(order, rng);
  const auto top = std::max_element(levels.begin(), levels.end());
  const auto entry = static_cast<uint32_t>(top - levels.begin());
  std::swap(order[0], *std::find(order.begin(), order.end(), entry));
  return order;
}

// A graph under construction. pairs(a, b) is the score of nodes a and b.
//
// Threads work without locks. In each phase either every list has one writer
// and nobody else reads it, or the lists are only read.
template <typename Pairs>
class GraphBuild {
 public:
  GraphBuild(const Pairs& pairs, const HnswParams& params, unsigned threads,
             std::vector<uint8_t> levels, std::vector<uint32_t> order)
      : pairs_(pairs),
        params_(params),
        threads_(threads),
        levels_(std::move(levels)),
        order_(std::move(order)),
        entry_(order_[0]),
        max_level_(levels_[entry_]) {
    const size_t n = levels_.size();
    base_stride_ = size_t{HnswLayer0MaxDegree(params_)} + 1;
    upper_stride_ = size_t{params_.m} + 1;
    base_.resize(n * base_stride_);
    upper_at_.resize(n);
    size_t upper_records = 0;
    for (size_t i = 0; i < n; ++i) {
      upper_at_[i] = static_cast<uint32_t>(upper_records);
      upper_records += levels_[i];
    }
    upper_.resize(upper_records * upper_stride_);
    incoming_.assign(n + upper_records, kNone);
  }

  // Inserts everything after the first `done` nodes of the order, which must
  // already be linked (a single node counts as such). False when cancelled.
  bool Run(uint32_t done, const std::atomic<bool>* cancel) {
    const auto n = static_cast<uint32_t>(order_.size());
    while (done < n) {
      if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
        return false;
      }
      const uint32_t batch =
          std::min({std::max(done / kBatchFraction, 1u), kMaxBatch, n - done});
      InsertBatch(done, batch);
      done += batch;
    }
    ConnectAll();
    return MakeFindable(cancel);
  }

  // Takes over the lists of `base` for the first `count` nodes of the order.
  // slot_of[b] is the node here for node b of `base` (kNone: removed) and
  // base_of its inverse.
  void Adopt(const HnswGraph& base, std::span<const uint32_t> slot_of,
             const std::vector<uint32_t>& base_of, uint32_t count) {
    For(count, 256, [&](size_t begin, size_t end) {
      for (size_t i = begin; i < end; ++i) {
        const uint32_t node = order_[i];
        for (uint16_t layer = 0; layer <= levels_[node]; ++layer) {
          AdoptList(base, slot_of, base_of[node], node, layer);
        }
      }
    });
  }

  HnswGraph Take(std::vector<uint32_t> row_ordinals) && {
    return HnswGraph::FromRecords(
        params_, std::move(levels_), std::move(row_ordinals), entry_,
        std::move(base_), std::move(upper_), std::move(upper_at_));
  }

 private:
  struct Edge {
    uint32_t source;
    uint32_t next;  // next edge into the same list
  };
  struct Target {
    uint32_t node;
    uint16_t layer;
  };

  float Self(uint32_t node) const { return Ordered(pairs_(node, node)); }
  uint32_t Cap(uint16_t layer) const {
    return layer == 0 ? HnswLayer0MaxDegree(params_) : params_.m;
  }
  uint32_t* Record(uint32_t node, uint16_t layer) {
    return layer == 0 ? base_.data() + node * base_stride_
                      : upper_.data() + (size_t{upper_at_[node]} + layer - 1) *
                                            upper_stride_;
  }
  NeighborList Neighbors(uint32_t node, uint16_t layer) {
    const uint32_t* record = Record(node, layer);
    return {record + 1, record[0]};
  }
  size_t ListIndex(uint32_t node, uint16_t layer) const {
    return layer == 0 ? node : levels_.size() + upper_at_[node] + layer - 1;
  }

  template <typename Fn>
  void For(size_t n, size_t grain, const Fn& fn) {
    if (threads_ <= 1 || n <= grain) {
      if (n > 0) fn(size_t{0}, n);
      return;
    }
    ThreadPool::ForBuilds().ParallelFor(n, grain, fn, threads_ - 1);
  }

  void AdoptList(const HnswGraph& base, std::span<const uint32_t> slot_of,
                 uint32_t base_node, uint32_t node, uint16_t layer) {
    uint32_t* record = Record(node, layer);
    const NeighborList old = base.Neighbors(base_node, layer);
    uint32_t degree = 0;
    for (uint32_t b : old) {
      if (slot_of[b] != kNone) record[++degree] = slot_of[b];
    }
    record[0] = degree;
    if (degree == old.size()) return;

    // Bridge over each removed neighbor: whatever it linked to is a candidate.
    SearchScratch& scratch = ThreadScratch();
    scratch.visited.Reset(static_cast<uint32_t>(levels_.size()));
    (void)scratch.visited.Insert(node);
    thread_local std::vector<ScoredNode> candidates;
    candidates.clear();
    const auto add = [&](uint32_t id) {
      if (scratch.visited.Insert(id)) {
        candidates.push_back({Ordered(pairs_(node, id)), id});
      }
    };
    for (uint32_t i = 1; i <= degree; ++i) add(record[i]);
    for (uint32_t b : old) {
      if (slot_of[b] != kNone) continue;
      for (uint32_t c : base.Neighbors(b, layer)) {
        if (slot_of[c] != kNone) add(slot_of[c]);
      }
    }
    std::sort(candidates.begin(), candidates.end(), Better);
    record[0] = SelectDiverse(candidates.data(), candidates.size(), Cap(layer),
                              pairs_, Self(node), record + 1);
  }

  void InsertBatch(uint32_t first, uint32_t count) {
    // Nothing links to the batch yet, so each node's own lists can be written
    // while others search.
    For(count, 4, [&](size_t begin, size_t end) {
      for (size_t i = begin; i < end; ++i) FindNeighbors(order_[first + i]);
    });

    // Group the links back by the list that they go into. One thread does this
    // in the order of insertion, so that the graph does not depend on the
    // threads.
    edges_.clear();
    targets_.clear();
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t node = order_[first + i];
      for (uint16_t layer = 0; layer <= levels_[node]; ++layer) {
        for (uint32_t target : Neighbors(node, layer)) {
          uint32_t& head = incoming_[ListIndex(target, layer)];
          if (head == kNone) targets_.push_back({target, layer});
          edges_.push_back({node, head});
          head = static_cast<uint32_t>(edges_.size() - 1);
        }
      }
    }

    // Every list has exactly one entry in targets_, hence one writer.
    For(targets_.size(), 32, [&](size_t begin, size_t end) {
      for (size_t i = begin; i < end; ++i) AddIncoming(targets_[i]);
    });
  }

  // Links nodes that no path from the entry point leads to on layer 0. That
  // happens, rarely, when the lists that named them were full and chose others.
  void ConnectAll() {
    constexpr int kPasses = 3;  // a displaced link may cut off another node
    const auto n = static_cast<uint32_t>(levels_.size());
    std::vector<bool> reached;
    std::vector<uint32_t> queue;
    const auto reach = [&](uint32_t from) {
      reached[from] = true;
      queue.assign(1, from);
      while (!queue.empty()) {
        const uint32_t node = queue.back();
        queue.pop_back();
        for (uint32_t id : Neighbors(node, 0)) {
          if (reached[id]) continue;
          reached[id] = true;
          queue.push_back(id);
        }
      }
    };
    for (int pass = 0; pass < kPasses; ++pass) {
      reached.assign(n, false);
      reach(entry_);
      bool displaced = false;
      std::vector<uint32_t> linked;
      for (uint32_t node = 0; node < n; ++node) {
        if (reached[node]) continue;
        displaced |= LinkFromNearest(node, linked);
        reach(node);
      }
      if (!displaced) return;
    }
  }

  // Searches for every node by its own vector and links those that a narrow
  // beam misses from where it ended. A path to them exists, but it leads
  // through nodes too far away to be kept. False when cancelled.
  bool MakeFindable(const std::atomic<bool>* cancel) {
    constexpr uint32_t kBeam = 32;
    constexpr uint32_t kBlock = 8192;  // links are added between blocks
    const auto n = static_cast<uint32_t>(levels_.size());
    if (n <= hnsw_internal::kBruteForceThreshold) return true;  // scanned
    std::vector<uint32_t> ends(size_t{kBlock} * kBeam);
    std::vector<uint32_t> counts(kBlock);
    for (uint32_t first = 0; first < n; first += kBlock) {
      if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
        return false;
      }
      const uint32_t count = std::min(kBlock, n - first);
      For(count, 64, [&](size_t begin, size_t end) {
        SearchScratch& scratch = ThreadScratch();
        for (size_t i = begin; i < end; ++i) {
          const auto node = static_cast<uint32_t>(first + i);
          SearchLayers(
              FromNode{pairs_, node},
              [&](uint32_t v, uint16_t layer) { return Neighbors(v, layer); },
              n, entry_, max_level_, std::min(kBeam, n), scratch);
          counts[i] = 0;
          // Another node with the same score is as good an answer.
          if (scratch.pool[0].id == node ||
              scratch.pool[0].score >= Self(node)) {
            continue;
          }
          counts[i] = static_cast<uint32_t>(scratch.pool.size());
          for (uint32_t j = 0; j < counts[i]; ++j) {
            ends[i * kBeam + j] = scratch.pool[j].id;
          }
        }
      });
      for (uint32_t i = 0; i < count; ++i) {
        for (uint32_t j = 0; j < counts[i]; ++j) {
          uint32_t* record = Record(ends[size_t{i} * kBeam + j], 0);
          if (record[0] == Cap(0)) continue;  // taking a place cuts off others
          record[++record[0]] = first + i;
          break;
        }
      }
    }
    return true;
  }

  // Adds `node` to the list of a close node that can be reached. True when that
  // took the place of another link, as every node in reach had a full list.
  bool LinkFromNearest(uint32_t node, std::vector<uint32_t>& linked) {
    const auto link = [&](uint32_t from) {
      uint32_t* record = Record(from, 0);
      if (record[0] == Cap(0)) return false;
      record[++record[0]] = node;
      return true;
    };
    // Copies of one vector are often cut off together: no need to search for
    // each of them.
    constexpr size_t kRecent = 16;
    const FromNode scorer{pairs_, node};
    const float self = Self(node);
    const size_t recent = std::min(kRecent, linked.size());
    linked.push_back(node);
    for (size_t i = linked.size() - 1 - recent; i + 1 < linked.size(); ++i) {
      if (Ordered(scorer(linked[i])) == self && link(linked[i])) return false;
    }

    // Search from the entry point, so that whatever is found can be reached. If
    // all the lists found are full, look four times as far, up to everything.
    SearchScratch& scratch = ThreadScratch();
    const auto n = static_cast<uint32_t>(levels_.size());
    const ScoredNode from{Ordered(scorer(entry_)), entry_};
    for (uint32_t ef = std::min(params_.ef_construction, n);;
         ef = ef > n / 4 ? n : ef * 4) {
      SearchLayer(
          scorer, [&](uint32_t v) { return Neighbors(v, 0); }, n, from, from,
          ef, scratch);
      for (size_t i = 0; i < scratch.pool.size(); ++i) {
        if (link(scratch.pool[i].id)) return false;
      }
      if (scratch.pool.size() < ef || ef == n) break;
    }
    // No room anywhere: take the last place in the list of the closest node.
    uint32_t* record = Record(scratch.pool[0].id, 0);
    record[record[0]] = node;
    return true;
  }

  struct FromNode {
    const Pairs& pairs;
    uint32_t node;
    float operator()(uint32_t other) const { return pairs(node, other); }
    void Four(const uint32_t* others, float* out) const
      requires requires { pairs.Four(node, others, out); }
    {
      pairs.Four(node, others, out);
    }
    void Prefetch(uint32_t other) const { pairs.Prefetch(other); }
    void ReadAhead(uint32_t other) const
      requires requires { pairs.ReadAhead(other); }
    {
      pairs.ReadAhead(other);
    }
  };

  // Fills in the node's own lists: descends to its top layer, then on each
  // layer from there searches widely and keeps a diverse choice of what it
  // finds.
  void FindNeighbors(uint32_t node) {
    SearchScratch& scratch = ThreadScratch();
    thread_local std::vector<ScoredNode> found;
    const FromNode scorer{pairs_, node};
    ScoredNode entry{Ordered(scorer(entry_)), entry_};
    for (uint16_t layer = max_level_; layer > levels_[node]; --layer) {
      entry = GreedyDescent(
          scorer, [&](uint32_t v) { return Neighbors(v, layer); }, entry);
    }
    for (int l = levels_[node]; l >= 0; --l) {
      const auto layer = static_cast<uint16_t>(l);
      SearchLayer(
          scorer, [&](uint32_t v) { return Neighbors(v, layer); },
          static_cast<uint32_t>(levels_.size()), entry, entry,
          params_.ef_construction, scratch);
      found.clear();
      for (size_t i = 0; i < scratch.pool.size(); ++i) {
        found.push_back(scratch.pool[i]);
      }
      uint32_t* record = Record(node, layer);
      record[0] = SelectDiverse(found.data(), found.size(), Cap(layer), pairs_,
                                Self(node), record + 1);
      entry = found[0];
    }
  }

  // Adds the links that the batch made into one list.
  void AddIncoming(Target target) {
    uint32_t* record = Record(target.node, target.layer);
    uint32_t& head = incoming_[ListIndex(target.node, target.layer)];
    const uint32_t cap = Cap(target.layer);
    uint32_t edge = head;
    head = kNone;
    for (; edge != kNone && record[0] < cap; edge = edges_[edge].next) {
      record[++record[0]] = edges_[edge].source;
    }
    if (edge == kNone) return;

    // Full: choose again among the old and the new neighbors.
    thread_local std::vector<ScoredNode> candidates;
    thread_local std::vector<uint32_t> ids;
    ids.assign(record + 1, record + 1 + record[0]);
    for (; edge != kNone; edge = edges_[edge].next) {
      ids.push_back(edges_[edge].source);
    }
    candidates.resize(ids.size());
    ReadAheadEach(FromNode{pairs_, target.node}, ids.data(), ids.size());
    packed_internal::ScoreEach(
        FromNode{pairs_, target.node}, [&](size_t i) { return ids[i]; }, 0,
        ids.size(),
        [&](size_t i, float score) {
          candidates[i] = {Ordered(score), ids[i]};
        });
    std::sort(candidates.begin(), candidates.end(), Better);
    record[0] = SelectDiverse(candidates.data(), candidates.size(), cap, pairs_,
                              Self(target.node), record + 1);
  }

  const Pairs& pairs_;
  const HnswParams params_;
  const unsigned threads_;
  std::vector<uint8_t> levels_;
  std::vector<uint32_t> order_;
  uint32_t entry_;
  uint16_t max_level_;

  // Neighbor lists as [degree, ids...] records with room for the maximum
  // degree: one per node for layer 0, one per node and layer above.
  size_t base_stride_ = 0;
  size_t upper_stride_ = 0;
  std::vector<uint32_t> base_;
  std::vector<uint32_t> upper_;
  std::vector<uint32_t> upper_at_;  // node -> index of its layer-1 record

  // Links into existing nodes made by the current batch, chained per list.
  std::vector<uint32_t> incoming_;  // list -> last edge into it
  std::vector<Edge> edges_;
  std::vector<Target> targets_;
};

Status CheckParams(const HnswParams& params) {
  if (params.m == 0) {
    return Status::InvalidArgument("hnsw build: m must be > 0");
  }
  if (params.ef_construction == 0) {
    return Status::InvalidArgument("hnsw build: ef_construction must be > 0");
  }
  if (params.max_layers == 0 || params.max_layers > 255) {
    return Status::InvalidArgument("hnsw build: max_layers out of range");
  }
  return Status::Ok();
}

Status CheckInput(const HnswParams& params, size_t vectors, size_t ordinals) {
  if (auto st = CheckParams(params); !st.ok()) return st;
  if (vectors != ordinals) {
    return Status::InvalidArgument("hnsw build: row_ordinals size mismatch");
  }
  // List offsets inside a graph are 32-bit.
  if (vectors > HnswGraph::kMaxNodes ||
      vectors * (size_t{HnswLayer0MaxDegree(params)} + 1) >
          std::numeric_limits<uint32_t>::max()) {
    return Status(StatusCode::kResourceExhausted,
                  "hnsw build: too many vectors for one graph");
  }
  return Status::Ok();
}

// Pairs of nodes that are not stored in slot order.
template <typename Pairs>
struct SlotPairs {
  const Pairs& pairs;
  const uint32_t* slots;
  float operator()(uint32_t a, uint32_t b) const {
    return pairs(slots[a], slots[b]);
  }
  void Four(uint32_t a, const uint32_t* b, float* out) const
    requires requires { pairs.Four(a, b, out); }
  {
    const uint32_t at[4] = {slots[b[0]], slots[b[1]], slots[b[2]], slots[b[3]]};
    pairs.Four(slots[a], at, out);
  }
  void Prefetch(uint32_t b) const { pairs.Prefetch(slots[b]); }
  void ReadAhead(uint32_t b) const
    requires requires { pairs.ReadAhead(b); }
  {
    pairs.ReadAhead(slots[b]);
  }
};

// Calls fn with the scorer for pairs of nodes.
template <typename Fn>
Result<HnswGraph> VisitNodes(const PackedPairs& pairs,
                             std::span<const uint32_t> slots, Fn&& fn) {
  return pairs.Visit([&](const auto& scorer) -> Result<HnswGraph> {
    if (slots.empty()) return fn(scorer);
    return fn(SlotPairs<std::decay_t<decltype(scorer)>>{scorer, slots.data()});
  });
}

Status Cancelled() { return Status::Unavailable("hnsw build cancelled"); }

}  // namespace

HnswBuilder::HnswBuilder(Metric metric, HnswParams params, uint64_t rng_seed,
                         unsigned threads)
    : metric_(metric),
      params_(params),
      seed_(rng_seed),
      threads_(threads == 0 ? ThreadPool::HardwareThreads() : threads) {}

std::vector<uint32_t> HnswBuilder::SelectNeighborsHeuristic(
    Metric metric, VectorView base,
    const std::vector<std::pair<uint32_t, VectorView>>& candidates,
    uint32_t max_keep) {
  // Score positions, then translate back: ids need not index a vector array.
  std::vector<ScoredNode> ordered;
  ordered.reserve(candidates.size());
  for (uint32_t i = 0; i < candidates.size(); ++i) {
    ordered.push_back({Ordered(Score(metric, base, candidates[i].second)), i});
  }
  std::sort(ordered.begin(), ordered.end(),
            [&](const ScoredNode& a, const ScoredNode& b) {
              return a.score != b.score
                         ? a.score > b.score
                         : candidates[a.id].first < candidates[b.id].first;
            });
  std::vector<uint32_t> selected(std::min<size_t>(max_keep, candidates.size()));
  selected.resize(SelectDiverse(
      ordered.data(), ordered.size(), static_cast<uint32_t>(selected.size()),
      [&](uint32_t a, uint32_t b) {
        return Score(metric, candidates[a].second, candidates[b].second);
      },
      Ordered(Score(metric, base, base)), selected.data()));
  for (uint32_t& s : selected) s = candidates[s].first;
  return selected;
}

Result<HnswGraph> HnswBuilder::Build(
    const std::vector<std::vector<float>>& vectors) {
  std::vector<uint32_t> ordinals(vectors.size());
  for (uint32_t i = 0; i < ordinals.size(); ++i) ordinals[i] = i;
  return Build(vectors, ordinals);
}

Result<HnswGraph> HnswBuilder::Build(
    const std::vector<std::vector<float>>& vectors,
    const std::vector<uint32_t>& row_ordinals) {
  if (vectors.size() != row_ordinals.size()) {
    return Status::InvalidArgument("hnsw build: row_ordinals size mismatch");
  }
  const size_t dim = vectors.empty() ? 1 : vectors[0].size();
  std::vector<float> dense;
  dense.reserve(vectors.size() * dim);
  for (const std::vector<float>& v : vectors) {
    if (v.empty()) {
      return Status::InvalidArgument("hnsw build: empty vector");
    }
    if (v.size() != dim) {
      return Status::InvalidArgument("hnsw build: dimension mismatch");
    }
    dense.insert(dense.end(), v.begin(), v.end());
  }
  auto store = CompactVectorStore::Encode(VectorEncoding::kFloat32,
                                          static_cast<uint32_t>(dim),
                                          dense.data(), vectors.size());
  if (!store.ok()) return store.status();
  return Build(store.value(), row_ordinals);
}

Result<HnswGraph> HnswBuilder::Build(const CompactVectorStore& vectors,
                                     std::vector<uint32_t> row_ordinals,
                                     std::span<const uint32_t> slots) {
  if (auto st = CheckParams(params_); !st.ok()) return st;
  if (row_ordinals.empty()) return HnswGraph(params_);
  const size_t n = slots.empty() ? vectors.size() : slots.size();
  if (auto st = CheckInput(params_, n, row_ordinals.size()); !st.ok())
    return st;

  std::mt19937_64 rng(seed_);
  std::vector<uint8_t> levels(n);
  for (uint8_t& level : levels) level = SampleLevel(params_, rng);
  std::vector<uint32_t> order = InsertionOrder(levels, rng);

  const PackedPairs pairs(metric_, compared_ != nullptr ? *compared_ : vectors);
  return VisitNodes(pairs, slots,
                    [&](const auto& pair_scorer) -> Result<HnswGraph> {
                      GraphBuild<std::decay_t<decltype(pair_scorer)>> build(
                          pair_scorer, params_, threads_, std::move(levels),
                          std::move(order));
                      if (!build.Run(1, cancel_)) return Cancelled();
                      return std::move(build).Take(std::move(row_ordinals));
                    });
}

Result<HnswGraph> HnswBuilder::Extend(const HnswGraph& base,
                                      std::span<const uint32_t> base_slots,
                                      const CompactVectorStore& vectors,
                                      std::vector<uint32_t> row_ordinals,
                                      std::span<const uint32_t> slots) {
  const size_t n = slots.empty() ? vectors.size() : slots.size();
  if (auto st = CheckInput(params_, n, row_ordinals.size()); !st.ok())
    return st;
  if (base_slots.size() != base.node_count()) {
    return Status::InvalidArgument("hnsw build: base_slots size mismatch");
  }

  std::vector<uint32_t> base_of(n, kNone);
  std::vector<uint32_t> order;
  order.reserve(n);
  uint32_t entry = 0;
  for (uint32_t b = 0; b < base_slots.size(); ++b) {
    const uint32_t slot = base_slots[b];
    if (slot == kRemoved) continue;
    if (slot >= n || base_of[slot] != kNone) {
      return Status::InvalidArgument("hnsw build: bad base slot");
    }
    base_of[slot] = b;
    // Highest node; the previous entry point when it is one of several.
    const int above = order.empty() ? 1
                                    : int{base.NodeLevel(b)} -
                                          int{base.NodeLevel(base_of[entry])};
    if (above > 0 || (above == 0 && b == base.entry_point())) entry = slot;
    order.push_back(slot);
  }
  if (order.empty() || base.params().m != params_.m) {
    return Build(vectors, std::move(row_ordinals), slots);
  }
  std::swap(order[0], *std::find(order.begin(), order.end(), entry));
  const auto kept = static_cast<uint32_t>(order.size());

  // The entry point does not move, so nothing may rise above it.
  const uint8_t top = base.NodeLevel(base_of[entry]);
  std::mt19937_64 rng(seed_);
  std::vector<uint8_t> levels(n);
  for (uint32_t slot = 0; slot < n; ++slot) {
    if (base_of[slot] != kNone) {
      levels[slot] = base.NodeLevel(base_of[slot]);
    } else {
      levels[slot] = std::min(SampleLevel(params_, rng), top);
      order.push_back(slot);
    }
  }
  Shuffle(std::span(order).subspan(kept), rng);

  const PackedPairs pairs(metric_, compared_ != nullptr ? *compared_ : vectors);
  return VisitNodes(pairs, slots,
                    [&](const auto& pair_scorer) -> Result<HnswGraph> {
                      GraphBuild<std::decay_t<decltype(pair_scorer)>> build(
                          pair_scorer, params_, threads_, std::move(levels),
                          std::move(order));
                      build.Adopt(base, base_slots, base_of, kept);
                      if (!build.Run(kept, cancel_)) return Cancelled();
                      return std::move(build).Take(std::move(row_ordinals));
                    });
}

}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
