// Build: k-means on a sample, then every vector goes to its nearest centroid.
// In memory the index is the body of its file (docs/ivf-format.md), so that a
// mapped file and a fresh build are read the same way.

#include "aster/index/ivf.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <type_traits>
#include <utility>

#include "aster/core/crc32.h"
#include "aster/core/disk_reads.h"
#include "aster/core/thread_pool.h"
#include "aster/core/topk_heap.h"
#include "aster/vector/distance.h"
#include "aster/vector/packed_scorer.h"

namespace aster {
namespace {

constexpr uint32_t kMagic = 0x41495646u;  // AIVF
constexpr uint32_t kFormatVersion = 1;
constexpr size_t kHeaderWords = 16;
constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

constexpr int kRounds = 10;                           // of k-means
constexpr size_t kSamplePerList = 64;                 // vectors to train on
constexpr size_t kMaxSampleBytes = size_t{32} << 20;  // of them, as floats

// What centroids are compared by. Rows are grouped with plain k-means, whose
// centroids are means; cosine and Jaccard ignore a vector's length, so theirs
// are scaled to length 1.
bool IgnoresLength(Metric metric) {
  return metric == Metric::kCosine || metric == Metric::kJaccard;
}
Metric GroupingMetric(Metric metric) {
  if (IgnoresLength(metric)) return Metric::kDot;
  return metric == Metric::kL1 ? Metric::kL1 : Metric::kL2;
}
// The lists to read for a dot product are those pointing the query's way.
Metric ProbingMetric(Metric metric) {
  return metric == Metric::kDot ? Metric::kDot : GroupingMetric(metric);
}

void ScaleToUnit(std::span<float> v) {
  const float norm = std::sqrt(Dot(v, v));
  if (norm > 0.0f) {
    for (float& x : v) x /= norm;
  }
}

// Position of the row in `centroids` nearest to v. `sign` is -1 for kernels
// that return a distance.
uint32_t Nearest(FloatKernel kernel, float sign, const float* centroids,
                 uint32_t count, std::span<const float> v) {
  uint32_t best = 0;
  float best_score = -std::numeric_limits<float>::infinity();
  for (uint32_t c = 0; c < count; ++c) {
    const float score =
        sign * kernel(centroids + size_t{c} * v.size(), v.data(), v.size());
    if (score > best_score) {
      best_score = score;
      best = c;
    }
  }
  return best;
}

// The same answer as Nearest, when `previous` was it before some centroids
// moved: a centroid that stayed scores as it did then, so only the previous one
// and those in `changed` (ascending) can be nearest now. `moved` flags them.
uint32_t NearestAgain(FloatKernel kernel, float sign, const float* centroids,
                      uint32_t count, std::span<const float> v,
                      uint32_t previous, const std::vector<uint8_t>& moved,
                      const std::vector<uint32_t>& changed) {
  const auto score = [&](uint32_t c) {
    return sign * kernel(centroids + size_t{c} * v.size(), v.data(), v.size());
  };
  // Where most moved, scoring them one by one saves too little to matter.
  if (!moved[previous] && changed.size() * 4 < size_t{count} * 3) {
    uint32_t best = previous;
    float best_score = score(previous);
    // Without a finite score to beat, all of them are looked at again.
    if (std::isfinite(best_score)) {
      for (const uint32_t c : changed) {
        const float s = score(c);
        if (s > best_score || (s == best_score && c < best)) {
          best_score = s;
          best = c;
        }
      }
      return best;
    }
  }
  return Nearest(kernel, sign, centroids, count, v);
}

template <typename Fn>
void For(size_t n, unsigned threads, const Fn& fn) {
  constexpr size_t kGrain = 256;
  if (threads <= 1 || n <= kGrain) {
    if (n > 0) fn(size_t{0}, n);
    return;
  }
  ThreadPool::ForBuilds().ParallelFor(n, kGrain, fn, threads - 1);
}

}  // namespace

Status IvfLists::Point(std::span<const uint32_t> body) {
  static_assert(sizeof(float) == sizeof(uint32_t));
  const size_t centroid_words = size_t{lists_} * dimension_;
  if (body.size() < centroid_words + lists_ + 1) {
    return Status::Corruption("ivf file too small");
  }
  centroids_ = {reinterpret_cast<const float*>(body.data()), centroid_words};
  starts_ = body.subspan(centroid_words, size_t{lists_} + 1);
  rows_ = body.subspan(centroid_words + lists_ + 1);
  if (starts_.front() != 0 || starts_.back() != rows_.size() ||
      !std::is_sorted(starts_.begin(), starts_.end())) {
    return Status::Corruption("ivf lists damaged");
  }
  return Status::Ok();
}

Result<IvfLists> IvfLists::Build(Metric metric, const IvfParams& params,
                                 const CompactVectorStore& vectors,
                                 std::span<const uint32_t> rows,
                                 std::span<const uint32_t> slots, uint64_t seed,
                                 unsigned threads,
                                 const std::atomic<bool>* cancel) {
  if (rows.size() != slots.size() || rows.size() >= kNoSlot) {
    return Status::InvalidArgument("ivf build: bad rows");
  }
  if (threads == 0) threads = ThreadPool::HardwareThreads();
  const auto cancelled = [cancel] {
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
  };
  const size_t n = rows.size();
  const uint32_t dim = vectors.dimension();
  const auto wanted = params.lists > 0
                          ? params.lists
                          : static_cast<uint32_t>(
                                std::lround(std::sqrt(static_cast<double>(n))));
  const uint32_t lists = static_cast<uint32_t>(std::min<size_t>(
      {std::max(wanted, 1u), kMaxLists, std::max<size_t>(n, 1)}));

  const Metric grouping = GroupingMetric(metric);
  const FloatKernel kernel = KernelFor(grouping);
  const float sign = IsDistance(grouping) ? -1.0f : 1.0f;
  const bool unit = IgnoresLength(metric);
  const auto load = [&](size_t i, std::span<float> out) {
    (void)vectors.Decode(slots[i], out);
    if (unit) ScaleToUnit(out);
  };

  // Train on a random sample. The limit in bytes gives way where it would leave
  // fewer than four vectors per list.
  std::mt19937_64 rng(seed);
  size_t sample_size = std::min(n, size_t{lists} * kSamplePerList);
  sample_size = std::min(
      sample_size,
      std::max<size_t>(size_t{lists} * 4,
                       kMaxSampleBytes / (std::max(dim, 1u) * sizeof(float))));
  sample_size = std::min(sample_size, n);
  std::vector<uint32_t> picks;
  if (sample_size == n) {
    picks.resize(n);
    for (uint32_t i = 0; i < n; ++i) picks[i] = i;
  } else {
    // One from each of sample_size equal stretches.
    for (size_t i = 0; i < sample_size; ++i) {
      const size_t begin = i * n / sample_size;
      const size_t end = (i + 1) * n / sample_size;
      picks.push_back(static_cast<uint32_t>(begin + rng() % (end - begin)));
    }
  }
  for (size_t i = picks.size(); i > 1; --i) {
    std::swap(picks[i - 1], picks[rng() % i]);
  }
  std::vector<float> sample(sample_size * dim);
  const auto sample_at = [&](size_t i) {
    return std::span<float>(sample.data() + i * dim, dim);
  };
  For(sample_size, threads, [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) load(picks[i], sample_at(i));
  });

  // The sample is in random order, so its first vectors are random centroids to
  // begin with.
  const size_t centroid_words = size_t{lists} * dim;
  std::vector<float> centroids(centroid_words, 0.0f);
  std::copy_n(sample.begin(), std::min(centroid_words, sample.size()),
              centroids.begin());
  std::vector<uint32_t> nearest(sample_size);
  // With short vectors the bookkeeping can cost more than a full scan.
  const bool incremental = dim >= 128 && lists > 1;
  // Which centroids changed in the last round: at first all count as new.
  std::vector<uint8_t> moved(incremental ? lists : 0, 1);
  std::vector<uint32_t> changed;
  if (incremental) changed.reserve(lists);
  std::vector<float> before(incremental ? dim : 0);
  for (int round = 0; round < kRounds && lists > 1; ++round) {
    if (cancelled()) return Status::Unavailable("ivf build cancelled");
    For(sample_size, threads, [&](size_t begin, size_t end) {
      for (size_t i = begin; i < end && !cancelled(); ++i) {
        const auto v = sample_at(i);
        nearest[i] = incremental
                         ? NearestAgain(kernel, sign, centroids.data(), lists,
                                        v, nearest[i], moved, changed)
                         : Nearest(kernel, sign, centroids.data(), lists, v);
      }
    });
    std::vector<double> sums(centroid_words, 0.0);
    std::vector<uint32_t> counts(lists, 0);
    for (size_t i = 0; i < sample_size; ++i) {
      const std::span<float> v = sample_at(i);
      double* sum = sums.data() + size_t{nearest[i]} * dim;
      for (uint32_t d = 0; d < dim; ++d) sum[d] += v[d];
      ++counts[nearest[i]];
    }
    changed.clear();
    bool reseeded = false;
    for (uint32_t c = 0; c < lists; ++c) {
      const std::span<float> centroid(centroids.data() + size_t{c} * dim, dim);
      if (incremental)
        std::copy(centroid.begin(), centroid.end(), before.begin());
      if (counts[c] == 0) {
        // Start over from some vector of the sample.
        const std::span<float> v = sample_at(rng() % sample_size);
        std::copy(v.begin(), v.end(), centroid.begin());
        reseeded = true;
      } else {
        for (uint32_t d = 0; d < dim; ++d) {
          centroid[d] =
              static_cast<float>(sums[size_t{c} * dim + d] / counts[c]);
        }
        if (unit) ScaleToUnit(centroid);
      }
      if (incremental) {
        // By bytes: a score can tell -0 from 0 or one NaN from another.
        moved[c] = !std::ranges::equal(std::as_bytes(centroid),
                                       std::as_bytes(std::span(before)));
        if (moved[c]) changed.push_back(c);
      }
    }
    // Later rounds would repeat this one. A reseeded list draws again.
    if (incremental && changed.empty() && !reseeded) break;
  }
  std::vector<float>().swap(sample);

  std::vector<uint32_t> list_of(n);
  For(n, threads, [&](size_t begin, size_t end) {
    if (cancelled()) return;
    std::vector<float> v(dim);
    for (size_t i = begin; i < end; ++i) {
      load(i, v);
      list_of[i] = Nearest(kernel, sign, centroids.data(), lists, v);
    }
  });
  if (cancelled()) return Status::Unavailable("ivf build cancelled");

  IvfLists out;
  out.metric_ = metric;
  out.dimension_ = dim;
  out.lists_ = lists;
  out.probes_ = params.probes;
  auto body =
      std::make_shared<std::vector<uint32_t>>(centroid_words + lists + 1 + n);
  if (centroid_words > 0) {
    std::memcpy(body->data(), centroids.data(), centroid_words * 4);
  }
  // Counting sort by list. starts[c + 1] first counts the rows of list c, then
  // the sum turns the counts into positions. Rows stay ascending in each list.
  uint32_t* starts = body->data() + centroid_words;
  for (uint32_t list : list_of) ++starts[list + 1];
  for (uint32_t c = 0; c < lists; ++c) starts[c + 1] += starts[c];
  std::vector<uint32_t> next(starts, starts + lists);
  uint32_t* members = starts + lists + 1;
  for (size_t i = 0; i < n; ++i) members[next[list_of[i]]++] = rows[i];
  if (auto st = out.Point(*body); !st.ok()) return st;
  out.owned_ = std::move(body);
  return out;
}

Status IvfLists::Write(
    const std::function<Status(std::string_view)>& sink) const {
  uint32_t header[kHeaderWords] = {kMagic,
                                   kFormatVersion,
                                   static_cast<uint32_t>(metric_),
                                   dimension_,
                                   lists_,
                                   row_count(),
                                   probes_,
                                   0,
                                   static_cast<uint32_t>(segment_id_),
                                   static_cast<uint32_t>(segment_id_ >> 32)};
  uint32_t crc = 0;
  const auto put = [&](const void* data, size_t bytes) -> Status {
    if (bytes == 0) return Status::Ok();
    crc = Crc32Extend(crc, data, bytes);
    return sink({static_cast<const char*>(data), bytes});
  };
  if (auto st = put(header, sizeof(header)); !st.ok()) return st;
  if (auto st = put(centroids_.data(), centroids_.size_bytes()); !st.ok()) {
    return st;
  }
  if (auto st = put(starts_.data(), starts_.size_bytes()); !st.ok()) return st;
  if (auto st = put(rows_.data(), rows_.size_bytes()); !st.ok()) return st;
  return sink({reinterpret_cast<const char*>(&crc), sizeof(crc)});
}

Result<IvfLists> IvfLists::Load(std::string_view bytes,
                                std::shared_ptr<const void> keep_alive) {
  static_assert(std::endian::native == std::endian::little,
                "ivf files are read in place");
  constexpr size_t kOverhead = (kHeaderWords + 1) * 4;
  if (bytes.size() < kOverhead || bytes.size() % 4 != 0) {
    return Status::Corruption("ivf file too small");
  }
  std::shared_ptr<const std::vector<uint32_t>> owned;
  const uint32_t* words = reinterpret_cast<const uint32_t*>(bytes.data());
  if (keep_alive == nullptr ||
      reinterpret_cast<uintptr_t>(bytes.data()) % alignof(uint32_t) != 0) {
    auto copy = std::make_shared<std::vector<uint32_t>>(bytes.size() / 4);
    std::memcpy(copy->data(), bytes.data(), bytes.size());
    words = copy->data();
    owned = std::move(copy);
    keep_alive = nullptr;
  }
  const size_t count = bytes.size() / 4;
  if (words[0] != kMagic) return Status::Corruption("bad ivf magic");
  if (words[1] != kFormatVersion) {
    return Status::Corruption("unsupported ivf version");
  }
  if (Crc32(words, (count - 1) * 4) != words[count - 1]) {
    return Status::Corruption("ivf crc mismatch");
  }
  IvfLists out;
  out.metric_ = static_cast<Metric>(words[2]);
  out.dimension_ = words[3];
  out.lists_ = words[4];
  out.probes_ = words[6];
  out.segment_id_ = words[8] | uint64_t{words[9]} << 32;
  if (out.lists_ == 0 || out.lists_ > kMaxLists) {
    return Status::Corruption("ivf list count invalid");
  }
  if (auto st = out.Point({words + kHeaderWords, count - 1 - kHeaderWords});
      !st.ok()) {
    return st;
  }
  if (out.row_count() != words[5]) {
    return Status::Corruption("ivf row count mismatch");
  }
  out.owned_ = std::move(owned);
  out.keep_alive_ = std::move(keep_alive);
  return out;
}

uint32_t IvfLists::default_probes() const {
  return probes_ > 0 ? probes_ : std::max(8u, (lists_ + 9) / 10);
}

namespace {

class IvfIndex final : public VectorIndex {
 public:
  IvfIndex(Metric metric, IvfLists lists, std::shared_ptr<const RowTable> rows,
           std::shared_ptr<const CompactVectorStore> vectors,
           std::shared_ptr<const std::vector<uint32_t>> live_slots)
      : metric_(metric),
        lists_(std::move(lists)),
        rows_(std::move(rows)),
        vectors_(std::move(vectors)),
        live_slots_(std::move(live_slots)) {}

  size_t size() const override { return lists_.row_count(); }

  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t probes, const RowMask* hidden,
                                 const JointScan* /*joint*/) const override {
    top_k = std::min(top_k, lists_.row_count());
    if (top_k == 0) return {};
    const PackedQuery prepared(metric_, *vectors_, query);
    if (!prepared.ok()) return {};

    const uint32_t count = lists_.list_count();
    probes = std::min(probes == 0 ? lists_.default_probes() : probes, count);
    std::vector<std::pair<float, uint32_t>> order(count);
    std::vector<float> scaled;
    if (IgnoresLength(metric_)) {
      scaled.assign(query.begin(), query.end());
      ScaleToUnit(scaled);
      query = scaled;
    }
    const FloatKernel kernel = KernelFor(ProbingMetric(metric_));
    const float sign = IsDistance(ProbingMetric(metric_)) ? -1.0f : 1.0f;
    for (uint32_t c = 0; c < count; ++c) {
      order[c] = {
          sign * kernel(query.data(), lists_.centroid(c).data(), query.size()),
          c};
    }
    const auto better = [](const auto& a, const auto& b) {
      return a.first != b.first ? a.first > b.first : a.second < b.second;
    };

    // A rounded query leaves the order of near-ties open: keep some spares.
    const uint32_t keep =
        prepared.approximate() ? top_k + top_k / 2 + 8 : top_k;
    TopKHeap heap(keep);
    size_t found = 0;
    for (uint32_t read = 0; read < count && (read < probes || found < top_k);) {
      // More than asked for only while hits are missing.
      const uint32_t until =
          read == 0 ? probes : std::min(count, std::max(read * 2, read + 1));
      // Only as many centroids are put in order as are read next.
      std::partial_sort(order.begin() + read, order.begin() + until,
                        order.end(), better);
      prepared.Visit([&](const auto& scorer) {
        for (; read < until; ++read) {
          Scan(scorer, lists_.list(order[read].second), hidden, heap, &found);
        }
      });
    }
    std::vector<RowHit> hits;
    for (const auto& e : heap.TakeSorted())
      hits.push_back({e.ordinal, e.score});
    if (prepared.approximate()) {
      for (RowHit& hit : hits) {
        hit.score = prepared.Precise((*live_slots_)[hit.ordinal]);
      }
      std::sort(hits.begin(), hits.end(), [](const RowHit& a, const RowHit& b) {
        return a.score != b.score ? a.score > b.score : a.ordinal < b.ordinal;
      });
      if (hits.size() > top_k) hits.resize(top_k);
    }
    return hits;
  }

  std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                uint32_t probes) const override {
    std::vector<SearchHit> hits;
    for (const RowHit& hit :
         SearchRows(query, top_k, probes, nullptr, nullptr)) {
      hits.push_back({RowId(rows_->id(hit.ordinal)), hit.score});
    }
    return hits;
  }

 private:
  // Scores one list. `found` counts the rows that are not hidden.
  template <typename Scorer>
  void Scan(const Scorer& scorer, std::span<const uint32_t> members,
            const RowMask* hidden, TopKHeap& heap, size_t* found) const {
    constexpr size_t kAhead = 4;
    const std::vector<uint32_t>& slots = *live_slots_;
    DiskReads& reads = DiskReads::OfThread();
    if constexpr (requires { scorer.ReadAhead(uint32_t{0}); }) {
      if (reads.active()) {
        for (uint32_t row : members) scorer.ReadAhead(slots[row]);
      }
    }
    packed_internal::ScoreEach(
        scorer,
        [&](size_t i) {
          if (i + kAhead < members.size()) {
            scorer.Prefetch(slots[members[i + kAhead]]);
          }
          return slots[members[i]];
        },
        0, members.size(),
        [&](size_t i, float score) {
          if (hidden != nullptr && hidden->Contains(members[i])) return;
          ++*found;
          heap.Push(score, members[i]);
        });
    reads.Update(members.size() / 16 + 1);
  }

  Metric metric_;
  IvfLists lists_;
  std::shared_ptr<const RowTable> rows_;
  std::shared_ptr<const CompactVectorStore> vectors_;
  std::shared_ptr<const std::vector<uint32_t>> live_slots_;
};

}  // namespace

std::unique_ptr<VectorIndex> MakeIvfIndex(
    Metric metric, IvfLists lists, std::shared_ptr<const RowTable> rows,
    std::shared_ptr<const CompactVectorStore> vectors,
    std::shared_ptr<const std::vector<uint32_t>> live_slots) {
  if (rows == nullptr || vectors == nullptr || live_slots == nullptr ||
      lists.dimension() != vectors->dimension()) {
    return nullptr;
  }
  for (uint32_t c = 0; c < lists.list_count(); ++c) {
    for (uint32_t row : lists.list(c)) {
      if (row >= live_slots->size() || (*live_slots)[row] >= vectors->size()) {
        return nullptr;
      }
    }
  }
  return std::make_unique<IvfIndex>(metric, std::move(lists), std::move(rows),
                                    std::move(vectors), std::move(live_slots));
}

}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
