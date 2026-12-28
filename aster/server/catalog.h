#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "aster/core/features.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/db/db.h"

namespace aster {

class S3Storage;

struct CollectionInfo {
  std::string name;
  uint32_t dimension = 0;
  Metric metric = Metric::kCosine;
  StorageMode storage_mode = StorageMode::kHot;
  ResourceLimits resource_limits{};
#if ASTER_ENABLE_HNSW
  // 0 = Db default (m=16, ef_construction=128, ef_search_default=64).
  uint32_t hnsw_m = 0;
  uint32_t hnsw_ef_construction = 0;
  uint32_t hnsw_ef_search_default = 0;
#endif
};

// Settings that can change while a collection is in use. Unset fields keep
// their value.
struct CollectionChanges {
  std::optional<uint64_t> max_vectors;
  std::optional<size_t> memory_budget_bytes;
  std::optional<uint32_t> max_qps;
  std::optional<uint64_t> storage_quota_bytes;
  std::optional<IsolationLevel> isolation;
#if ASTER_ENABLE_HNSW
  std::optional<uint32_t> hnsw_ef_search_default;
#endif

  void ApplyTo(CollectionInfo* info) const;
};

struct UsageStats {
  uint64_t upserts = 0;
  uint64_t deletes = 0;
  uint64_t searches = 0;
  uint64_t gets = 0;
  size_t collections = 0;
  size_t vectors_estimate = 0;
  size_t segments = 0;
  size_t memtable_rows = 0;
  // Segments above compaction_tier_threshold, summed across collections.
  size_t compaction_backlog = 0;
};

// Per-collection statistics (GET /v1/collections/{name}/stats).
struct CollectionStats {
  uint32_t dimension = 0;
  Metric metric = Metric::kCosine;
  size_t vectors_estimate = 0;
  size_t segments = 0;
  size_t memtable_rows = 0;
  size_t write_memory_bytes = 0;
  size_t compaction_backlog = 0;
  // Segments will be merged once writes pause.
  bool idle_merge_pending = false;
};

// Optional breakdown returned by Catalog::Flush (memtable seal vs HNSW build).
struct CatalogFlushStats {
  double memtable_flush_seconds = 0.0;
  double index_build_seconds = 0.0;
};

// Multi-collection facade over aster::Db for the single-node SaaS kernel.
// Layout under data_dir:
//   CATALOG          — one line per collection:
//                      name\tdimension\tmetric[\tstorage_mode
//                      [\tmax_vectors\tmemory_budget\tmax_qps
//                       \tstorage_quota\tisolation]]
//   <name>/          — Db durable directory (MANIFEST, WAL, seg_*.ast)
//
// Db instances are shared_ptr so search/get can run without holding mu_
// for the whole call (DropCollection cannot free a Db still in use).
class Catalog {
 public:
  static constexpr uint32_t kMaxDimension = 8192;

  struct Options {
    std::string data_dir;  // required (durable)
    SyncPolicy wal_sync = SyncPolicy::kEveryMs;
    size_t memtable_flush_bytes = 64 << 20;
    size_t compaction_tier_threshold = 4;
    size_t max_segments_before_compact = 8;
    uint64_t idle_compaction_ms = 5000;  // 0 = off; see Db::Options
    // Shared object store for WARM/COLD collections (optional; required when
    // any collection uses a non-HOT storage mode).
    std::shared_ptr<S3Storage> object_store;
  };

  static Result<std::unique_ptr<Catalog>> Open(Options options);

  static std::string MetricToString(Metric m);
  static Result<Metric> MetricFromString(const std::string& s);

  // Lifecycle phase 1: durable placeholder (not searchable/writeable yet).
  Status CreateCollectionCreated(const std::string& name);
  // Lifecycle phase 2: provides vector config and opens the underlying Db.
  Status ConfigureCollection(const CollectionInfo& info);

  // Backwards compatible: single-call create+configure (used by HTTP API).
  Status CreateCollection(const CollectionInfo& info);
  // Applies the changes to the running collection and persists them. Returns
  // the new configuration.
  Result<CollectionInfo> UpdateCollection(const std::string& name,
                                          const CollectionChanges& changes);
  // Removes the collection from the catalog and deletes data_dir/<name>/.
  Status DropCollection(const std::string& name);
  std::vector<CollectionInfo> ListCollections() const;
  std::optional<CollectionInfo> GetCollection(const std::string& name) const;

  Status Upsert(const std::string& collection, Row row);
  // One WAL write for all rows; see Db::UpsertBatch for partial failures.
  Status UpsertBatch(const std::string& collection, std::vector<Row> rows);
  Status Delete(const std::string& collection, const RowId& id,
                Timestamp timestamp);
  Result<std::optional<Row>> Get(const std::string& collection,
                                 const RowId& id) const;
  Result<std::vector<SearchHit>> Search(const std::string& collection,
                                        const SearchRequest& request) const;
  Status Flush(const std::string& collection,
               CatalogFlushStats* stats = nullptr);
  Status Compact(const std::string& collection);

  UsageStats Usage() const;
  // nullopt when the collection does not exist or is not yet configured.
  std::optional<CollectionStats> Stats(const std::string& collection) const;

 private:
  explicit Catalog(Options options);

  Status Load();
  Status PersistCatalog() const;
  Result<std::shared_ptr<Db>> LookupDb(const std::string& name) const;
  static Status ValidateName(const std::string& name);
  std::string CollectionDir(const std::string& name) const;

  Options options_;
  // Serializes UpdateCollection, so that the last change persisted is also the
  // last one applied. Taken before mu_.
  std::mutex update_mu_;
  mutable std::mutex mu_;
  std::unordered_map<std::string, CollectionInfo> infos_;
  std::unordered_map<std::string, std::shared_ptr<Db>> dbs_;
  // Dropped collections whose files are still being removed. Their names
  // cannot be reused yet: a new Db would share the directory with the old one.
  std::unordered_set<std::string> dropping_;
  mutable UsageStats usage_;
};

}  // namespace aster
