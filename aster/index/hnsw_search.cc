// HnswIndex joins a graph with the packed vectors of a segment. Three
// numberings meet here: nodes of the graph, slots of the vector store, and
// ordinals of rows.

#include "aster/index/hnsw_search.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include "aster/core/memory.h"
#include "aster/core/topk_heap.h"
#include "aster/index/hnsw_build.h"
#include "aster/index/hnsw_search_layer.h"
#include "aster/index/vector_index.h"
#include "aster/vector/packed_scorer.h"

namespace aster {
namespace {

using hnsw_internal::BuildNormCache;
using hnsw_internal::kBruteForceThreshold;
using hnsw_internal::QueryNorm;
using hnsw_internal::RowVectorScorer;
using hnsw_internal::ScoredNode;
using hnsw_internal::SearchLayers;
using hnsw_internal::SearchScratch;
using hnsw_internal::ThreadScratch;

// In live_slots: the row has no vector.
constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

// Beam width for a query. Never beyond the graph: buffers are sized by it.
uint32_t EffectiveEf(const HnswGraph& graph, uint32_t top_k, uint32_t ef) {
  return std::min(
      std::max(ef == 0 ? graph.params().ef_search_default : ef, top_k),
      graph.node_count());
}

struct GraphLinks {
  const HnswGraph& graph;
  NeighborList operator()(uint32_t node, uint16_t layer) const {
    return graph.Neighbors(node, layer);
  }
  void Prefetch(uint32_t node) const { graph.PrefetchNeighbors(node); }
  void ReadAhead(uint32_t node) const { graph.ReadAheadNeighbors(node); }
};

// Best `keep` nodes by `scorer`, best first. Scans small graphs, walks others.
template <typename Scorer>
std::vector<ScoredNode> SearchGraph(const HnswGraph& graph,
                                    const Scorer& scorer, uint32_t keep,
                                    uint32_t ef) {
  std::vector<ScoredNode> out;
  if (graph.node_count() <= kBruteForceThreshold) {
    TopKHeap heap(keep);
    for (uint32_t node = 0; node < graph.node_count(); ++node) {
      heap.Push(scorer(node), node);
    }
    for (const auto& e : heap.TakeSorted()) out.push_back({e.score, e.ordinal});
    return out;
  }
  SearchScratch& scratch = ThreadScratch();
  SearchLayers(scorer, GraphLinks{graph}, graph.node_count(),
               graph.entry_point(), graph.max_level(), ef, scratch);
  out.reserve(std::min<size_t>(keep, scratch.pool.size()));
  for (size_t i = 0; i < scratch.pool.size() && i < keep; ++i) {
    out.push_back(scratch.pool[i]);
  }
  return out;
}

// Adapts a packed-slot scorer to graph nodes.
template <typename Scorer>
struct NodeScorer {
  const Scorer& scorer;
  const uint32_t* slots;  // null: node i is slot i

  uint32_t SlotOf(uint32_t node) const {
    return slots == nullptr ? node : slots[node];
  }
  float operator()(uint32_t node) const { return scorer(SlotOf(node)); }
  void Four(const uint32_t* nodes, float* out) const
    requires requires { scorer.Four(nodes, out); }
  {
    const uint32_t at[4] = {SlotOf(nodes[0]), SlotOf(nodes[1]),
                            SlotOf(nodes[2]), SlotOf(nodes[3])};
    scorer.Four(at, out);
  }
  void Prefetch(uint32_t node) const { scorer.Prefetch(SlotOf(node)); }
  void ReadAhead(uint32_t node) const
    requires requires { scorer.ReadAhead(node); }
  {
    scorer.ReadAhead(SlotOf(node));
  }
};

class HnswIndex final : public VectorIndex {
 public:
  // RowOrdinal(node) of `graph` indexes `rows`; `node_slots` is empty when
  // node i is stored in slot i.
  HnswIndex(Metric metric, HnswGraph graph,
            std::shared_ptr<const RowTable> rows,
            std::shared_ptr<const CompactVectorStore> vectors,
            std::vector<uint32_t> node_slots)
      : metric_(metric),
        graph_(std::move(graph)),
        rows_(std::move(rows)),
        vectors_(std::move(vectors)),
        node_slots_(std::move(node_slots)) {
    graph_.ShrinkToFit();
  }

  size_t size() const override { return graph_.node_count(); }
  const HnswGraph* graph() const override { return &graph_; }

  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t ef_search, const RowMask* hidden,
                                 const JointScan* /*joint*/) const override {
    top_k = std::min(top_k, graph_.node_count());
    if (top_k == 0) return {};
    const PackedQuery prepared(metric_, *vectors_, query);
    if (!prepared.ok()) return {};

    uint32_t ef = EffectiveEf(graph_, top_k, ef_search);
    std::vector<ScoredNode> nodes = Nearest(prepared, top_k, ef, hidden);
    // Hidden nodes take up places in the beam. Widen it while they leave too
    // few results.
    while (hidden != nullptr && nodes.size() < top_k &&
           ef < graph_.node_count()) {
      ef = static_cast<uint32_t>(
          std::min<uint64_t>(uint64_t{ef} * 4, graph_.node_count()));
      nodes = Nearest(prepared, top_k, ef, hidden);
    }

    return Hits(nodes);
  }

  std::optional<std::vector<RowHit>> SearchAdmitted(
      VectorView query, uint32_t top_k, uint32_t beam, uint32_t enough,
      const std::function<bool(uint32_t)>& admit) const override {
    const PackedQuery prepared(metric_, *vectors_, query);
    if (top_k == 0 || !prepared.ok()) return std::nullopt;
    beam = std::min(beam, graph_.node_count());
    const uint32_t keep = Spare(prepared, top_k);
    enough = std::max(enough, top_k);
    const size_t collect = std::max(enough, keep);
    // The walk itself ignores `admit`: leaving out nodes would cut the paths
    // that lead through them.
    std::vector<ScoredNode> nodes = Walk(prepared, beam, beam);
    size_t accepted = 0;
    for (size_t i = 0; i < nodes.size() && accepted < collect; ++i) {
      if (admit(graph_.RowOrdinal(nodes[i].id))) nodes[accepted++] = nodes[i];
    }
    if (accepted < enough) return std::nullopt;
    nodes.resize(std::min<size_t>(accepted, keep));
    Refine(prepared, top_k, nodes);
    return Hits(nodes);
  }

  std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                uint32_t ef_search) const override {
    std::vector<SearchHit> hits;
    for (const RowHit& hit :
         SearchRows(query, top_k, ef_search, nullptr, nullptr)) {
      hits.push_back({RowId(rows_->id(hit.ordinal)), hit.score});
    }
    return hits;
  }

 private:
  std::vector<RowHit> Hits(const std::vector<ScoredNode>& nodes) const {
    std::vector<RowHit> hits;
    hits.reserve(nodes.size());
    for (const ScoredNode& n : nodes) {
      hits.push_back({graph_.RowOrdinal(n.id), n.score});
    }
    return hits;
  }

  // With a rounded query the order of near-ties is uncertain, so rescore a few
  // more candidates than requested.
  static uint32_t Spare(const PackedQuery& prepared, uint32_t top_k) {
    return prepared.approximate() ? top_k + top_k / 2 + 8 : top_k;
  }

  uint32_t SlotOf(uint32_t node) const {
    return node_slots_.empty() ? node : node_slots_[node];
  }

  // Best `keep` nodes with fast scores, from a beam of `ef`.
  std::vector<ScoredNode> Walk(const PackedQuery& prepared, uint32_t keep,
                               uint32_t ef) const {
    const uint32_t* slots = node_slots_.empty() ? nullptr : node_slots_.data();
    return prepared.Visit([&](const auto& scorer) {
      return SearchGraph(
          graph_, NodeScorer<std::decay_t<decltype(scorer)>>{scorer, slots},
          keep, ef);
    });
  }

  // Exact scores for approximate ones, and the best top_k by them.
  void Refine(const PackedQuery& prepared, uint32_t top_k,
              std::vector<ScoredNode>& nodes) const {
    if (!prepared.approximate()) return;
    for (ScoredNode& n : nodes) n.score = prepared.Precise(SlotOf(n.id));
    std::sort(nodes.begin(), nodes.end(), hnsw_internal::Better);
    if (nodes.size() > top_k) nodes.resize(top_k);
  }

  // Best top_k nodes that are not hidden, among those in a beam of `ef`. May be
  // fewer when much of the beam is hidden.
  std::vector<ScoredNode> Nearest(const PackedQuery& prepared, uint32_t top_k,
                                  uint32_t ef, const RowMask* hidden) const {
    const uint32_t keep = Spare(prepared, top_k);
    std::vector<ScoredNode> nodes =
        Walk(prepared, hidden == nullptr ? keep : ef, ef);
    if (hidden != nullptr) {
      std::erase_if(nodes, [&](const ScoredNode& n) {
        return hidden->Contains(graph_.RowOrdinal(n.id));
      });
      if (nodes.size() > keep) nodes.resize(keep);
    }
    Refine(prepared, top_k, nodes);
    return nodes;
  }

  Metric metric_;
  HnswGraph graph_;
  std::shared_ptr<const RowTable> rows_;
  std::shared_ptr<const CompactVectorStore> vectors_;
  std::vector<uint32_t> node_slots_;  // empty: node i is in slot i
};

// Copies one float vector per node into a dense store. Null when dimensions
// differ.
std::shared_ptr<const CompactVectorStore> PackFloat32(
    const std::vector<VectorView>& vectors) {
  const size_t dim = vectors.empty() ? 1 : vectors[0].size();
  std::vector<float> dense;
  dense.reserve(vectors.size() * dim);
  for (const VectorView& v : vectors) {
    if (v.empty() || v.size() != dim) return nullptr;
    dense.insert(dense.end(), v.begin(), v.end());
  }
  auto store = CompactVectorStore::Encode(VectorEncoding::kFloat32,
                                          static_cast<uint32_t>(dim),
                                          dense.data(), vectors.size());
  if (!store.ok()) return nullptr;
  return std::make_shared<CompactVectorStore>(std::move(store).value());
}

// Index over float vectors; vectors[i] belongs to row ordinals[i] of the rows
// named by `ids`. Null when a graph cannot be built.
std::unique_ptr<VectorIndex> BuildOver(Metric metric, const HnswParams& params,
                                       uint64_t rng_seed,
                                       const std::vector<VectorView>& vectors,
                                       std::vector<uint32_t> ordinals,
                                       std::vector<RowId> ids) {
  auto store = PackFloat32(vectors);
  if (store == nullptr) return nullptr;
  auto built =
      HnswBuilder(metric, params, rng_seed).Build(*store, std::move(ordinals));
  if (!built.ok()) return nullptr;
  RowTableBuilder rows;
  rows.Reserve(ids.size());
  for (const RowId& id : ids) rows.Add(id, {}, false, {});
  auto table = std::move(rows).Finish();
  if (!table.ok()) return nullptr;
  return std::make_unique<HnswIndex>(metric, std::move(built).value(),
                                     std::move(table).value(), std::move(store),
                                     std::vector<uint32_t>{});
}

}  // namespace

std::unique_ptr<VectorIndex> LoadHnswIndexFromGraph(
    Metric metric, HnswGraph graph, std::shared_ptr<const RowTable> rows,
    std::shared_ptr<const CompactVectorStore> packed,
    std::shared_ptr<const std::vector<uint32_t>> live_slots) {
  if (rows == nullptr) return nullptr;
  const uint32_t n = graph.node_count();
  if (packed == nullptr || live_slots == nullptr) {
    // Unpacked rows: gather the vectors into a dense store, node by node.
    std::vector<VectorView> vectors;
    vectors.reserve(n);
    for (uint32_t node = 0; node < n; ++node) {
      const uint32_t ord = graph.RowOrdinal(node);
      if (ord >= rows->size()) return nullptr;
      const VectorView v = rows->vector(ord);
      if (rows->tombstone(ord) || v.empty()) return nullptr;
      vectors.emplace_back(v);
    }
    auto store = PackFloat32(vectors);
    if (store == nullptr) return nullptr;
    return std::make_unique<HnswIndex>(metric, std::move(graph),
                                       std::move(rows), std::move(store),
                                       std::vector<uint32_t>{});
  }

  std::vector<uint32_t> node_slots(n);
  bool identity = true;
  for (uint32_t node = 0; node < n; ++node) {
    const uint32_t ord = graph.RowOrdinal(node);
    if (ord >= rows->size() || ord >= live_slots->size()) return nullptr;
    const uint32_t slot = (*live_slots)[ord];
    // Tombstones have no slot.
    if (slot == kNoSlot || slot >= packed->size()) return nullptr;
    node_slots[node] = slot;
    identity = identity && slot == node;
  }
  if (identity) FreeStorage(node_slots);
  return std::make_unique<HnswIndex>(metric, std::move(graph), std::move(rows),
                                     std::move(packed), std::move(node_slots));
}

std::unique_ptr<VectorIndex> LoadHnswIndexFromGraph(
    Metric metric, HnswGraph graph, const std::vector<Row>& rows) {
  auto table = RowTable::FromRows(rows);
  if (!table.ok()) return nullptr;
  return LoadHnswIndexFromGraph(metric, std::move(graph),
                                std::move(table).value());
}

std::vector<std::pair<uint32_t, float>> HnswSearch(
    Metric metric, const HnswGraph& graph,
    const std::vector<std::vector<float>>& vectors,
    const std::vector<float>& norms, VectorView query, uint32_t top_k,
    uint32_t ef_search) {
  if (graph.node_count() == 0 || top_k == 0 || query.empty()) return {};
  if (vectors.size() != graph.node_count()) return {};
  if (metric == Metric::kCosine && norms.size() != vectors.size()) return {};
  top_k = std::min(top_k, graph.node_count());

  const RowVectorScorer scorer{metric, vectors, norms, query,
                               QueryNorm(metric, query)};
  std::vector<std::pair<uint32_t, float>> out;
  for (const ScoredNode& n : SearchGraph(
           graph, scorer, top_k, EffectiveEf(graph, top_k, ef_search))) {
    out.emplace_back(n.id, n.score);
  }
  return out;
}

std::vector<std::pair<uint32_t, float>> HnswSearch(
    Metric metric, const HnswGraph& graph,
    const std::vector<std::vector<float>>& vectors, VectorView query,
    uint32_t top_k, uint32_t ef_search) {
  return HnswSearch(metric, graph, vectors, BuildNormCache(metric, vectors),
                    query, top_k, ef_search);
}

std::unique_ptr<VectorIndex> BuildHnswIndex(Metric metric, HnswParams params,
                                            std::vector<IndexEntry> entries,
                                            uint64_t rng_seed) {
  std::vector<RowId> ids;
  std::vector<VectorView> vectors;
  std::vector<uint32_t> ordinals;
  for (IndexEntry& e : entries) {
    ordinals.push_back(static_cast<uint32_t>(ids.size()));
    ids.push_back(std::move(e.id));
    vectors.push_back(e.vector);
  }
  return BuildOver(metric, params, rng_seed, vectors, std::move(ordinals),
                   std::move(ids));
}

std::unique_ptr<VectorIndex> RebuildHnswFromLiveRows(
    Metric metric, HnswParams params, const std::vector<Row>& rows,
    uint64_t rng_seed) {
  std::vector<RowId> ids;
  std::vector<VectorView> vectors;
  std::vector<uint32_t> ordinals;
  ids.reserve(rows.size());
  for (const Row& row : rows) {
    if (!row.tombstone && !row.vector.empty()) {
      ordinals.push_back(static_cast<uint32_t>(ids.size()));
      vectors.push_back(row.vector);
    }
    ids.push_back(row.id);
  }
  return BuildOver(metric, params, rng_seed, vectors, std::move(ordinals),
                   std::move(ids));
}

}  // namespace aster

#else  // !ASTER_ENABLE_HNSW

namespace aster {
namespace {
[[maybe_unused]] constexpr int kHnswSearchDisabledStub = 0;
}  // namespace
}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
