#pragma once

// Public embedded / in-process API contract for Aster.
//
// This header is the stable surface for linking the installable engine into a
// process (single collection, LSM memtable + segments). Prefer Bazel dep
// `//aster:embedded_lib` (re-exports `//aster/db`). Downstream code should
// depend only on the public declarations below — not on private members or
// .cc details.

//
// Versioning
// ----------
// Product / API version: repo-root VERSION, mirrored by ASTER_VERSION_* in
// aster/core/version.h (kept in sync by scripts/bump-version.sh).
// Breaking changes to this contract require a MAJOR bump, a CHANGELOG.md
// entry, and a note in docs/versioning.md. Additive / clarifying changes
// are MINOR or PATCH. See docs/versioning.md § Embedded C++ API.
//
// Thread safety
// -------------
// A single Db instance is safe for concurrent use from multiple threads.
// Get and Search work on an immutable snapshot: they run in parallel and never
// wait for writes, Flush, Compact or index builds. A search sees every write
// acknowledged before it began. Writes are applied one group at a time; they
// wait for flushing only when two full memtables are already queued for it, or
// when a memory budget is used up.
// Open() / construction must complete on one thread before other threads call
// methods. Destroying a Db while other threads still use it is undefined.
// Distinct Db instances do not share locks (do not open the same data_dir from
// two live Db objects).
//
// Tutorial: docs/tutorials/database-management.md

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aster/core/features.h"
#include "aster/core/memory.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/core/version.h"
#include "aster/db/resource_limits.h"
#include "aster/db/storage_mode.h"
#include "aster/db/vector_schema.h"
#include "aster/index/vector_field.h"
#include "aster/storage/memtable.h"
#include "aster/storage/segment.h"
#include "aster/storage/storage_policy.h"
#include "aster/storage/wal.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_graph.h"
#endif

namespace aster {

class S3Storage;

// Single-node, single-collection engine: memtable + immutable indexed
// segments, searched together and merged (LSM-style, docs/design.md).
//
// When Options::data_dir is set, Flush persists SSTables + a manifest and
// Upsert/Delete append to a WAL so Open() can recover after a crash
// (tla/AsterLsmIndex.tla WalTruncationSafe / SearchCompleteness).
//
// Background threads flush the memtable when size (memtable_flush_bytes)
// and/or time (memtable_flush_ms) triggers are hit, merge similar-sized
// segments (size-tiered compaction, compaction_tier_threshold) and build HNSW
// graphs. Everything stays searchable meanwhile.
class Db {
 public:
  // Construction / open options. Fix dimension and metric for the life of
  // the Db (and for a durable data_dir across restarts).
  struct Options {
    uint32_t dimension = 0;  // 0 = do not enforce on Upsert
    Metric metric = Metric::kCosine;
    // Sealed-segment vector packing (RAM + SSTable). Memtable/WAL stay
    // float32. See docs/vector-encoding.md.
    VectorEncoding vector_encoding = VectorEncoding::kFloat32;
    // How sealed segments are searched (docs/indexing.md).
    IndexKind index = IndexKind::kHnsw;
    IvfParams ivf_params{};
    // Named vectors, for rows with several. Replaces dimension, metric,
    // vector_encoding, index, hnsw_params and ivf_params. Fill Row::vector with
    // JoinVectors(). Fixed for the life of the data_dir.
    std::vector<VectorField> vectors;
    // Typed values of rows (docs/columns.md), encoded in Row::fields. With
    // columns, a row may have no vector if vectors have names; and if dimension
    // is 0 and `vectors` empty, rows have none at all.
    std::vector<ColumnInfo> columns;
    // Residency of sealed vectors / HNSW layers (default: cold mmap vectors).
    // See aster/storage/storage_policy.h and docs/vector-encoding.md.
    StoragePolicy storage_policy{};
    // Soft size trigger: background flush when memtable reaches this many
    // approximate bytes. Also checked on the write path. At most a sixteenth
    // of the memory the process may use.
    size_t memtable_flush_bytes = 64 << 20;
    // Periodic flush while the memtable is non-empty. 0 disables the timer.
    uint64_t memtable_flush_ms = 0;
    // Empty = in-memory only (constructor). Non-empty = durable (prefer Open).
    std::string data_dir;
    SyncPolicy wal_sync = SyncPolicy::kAlways;
    // SPANN-style query-aware pruning (NeurIPS 2021): when > 0, unfiltered
    // searches skip segments whose centroid is farther from the query than
    // (1 + epsilon) x the closest segment centroid (L2 / cosine only). Only
    // safe when segments are spatially clustered; 0 disables (exact fan-out).
    double segment_prune_epsilon = 0.0;
    // Size-tiered compaction: merge when a size bucket has this many
    // similar-sized segments (Cassandra-style; see docs/indexing.md §6.1).
    // 0 disables size-tiered auto-compaction.
    size_t compaction_tier_threshold = 4;
    // Size bucket growth factor between tiers (default 4 → L0, ~4×, ~16×…).
    size_t compaction_bucket_ratio = 4;
    // Optional hard cap: full-compact when total segment count reaches this.
    // 0 disables the cap. Kept as a safety net beside size-tiered policy.
    size_t max_segments_before_compact = 8;
    // Once no write arrived for this long and all graphs are built, segments
    // too few or too different in size for the triggers above are merged too:
    // each one costs every search a graph walk. Only segments whose size is at
    // most compaction_bucket_ratio times that of all smaller ones together are
    // rewritten, so data is not rewritten over and over. A memtable with 2048
    // rows or more is flushed after the same pause, as searches go through it
    // row by row. 0 disables both, as does disabling both triggers.
    uint64_t idle_compaction_ms = 5000;
    // Largest segment file a compaction writes; a bigger merge is split into
    // several segments with disjoint id ranges. 0 = the format's limit (4 GiB).
    // Never larger than what a third of the memory suffices to index.
    uint64_t max_segment_bytes = 0;
    // Merges forget deletes only if they are older than what this returns, so
    // that replicas which missed one can still learn of it. Called from
    // background threads. Not set = all of them.
    std::function<Timestamp()> purge_tombstones_before;
    // Time for Row::expires_at, in microseconds since the epoch; the system
    // clock unless set. Expired rows are dropped from files once they are a
    // quarter of a segment, for which segments are looked at this often.
    std::function<Timestamp()> clock;
    uint64_t expiry_check_ms = 30000;
    // Scans of several segments and memtables for one search leave out rows
    // that the others already have enough better ones for. The results are the
    // same without it, which tests and benchmarks check.
    bool joint_scans = true;
    // Hard cap on write-path memory: the memtable plus those being flushed.
    // 0 = unlimited. A write that would exceed it first waits for a flush to
    // reclaim memory; one that can never fit returns ResourceExhausted.
    // Used only when resource_limits.memory_budget_bytes is 0.
    size_t memory_budget_bytes = 0;
    // Per-collection quotas + isolation, see resource_limits.h. Can be
    // changed online with SetResourceLimits(). 0 numeric fields =
    // unlimited.
    ResourceLimits resource_limits{};
    // HOT / WARM / COLD cache layout, see storage_mode.h. Can be changed
    // online with SetStorageMode(). HOT uses local files only.
    StorageMode storage_mode = StorageMode::kHot;
    // Optional S3-compatible object store used by WARM/COLD mirroring and
    // HNSW upper-layer pins. Required when storage_mode != HOT.
    std::shared_ptr<S3Storage> object_store;
#if ASTER_ENABLE_HNSW
    // Background PENDING→BUILDING→READY HNSW builds (docs/indexing.md §4.3).
    // When false, Flush still leaves segments PENDING (exact search) until
    // BuildPendingIndexes() or the index thread is re-enabled.
    bool background_index_build = true;
    HnswParams hnsw_params{};
    uint64_t hnsw_rng_seed = 1;
    // Threads per index build. 0 = all cores on the Server profile, one
    // elsewhere. Builds run at background priority and give the same graph
    // whatever the number.
    unsigned index_build_threads = 0;
    // Optional accuracy preset that deterministically maps onto HNSW params.
    // When set, it overrides `hnsw_params` for newly built READY
    // graphs. (Already-built durable graphs still use their persisted params.)
    std::optional<AccuracyProfile> accuracy_profile = std::nullopt;
    // Compactions continue from the largest input graph (docs/indexing.md
    // §6.2): rows that are gone are unlinked and only the other inputs' rows
    // inserted. When more than this fraction of that graph's nodes are gone,
    // or with the option off, the graph is built from scratch.
    bool hnsw_compaction_insert_into_largest = true;
    double hnsw_compaction_staleness_debt_threshold = 0.3;
#endif
  };

  // In-memory or caller-managed durable setup. Starts the background flush
  // thread. For crash-safe open of an existing data_dir, use Open().
  explicit Db(Options options);
  ~Db();

  Db(const Db&) = delete;
  Db& operator=(const Db&) = delete;

  // Opens (or creates) a durable database under options.data_dir.
  // Requires non-empty data_dir. Loads manifest segments and replays WAL.
  static Result<std::unique_ptr<Db>> Open(Options options);

  // Insert or replace by id (LWW via Row::timestamp / Row::version).
  // Rejects non-tombstone vectors whose size != Options::dimension when
  // dimension != 0. Durable mode appends to the WAL before applying.
  Status Upsert(Row row);

  // Upserts (or, for tombstone rows, deletes) many rows with one WAL write and
  // at most one fsync: much cheaper than single calls when durable. Rejected
  // as a whole if any vector has the wrong size. With a memory budget or quota
  // configured, rows are admitted one by one and the first one refused stops
  // the batch; earlier rows stay applied.
  Status UpsertBatch(std::vector<Row> rows);

  // Stores a row's named vectors in row->vector, and reads them back from it.
  // Every row needs at least one of them.
  Status JoinVectors(const NamedVectors& vectors, Row* row) const;
  NamedVectors SplitVectors(const Row& row) const;

  // Tombstone delete; needs a timestamp newer than the live row to win LWW.
  Status Delete(const RowId& id, Timestamp timestamp);

  // Point lookup after reconciling memtable + segments. nullopt if missing
  // or the newest version is a tombstone.
  std::optional<Row> Get(const RowId& id) const;

  // Point lookup including tombstones. A missing row is represented by a
  // tombstone with timestamp 0. Distributed read repair uses this to ensure
  // deletes win over stale live replicas.
  Row GetRaw(const RowId& id) const;

  // For replication: applies versions that another replica has, deletes too,
  // whatever the limits say.
  Status Merge(std::vector<Row> rows);
  // Which version of a row there is, without reading it.
  struct RowState {
    RowStamp stamp{};
    bool found = false;
    bool tombstone = false;
  };
  // One state per id, in the order of `ids`. Rows that have expired count as
  // tombstones.
  std::vector<RowState> States(std::span<const RowId> ids) const;
  // Calls `visit` once for the newest version of every row, tombstones
  // included, in no particular order.
  using RowVisitor = std::function<void(std::string_view id,
                                        const RowStamp& stamp, bool tombstone)>;
  void ForEachRow(const RowVisitor& visit) const;

  // Top-k over memtable + segments; higher score is always better. Exact
  // except in segments whose HNSW graph is READY. A non-empty request.tags
  // keeps only rows with all of these tags and is always answered exactly.
  // A request over several vector fields ranks rows by request.fusion.
  // NotFound when request.like names no live row, InvalidArgument when the
  // request does not suit the vectors rows have.
  // Enforces max_qps when configured; returns ResourceExhausted on exceed.
  // Prefer this overload when callers need Status (Catalog / RPC).
  Result<std::vector<SearchHit>> TrySearch(const SearchRequest& request) const;

  // Same search as TrySearch, but drops the Status (returns {} on QPS exceed).
  // Prefer TrySearch when quota errors must be surfaced.
  std::vector<SearchHit> Search(const SearchRequest& request) const;

  // Seals the memtable into a new immutable segment. When durable, also
  // writes an SSTable, publishes the manifest, and drops the WAL behind it.
  // Then runs whatever compaction Options call for before returning.
  Status Flush();

  // Full compaction: merges all segments, LWW, purges tombstones.
  // Rewrites even a single segment when it still contains tombstones;
  // removes all SSTables when nothing live remains.
  Status Compact();

  size_t segment_count() const;
  // Whether rows will be flushed or segments merged once writes pause
  // (idle_compaction_ms).
  bool idle_merge_pending() const;
  // Of the columns and their indexes in all segments.
  size_t column_bytes() const;
  size_t memtable_rows() const;
  // Memtable + all segment rows (includes tombstones until compacted).
  size_t approximate_row_count() const;
  // Estimated bytes of the memtable and of those being flushed, replaced row
  // versions included (write-path footprint).
  size_t approximate_write_memory_bytes() const;

  // Per-segment index build states (oldest first). Empty when no segments.
  std::vector<SegState> segment_index_states() const;
  // True when that segment's Search path uses the HNSW graph.
  std::vector<bool> segment_uses_hnsw() const;

  // Number of vectors/nodes in the installed HNSW index for each segment.
  // Returns 0 when the segment has no installed READY HNSW graph.
  std::vector<size_t> segment_hnsw_index_sizes() const;

  // Synchronously run PENDING→BUILDING→READY for every live segment that is
  // still PENDING (and finish in-flight BUILDING). Used by tests; also safe
  // for callers that want READY before returning from Flush-heavy workloads.
  Status BuildPendingIndexes();

  // Current storage cache mode (HOT / WARM / COLD).
  StorageMode storage_mode() const;
  // Switches the mode while the Db is in use. WARM/COLD require
  // Options::object_store. Switching into WARM/COLD mirrors live
  // segment/index objects and (re)pins HNSW upper layers; if that fails, the
  // error is returned but the new mode is in effect.
  Status SetStorageMode(StorageMode mode);

  // Current per-collection resource limits + isolation.
  ResourceLimits resource_limits() const;
  // Replaces all limits while the Db is in use, the memory budget included.
  // Rows that are stored already stay, even above a new quota.
  Status SetResourceLimits(ResourceLimits limits);

  // How hard searches of a field try when the request does not say: ef_search
  // for graphs, lists read for IVF. 0 keeps the current value.
  void SetSearchDefaults(size_t field, uint32_t ef_search, uint32_t probes);

  // What the vectors of rows are. Immutable after construction.
  const VectorSchema& vector_schema() const;
  // The columns of rows. Immutable after construction.
  const ColumnSchema& column_schema() const;

  // Immutable after construction.
  const std::string& data_dir() const;

 private:
  class Impl;  // db_impl.h
  explicit Db(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace aster
