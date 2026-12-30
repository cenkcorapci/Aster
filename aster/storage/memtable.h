#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "aster/core/types.h"

namespace aster {

// Single-threaded write buffer of the embedded (Tiny) engine. Rows accumulate
// here until the table is flushed into an immutable segment. aster::Db uses
// ConcurrentMemtable instead.
//
// Deletes are recorded as tombstone rows so they propagate through flush,
// segment search, and compaction (see tla/AsterLsmIndex.tla).
class Memtable {
 public:
  // Applies a write with LWW semantics: an older write never overwrites a
  // newer one. Returns true if the row was applied.
  bool Apply(Row row);

  // Newest version of the row. A deleted one is returned too, with `tombstone`
  // set; nothing means that the memtable does not know the id.
  std::optional<Row> Get(const RowId& id) const;

  // All rows including tombstones, in id order (copy). Prefer Take()/ForEach.
  std::vector<Row> Scan() const;

  // Moves all rows out, in id order, and leaves the memtable empty. For a
  // flush, which needs no second copy of them this way.
  std::vector<Row> Take();

  // Zero-copy iteration for search / stats.
  template <typename Fn>
  void ForEach(Fn&& fn) const {
    for (const auto& [_, row] : rows_) fn(row);
  }

  size_t row_count() const { return rows_.size(); }
  // Ids, vectors, metadata and tags, plus sizeof(Row) for each row.
  size_t approximate_bytes() const { return approximate_bytes_; }
  bool empty() const { return rows_.empty(); }

 private:
  std::map<RowId, Row> rows_;
  size_t approximate_bytes_ = 0;
};

}  // namespace aster
