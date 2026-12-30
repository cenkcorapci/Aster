#pragma once

// Private implementation of aster::Db. Not part of the embedded API.
//
// Concurrency follows tla/AsterLsmIndex.tla. Readers copy one pointer to an
// immutable View and never wait for a writer, flush, compaction or index
// build. Every change installs a new View in a single step:
//
//   write       append to WAL, then to the active memtable     (write_mu_)
//   Rotate      freeze the memtable together with its WAL      (write_mu_)
//   flush       oldest frozen memtable -> segment              (flush_mu_)
//   compaction  several segments -> their merge                (compaction_mu_)
//   manifest    write the durable segment list, then delete
//               the files it made redundant                    (manifest_mu_)
//
// Locks are taken in this order: compaction_mu_, flush_mu_, install_mu_,
// manifest_mu_, write_mu_, wal_sync_mu_, background_mu_, view_mu_. No lock is
// taken while one of the others is held, except for the one inside
// MergeWhenIdle(), which comes before all of these. The work is split over
// four files: db_write.cc, db_read.cc, db_maintenance.cc and db_files.cc. For
// the reasoning see docs/consistency.md, "How it works: one server".

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "aster/columns/search_terms.h"
#include "aster/core/row_mask.h"
#include "aster/db/db.h"
#include "aster/storage/concurrent_memtable.h"
#include "aster/storage/segment_merge.h"

namespace aster {

class Db::Impl {
 public:
  explicit Impl(Options options);
  // Stops background work. A durable Db first writes out frozen memtables so
  // that a clean shutdown leaves a single WAL file.
  ~Impl();

  // Loads options.data_dir. Call before StartThreads() and any other method.
  Status Recover();
  void StartThreads();

  // Logs and applies the rows, which are moved from. `limited`: subject to
  // the resource limits.
  Status Write(std::span<Row> rows, bool limited = true);
  Row GetRaw(const RowId& id) const;
  std::vector<RowState> States(std::span<const RowId> ids) const;
  void ForEachRow(const RowVisitor& visit) const;
  Result<std::vector<SearchHit>> Search(const SearchRequest& request) const;
  Status Flush();
  Status Compact();
  Status BuildPendingIndexes();

  size_t segment_count() const;
  bool idle_merge_pending() const;
  bool idle_work_pending() const {
    return idle_flush_pending() || idle_merge_pending();
  }
  size_t column_bytes() const;
  // Whether any segment has rows that will expire.
  bool expiry_pending() const;
  size_t memtable_rows() const;
  size_t approximate_row_count() const;
  size_t approximate_write_memory_bytes() const;
  std::vector<std::shared_ptr<const Segment>> segments() const;

  StorageMode storage_mode() const { return storage_mode_.load(); }
  Status SetStorageMode(StorageMode mode);
  ResourceLimits resource_limits() const;
  Status SetResourceLimits(const ResourceLimits& limits);
  const std::string& data_dir() const { return options_.data_dir; }
  // Whether the options make sense; nothing can be stored otherwise.
  const Status& setup() const { return setup_; }
  const VectorSchema& schema() const { return schema_; }
  const ColumnSchema& columns() const { return columns_; }
  Timestamp Now() const;
  void SetSearchDefaults(size_t field, uint32_t ef_search, uint32_t probes) {
    if (field >= schema_.fields().size()) return;
    if (ef_search > 0) ef_search_[field] = ef_search;
    if (probes > 0) probes_[field] = probes;
  }

 private:
  // A memtable and the rotated WAL files that can rebuild it. wal_files is
  // guarded by write_mu_ until the memtable is frozen, and constant from
  // then on.
  struct Stage {
    explicit Stage(const VectorSchema& schema)
        : rows(schema.named() ? ConcurrentMemtable(schema.LayoutFor(0).parts(),
                                                   schema.metrics())
                              : ConcurrentMemtable(schema.metrics()[0])) {}
    ConcurrentMemtable rows;
    std::vector<std::string> wal_files;
    // steady_clock ticks of the first write; 0 while empty.
    std::atomic<int64_t> first_write{0};
  };

  // A segment as readers see it. No two rows of a View's segments with the
  // same id are both visible: all but the newest are in `hidden`.
  struct LiveSegment {
    std::shared_ptr<const Segment> segment;
    std::shared_ptr<const RowMask> hidden;  // null: nothing hidden
    size_t live_rows = 0;                   // visible, not a tombstone
  };

  // Everything that a read needs. Immutable but for the active memtable,
  // which grows; a reader limits itself to a snapshot of it. Whoever holds a
  // View keeps its memtables and segments alive.
  struct View {
    std::shared_ptr<Stage> active;
    std::vector<std::shared_ptr<Stage>> frozen;  // oldest first
    std::vector<LiveSegment> segments;           // oldest first
  };

  struct PendingWrite;

  std::shared_ptr<const View> CurrentView() const;
  // Replaces the view by a copy changed by `change`.
  void UpdateView(const std::function<void(View&)>& change);

  // --- Writing (db_write.cc) ---
  // Appends and applies a group of writes as one unit and sets their status.
  void Commit(std::span<PendingWrite* const> group);
  // Commit() for SyncPolicy::kAlways: writes that arrive during an fsync share
  // the next one.
  void CommitGrouped(PendingWrite& write);
  // One row under a memory budget or quota.
  Status WriteWithLimits(PendingWrite& write);
  // Whether max_vectors and storage_quota_bytes admit the row. *live_change
  // becomes what it adds to the number of live rows: -1, 0 or 1.
  // CheckCountLocked() compares with live_rows_ as it is; CheckQuotaLocked()
  // counts the rows when needed.
  Status CheckQuotaLocked(const Row& row, int* live_change);
  Status CheckCountLocked(const Row& row, int* live_change) const;
  // Writes the group to the log; all of it or, on failure, none.
  Status AppendLocked(std::span<PendingWrite* const> group);
  void ApplyLocked(PendingWrite& write);
  // Returns once the active memtable may grow; releases the lock to wait.
  Status WaitForRoomLocked(std::unique_lock<std::mutex>& write_lock);
  // Freezes the active memtable unless it is empty.
  Status RotateLocked();
  // Renames the log to WAL.<n>, hands it to the active memtable and starts
  // an empty one. On failure the old log stays in use.
  Status RotateWalLocked();
  // Freezes the active memtable when it reached its size limit.
  void RotateIfFullLocked();
  size_t memtable_limit() const;
  // Goes through all memtables, and through segments whose rows expire.
  size_t CountLiveRowsLocked();
  // Thread for SyncPolicy::kEveryMs.
  void SyncLoop();

  // --- Reading (db_read.cc) ---
  // Newest version of a row: in a memtable or in a segment.
  struct Located {
    const ConcurrentMemtable* memtable = nullptr;
    const Segment* segment = nullptr;  // both null: no version anywhere
    uint32_t position = 0;
    RowStamp stamp{};
    bool tombstone = false;

    bool found() const { return memtable != nullptr || segment != nullptr; }
    bool live() const { return found() && !tombstone; }
  };
  // One state of the Db for all of a read: what is written, or expires, while
  // it runs makes no difference to it.
  struct Reading {
    struct Memtable {
      const ConcurrentMemtable* rows;
      uint32_t snapshot;
    };
    std::shared_ptr<const View> view;
    std::vector<Memtable> memtables;  // oldest first
    Timestamp now = 0;
  };
  // Takes the current state. Everything acknowledged before is in it.
  Reading Read() const;
  // Rows that have expired are located as tombstones.
  static Located FindInSegments(const View& view, std::string_view id,
                                uint64_t hash, Timestamp now);
  static Located FindNewest(const Reading& reading, std::string_view id);
  // Counts a search towards max_qps; ResourceExhausted when it is one too
  // many.
  Status AdmitSearch() const;
  // What to search a searchable column for.
  struct Match {
    size_t column = 0;
    PostingIndex::Request request;  // but for top_k and the masks
    // Rows of each memtable that match, best first.
    std::vector<std::vector<RowHit>> in_memtables;
  };
  // A vector to search a field for, or words or a sparse vector for a column.
  struct Target {
    size_t field = 0;
    std::vector<float> vector;
    float weight = 1.0f;
    std::shared_ptr<Match> match = nullptr;  // null: a vector
  };
  // What a request asks for; empty when that cannot match anything.
  Result<std::vector<Target>> ResolveTargets(
      const Reading& reading, const SearchRequest& request) const;
  Result<Target> ResolveMatch(const Reading& reading, const MatchQuery& query,
                              const SearchRequest& request) const;
  // Score of a memtable's row, or NaN if it does not match.
  float MatchScore(const Match& match, const Row& row) const;
  // `alone`: the request has no other target.
  std::vector<SearchHit> SearchTarget(const Reading& reading,
                                      const Target& target, uint32_t top_k,
                                      const SearchRequest& request,
                                      bool alone) const;
  // Candidates of every target, ranked by request.fusion.
  std::vector<SearchHit> SearchTargets(const Reading& reading,
                                       const std::vector<Target>& targets,
                                       uint32_t top_k,
                                       const SearchRequest& request) const;
  // Fills SearchHit::fields.
  Status AddColumns(const Reading& reading, const SearchRequest& request,
                    std::vector<SearchHit>* hits) const;
  // Per segment of the view, whether segment_prune_epsilon lets a search
  // skip it.
  std::vector<bool> FarSegments(const View& view, VectorView query) const;

  // --- Flush, compaction, index builds (db_maintenance.cc) ---
  // Both need flush_mu_. FlushFrozen turns every frozen memtable into a
  // segment, oldest first; RotateAndFlush freezes the active one before.
  Status FlushFrozen();
  Status RotateAndFlush();
  // Writes one memtable, which must be the oldest frozen one, and replaces
  // it by its segment in the view.
  Status FlushStage(const std::shared_ptr<Stage>& stage);
  // The next three need compaction_mu_.
  // Merges segments until neither compaction trigger applies.
  Status RunCompactions();
  // The positions of what to merge next, except of the segments in `busy`.
  std::vector<size_t> PickCompaction(
      const View& view, const std::vector<uint64_t>& busy = {}) const;
  // Replaces the segments at the given positions of `view`, which must be the
  // current one, by their merge. Fails with kUnavailable once *cancel is true.
  // `extend_graph`: continue from the largest input graph where possible.
  Status CompactInputs(const View& view, const std::vector<size_t>& inputs,
                       const std::atomic<bool>& cancel, bool extend_graph);
  // Segments worth merging while nothing is written; none if fewer than two.
  std::vector<size_t> PickIdleMerge(const View& view) const;
  // Merges PickIdleMerge() if writes_ is still *seen and nothing else is going
  // on. True when it is worth trying again later.
  bool MergeWhenIdle(uint64_t* seen);
  // Takes compaction_mu_ for a caller that is waited for: an idle merge that
  // holds it gives up.
  std::unique_lock<std::mutex> LockCompaction();
  // After a flush outside Flush(): leaves compaction to its thread, but waits
  // when that one has fallen far behind.
  void CompactLater();
  // Writes rows into a new segment. `append_codes` as in SstableVectors.
  Result<std::shared_ptr<const Segment>> MakeSegment(
      uint64_t id, std::shared_ptr<const RowTable> rows,
      const VectorLayout& layout,
      const std::function<Status(size_t, std::string*)>& append_codes);
  // Hides, in either segment, the rows for which the other has a newer
  // version. On equal versions `older` wins.
  static void HideReplaced(LiveSegment& older, LiveSegment& newer);

  // Builds and installs the graph of a segment whose build the caller began.
  Status BuildIndex(const std::shared_ptr<const Segment>& segment);
#if ASTER_ENABLE_HNSW
  HnswBuilder NewBuilder(const VectorField& field,
                         const std::atomic<bool>& cancel) const;
  // Makes the graph of one HNSW field.
  using BuildGraph =
      std::function<Result<HnswGraph>(size_t field, HnswBuilder& builder)>;
  // Builds, stores and installs the indexes of a segment whose build the caller
  // began.
  Status InstallIndexes(const Segment& segment, const BuildGraph& build_graph,
                        const std::atomic<bool>& cancel);
  // A copy of `vectors` in int8 codes, for building a graph when the vectors do
  // not fit into the memory: a build compares them in random order, hundreds of
  // times each. In a file that is gone when the copy is. Null when there is no
  // need or no gain. `lists` is the memory that the build itself takes.
  Result<std::shared_ptr<const CompactVectorStore>> CopyForBuild(
      const CompactVectorStore& vectors, Metric metric, uint64_t lists,
      const std::string& name) const;
  Result<std::unique_ptr<VectorIndex>> MakeIndex(
      const Segment& segment, size_t field, const BuildGraph& build_graph,
      const std::atomic<bool>& cancel) const;
  // Writes an index file through `write` unless the Db is in memory.
  Status StoreIndex(
      const std::string& name,
      const std::function<Status(
          const std::function<Status(std::string_view)>& sink)>& write) const;
#endif

  // Starts a background thread on its first use: an idle Db, one of many in a
  // multi-tenant server, should not cost more than it must. Needs
  // background_mu_.
  void StartOnce(std::thread& thread, void (Impl::*loop)());
  // Memtables are searched row by row. One with this many rows is flushed once
  // writes pause, to be searched by an index: smaller ones cost no more than
  // an additional graph.
  static constexpr uint32_t kIdleFlushRows = 2048;
  bool flushes_when_idle() const;
  bool idle_flush_pending() const;
  void FlushLoop();
  void CompactionLoop();
  void IndexLoop();
  // Segments that the next compaction will take soon, so that graphs of their
  // own would be wasted work. Needs background_mu_.
  std::vector<uint64_t> SoonMerged() const;
  void RequestFlush();
  void RequestCompaction();
  void RequestIndexBuild();

  // --- Files (db_files.cc) ---
  Result<std::shared_ptr<const Segment>> LoadSegment(
      uint64_t id, const std::string& path) const;
  Status RecoverSegments();
#if ASTER_ENABLE_HNSW
  // The index of a segment's field from its file, mapped unless the policy pins
  // it.
  Result<std::unique_ptr<VectorIndex>> LoadIndex(const Segment& segment,
                                                 size_t field) const;
  // Installs the indexes of a segment whose build the caller began, from its
  // files.
  Status LoadIndexes(const Segment& segment) const;
#endif
  Status RecoverWal();
  void RemoveOrphans() const;
  // `paths` are redundant given the current view; the next manifest that gets
  // written deletes them.
  void DeleteAfterPublish(const std::vector<std::string>& paths);
  // Writes the list of current segments, then deletes files made redundant.
  // After a failure the old manifest and all its files remain, and
  // manifest_stale_ is set.
  Status PublishManifest();
  // Copies a file to the object store, if the mode asks for that.
  Status MirrorObject(const std::string& name) const;
  // Copies a graph file there and pins its upper layers in local memory, if
  // the mode asks for that.
  Status PinHnswUpperLayers(const std::string& name) const;
  // Both of the above for all files of the current segments.
  Status ApplyObjectStorePolicy() const;

  bool durable() const { return !options_.data_dir.empty(); }
  // Whether files must survive a power failure.
  bool sync_files() const { return options_.wal_sync != SyncPolicy::kNever; }
  uint64_t max_segment_bytes() const;
  std::string PathTo(const std::string& name) const;
  static std::string SegmentName(uint64_t id);
  // Empty for fields without an index.
  std::string IndexName(uint64_t id, size_t field) const;
  std::vector<std::string> IndexNames(uint64_t id) const;
  std::string WalPath() const { return PathTo("WAL"); }

  // See setup().
  Status setup_;
  VectorSchema schema_;
  ColumnSchema columns_;
  std::unique_ptr<SearchTerms> search_terms_;
  std::array<std::atomic<uint32_t>, VectorLayout::kMaxParts> ef_search_{};
  std::array<std::atomic<uint32_t>, VectorLayout::kMaxParts> probes_{};
  Options options_;  // storage_mode and limits live in the members below
  std::atomic<StorageMode> storage_mode_;

  mutable std::mutex view_mu_;
  std::shared_ptr<const View> view_;

  std::mutex compaction_mu_;
  std::atomic<int> compaction_waiters_{0};
  std::atomic<bool> cancel_idle_merge_{false};
  std::mutex flush_mu_;
  // Held to replace View::segments, which a flush and a compaction may want
  // to do at the same time.
  std::mutex install_mu_;
  std::atomic<uint64_t> next_segment_id_{1};

  std::mutex manifest_mu_;
  uint64_t manifest_generation_ = 0;
  std::atomic<bool> manifest_stale_{false};  // the last write of it failed
  std::mutex obsolete_mu_;
  // Paths that the next manifest makes redundant. Guarded by obsolete_mu_.
  std::vector<std::string> obsolete_files_;

  // Writers. Guarded by write_mu_, but for the atomics and as noted.
  mutable std::mutex write_mu_;
  std::condition_variable room_cv_;  // a frozen memtable was flushed
  std::atomic<uint64_t> writes_{0};  // applied so far
  std::shared_ptr<Stage> active_;    // same as view_->active
  std::optional<WalWriter> wal_;
  uint64_t wal_sequence_ = 0;  // of the last rotated WAL file
  Status flush_error_;         // of the last flush attempt
  ResourceLimits limits_;
  // Live rows, maintained only while a quota needs it.
  std::optional<size_t> live_rows_;
  Timestamp live_rows_at_ = 0;  // counts what had not expired by then
  std::chrono::steady_clock::time_point recount_after_;
  std::atomic<bool> limits_writes_{false};

  // Group commit under SyncPolicy::kAlways.
  std::mutex queue_mu_;
  std::vector<PendingWrite*> write_queue_;
  bool has_leader_ = false;

  // Periodic fsync under SyncPolicy::kEveryMs.
  std::mutex wal_sync_mu_;  // held while syncing or replacing wal_
  std::condition_variable wal_sync_cv_;
  std::atomic<bool> wal_sync_idle_{true};
  // Set until the log is replaced: pages of a failed fsync may be lost even if
  // the next one succeeds.
  std::atomic<bool> wal_sync_failed_{false};
  bool stop_sync_ = false;

  mutable std::mutex qps_mu_;
  mutable std::chrono::steady_clock::time_point qps_window_start_{};
  mutable uint32_t qps_window_count_ = 0;
  // Of a durable Db whose options name no dimension: that of its first vector.
  std::atomic<uint32_t> adopted_dimension_{0};
  // False if a stored vector cannot have this size.
  bool AdoptDimension(size_t size);
  // Copy of limits_.max_qps, so that searches do not take write_mu_.
  std::atomic<uint32_t> max_qps_{0};
  // Searches under way, which share the cores.
  mutable std::atomic<unsigned> active_searches_{0};

  // Background threads. The flags and compacting_ are guarded by
  // background_mu_.
  std::mutex background_mu_;
  std::condition_variable flush_cv_;
  std::condition_variable compaction_cv_;
  std::condition_variable index_cv_;
  std::condition_variable index_done_cv_;
  bool flush_requested_ = false;
  bool compaction_requested_ = false;
  bool index_requested_ = false;
  bool stopping_ = false;
  std::atomic<bool> cancel_builds_{false};
  // Segments being merged; building their own graphs would be wasted work.
  std::vector<uint64_t> compacting_;
  int compactions_running_ = 0;  // calls of RunCompactions()

  std::thread flush_thread_;
  std::thread compaction_thread_;
  std::thread index_thread_;
  std::thread sync_thread_;
};

}  // namespace aster
