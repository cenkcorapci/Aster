#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "aster/core/row_mask.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/row_table.h"
#include "aster/index/tags.h"
#include "aster/index/vector_index.h"
#include "aster/storage/id_filter.h"
#include "aster/vector/vector_encoding.h"

namespace aster {

// Per-segment HNSW build lifecycle (tla/AsterLsmIndex.tla SegState,
// docs/indexing.md §4.3). Rows are searchable via exact scan in every state;
// search switches to the graph only after READY.
enum class SegState : uint8_t {
  kPending = 0,
  kBuilding = 1,
  kReady = 2,
};

// An immutable segment: the unit of storage, indexing, compaction, and
// replication repair. Produced by a memtable flush or by compacting other
// segments; row data is never mutated afterwards (lock-free reads of rows).
//
// Searches may run while the HNSW graph is built and installed: whoever moves
// the state PENDING→BUILDING owns the build, and the graph becomes visible
// with the final step to READY, which is never left again.
//
// Rows are kept encoded in a RowTable and vectors in a CompactVectorStore
// (docs/vector-encoding.md); both usually view the mapped SSTable, so neither
// takes heap memory. Get() and search decode on demand. Segments built from
// float32 rows keep the vectors in the RowTable instead.
class Segment {
 public:
  // `rows` must be sorted by id and deduplicated (one version per id).
  // Tombstones are kept so compaction and read-repair can honor deletes.
  // New segments start in PENDING with an exact index only.
  static std::shared_ptr<const Segment> Build(uint64_t id, Metric metric,
                                              std::vector<Row> rows);
  static std::shared_ptr<const Segment> Build(
      uint64_t id, Metric metric, std::shared_ptr<std::vector<Row>> rows);

  // Segment over rows that hold their own vectors, if any.
  static std::shared_ptr<const Segment> Build(
      uint64_t id, Metric metric, std::shared_ptr<const RowTable> rows);

  // Build and pack live vectors with `encoding`. float32 leaves the vectors
  // with the rows.
  static Result<std::shared_ptr<const Segment>> Build(
      uint64_t id, Metric metric, std::shared_ptr<std::vector<Row>> rows,
      VectorEncoding encoding);

  // Lowest-RAM sealed segment: codes live in `packed` (often a MappedFile
  // view). `live_slots[i]` maps row ordinal → packed slot (UINT32_MAX for
  // tombstones).
  static Result<std::shared_ptr<const Segment>> BuildFromPacked(
      uint64_t id, Metric metric, std::shared_ptr<const RowTable> rows,
      std::shared_ptr<const CompactVectorStore> packed,
      std::shared_ptr<const std::vector<uint32_t>> live_slots,
      VectorEncoding encoding);

  // The same for rows with several vectors: metrics[i] belongs to part i of the
  // store's layout.
  static Result<std::shared_ptr<const Segment>> BuildFromPacked(
      uint64_t id, const std::vector<Metric>& metrics,
      std::shared_ptr<const RowTable> rows,
      std::shared_ptr<const CompactVectorStore> packed,
      std::shared_ptr<const std::vector<uint32_t>> live_slots);

  uint64_t id() const { return id_; }
  size_t row_count() const { return rows_->size(); }
  // Rows that are not tombstones.
  size_t live_row_count() const { return rows_->live_size(); }
  const RowTable& rows() const { return *rows_; }
  std::shared_ptr<const RowTable> ShareRows() const { return rows_; }
  // Dimension of the first live vector; 0 without any.
  uint32_t dimension() const { return dimension_; }
  const TagIndex& tag_index() const { return rows_->tag_index(); }
  VectorEncoding vector_encoding() const { return vector_encoding_; }
  const CompactVectorStore* packed_vectors() const {
    return packed_ ? packed_.get() : nullptr;
  }
  std::shared_ptr<const CompactVectorStore> SharePackedVectors() const {
    return packed_;
  }
  std::shared_ptr<const std::vector<uint32_t>> ShareLiveSlots() const {
    return live_slots_;
  }

  // The vectors of one part of the rows, "field" from here on. Rows without
  // that vector have no slot in FieldSlots(). Rows usually have only one, and
  // then this is the same as the two methods above.
  size_t field_count() const { return fields_.size(); }
  Metric field_metric(size_t field) const { return fields_[field].metric; }
  std::shared_ptr<const CompactVectorStore> FieldVectors(size_t field) const {
    return fields_[field].vectors;
  }
  std::shared_ptr<const std::vector<uint32_t>> FieldSlots(size_t field) const {
    return fields_[field].slots;
  }

  // Logical live vector payload bytes (on-disk / packed size).
  uint64_t VectorBytesUsed() const;
  // Anonymous heap retaining vector payloads (0 when file-backed).
  uint64_t VectorHeapBytesUsed() const;

  // Copies of all rows with float32 vectors.
  std::vector<Row> MaterializedRows() const;

  SegState index_state() const {
    return index_state_.load(std::memory_order_acquire);
  }

  // Installed HNSW or IVF index of a field; null while not READY and when there
  // is none.
  const VectorIndex* hnsw_index(size_t field = 0) const {
    // Segments of nothing but tombstones have a single, empty field.
    return index_state() == SegState::kReady && field < fields_.size()
               ? fields_[field].index.get()
               : nullptr;
  }

  // True when Search uses the HNSW graph (READY with a installed graph).
  bool search_uses_hnsw() const { return hnsw_index() != nullptr; }

  // Number of vectors/nodes currently inside the installed HNSW index.
  // Returns 0 when the segment has no installed HNSW graph (PENDING/BUILDING
  // or Tiny / HNSW disabled builds).
  size_t hnsw_index_size() const {
    const VectorIndex* index = hnsw_index();
    return index != nullptr ? index->size() : 0u;
  }

  // PENDING → BUILDING. Returns false if not PENDING; true makes the caller
  // the owner of the build, who must end it with Complete or Abort.
  bool TryBeginIndexBuild() const;
  // BUILDING → READY after installing `hnsw` (may be null on Tiny / empty).
  // No-op if not BUILDING.
  void CompleteIndexBuild(std::unique_ptr<VectorIndex> hnsw) const;
  // The same with one index per field.
  void CompleteIndexBuild(
      std::vector<std::unique_ptr<VectorIndex>> indexes) const;
  // BUILDING → PENDING (build interrupted / abandoned).
  void AbortIndexBuild() const;

  // Rows a search has to skip at a point in time: `hidden`, which may be null,
  // and those that expired. A row that expired within the last second may be
  // missing, so ask rows().expires_at() about hits. Null if there are none.
  std::shared_ptr<const RowMask> HiddenAt(
      Timestamp now, const std::shared_ptr<const RowMask>& hidden) const;
  // Rows that have expired and are not tombstones yet, as of the last search.
  size_t expired_count(Timestamp now) const;

  // Mean of live vectors (lazily computed once, thread-safe). Empty when the
  // segment has no live vectors. Used for SPANN-style query-aware pruning.
  const std::vector<float>& Centroid() const;

  // Point lookup by binary search over the sorted id index.
  std::optional<Row> Get(const RowId& row_id) const;

  // Position in rows() of the row with this id, or kNoRow. `hash` is
  // Hash64(id); passing it saves rehashing when probing several segments.
  static constexpr uint32_t kNoRow = RowTable::kNoRow;
  uint32_t Find(std::string_view id, uint64_t hash) const;
  uint32_t Find(std::string_view id) const;

  // Copy of rows()[ordinal] with its vector filled in.
  Row MaterializeRow(uint32_t ordinal) const;

  // Appends the codes of a live row's vectors in `layout`; a plain copy when
  // that is how the segment stores them.
  Status AppendCodes(uint32_t ordinal, const VectorLayout& layout,
                     std::string* out) const;

  // ANN search over non-tombstoned rows of this segment.
  // When `tags` is non-empty, only ordinals matching the tag bitmap AND are
  // scored (post-filter / bitmap-driven exact scan — docs/indexing.md §7).
  // Unfiltered: exact while not READY; HNSW graph after READY (when present).
  std::vector<SearchHit> Search(VectorView query, uint32_t top_k,
                                uint32_t ef_search,
                                const std::set<std::string>& tags = {}) const;

  // Same search returning positions in rows(). Rows in `hidden` are neither
  // returned nor counted. `ef_search` is the number of lists to read when the
  // field has an IVF index. With `fast_tags`, rows with many matches are
  // searched through the HNSW graph, which may miss some.
  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t ef_search,
                                 const std::set<std::string>& tags = {},
                                 const RowMask* hidden = nullptr,
                                 size_t field = 0,
                                 bool fast_tags = false) const;

 private:
  struct Field {
    Metric metric = Metric::kCosine;
    std::shared_ptr<const CompactVectorStore> vectors;
    std::shared_ptr<const std::vector<uint32_t>> slots;
    std::unique_ptr<VectorIndex> exact;  // always present
    // Written only by the owner of a BUILDING state and read only after
    // observing READY.
    mutable std::unique_ptr<VectorIndex> index;
  };

  Segment(uint64_t id, std::shared_ptr<const RowTable> rows,
          std::vector<Field> fields, VectorEncoding encoding,
          std::shared_ptr<const CompactVectorStore> packed,
          std::shared_ptr<const std::vector<uint32_t>> live_slots);

  Status DecodeRowVector(size_t ordinal, std::vector<float>* out) const;

  uint64_t id_;
  std::shared_ptr<const RowTable> rows_;  // never null
  uint32_t dimension_ = 0;
  IdFilter id_filter_;
  std::vector<Field> fields_;  // at least one
  VectorEncoding vector_encoding_ = VectorEncoding::kFloat32;
  std::shared_ptr<const CompactVectorStore> packed_;
  // Parallel to rows_: packed slot for live rows, else UINT32_MAX.
  std::shared_ptr<const std::vector<uint32_t>> live_slots_;

  mutable std::atomic<SegState> index_state_{SegState::kPending};

  // What HiddenAt() returned last.
  struct Expired {
    std::shared_ptr<const RowMask> hidden;  // the input
    std::shared_ptr<const RowMask> all;
    size_t count = 0;  // of rows that expired
    Timestamp made = 0;
    Timestamp next = 0;  // when the next row expires
  };
  Expired ExpiredAt(Timestamp now,
                    const std::shared_ptr<const RowMask>* hidden) const;
  mutable std::mutex expired_mu_;
  mutable Expired expired_;

  mutable std::once_flag centroid_once_;
  mutable std::vector<float> centroid_;
};

// Merges segments into one, applying LWW per id. Tombstones may only be
// dropped when the compaction covers every segment that could hold an older
// version of the key (a "full" compaction); otherwise an old value in a
// non-participating segment would resurrect. This is exactly the invariant
// checked by tla/AsterLsmIndex.tla's Compact action (NoResurrection).
//
// When HNSW is enabled the output is READY. Its graph is built from scratch
// over the live rows or, with `enable_insert_into_largest`, continues from the
// largest READY input graph unless more than
// `insert_largest_staleness_debt_threshold` of that graph's nodes are gone
// (docs/indexing.md §6.2). Tiny / no-HNSW builds stay PENDING with exact
// search only.
std::shared_ptr<const Segment> CompactSegments(
    uint64_t new_id, Metric metric,
    const std::vector<std::shared_ptr<const Segment>>& inputs,
    bool drop_tombstones
#if ASTER_ENABLE_HNSW
    ,
    HnswParams hnsw_params = {}, uint64_t hnsw_rng_seed = 1,
    bool enable_insert_into_largest = false,
    double insert_largest_staleness_debt_threshold = 0.3
#endif
);

}  // namespace aster
