#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "aster/core/types.h"
#include "aster/index/vector_index.h"
#include "aster/vector/vector_encoding.h"

namespace aster {

// The write buffer of aster::Db, for one writer and any number of concurrent
// readers that never block (tla/AsterLsmIndex.tla `mem`, `frozen`;
// docs/consistency.md, "Why a write is visible at once").
//
// Each accepted write appends an entry. Entries never move and never change;
// replacing a row only links the old entry to the new one. A reader takes a
// snapshot (the number of entries) and ignores anything appended later, so it
// sees exactly the writes applied before the snapshot. Memory is released all
// at once, when the memtable is destroyed.
class ConcurrentMemtable {
 public:
  static constexpr uint32_t kNone = 0xFFFFFFFFu;

  explicit ConcurrentMemtable(Metric metric);
  // For joined vectors of several parts (VectorLayout), with a metric each.
  ConcurrentMemtable(const std::vector<VectorLayout::Part>& parts,
                     const std::vector<Metric>& metrics);
  ~ConcurrentMemtable();

  ConcurrentMemtable(const ConcurrentMemtable&) = delete;
  ConcurrentMemtable& operator=(const ConcurrentMemtable&) = delete;

  // Adds a write unless the memtable already has the same or a newer version
  // of the row (LWW); returns whether it was added. One caller at a time.
  bool Apply(Row row);

  // Everything below may be called from any thread at any time.

  // Distinct rows, tombstones included.
  size_t row_count() const { return rows_.load(std::memory_order_relaxed); }
  bool empty() const { return size_.load(std::memory_order_acquire) == 0; }
  // EstimateRowBytes over all entries, replaced ones included.
  size_t approximate_bytes() const {
    return bytes_.load(std::memory_order_relaxed);
  }

  // The number of entries so far. Passed to the calls below, it makes them all
  // see the same state.
  uint32_t snapshot() const { return size_.load(std::memory_order_acquire); }

  // Entry holding the newest version of a row in the snapshot, or kNone.
  // `hash` is Hash64(id).
  uint32_t Find(std::string_view id, uint64_t hash, uint32_t snapshot) const;

  // Contents of an entry below a snapshot(); valid as long as the memtable.
  // Do not read `row(e).vector`: use vector(e).
  const Row& row(uint32_t entry) const;
  VectorView vector(uint32_t entry) const;
  // Copy of the row with its vector.
  Row Materialize(uint32_t entry) const;

  // Exact top_k over the live rows of the snapshot that have all of `tags`.
  // RowHit::ordinal is the entry. Large scans use ThreadPool::Shared(). With
  // several parts, `query` is compared to that part of the rows that have it.
  // Expired rows are found like others; the caller has to drop them, or leave
  // them out with `joint` (vector_index.h).
  std::vector<RowHit> Search(VectorView query, uint32_t top_k,
                             const std::set<std::string>& tags,
                             uint32_t snapshot, size_t part = 0,
                             const JointScan* joint = nullptr) const;

  // Newest entry of every row, sorted by id, tombstones included: what a flush
  // writes.
  std::vector<uint32_t> SortedEntries() const;

 private:
  // What a scan reads; kept apart from the bulky Row.
  struct Hot {
    const float* vector;  // null for tombstones and empty vectors
    uint32_t dimension;
    float norm;                         // see NormFor(), of the first part
    std::atomic<uint32_t> replaced_by;  // later entry for the row, or kNone
    uint32_t replaces;                  // earlier entry for the row, or kNone
  };
  // Storage grows by adding chunks, so that entries never move. Chunk c holds
  // kFirstChunk << c entries, which lets ChunkOf() compute where an entry is.
  struct Chunk {
    Row* rows = nullptr;
    Hot* hot = nullptr;
    float* vectors = nullptr;
    float* norms = nullptr;  // of the other parts, entry by entry
    uint32_t capacity = 0;
  };
  // Open-addressing map from id to newest entry. A slot is 0 or
  // (high hash bits << 32 | entry + 1). The hash bits spare most comparisons of
  // ids. Never more than half full, so probing always meets an empty slot.
  struct Table {
    explicit Table(size_t slots) : mask(slots - 1), slots(slots) {}
    size_t mask;
    std::vector<std::atomic<uint64_t>> slots;
  };

  // One vector within the joined ones. Without names there is a single part,
  // whose position and dimension stay 0.
  struct Part {
    Metric metric;
    uint32_t first;
    uint32_t dimension;
  };

  static constexpr uint32_t kFirstChunk = 64;
  static constexpr int kMaxChunks = 26;  // enough for all 32-bit entry numbers

  // Chunk of an entry, and its position in there.
  static int ChunkOf(uint32_t entry, uint32_t* offset);
  const Hot& hot(uint32_t entry) const;
  void InsertSlot(Table& table, uint64_t hash, uint32_t entry);
  // Replaces the table by one of twice the size, without blocking readers.
  void GrowTable();

  template <typename ScoreFn>
  void Scan(const ScoreFn& score, uint32_t dimension,
            const std::set<std::string>& tags, uint32_t snapshot,
            uint32_t begin, uint32_t end, const JointScan* joint,
            class TopKHeap& heap) const;
  // What scoring needs to know of a stored vector besides itself: 1/|v| for
  // cosine, the number of set bits for Jaccard.
  static float NormFor(Metric metric, VectorView v);

  const bool named_;  // vectors are joined from parts
  std::vector<Part> parts_;
  std::atomic<Chunk*> chunks_[kMaxChunks] = {};
  uint32_t dimension_ = 0;  // of the vectors stored in the chunks
  std::atomic<Table*> table_;
  std::vector<std::unique_ptr<Table>> tables_;  // current one last
  // Number of entries. Raising it is what makes a write visible.
  std::atomic<uint32_t> size_{0};
  std::atomic<size_t> rows_{0};
  std::atomic<size_t> bytes_{0};
};

}  // namespace aster
