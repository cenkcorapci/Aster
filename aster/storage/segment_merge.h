#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "aster/columns/column.h"
#include "aster/core/features.h"
#include "aster/core/row_mask.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/storage/segment.h"
#include "aster/vector/vector_encoding.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_build.h"
#endif

namespace aster {

// Last-write-wins merge of immutable segments (docs/indexing.md §6). Decides
// which rows survive, in id order, and hands out their contents piece by piece
// so that a compaction never holds a second copy of the vectors in memory.
// Compactions of aster::Db (aster/db/db_maintenance.cc) and CompactSegments()
// are made of it.
//
// The constructor makes all decisions; the methods only read, and any number of
// threads may call them. "Row" means a position among the surviving rows.
class SegmentMerge {
 public:
  using Inputs = std::vector<std::shared_ptr<const Segment>>;

  using DropTombstone =
      std::function<bool(std::string_view id, const RowStamp& stamp)>;

  // `inputs` are ordered from oldest to newest: of two versions with the same
  // stamp, that of the earlier input stays.
  // hidden[i] lists rows of inputs[i] to leave out because a newer version
  // exists elsewhere; it may be null, and `hidden` may be empty. The masks are
  // not needed after the constructor.
  // drop_tombstone decides, per surviving tombstone, whether it is purged;
  // that is only safe when no older version of the row can exist outside
  // `inputs` (tla/AsterLsmIndex.tla NoResurrection).
  // Rows that have expired by `now` become tombstones.
  SegmentMerge(Inputs inputs, std::vector<const RowMask*> hidden,
               const DropTombstone& drop_tombstone, Timestamp now = 0);

  size_t row_count() const { return rows_.size(); }
  // Whether all surviving vectors have dimension().
  bool uniform_dimension() const { return uniform_dimension_; }
  uint32_t dimension() const { return dimension_; }

  // Surviving rows [begin, end).
  struct Range {
    size_t begin = 0;
    size_t end = 0;
  };

  // Splits the output into ranges of at most about `max_bytes` each when a
  // row's vectors take `vector_bytes`. Every range has at least one row.
  std::vector<Range> Split(uint64_t max_bytes, uint64_t vector_bytes) const;

  // The rows of a range, encoded, with their columns. `columns` is the schema;
  // without it the output has no columns, only the times of expiry.
  Result<std::shared_ptr<const RowTable>> Rows(
      Range range, bool with_vectors = false,
      const ColumnSchema& columns = {}) const;
  // Per row of the range its position among the live rows, or UINT32_MAX.
  std::vector<uint32_t> LiveSlots(Range range) const;
  // Vector of a surviving live row.
  std::vector<float> VectorOf(size_t row) const;
  // Appends the codes of a live row's vectors, packed by `layout`.
  Status AppendCodes(size_t row, const VectorLayout& layout,
                     std::string* out) const;
  // Codes of the range's live rows in one heap store. Needs
  // uniform_dimension().
  Result<std::shared_ptr<const CompactVectorStore>> Pack(
      Range range, VectorEncoding encoding) const;

#if ASTER_ENABLE_HNSW
  // Graph for a field of `output`, the packed segment made from `range`.
  // Continues from the input graph that covers most of it when at most
  // `max_removed` (a share, 0 to 1) of that graph's nodes did not survive in
  // `range`. Negative: always starts from scratch.
  Result<HnswGraph> BuildGraph(Range range, const Segment& output,
                               HnswBuilder& builder, double max_removed,
                               size_t field = 0) const;
#endif

 private:
  // Where a surviving row comes from.
  struct Source {
    uint32_t input;
    uint32_t ordinal;
    bool tombstone = false;  // deleted, or expired by the time of the merge
  };
  const RowTable& TableOf(size_t row) const {
    return inputs_[rows_[row].input]->rows();
  }
  bool IsTombstone(size_t row) const { return rows_[row].tombstone; }
  std::string ColumnsOf(Range range, const ColumnSchema& columns) const;

  Inputs inputs_;
  std::vector<Source> rows_;
  uint32_t dimension_ = 0;
  bool uniform_dimension_ = true;
};

}  // namespace aster
