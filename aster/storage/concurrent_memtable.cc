// Apply() writes an entry where no reader looks yet and publishes it by raising
// size_ with release order. Readers load size_ with acquire order, so whatever
// lies below their snapshot is complete and can be read without further care.

#include "aster/storage/concurrent_memtable.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <utility>

#include "aster/core/features.h"
#include "aster/core/hash.h"
#include "aster/core/memory.h"
#include "aster/core/thread_pool.h"
#include "aster/core/topk_heap.h"
#include "aster/vector/distance.h"

namespace aster {
namespace {

constexpr size_t kFirstTable = 128;

uint64_t SlotTag(uint64_t hash) { return hash & 0xFFFFFFFF00000000ull; }

bool HasAllTags(const Row& row, const std::set<std::string>& wanted) {
  return std::includes(row.tags.begin(), row.tags.end(), wanted.begin(),
                       wanted.end());
}

}  // namespace

ConcurrentMemtable::ConcurrentMemtable(Metric metric)
    : named_(false), parts_{{metric, 0, 0}} {
  tables_.push_back(std::make_unique<Table>(kFirstTable));
  table_.store(tables_.back().get(), std::memory_order_release);
}

ConcurrentMemtable::ConcurrentMemtable(
    const std::vector<VectorLayout::Part>& parts,
    const std::vector<Metric>& metrics)
    : named_(true) {
  for (size_t i = 0; i < parts.size(); ++i) {
    parts_.push_back({metrics[i], parts[i].first, parts[i].dimension});
  }
  tables_.push_back(std::make_unique<Table>(kFirstTable));
  table_.store(tables_.back().get(), std::memory_order_release);
}

ConcurrentMemtable::~ConcurrentMemtable() {
  // Chunks are raw memory: only the entries in use have Rows to destroy.
  uint32_t left = size_.load(std::memory_order_acquire);
  for (auto& slot : chunks_) {
    Chunk* chunk = slot.load(std::memory_order_acquire);
    if (chunk == nullptr) break;
    const uint32_t used = std::min(left, chunk->capacity);
    std::destroy_n(chunk->rows, used);
    left -= used;
    ::operator delete(chunk->rows);
    ::operator delete(chunk->hot);
    delete[] chunk->vectors;
    delete[] chunk->norms;
    delete chunk;
  }
}

int ConcurrentMemtable::ChunkOf(uint32_t entry, uint32_t* offset) {
  // The chunks before c hold kFirstChunk * (2^c - 1) entries together, so the
  // chunk is the position of the highest bit of entry / kFirstChunk + 1.
  const int chunk = std::bit_width(entry / kFirstChunk + 1) - 1;
  *offset = entry - kFirstChunk * ((1u << chunk) - 1);
  return chunk;
}

const Row& ConcurrentMemtable::row(uint32_t entry) const {
  uint32_t offset;
  const int chunk = ChunkOf(entry, &offset);
  return chunks_[chunk].load(std::memory_order_acquire)->rows[offset];
}

const ConcurrentMemtable::Hot& ConcurrentMemtable::hot(uint32_t entry) const {
  uint32_t offset;
  const int chunk = ChunkOf(entry, &offset);
  return chunks_[chunk].load(std::memory_order_acquire)->hot[offset];
}

VectorView ConcurrentMemtable::vector(uint32_t entry) const {
  const Hot& h = hot(entry);
  return {h.vector, h.vector == nullptr ? 0 : h.dimension};
}

Row ConcurrentMemtable::Materialize(uint32_t entry) const {
  Row out = row(entry);
  const VectorView v = vector(entry);
  out.vector.assign(v.begin(), v.end());
  return out;
}

void ConcurrentMemtable::InsertSlot(Table& table, uint64_t hash,
                                    uint32_t entry) {
  size_t i = hash & table.mask;
  while (table.slots[i].load(std::memory_order_relaxed) != 0) {
    i = (i + 1) & table.mask;
  }
  table.slots[i].store(SlotTag(hash) | (entry + 1), std::memory_order_release);
}

void ConcurrentMemtable::GrowTable() {
  auto grown = std::make_unique<Table>(tables_.back()->slots.size() * 2);
  const uint32_t n = size_.load(std::memory_order_relaxed);
  for (uint32_t e = 0; e < n; ++e) {
    if (hot(e).replaced_by.load(std::memory_order_relaxed) != kNone) continue;
    InsertSlot(*grown, Hash64(row(e).id), e);
  }
  // Readers may still probe the old table, so it lives as long as this object.
  tables_.push_back(std::move(grown));
  table_.store(tables_.back().get(), std::memory_order_release);
}

float ConcurrentMemtable::NormFor(Metric metric, VectorView v) {
  if (metric != Metric::kCosine && metric != Metric::kJaccard) return 0.0f;
  const float norm2 = Dot(v, v);
  if (metric == Metric::kJaccard) return norm2;
  return norm2 > 0.0f ? 1.0f / std::sqrt(norm2) : 0.0f;
}

bool ConcurrentMemtable::Apply(Row row) {
  const uint64_t hash = Hash64(row.id);
  const uint32_t entry = size_.load(std::memory_order_relaxed);
  const uint32_t previous = Find(row.id, hash, entry);
  if (previous != kNone && !NewerThan(row, this->row(previous))) return false;

  uint32_t offset;
  const int chunk_index = ChunkOf(entry, &offset);
  Chunk* chunk = chunks_[chunk_index].load(std::memory_order_relaxed);
  if (chunk == nullptr) {
    auto fresh = std::make_unique<Chunk>();
    fresh->capacity = kFirstChunk << chunk_index;
    // Raw memory: entries are constructed one by one, and the untouched rest
    // of a large chunk costs nothing.
    fresh->rows =
        static_cast<Row*>(::operator new(sizeof(Row) * fresh->capacity));
    fresh->hot =
        static_cast<Hot*>(::operator new(sizeof(Hot) * fresh->capacity));
    chunk = fresh.release();
    chunks_[chunk_index].store(chunk, std::memory_order_release);
  }

  // Construct the entry. No reader looks at it before it is in the table or
  // below size_.
  const size_t bytes = EstimateRowBytes(row);
  const auto dimension = static_cast<uint32_t>(row.vector.size());
  Hot& h = *new (&chunk->hot[offset])
               Hot{nullptr, dimension, 0.0f, {kNone}, previous};
  Row& stored = *new (&chunk->rows[offset]) Row(std::move(row));
  if (!stored.tombstone && dimension > 0) {
    const auto part_of = [&](const Part& p) {
      return named_ ? VectorView(stored.vector).subspan(p.first, p.dimension)
                    : VectorView(stored.vector);
    };
    h.norm = NormFor(parts_[0].metric, part_of(parts_[0]));
    if (const size_t others = parts_.size() - 1; others > 0) {
      if (chunk->norms == nullptr) {
        chunk->norms = new float[others * chunk->capacity];
      }
      for (size_t i = 0; i < others; ++i) {
        const Part& p = parts_[i + 1];
        chunk->norms[others * offset + i] = NormFor(p.metric, part_of(p));
      }
    }
    // Vectors of the usual dimension lie side by side, which is what makes a
    // scan fast. The first vector decides what is usual.
    if (dimension_ == 0) dimension_ = dimension;
    if (dimension == dimension_) {
      if (chunk->vectors == nullptr) {
        chunk->vectors = new float[size_t{dimension} * chunk->capacity];
      }
      float* slot = chunk->vectors + size_t{dimension} * offset;
      std::copy(stored.vector.begin(), stored.vector.end(), slot);
      FreeStorage(stored.vector);
      h.vector = slot;
    } else {
      h.vector = stored.vector.data();  // odd one out keeps its own storage
    }
  } else {
    FreeStorage(stored.vector);
  }

  // Make it findable: a new id takes a free slot, a known one its old slot.
  // Readers with an older snapshot follow `replaces` back from there.
  bytes_.fetch_add(bytes, std::memory_order_relaxed);
  if (previous == kNone) {
    const size_t rows = rows_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (rows * 2 > tables_.back()->slots.size()) GrowTable();
    InsertSlot(*tables_.back(), hash, entry);
  } else {
    const_cast<Hot&>(hot(previous))
        .replaced_by.store(entry, std::memory_order_relaxed);
    Table& table = *tables_.back();
    size_t i = hash & table.mask;
    while (table.slots[i].load(std::memory_order_relaxed) !=
           (SlotTag(hash) | (previous + 1))) {
      i = (i + 1) & table.mask;
    }
    table.slots[i].store(SlotTag(hash) | (entry + 1),
                         std::memory_order_release);
  }
  // Publishes the entry and everything written above.
  size_.store(entry + 1, std::memory_order_release);
  return true;
}

uint32_t ConcurrentMemtable::Find(std::string_view id, uint64_t hash,
                                  uint32_t snapshot) const {
  const Table& table = *table_.load(std::memory_order_acquire);
  for (size_t i = hash & table.mask;; i = (i + 1) & table.mask) {
    const uint64_t slot = table.slots[i].load(std::memory_order_acquire);
    if (slot == 0) return kNone;
    if (SlotTag(slot) != SlotTag(hash)) continue;
    uint32_t entry = static_cast<uint32_t>(slot) - 1;
    if (row(entry).id != id) continue;
    // The slot names the newest version; go back to the one in the snapshot.
    while (entry != kNone && entry >= snapshot) entry = hot(entry).replaces;
    return entry;
  }
}

template <typename ScoreFn>
void ConcurrentMemtable::Scan(const ScoreFn& score, uint32_t dimension,
                              const std::set<std::string>& tags,
                              uint32_t snapshot, uint32_t begin, uint32_t end,
                              const JointScan* joint, TopKHeap& heap) const {
  while (begin < end) {
    uint32_t offset;
    const int c = ChunkOf(begin, &offset);
    const Chunk& chunk = *chunks_[c].load(std::memory_order_acquire);
    const uint32_t count = std::min(end - begin, chunk.capacity - offset);
    for (uint32_t i = 0; i < count; ++i) {
      const Hot& h = chunk.hot[offset + i];
      if (h.vector == nullptr || h.dimension != dimension) continue;
      const std::optional<float> scored = score(chunk, offset + i);
      if (!scored.has_value()) continue;
      // The cheapest test first: few rows score high enough for the others.
      const float s = *scored;
      if (heap.full() && s < heap.threshold()) continue;
      if (joint != nullptr && s < joint->cut->value()) continue;
      // A replacement outside the snapshot does not count.
      if (h.replaced_by.load(std::memory_order_relaxed) < snapshot) continue;
      if (!tags.empty() && !HasAllTags(chunk.rows[offset + i], tags)) continue;
      if (joint != nullptr && joint->counts && !joint->counts(begin + i)) {
        continue;
      }
      heap.Push(s, begin + i);
      if (joint != nullptr && heap.full()) joint->cut->Raise(heap.threshold());
    }
    begin += count;
  }
}

std::vector<RowHit> ConcurrentMemtable::Search(
    VectorView query, uint32_t top_k, const std::set<std::string>& tags,
    uint32_t snapshot, size_t part, const JointScan* joint) const {
  if (joint != nullptr) top_k = joint->top_k;
  if (snapshot == 0 || top_k == 0 || query.empty()) return {};
  const Part searched = parts_[part];
  const Metric metric = searched.metric;
  const size_t length = query.size();
  if (named_ && length != searched.dimension) return {};
  const uint32_t dimension = named_
                                 ? parts_.back().first + parts_.back().dimension
                                 : static_cast<uint32_t>(length);

  // With the query scaled to length 1, cosine is a dot product times 1/|v|.
  std::vector<float> normalized;
  if (metric == Metric::kCosine) {
    const float norm = std::sqrt(Dot(query, query));
    normalized.assign(query.begin(), query.end());
    for (float& x : normalized) x = norm > 0.0f ? x / norm : 0.0f;
    query = normalized;
  }
  const float query_norm = NormFor(metric, query);
  const FloatKernel kernel = KernelFor(metric);
  const auto score = [&](const Chunk& chunk,
                         uint32_t offset) -> std::optional<float> {
    const Hot& h = chunk.hot[offset];
    const float* vector = h.vector + searched.first;
    // NaN stands for a vector that the row does not have (VectorLayout).
    if (named_ && std::isnan(vector[0])) return std::nullopt;
    const float raw = kernel(query.data(), vector, length);
    const float norm =
        part == 0 ? h.norm
                  : chunk.norms[(parts_.size() - 1) * offset + part - 1];
    switch (metric) {
      case Metric::kL2:
      case Metric::kL1:
      case Metric::kHamming:
        return -raw;
      case Metric::kDot:
        return raw;
      case Metric::kCosine:
        return raw * norm;
      case Metric::kJaccard:
        return JaccardOf(raw, query_norm, norm);
    }
    return raw;
  };

  TopKHeap best(top_k);
#if defined(ASTER_PROFILE_SERVER) && !defined(ASTER_BAREMETAL)
  // A worker must have this much to read before waking it pays off.
  constexpr size_t kBytesPerWorker = size_t{4} << 20;
  constexpr size_t kChunkBytes = size_t{1} << 20;
  constexpr size_t kMaxWorkers = 8;
  const size_t row_bytes = size_t{dimension} * sizeof(float);
  const size_t bytes = snapshot * row_bytes;
  if (bytes >= 2 * kBytesPerWorker) {
    std::mutex mu;
    ThreadPool::Shared().ParallelFor(
        snapshot, std::max<size_t>(1, kChunkBytes / row_bytes),
        [&](size_t begin, size_t end) {
          TopKHeap heap(top_k);
          Scan(score, dimension, tags, snapshot, static_cast<uint32_t>(begin),
               static_cast<uint32_t>(end), joint, heap);
          std::lock_guard lock(mu);
          best.Merge(heap);
        },
        static_cast<unsigned>(std::min(kMaxWorkers, bytes / kBytesPerWorker)) -
            1);
  } else
#endif
  {
    Scan(score, dimension, tags, snapshot, 0, snapshot, joint, best);
  }
  std::vector<RowHit> hits;
  for (const auto& e : best.TakeSorted()) hits.push_back({e.ordinal, e.score});
  return hits;
}

std::vector<uint32_t> ConcurrentMemtable::SortedEntries() const {
  const uint32_t n = snapshot();
  std::vector<uint32_t> entries;
  entries.reserve(row_count());
  for (uint32_t e = 0; e < n; ++e) {
    if (hot(e).replaced_by.load(std::memory_order_relaxed) >= n) {
      entries.push_back(e);
    }
  }
  std::sort(entries.begin(), entries.end(),
            [this](uint32_t a, uint32_t b) { return row(a).id < row(b).id; });
  return entries;
}

}  // namespace aster
