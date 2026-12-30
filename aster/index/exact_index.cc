// The exact indexes of vector_index.h: scans over float rows or packed codes. A
// large scan of codes is split into chunks for several threads. The result does
// not depend on that, as TopKHeap orders hits totally.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "aster/core/disk_reads.h"
#include "aster/core/features.h"
#include "aster/core/memory.h"
#include "aster/core/stop.h"
#include "aster/core/thread_pool.h"
#include "aster/core/topk_heap.h"
#include "aster/index/vector_index.h"
#include "aster/vector/distance.h"
#include "aster/vector/packed_scorer.h"
#include "aster/vector/vector_encoding.h"

#if defined(ASTER_PROFILE_SERVER) && !defined(ASTER_BAREMETAL)
#define ASTER_PARALLEL_SCAN 1
#include <mutex>
#endif

namespace aster {
namespace {

// In live_slots: the row has no vector.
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

bool LeftOut(uint32_t row, const RowMask* hidden, const JointScan* joint) {
  if (hidden != nullptr && hidden->Contains(row)) return true;
  return joint != nullptr && joint->counts && !joint->counts(row);
}

// Collects the best rows of a scan over float vectors.
class FloatScan {
 public:
  FloatScan(uint32_t top_k, const RowMask* hidden, const JointScan* joint)
      : heap_(top_k), hidden_(hidden), joint_(joint) {}

  void Add(float score, uint32_t row) {
    // The cheapest test first: few rows score high enough for the others.
    if (heap_.full() && score < heap_.threshold()) return;
    if (joint_ != nullptr && score < joint_->cut->value()) return;
    if (LeftOut(row, hidden_, joint_)) return;
    heap_.Push(score, row);
    if (joint_ != nullptr && heap_.full()) {
      joint_->cut->Raise(heap_.threshold());
    }
  }
  std::vector<RowHit> Take() {
    std::vector<RowHit> out;
    for (const auto& e : heap_.TakeSorted()) {
      out.push_back({e.ordinal, e.score});
    }
    return out;
  }

 private:
  TopKHeap heap_;
  const RowMask* hidden_;
  const JointScan* joint_;
};

// Scores positions [begin, end) into `heap`. slot_of(i) is the store slot of
// position i; positions for which skip(i) holds are left out. Anything scoring
// below `shared` cannot reach the final top-k; a full heap raises it.
template <typename SlotOf, typename Skip>
void ScanRange(const PackedQuery& query, size_t stride, SlotOf slot_of,
               Skip skip, size_t begin, size_t end, SharedCut& shared,
               TopKHeap& heap) {
  float cut = shared.value();
  query.Visit([&](const auto& scorer) {
    using Scorer = std::decay_t<decltype(scorer)>;
    const auto add = [&](size_t i, float score) {
      if (score < cut || skip(i)) return;
      heap.Push(score, static_cast<uint32_t>(i));
      if (heap.full()) cut = std::max(cut, heap.threshold());
    };
    // Block by block, to ask for each of them at once when the vectors come
    // from the disk.
    constexpr size_t kBlockBytes = size_t{256} << 10;
    const size_t block = std::max<size_t>(1, kBlockBytes / stride);
    DiskReads& reads = DiskReads::OfThread();
    for (size_t next = begin; next < end;) {
      const size_t at = next;
      next = std::min(end, at + block);
      cut = std::max(cut, shared.value());
      if constexpr (requires { scorer.ReadAhead(uint32_t{0}, size_t{1}); }) {
        if (reads.active()) {
          const uint32_t first = slot_of(at);
          if (slot_of(next - 1) - first == next - 1 - at) {  // no gaps
            scorer.ReadAhead(first, next - at);
          } else {
            for (size_t i = at; i < next; ++i) scorer.ReadAhead(slot_of(i));
          }
        }
      }
      if constexpr (Scorer::kApproximate) {
        // `slack` bounds the error of the fast score, so a row is skipped only
        // if it cannot reach the cut: the scan stays exact. Written so that NaN
        // is not skipped.
        for (size_t i = at; i < next; ++i) {
          const uint32_t slot = slot_of(i);
          float slack;
          const float fast = scorer.WithSlack(slot, &slack);
          if (!(fast + slack < cut)) add(i, query.Precise(slot));
        }
      } else {
        packed_internal::ScoreEach(scorer, slot_of, at, next, add);
      }
      if (heap.full()) shared.Raise(heap.threshold());
      reads.Update((next - at) * stride / 4096 / 4 + 1);
    }
  });
}

#if defined(ASTER_PARALLEL_SCAN)
// A worker must have this much to read before waking it pays off.
constexpr size_t kBytesPerWorker = size_t{4} << 20;
constexpr size_t kChunkBytes = size_t{1} << 20;
constexpr unsigned kMaxScanWorkers = 8;
#endif

// Best top_k of positions [0, n), best first. `stride` is the bytes read per
// position, by which the scan decides on the number of threads. `joint_cut` is
// null for a scan on its own.
template <typename SlotOf, typename Skip>
std::vector<TopKHeap::Entry> ScanPacked(const PackedQuery& query, size_t n,
                                        size_t stride, uint32_t top_k,
                                        SlotOf slot_of, Skip skip,
                                        SharedCut* joint_cut) {
  SharedCut own_cut;
  SharedCut& cut = joint_cut != nullptr ? *joint_cut : own_cut;
#if defined(ASTER_PARALLEL_SCAN)
  const size_t bytes = n * stride;
  if (bytes >= 2 * kBytesPerWorker) {
    const unsigned workers = static_cast<unsigned>(
        std::min<size_t>(kMaxScanWorkers, bytes / kBytesPerWorker));
    std::mutex mu;
    TopKHeap best(top_k);
    // Taken here: helper threads have no ScopedStop of their own.
    const std::atomic<bool>* const stop = ScopedStop::Current();
    ThreadPool::Shared().ParallelFor(
        n, std::max<size_t>(1, kChunkBytes / stride),
        [&](size_t begin, size_t end) {
          if (stop != nullptr && stop->load(std::memory_order_relaxed)) return;
          TopKHeap heap(top_k);
          ScanRange(query, stride, slot_of, skip, begin, end, cut, heap);
          std::lock_guard lock(mu);
          best.Merge(heap);
          if (best.full()) cut.Raise(best.threshold());
        },
        workers - 1);
    return best.TakeSorted();
  }
#endif
  TopKHeap heap(top_k);
  ScanRange(query, stride, slot_of, skip, 0, n, cut, heap);
  return heap.TakeSorted();
}

std::vector<SearchHit> WithIds(const RowTable& rows,
                               const std::vector<RowHit>& hits) {
  std::vector<SearchHit> out;
  out.reserve(hits.size());
  for (const RowHit& hit : hits) {
    out.push_back({RowId(rows.id(hit.ordinal)), hit.score});
  }
  return out;
}

// Exact index over rows that hold their own vectors.
class ExactIndex final : public VectorIndex {
 public:
  ExactIndex(Metric metric, std::shared_ptr<const RowTable> rows)
      : metric_(metric), rows_(std::move(rows)) {
    if (!rows_) return;
    live_.reserve(rows_->size());
    for (uint32_t i = 0; i < rows_->size(); ++i) {
      const VectorView v = rows_->vector(i);
      if (rows_->tombstone(i) || v.empty()) continue;
      live_.push_back(i);
      if (metric_ == Metric::kCosine) norms_.push_back(std::sqrt(Dot(v, v)));
    }
  }

  size_t size() const override { return live_.size(); }

  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t /*ef_search*/, const RowMask* hidden,
                                 const JointScan* joint) const override {
    if (joint != nullptr) top_k = joint->top_k;
    if (live_.empty() || top_k == 0 || query.empty()) return {};
    const float qnorm = QueryNorm(metric_, query);
    FloatScan scan(top_k, hidden, joint);
    for (size_t j = 0; j < live_.size(); ++j) {
      const VectorView vec = rows_->vector(live_[j]);
      if (vec.size() != query.size()) continue;  // rows of mixed dimension
      scan.Add(ScoreRow(metric_, query, qnorm, vec,
                        norms_.empty() ? 0.0f : norms_[j]),
               live_[j]);
    }
    return scan.Take();
  }

  std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                uint32_t ef_search) const override {
    if (!rows_) return {};
    return WithIds(*rows_,
                   SearchRows(query, top_k, ef_search, nullptr, nullptr));
  }

 private:
  Metric metric_;
  std::shared_ptr<const RowTable> rows_;
  std::vector<uint32_t> live_;
  std::vector<float> norms_;  // parallel to live_ when metric is Cosine
};

// Exact scan over packed codes, in storage order.
class ExactIndexPacked final : public VectorIndex {
 public:
  ExactIndexPacked(Metric metric, std::shared_ptr<const RowTable> rows,
                   std::shared_ptr<const CompactVectorStore> packed,
                   std::shared_ptr<const std::vector<uint32_t>> live_slots)
      : metric_(metric),
        rows_(std::move(rows)),
        packed_(std::move(packed)),
        live_slots_(std::move(live_slots)) {
    if (!rows_ || !packed_ || !live_slots_) return;
    const size_t n = std::min<size_t>(rows_->size(), live_slots_->size());
    ordinals_.reserve(n);
    bool dense = true;  // the i-th live row sits in slot i
    for (size_t i = 0; i < n; ++i) {
      const uint32_t slot = (*live_slots_)[i];
      // Tombstones have no slot.
      if (slot >= packed_->size()) continue;
      dense = dense && slot == ordinals_.size();
      ordinals_.push_back(static_cast<uint32_t>(i));
    }
    live_ = ordinals_.size();
    dense_slots_ = dense;
    // Without tombstones position == ordinal == slot; keep no per-row state.
    if (dense && live_ == rows_->size()) {
      FreeStorage(ordinals_);
    } else {
      ordinals_.shrink_to_fit();
    }
  }

  size_t size() const override { return live_; }

  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t /*ef_search*/, const RowMask* hidden,
                                 const JointScan* joint) const override {
    if (joint != nullptr) top_k = joint->top_k;
    if (live_ == 0 || top_k == 0 || query.empty()) return {};
    const PackedQuery prepared(metric_, *packed_, query);
    if (!prepared.ok()) return {};
    const auto skip = [this, hidden, joint](size_t i) {
      return LeftOut(OrdinalAt(i), hidden, joint);
    };
    SharedCut* const cut = joint != nullptr ? joint->cut : nullptr;
    std::vector<TopKHeap::Entry> best;
    if (dense_slots_) {
      best = ScanPacked(
          prepared, live_, packed_->stride(), top_k,
          [](size_t i) { return static_cast<uint32_t>(i); }, skip, cut);
    } else {
      best = ScanPacked(
          prepared, live_, packed_->stride(), top_k,
          [this](size_t i) { return (*live_slots_)[OrdinalAt(i)]; }, skip, cut);
    }
    std::vector<RowHit> out;
    out.reserve(best.size());
    for (const auto& e : best) out.push_back({OrdinalAt(e.ordinal), e.score});
    return out;
  }

  std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                uint32_t ef_search) const override {
    if (!rows_) return {};
    return WithIds(*rows_,
                   SearchRows(query, top_k, ef_search, nullptr, nullptr));
  }

 private:
  uint32_t OrdinalAt(size_t i) const {
    return ordinals_.empty() ? static_cast<uint32_t>(i) : ordinals_[i];
  }

  Metric metric_;
  std::shared_ptr<const RowTable> rows_;
  std::shared_ptr<const CompactVectorStore> packed_;
  std::shared_ptr<const std::vector<uint32_t>> live_slots_;
  size_t live_ = 0;
  bool dense_slots_ = false;
  std::vector<uint32_t> ordinals_;  // live rows; empty when it is the identity
};

}  // namespace

std::unique_ptr<VectorIndex> BuildExactIndex(Metric metric,
                                             std::vector<IndexEntry> entries) {
  std::vector<Row> rows;
  rows.reserve(entries.size());
  for (auto& e : entries) {
    Row row;
    row.id = std::move(e.id);
    row.vector.assign(e.vector.begin(), e.vector.end());
    rows.push_back(std::move(row));
  }
  auto table = RowTable::FromRows(std::move(rows));
  if (!table.ok()) return nullptr;
  return std::make_unique<ExactIndex>(metric, std::move(table).value());
}

std::unique_ptr<VectorIndex> BuildExactIndex(
    Metric metric, std::shared_ptr<const RowTable> rows) {
  return std::make_unique<ExactIndex>(metric, std::move(rows));
}

std::unique_ptr<VectorIndex> BuildExactIndex(
    Metric metric, std::shared_ptr<const RowTable> rows,
    std::shared_ptr<const CompactVectorStore> packed,
    std::shared_ptr<const std::vector<uint32_t>> live_slots) {
  return std::make_unique<ExactIndexPacked>(
      metric, std::move(rows), std::move(packed), std::move(live_slots));
}

std::vector<RowHit> ExactSearchOrdinals(Metric metric, const RowTable& rows,
                                        const CompactVectorStore* packed,
                                        const std::vector<uint32_t>* live_slots,
                                        std::span<const uint32_t> ordinals,
                                        VectorView query, uint32_t top_k,
                                        const RowMask* hidden,
                                        const JointScan* joint) {
  if (joint != nullptr) top_k = joint->top_k;
  if (ordinals.empty() || top_k == 0 || query.empty()) return {};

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
        [&](size_t i) { return LeftOut(live[i], hidden, joint); },
        joint != nullptr ? joint->cut : nullptr);
    std::vector<RowHit> out;
    out.reserve(best.size());
    for (const auto& e : best) out.push_back({live[e.ordinal], e.score});
    return out;
  }

  const float qnorm = QueryNorm(metric, query);
  FloatScan scan(top_k, hidden, joint);
  for (uint32_t ord : ordinals) {
    if (ord >= rows.size()) continue;
    const VectorView v = rows.vector(ord);
    if (rows.tombstone(ord) || v.size() != query.size()) continue;
    const float norm = metric == Metric::kCosine ? std::sqrt(Dot(v, v)) : 0.0f;
    scan.Add(ScoreRow(metric, query, qnorm, v, norm), ord);
  }
  return scan.Take();
}

}  // namespace aster
