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

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/row_mask.h"
#include "aster/index/tags.h"
#include "aster/index/vector_encoding.h"
#include "aster/index/vector_index.h"
#include "aster/storage/id_filter.h"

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
// with the final step to READY, which is never left again. Rows and the exact
// index share one vector copy (shared_ptr) so search stays cache-friendly
// without doubling RAM.
//
// When `vector_encoding != float32`, live float payloads are replaced by a
// CompactVectorStore (docs/vector-encoding.md): Row::vector is empty for live
// rows and Get()/search decode on demand — large RAM savings for sealed data.
class Segment {
 public:
  // `rows` must be sorted by id and deduplicated (one version per id).
  // Tombstones are kept so compaction and read-repair can honor deletes.
  // New segments start in PENDING with an exact index only.
  static std::shared_ptr<const Segment> Build(uint64_t id, Metric metric,
                                              std::vector<Row> rows);
  static std::shared_ptr<const Segment> Build(
      uint64_t id, Metric metric,
      std::shared_ptr<std::vector<Row>> rows);

  // Build and optionally pack live vectors with `encoding`. float32 keeps the
  // historical layout (vectors stay on each Row) unless a packed store is
  // supplied via BuildFromPacked.
  static Result<std::shared_ptr<const Segment>> Build(
      uint64_t id, Metric metric, std::shared_ptr<std::vector<Row>> rows,
      VectorEncoding encoding);

  // Lowest-RAM sealed segment: rows have empty live vectors; codes live in
  // `packed` (often a MappedFile view). `live_slots[i]` maps row ordinal →
  // packed slot (UINT32_MAX for tombstones).
  static Result<std::shared_ptr<const Segment>> BuildFromPacked(
      uint64_t id, Metric metric, std::shared_ptr<std::vector<Row>> rows,
      std::shared_ptr<const CompactVectorStore> packed,
      std::shared_ptr<const std::vector<uint32_t>> live_slots,
      VectorEncoding encoding);

  uint64_t id() const { return id_; }
  size_t row_count() const { return rows_->size(); }
  // Rows that are not tombstones.
  size_t live_row_count() const { return live_rows_; }
  const std::vector<Row>& rows() const { return *rows_; }
  std::shared_ptr<const std::vector<Row>> ShareRows() const { return rows_; }
  // Dimension of the first live vector; 0 without any.
  uint32_t dimension() const { return dimension_; }
  const TagIndex& tag_index() const { return tag_index_; }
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

  // Logical live vector payload bytes (on-disk / packed size).
  uint64_t VectorBytesUsed() const;
  // Anonymous heap retaining vector payloads (0 when file-backed).
  uint64_t VectorHeapBytesUsed() const;

  // Rows with float32 vectors materialized (for compaction / HNSW build).
  std::vector<Row> MaterializedRows() const;

  SegState index_state() const {
    return index_state_.load(std::memory_order_acquire);
  }

  // Installed HNSW index; null while not READY and when there is none.
  const VectorIndex* hnsw_index() const {
    return index_state() == SegState::kReady ? hnsw_index_.get() : nullptr;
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
  // BUILDING → PENDING (build interrupted / abandoned).
  void AbortIndexBuild() const;

  // Mean of live vectors (lazily computed once, thread-safe). Empty when the
  // segment has no live vectors. Used for SPANN-style query-aware pruning.
  const std::vector<float>& Centroid() const;

  // Point lookup by binary search over the sorted id index.
  std::optional<Row> Get(const RowId& row_id) const;

  // Position in rows() of the row with this id, or kNoRow. `hash` is
  // Hash64(id); passing it saves rehashing when probing several segments.
  static constexpr uint32_t kNoRow = 0xFFFFFFFFu;
  uint32_t Find(std::string_view id, uint64_t hash) const;
  uint32_t Find(std::string_view id) const;

  // Copy of rows()[ordinal] with its vector filled in.
  Row MaterializeRow(uint32_t ordinal) const;

  // Appends the codes of a live row's vector in `encoding`; a plain copy when
  // that is how the segment stores it.
  Status AppendCodes(uint32_t ordinal, VectorEncoding encoding,
                     std::string* out) const;

  // ANN search over non-tombstoned rows of this segment.
  // When `tags` is non-empty, only ordinals matching the tag bitmap AND are
  // scored (post-filter / bitmap-driven exact scan — docs/indexing.md §7).
  // Unfiltered: exact while not READY; HNSW graph after READY (when present).
  std::vector<SearchHit> Search(
      VectorView query, uint32_t top_k, uint32_t ef_search,
      const std::set<std::string>& tags = {}) const;

  // Same search returning positions in rows(). Rows in `hidden` are neither
  // returned nor counted.
  std::vector<RowHit> SearchRows(VectorView query, uint32_t top_k,
                                 uint32_t ef_search,
                                 const std::set<std::string>& tags = {},
                                 const RowMask* hidden = nullptr) const;

 private:
  Segment(uint64_t id, Metric metric,
          std::shared_ptr<const std::vector<Row>> rows,
          std::unique_ptr<VectorIndex> index, TagIndex tag_index,
          VectorEncoding encoding,
          std::shared_ptr<const CompactVectorStore> packed,
          std::shared_ptr<const std::vector<uint32_t>> live_slots);

  Status DecodeRowVector(size_t ordinal, std::vector<float>* out) const;

  uint64_t id_;
  Metric metric_;
  std::shared_ptr<const std::vector<Row>> rows_;  // never null
  size_t live_rows_ = 0;
  uint32_t dimension_ = 0;
  IdFilter id_filter_;
  std::unique_ptr<VectorIndex> index_;  // exact; always present
  TagIndex tag_index_;
  VectorEncoding vector_encoding_ = VectorEncoding::kFloat32;
  std::shared_ptr<const CompactVectorStore> packed_;
  // Parallel to rows_: packed slot for live rows, else UINT32_MAX.
  std::shared_ptr<const std::vector<uint32_t>> live_slots_;

  // hnsw_index_ is written only by the owner of a BUILDING state and read only
  // after observing READY.
  mutable std::atomic<SegState> index_state_{SegState::kPending};
  mutable std::unique_ptr<VectorIndex> hnsw_index_;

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
