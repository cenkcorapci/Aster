#pragma once

// The interface between the APIs (HTTP and Thrift) and whatever stores the
// collections: Catalog on a single server, ClusterCatalog on a node of a
// cluster, and PartitionedStore on top of either. Also the settings,
// statistics and options that all of them share.

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "aster/columns/column.h"
#include "aster/core/features.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/db/db.h"
#include "aster/db/vector_schema.h"
#include "aster/server/queries.h"

namespace aster {

// One of a collection's named vectors. Settings that are 0 are those of the
// collection, or else the Db's defaults.
struct VectorInfo {
  std::string name;
  uint32_t dimension = 0;
  Metric metric = Metric::kCosine;
  VectorEncoding encoding = VectorEncoding::kFloat32;
  IndexKind index = IndexKind::kHnsw;
  uint32_t hnsw_m = 0;
  uint32_t hnsw_ef_construction = 0;
  uint32_t hnsw_ef_search_default = 0;
  uint32_t ivf_lists = 0;
  uint32_t ivf_probes = 0;
};

// How many replicas must take part before a request is answered.
enum class Consistency : uint8_t { kOne, kQuorum, kAll };

// How a collection is spread over the nodes of a cluster (docs/cluster.md).
struct Replication {
  uint32_t factor = 0;  // number of copies; 0 = the server's default
  // Used by requests that do not name a level; unset = the server's default.
  std::optional<Consistency> write;
  std::optional<Consistency> read;
};

struct CollectionInfo {
  std::string name;
  // With named vectors: all of theirs together. 0 = rows have no vectors.
  uint32_t dimension = 0;
  Metric metric = Metric::kCosine;
  VectorEncoding encoding = VectorEncoding::kFloat32;
  IndexKind index = IndexKind::kHnsw;
  uint32_t ivf_lists = 0;   // 0 = by the number of vectors
  uint32_t ivf_probes = 0;  // 0 = a tenth of the lists, at least 8
  // Not empty: documents have these named vectors, and metric, encoding and
  // index above do not count.
  std::vector<VectorInfo> vectors;
  std::vector<ColumnInfo> columns;  // docs/columns.md
  // For how long documents live that do not say; 0 = forever.
  uint64_t ttl_seconds = 0;
  // Into how many parts the documents are split; see partitioned_store.h.
  uint32_t virtual_nodes = 1;
  std::string epoch;  // names the parts
  StorageMode storage_mode = StorageMode::kHot;
  ResourceLimits resource_limits{};
  Replication replication{};
  // Set by a cluster only: where the copies are, and whether they are being
  // moved.
  std::vector<std::string> replicas;
  bool moving = false;
#if ASTER_ENABLE_HNSW
  // 0 = Db default (m=16, ef_construction=128, ef_search_default=64).
  uint32_t hnsw_m = 0;
  uint32_t hnsw_ef_construction = 0;
  uint32_t hnsw_ef_search_default = 0;
#endif

  // False between the two steps of creating a collection.
  bool configured() const { return dimension > 0 || !columns.empty(); }
};

// What requests need to know about a collection.
struct CollectionShape {
  VectorSchema vectors;
  ColumnSchema columns;
  uint64_t ttl_seconds = 0;
  uint32_t virtual_nodes = 1;
  std::string epoch;
};

// Replaces `like` in a request by `vector`, that of the row it names, and sets
// `exclude` to the row, which is not returned itself. For stores where the row
// and the rows to search may be in different places.
Status ResolveLike(const CollectionShape& shape, std::vector<float> vector,
                   SearchRequest* request);

// The longest ttl: 100 years.
inline constexpr uint64_t kMaxTtlSeconds = uint64_t{100} * 366 * 86400;
// Row::expires_at of a document written at `now` that lives for `ttl_seconds`,
// or for as long as is usual in its collection. A ttl of 0 is forever.
inline Timestamp ExpiryOf(const CollectionShape& shape,
                          std::optional<uint64_t> ttl_seconds, Timestamp now) {
  const uint64_t ttl = ttl_seconds.value_or(shape.ttl_seconds);
  return ttl == 0 ? 0 : now + std::min(ttl, kMaxTtlSeconds) * 1'000'000;
}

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
  std::optional<uint32_t> ivf_probes;
  std::optional<uint64_t> ttl_seconds;  // of documents written from then on
  // Clusters only.
  std::optional<uint32_t> replication_factor;
  std::optional<Consistency> write_consistency;
  std::optional<Consistency> read_consistency;

  // A search setting also replaces the ones that named vectors have for
  // themselves.
  void ApplyTo(CollectionInfo* info) const;
};

// Totals of a server (GET /v1/usage and /metrics). The requests are counted
// from the start of the process.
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
  Metric metric = Metric::kCosine;  // see CollectionInfo
  std::vector<VectorInfo> vectors;
  size_t vectors_estimate = 0;
  size_t segments = 0;
  size_t memtable_rows = 0;
  size_t write_memory_bytes = 0;
  size_t compaction_backlog = 0;
  // Columns and their indexes on disk, compressed, with those of rows that were
  // replaced and wait for a merge.
  size_t column_bytes = 0;
  // Segments will be merged once writes pause.
  bool idle_merge_pending = false;
};

// Optional breakdown returned by Catalog::Flush (memtable seal vs HNSW build).
struct CatalogFlushStats {
  double memtable_flush_seconds = 0.0;
  double index_build_seconds = 0.0;
};

struct WriteOptions {
  std::optional<Consistency> consistency;
  // Rows with this timestamp got it from the server's clock, not the client.
  Timestamp now = 0;
};

// A node of a cluster, as another one sees it.
struct NodeState {
  std::string id;
  std::string address;
  bool self = false;
  bool up = false;     // answers
  bool ready = false;  // has all the data it should have
  std::string error;   // why not
  std::string datacenter;
  std::string rack;
  // "normal"; "leaving": gives its copies away; "joining": not a member yet.
  std::string state;
  bool voter = false;  // takes part in agreement on collections and nodes
};

struct ClusterState {
  std::string node_id;
  // Counts the changes of the voters; not settled just after one.
  uint64_t epoch = 0;
  bool settled = false;
  std::vector<NodeState> nodes;
};

// The collections that a server serves: those in its data directory (Catalog),
// or those of a cluster that it is a node of (ClusterCatalog). Thread-safe.
class CollectionStore {
 public:
  virtual ~CollectionStore() = default;

  // In two steps, where the first reserves the name, or in one.
  virtual Status CreateCollectionCreated(const std::string& name) = 0;
  virtual Status ConfigureCollection(const CollectionInfo& info) = 0;
  virtual Status CreateCollection(const CollectionInfo& info) = 0;
  // Returns the new configuration.
  virtual Result<CollectionInfo> UpdateCollection(
      const std::string& name, const CollectionChanges& changes) = 0;
  virtual Status DropCollection(const std::string& name) = 0;
  // Learns of all collections that others have changed. Fails if it cannot.
  virtual Status CatchUp() const { return Status::Ok(); }
  virtual std::vector<CollectionInfo> ListCollections() const = 0;
  virtual Result<CollectionInfo> Describe(const std::string& name) const = 0;

  // Applies all rows, deletes (tombstones) included; see Db::UpsertBatch()
  // for what a failure can leave.
  virtual Status Write(const std::string& collection, std::vector<Row> rows,
                       const WriteOptions& options) = 0;
  virtual Status Remove(const std::string& collection, const RowId& id,
                        Timestamp timestamp, const WriteOptions& options) = 0;
  // nullopt when there is no such document.
  virtual Result<std::optional<Row>> Read(
      const std::string& collection, const RowId& id,
      std::optional<Consistency> consistency) const = 0;
  virtual Result<std::vector<SearchHit>> Find(
      const std::string& collection, const SearchRequest& request,
      std::optional<Consistency> consistency) const = 0;

  virtual Status Flush(const std::string& collection,
                       CatalogFlushStats* stats = nullptr) = 0;
  // Merges all segments; see Db::Compact().
  virtual Status Compact(const std::string& collection) = 0;
  // Writes out everything that this server has in memory. Counts collections.
  virtual Status FlushAll(size_t* flushed) = 0;

  // What the documents of a collection look like.
  virtual Result<std::shared_ptr<const CollectionShape>> Shape(
      const std::string& collection) const = 0;
  // Of this server alone.
  virtual UsageStats Usage() const = 0;
  // Of one copy of the collection.
  virtual Result<CollectionStats> Statistics(
      const std::string& collection) const = 0;

  // Whether requests can be answered in full.
  virtual bool Ready() const { return true; }
  // nullopt when this is not a node of a cluster.
  virtual std::optional<ClusterState> Cluster() const { return std::nullopt; }

  // The requests that this server answers right now.
  virtual QueryRegistry& queries() const = 0;
  // Those of the whole cluster; see QueryRegistry::List() and Stop().
  virtual std::vector<QueryInfo> Queries(const std::string& client) const {
    return queries().List(client);
  }
  virtual size_t StopQueries(const std::string& id,
                             const std::string& client) const {
    return queries().Stop(id, client);
  }
};

}  // namespace aster
