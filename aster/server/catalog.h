#pragma once

// The collections of a single server, and of each node of a cluster, which
// keeps its copies in one. The layers above use it through CollectionStore
// (collection_store.h).

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "aster/core/features.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/db/db.h"
#include "aster/server/collection_store.h"

namespace aster {

class S3Storage;

// The collections in one data directory, each with a Db of its own.
// Thread-safe. Layout under data_dir:
//   CATALOG          — one line per collection:
//                      name\tdimension\tmetric[\tstorage_mode
//                      [\tmax_vectors\tmemory_budget\tmax_qps
//                       \tstorage_quota\tisolation
//                       [\thnsw_m\thnsw_ef_construction\thnsw_ef_search
//                        [\tencoding\tindex\tivf_lists\tivf_probes
//                         [\tname:dimension:metric:encoding:index:hnsw_m:
//                           hnsw_ef_construction:hnsw_ef_search:ivf_lists:
//                           ivf_probes]*]]]]
//                      The last two groups are only written for collections
//                      that need them. Named vectors have the metric "named",
//                      so that releases without them refuse the catalog; "ext:"
//                      before the metric does the same for every other
//                      setting from "encoding" on. Last come settings by name:
//                      \t+name=value (since 1.9; releases before that refuse
//                      them). The layout of a split collection is
//                      +virtual_nodes=number:epoch and, once it has changed,
//                      +layout=generation:phase:next number:next epoch.
//   CATALOG.lock     — locked by the process that has the directory open
//   <name>/          — Db durable directory (MANIFEST, WAL, seg_*.ast). A file
//                      DROPPED in it marks a drop that is under way.
//
// Db instances are shared_ptr so search/get can run without holding mu_
// for the whole call (DropCollection cannot free a Db still in use).
class Catalog : public CollectionStore {
 public:
  static constexpr uint32_t kMaxDimension = 8192;

  struct Options {
    std::string data_dir;  // required (durable)
    SyncPolicy wal_sync = SyncPolicy::kEveryMs;
    size_t memtable_flush_bytes = 64 << 20;
    size_t compaction_tier_threshold = 4;
    size_t max_segments_before_compact = 8;
    uint64_t idle_compaction_ms = 5000;  // 0 = off; see Db::Options
    // See Db::Options; asked with the name of the collection.
    std::function<Timestamp(const std::string& collection)>
        purge_tombstones_before;
    // Shared object store for WARM/COLD collections (optional; required when
    // any collection uses a non-HOT storage mode).
    std::shared_ptr<S3Storage> object_store;
  };

  // Fails while another process has the same data_dir open.
  static Result<std::unique_ptr<Catalog>> Open(Options options);
  ~Catalog() override;

  // "l2", "dot", "cosine", "l1", "hamming" or "jaccard".
  static std::string MetricToString(Metric m);
  static Result<Metric> MetricFromString(const std::string& s);
  // "float32", "float16", "int8", "int10", "binary" or "bits".
  static std::string EncodingToString(VectorEncoding e);
  static Result<VectorEncoding> EncodingFromString(const std::string& s);
  // "hnsw", "ivf" or "flat".
  static std::string IndexToString(IndexKind k);
  static Result<IndexKind> IndexFromString(const std::string& s);
  // "one", "quorum" or "all".
  static std::string ConsistencyToString(Consistency c);
  static Result<Consistency> ConsistencyFromString(const std::string& s);
  // Checks the vectors and columns. Fills in the total dimension and the
  // encodings that follow from metrics.
  static Status Check(CollectionInfo* info);
  static Status CheckReplication(Replication* replication);
  // Letters, digits, '_' and '-', at most 128. Also accepts the longer
  // names, with '~', of parts of split collections.
  static Status ValidateName(const std::string& name);
  // The schemas of a collection whose settings Check() accepts.
  static Result<CollectionShape> ShapeOf(const CollectionInfo& info);
  // The line of a collection in the CATALOG file.
  static std::string ToLine(const CollectionInfo& info);
  static Result<CollectionInfo> FromLine(const std::string& line);

  // Lifecycle phase 1: durable placeholder (not searchable/writeable yet).
  Status CreateCollectionCreated(const std::string& name) override;
  // Lifecycle phase 2: provides vector config and opens the underlying Db.
  Status ConfigureCollection(const CollectionInfo& info) override;

  // Both phases in one call, as the HTTP API needs it. Also configures a
  // placeholder that exists.
  Status CreateCollection(const CollectionInfo& info) override;
  Status CreatePart(const std::string& head,
                    const CollectionInfo& part) override;
  // Applies the changes to the running collection and persists them. Returns
  // the new configuration.
  Result<CollectionInfo> UpdateCollection(
      const std::string& name, const CollectionChanges& changes) override;
  // Removes the collection from the catalog and deletes data_dir/<name>/.
  // Waits for requests that still use the collection.
  Status DropCollection(const std::string& name) override;
  std::vector<CollectionInfo> ListCollections() const override;
  Result<CollectionInfo> Describe(const std::string& name) const override;
  std::optional<CollectionInfo> GetCollection(const std::string& name) const;

  // CollectionStore. A single copy meets every consistency level.
  Status Write(const std::string& collection, std::vector<Row> rows,
               const WriteOptions& options) override;
  Status Remove(const std::string& collection, const RowId& id,
                Timestamp timestamp, const WriteOptions& options) override;
  Result<std::optional<Row>> Read(const std::string& collection,
                                  const RowId& id,
                                  std::optional<Consistency> consistency,
                                  uint32_t layout = 0) const override;
  Result<std::vector<SearchHit>> Find(
      const std::string& collection, const SearchRequest& request,
      std::optional<Consistency> consistency) const override;
  Status Export(const std::string& collection, uint32_t piece, uint32_t pieces,
                uint32_t layout, const RowSink& sink) const override;
  Status FlushAll(size_t* flushed) override;
  Result<CollectionStats> Statistics(
      const std::string& collection) const override;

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
               CatalogFlushStats* stats = nullptr) override;
  Status Compact(const std::string& collection) override;

  Result<std::shared_ptr<const CollectionShape>> Shape(
      const std::string& collection) const override;
  // For replication; see the methods of Db with these names. The caller must
  // not keep the Db.
  Result<std::shared_ptr<Db>> Open(const std::string& collection) const;

  UsageStats Usage() const override;
  QueryRegistry& queries() const override { return queries_; }
  // nullopt when the collection does not exist or is not yet configured.
  std::optional<CollectionStats> Stats(const std::string& collection) const;

 private:
  // Orders the requests that name a generation of the layout against the
  // changes of it (WriteOptions::layout): requests share `mu`, a change has it
  // alone.
  struct Fence {
    std::shared_mutex mu;
    uint32_t layout = 1;  // CollectionInfo::layout; needs `mu`
    // The collection is being filled with copies of rows, which may be older
    // than deletes it has: merges must not forget those.
    std::atomic<bool> filling{false};
  };
  // Keeps the generation as it is while it lives.
  struct Pass {
    std::shared_ptr<Fence> fence;
    std::shared_lock<std::shared_mutex> lock;
  };

  explicit Catalog(Options options);

  // Takes CATALOG.lock for as long as this lives.
  Status Lock();
  Status Load();
  // The two steps of creating a collection. Need mu_.
  Status AddPlaceholder(const std::string& name);
  Status CreateLocked(const CollectionInfo& info);
  Status Configure(const CollectionInfo& info);
  Status SetShape(const CollectionInfo& info);  // needs mu_ too
  // Opens the Db of a configured collection. Needs mu_.
  Result<std::shared_ptr<Db>> OpenDb(const CollectionInfo& info) const;
  // The fence of a collection, made if there is none. Needs mu_.
  std::shared_ptr<Fence> FenceOf(const CollectionInfo& info) const;
  // Lets a request in that knows the generation `layout`; kAborted if the
  // collection has a later one. 0 lets everything in.
  Result<Pass> Enter(const std::string& collection, uint32_t layout) const;
  // Hands changed ef_search and probes to a running Db.
  static void ApplySearchDefaults(const CollectionInfo& info, Db& db);
  // Replaces the CATALOG file by the current state of infos_. Needs mu_.
  Status PersistCatalog() const;
  // Needs mu_. kUnavailable for a collection that is not configured yet.
  Result<std::shared_ptr<Db>> LookupDb(const std::string& name) const;
  std::string CollectionDir(const std::string& name) const;

  Options options_;
  int lock_fd_ = -1;
  // Serializes UpdateCollection, so that the last change persisted is also the
  // last one applied. Taken before a Fence::mu, and that before mu_.
  std::mutex update_mu_;
  // Guards everything below but queries_. Not held while a Db reads, writes
  // or merges.
  mutable std::mutex mu_;
  std::unordered_map<std::string, CollectionInfo> infos_;
  std::unordered_map<std::string, std::shared_ptr<Db>> dbs_;
  // Of the collections in dbs_.
  std::unordered_map<std::string, std::shared_ptr<const CollectionShape>>
      shapes_;
  // Dropped collections whose files are still being removed. Their names
  // cannot be reused yet: a new Db would share the directory with the old one.
  std::unordered_set<std::string> dropping_;
  mutable std::unordered_map<std::string, std::shared_ptr<Fence>> fences_;
  mutable UsageStats usage_;
  mutable QueryRegistry queries_;
};

}  // namespace aster
