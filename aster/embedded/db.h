#pragma once

// In-memory engine for Arduino, microcontrollers and other targets without
// files: a memtable and sealed segments, no log and no SSTables. It searches
// exactly, except that builds with HNSW give merged segments a graph. The
// durable engine is aster/db/db.h. To build this one:
//   bazel build --config=arduino //aster:embedded

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/storage/memtable.h"
#include "aster/storage/segment.h"

namespace aster {
namespace embedded {

// Not thread-safe. Nothing survives the object. Rows are merged by last write
// wins, as in aster::Db. Rows with columns or an expiry (Row::fields,
// Row::expires_at) are refused: those take the durable engine.
class Db {
 public:
  struct Options {
    uint32_t dimension = 0;
    Metric metric = Metric::kCosine;
    // Upsert() and Delete() call Flush() once the memtable has this many rows.
    size_t memtable_flush_rows = 256;
    // Compact after Flush when segment count reaches this (0 = never auto).
    size_t max_segments_before_compact = 8;
  };

  explicit Db(Options options);

  // Ok as well when the memtable has a newer version of the row, which stays.
  Status Upsert(Row row);
  // Writes a tombstone. It hides versions that are not newer than `timestamp`.
  Status Delete(const RowId& id, Timestamp timestamp);

  // Newest version of the row; nothing if there is none or it was deleted.
  std::optional<Row> Get(const RowId& id) const;
  // Best top_k rows, best first. Uses vector, top_k, ef_search and tags of the
  // request and ignores the rest.
  std::vector<SearchHit> Search(const SearchRequest& request) const;

  // Moves the memtable into a segment, then merges if there are too many.
  Status Flush();
  // Merges all segments into one. Drops tombstones, unless the memtable has
  // rows that one of them may hide.
  Status Compact();

  size_t segment_count() const { return segments_.size(); }
  size_t memtable_rows() const { return memtable_.row_count(); }

 private:
  // Newest version among memtable and segments; a tombstone if there is none.
  Row Reconcile(const RowId& id) const;
  Status MaybeCompact();

  Options options_;
  Memtable memtable_;
  std::vector<std::shared_ptr<const Segment>> segments_;
  uint64_t next_segment_id_ = 1;
};

}  // namespace embedded
}  // namespace aster
