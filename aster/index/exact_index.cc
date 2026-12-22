#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "aster/core/features.h"
#include "aster/core/thread_pool.h"
#include "aster/index/distance.h"
#include "aster/index/packed_scorer.h"
#include "aster/index/topk_heap.h"
#include "aster/index/vector_encoding.h"
#include "aster/index/vector_index.h"

#if defined(ASTER_PROFILE_SERVER) && !defined(ASTER_BAREMETAL)
#define ASTER_PARALLEL_SCAN 1
#include <atomic>
#include <mutex>
#endif

namespace aster {
namespace {

constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

float QueryNorm(Metric metric, VectorView query) {
  return metric == Metric::kCosine ? std::sqrt(Dot(query, query)) : 0.0f;
}

float ScoreRow(Metric metric, VectorView query, float query_norm,
               VectorView vec, float norm) {
  if (metric == Metric::kCosine) {
    return CosineSimilarityPreNorm(query, query_norm, vec, norm);
  }
  return Score(metric, query, vec);
}

// Scores positions [begin, end) into `heap`. slot_of(i) is the store slot of
// position i; positions for which skip(i) holds are left out. Anything scoring
// below `cut` cannot reach the final top-k.
template <typename SlotOf, typename Skip>
void ScanRange(const PackedQuery& query, SlotOf slot_of, Skip skip,
               size_t begin, size_t end, float cut, TopKHeap& heap) {
  query.Visit([&](const auto& scorer) {
    using Scorer = std::decay_t<decltype(scorer)>;
    for (size_t i = begin; i < end; ++i) {
      const uint32_t slot = slot_of(i);
      float score;
      if constexpr (Scorer::kApproximate) {
        float slack;
        const float fast = scorer.WithSlack(slot, &slack);
        if (fast + slack < cut) continue;
        score = query.Precise(slot);
      } else {
        score = scorer(slot);
      }
      if (score < cut || skip(i)) continue;
      heap.Push(score, static_cast<uint32_t>(i));
      if (heap.full()) cut = std::max(cut, heap.threshold());
    }
  });
}

#if defined(ASTER_PARALLEL_SCAN)
// A worker must have this much to read before waking it pays off.
constexpr size_t kBytesPerWorker = size_t{4} << 20;
constexpr size_t kChunkBytes = size_t{1} << 20;
constexpr unsigned kMaxScanWorkers = 8;
#endif

template <typename SlotOf, typename Skip>
std::vector<TopKHeap::Entry> ScanPacked(const PackedQuery& query, size_t n,
                                        size_t stride, uint32_t top_k,
                                        SlotOf slot_of, Skip skip) {
  constexpr float kNone = -std::numeric_limits<float>::infinity();
#if defined(ASTER_PARALLEL_SCAN)
  const size_t bytes = n * stride;
  if (bytes >= 2 * kBytesPerWorker) {
    const unsigned workers = static_cast<unsigned>(
        std::min<size_t>(kMaxScanWorkers, bytes / kBytesPerWorker));
    std::mutex mu;
    TopKHeap best(top_k);
    std::atomic<float> cut{kNone};
    ThreadPool::Shared().ParallelFor(
        n, std::max<size_t>(1, kChunkBytes / stride),
        [&](size_t begin, size_t end) {
          TopKHeap heap(top_k);
          ScanRange(query, slot_of, skip, begin, end,
                    cut.load(std::memory_order_relaxed), heap);
          std::lock_guard lock(mu);
          best.Merge(heap);
          if (best.full()) {
            cut.store(best.threshold(), std::memory_order_relaxed);
          }
        },
        workers - 1);
    return best.TakeSorted();
  }
#else
  (void)stride;
#endif
  TopKHeap heap(top_k);
  ScanRange(query, slot_of, skip, 0, n, kNone, heap);
  return heap.TakeSorted();
}

std::vector<SearchHit> WithIds(const std::vector<Row>& rows,
                               const std::vector<RowHit>& hits) {
  std::vector<SearchHit> out;
  out.reserve(hits.size());
  for (const RowHit& hit : hits) out.push_back({rows[hit.ordinal].id, hit.score});
  return out;
}

// Exact index over a shared row vector (one float copy in Segment::rows).
class ExactIndex final : public VectorIndex {
 public:
  ExactIndex(Metric metric, std::shared_ptr<const std::vector<Row>> rows)
      : metric_(metric), rows_(std::move(rows)) {
    if (!rows_) return;
    live_.reserve(rows_->size());
    for (size_t i = 0; i < rows_->size(); ++i) {
      const Row& row = (*rows_)[i];
      if (row.tombstone || row.vector.empty()) continue;
      live_.push_back(static_cast<uint32_t>(i));
      if (metric_ == Metric::kCosine) {
        norms_.push_back(std::sqrt(Dot(row.vector, row.vector)));
      }
    }
  }

  size_t size() const override { return live_.size(); }

  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t /*ef_search*/,
                                 const RowMask* hidden) const override {
    if (live_.empty() || top_k == 0 || query.empty()) return {};
    const float qnorm = QueryNorm(metric_, query);
    TopKHeap heap(top_k);
    for (size_t j = 0; j < live_.size(); ++j) {
      const std::vector<float>& vec = (*rows_)[live_[j]].vector;
      if (vec.size() != query.size()) continue;  // rows of mixed dimension
      if (hidden != nullptr && hidden->Contains(live_[j])) continue;
      heap.Push(ScoreRow(metric_, query, qnorm, vec,
                         norms_.empty() ? 0.0f : norms_[j]),
                live_[j]);
    }
    std::vector<RowHit> out;
    for (const auto& e : heap.TakeSorted()) out.push_back({e.ordinal, e.score});
    return out;
  }

  std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                uint32_t ef_search) const override {
    if (!rows_) return {};
    return WithIds(*rows_, SearchRows(query, top_k, ef_search, nullptr));
  }

 private:
  Metric metric_;
  std::shared_ptr<const std::vector<Row>> rows_;
  std::vector<uint32_t> live_;
  std::vector<float> norms_;  // parallel to live_ when metric is Cosine
};

// Exact scan over packed codes, in storage order.
class ExactIndexPacked final : public VectorIndex {
 public:
  ExactIndexPacked(Metric metric,
                   std::shared_ptr<const std::vector<Row>> rows,
                   std::shared_ptr<const CompactVectorStore> packed,
                   std::shared_ptr<const std::vector<uint32_t>> live_slots)
      : metric_(metric),
        rows_(std::move(rows)),
        packed_(std::move(packed)),
        live_slots_(std::move(live_slots)) {
    if (!rows_ || !packed_ || !live_slots_) return;
    const size_t n = std::min(rows_->size(), live_slots_->size());
    ordinals_.reserve(n);
    bool dense = true;  // the i-th live row sits in slot i
    for (size_t i = 0; i < n; ++i) {
      const uint32_t slot = (*live_slots_)[i];
      if ((*rows_)[i].tombstone || slot >= packed_->size()) continue;
      dense = dense && slot == ordinals_.size();
      ordinals_.push_back(static_cast<uint32_t>(i));
    }
    live_ = ordinals_.size();
    dense_slots_ = dense;
    // Without tombstones position == ordinal == slot; keep no per-row state.
    if (dense && live_ == rows_->size()) {
      ordinals_ = {};
    } else {
      ordinals_.shrink_to_fit();
    }
  }

  size_t size() const override { return live_; }

  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t /*ef_search*/,
                                 const RowMask* hidden) const override {
    if (live_ == 0 || top_k == 0 || query.empty()) return {};
    const PackedQuery prepared(metric_, *packed_, query);
    if (!prepared.ok()) return {};
    const auto skip = [this, hidden](size_t i) {
      return hidden != nullptr && hidden->Contains(OrdinalAt(i));
    };
    std::vector<TopKHeap::Entry> best;
    if (dense_slots_) {
      best = ScanPacked(prepared, live_, packed_->stride(), top_k,
                        [](size_t i) { return static_cast<uint32_t>(i); },
                        skip);
    } else {
      best = ScanPacked(prepared, live_, packed_->stride(), top_k,
                        [this](size_t i) {
                          return (*live_slots_)[OrdinalAt(i)];
                        },
                        skip);
    }
    std::vector<RowHit> out;
    out.reserve(best.size());
    for (const auto& e : best) out.push_back({OrdinalAt(e.ordinal), e.score});
    return out;
  }

  std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                uint32_t ef_search) const override {
    if (!rows_) return {};
    return WithIds(*rows_, SearchRows(query, top_k, ef_search, nullptr));
  }

 private:
  uint32_t OrdinalAt(size_t i) const {
    return ordinals_.empty() ? static_cast<uint32_t>(i) : ordinals_[i];
  }

  Metric metric_;
  std::shared_ptr<const std::vector<Row>> rows_;
  std::shared_ptr<const CompactVectorStore> packed_;
  std::shared_ptr<const std::vector<uint32_t>> live_slots_;
  size_t live_ = 0;
  bool dense_slots_ = false;
  std::vector<uint32_t> ordinals_;  // live rows; empty when it is the identity
};

}  // namespace

std::unique_ptr<VectorIndex> BuildExactIndex(Metric metric,
                                             std::vector<IndexEntry> entries) {
  auto rows = std::make_shared<std::vector<Row>>();
  rows->reserve(entries.size());
  for (auto& e : entries) {
    Row row;
    row.id = std::move(e.id);
    row.vector.assign(e.vector.begin(), e.vector.end());
    rows->push_back(std::move(row));
  }
  return std::make_unique<ExactIndex>(metric, std::move(rows));
}

std::unique_ptr<VectorIndex> BuildExactIndex(
    Metric metric, std::shared_ptr<const std::vector<Row>> rows) {
  return std::make_unique<ExactIndex>(metric, std::move(rows));
}

std::unique_ptr<VectorIndex> BuildExactIndex(
    Metric metric, std::shared_ptr<const std::vector<Row>> rows,
    std::shared_ptr<const CompactVectorStore> packed,
    std::shared_ptr<const std::vector<uint32_t>> live_slots) {
  return std::make_unique<ExactIndexPacked>(metric, std::move(rows),
                                            std::move(packed),
                                            std::move(live_slots));
}

std::vector<RowHit> ExactSearchOrdinals(
    Metric metric, const std::vector<Row>& rows,
    const CompactVectorStore* packed, const std::vector<uint32_t>* live_slots,
    std::span<const uint32_t> ordinals, VectorView query, uint32_t top_k,
    const RowMask* hidden) {
  if (ordinals.empty() || top_k == 0 || query.empty()) return {};
  const auto skip = [hidden](uint32_t ord) {
    return hidden != nullptr && hidden->Contains(ord);
  };
  std::vector<RowHit> out;

  if (packed != nullptr && live_slots != nullptr) {
    const PackedQuery prepared(metric, *packed, query);
    if (!prepared.ok()) return {};
    std::vector<uint32_t> live;
    live.reserve(ordinals.size());
    for (uint32_t ord : ordinals) {
      if (ord < live_slots->size() && (*live_slots)[ord] != kNoSlot) {
        live.push_back(ord);
      }
    }
    const auto best = ScanPacked(
        prepared, live.size(), packed->stride(), top_k,
        [&](size_t i) { return (*live_slots)[live[i]]; },
        [&](size_t i) { return skip(live[i]); });
    out.reserve(best.size());
    for (const auto& e : best) out.push_back({live[e.ordinal], e.score});
    return out;
  }

  const float qnorm = QueryNorm(metric, query);
  TopKHeap heap(top_k);
  for (uint32_t ord : ordinals) {
    if (ord >= rows.size()) continue;
    const Row& row = rows[ord];
    if (row.tombstone || row.vector.size() != query.size() || skip(ord)) {
      continue;
    }
    const float norm = metric == Metric::kCosine
                           ? std::sqrt(Dot(row.vector, row.vector))
                           : 0.0f;
    heap.Push(ScoreRow(metric, query, qnorm, row.vector, norm), ord);
  }
  for (const auto& e : heap.TakeSorted()) out.push_back({e.ordinal, e.score});
  return out;
}

}  // namespace aster
