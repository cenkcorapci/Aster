#pragma once

// Virtual nodes: the layer between the APIs and a Catalog or ClusterCatalog
// that splits large collections. Collections with one part go straight
// through. See docs/cluster.md, "Virtual nodes".

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "aster/core/thread_pool.h"
#include "aster/server/collection_store.h"

namespace aster {

// Splits collections into virtual nodes: each has a part of the documents,
// chosen by the hash of their ids, and is a collection of its own in the store
// below. In a cluster every part finds its own nodes, so that all nodes share
// the work, and when one comes or goes, a little moves from everywhere.
//
// The first part has the name of the collection and everybody's settings; the
// others are called NAME~EPOCH~1, ~2, ... and copy them. EPOCH is random, so
// that what a crash leaves behind is never taken for a part of a collection
// that is made again under the same name. Parts that are missing are made by
// whoever needs them. Nobody above sees these names.
class PartitionedStore : public CollectionStore {
 public:
  static constexpr uint32_t kMaxVirtualNodes = 64;

  explicit PartitionedStore(std::unique_ptr<CollectionStore> store);

  Status CreateCollectionCreated(const std::string& name) override;
  Status ConfigureCollection(const CollectionInfo& info) override;
  Status CreateCollection(const CollectionInfo& info) override;
  Result<CollectionInfo> UpdateCollection(
      const std::string& name, const CollectionChanges& changes) override;
  Status DropCollection(const std::string& name) override;
  std::vector<CollectionInfo> ListCollections() const override;
  Result<CollectionInfo> Describe(const std::string& name) const override;

  Status Write(const std::string& collection, std::vector<Row> rows,
               const WriteOptions& options) override;
  Status Remove(const std::string& collection, const RowId& id,
                Timestamp timestamp, const WriteOptions& options) override;
  Result<std::optional<Row>> Read(
      const std::string& collection, const RowId& id,
      std::optional<Consistency> consistency) const override;
  Result<std::vector<SearchHit>> Find(
      const std::string& collection, const SearchRequest& request,
      std::optional<Consistency> consistency) const override;

  Status Flush(const std::string& collection,
               CatalogFlushStats* stats = nullptr) override;
  Status Compact(const std::string& collection) override;
  Status FlushAll(size_t* flushed) override {
    return store_->FlushAll(flushed);
  }
  Result<std::shared_ptr<const CollectionShape>> Shape(
      const std::string& collection) const override;
  UsageStats Usage() const override;
  Result<CollectionStats> Statistics(
      const std::string& collection) const override;
  bool Ready() const override { return store_->Ready(); }
  std::optional<ClusterState> Cluster() const override {
    return store_->Cluster();
  }
  QueryRegistry& queries() const override { return store_->queries(); }
  std::vector<QueryInfo> Queries(const std::string& client) const override {
    return store_->Queries(client);
  }
  size_t StopQueries(const std::string& id,
                     const std::string& client) const override {
    return store_->StopQueries(id, client);
  }

 private:
  using ShapePtr = std::shared_ptr<const CollectionShape>;

  // Runs `work` with the name of every part, side by side, and those that were
  // missing again once they are there. Returns the first failure.
  Status ForEachPart(
      const std::string& name, const CollectionShape& shape,
      const std::function<Status(size_t part, const std::string& name)>& work)
      const;
  // The same for one of them.
  Status OnPart(
      const std::string& name, const CollectionShape& shape, size_t part,
      const std::function<Status(const std::string& name)>& work) const;
  Status MakeParts(const std::string& name) const;
  // Drops parts of collections that are gone. Runs after a split collection
  // is created, and once when collections are first listed.
  void Sweep() const;
  // One description out of those of all parts.
  static std::vector<CollectionInfo> Combine(std::vector<CollectionInfo> parts);
  ThreadPool& Pool() const;

  const std::unique_ptr<CollectionStore> store_;
  // Searches that the store below counted beyond the first part's, to report
  // each search of a client once.
  mutable std::atomic<uint64_t> extra_searches_{0};
  // Whether the first listing has called Sweep().
  mutable std::atomic<bool> swept_{false};
  mutable std::once_flag pool_made_;
  mutable std::unique_ptr<ThreadPool> pool_;  // may wait for other nodes
};

}  // namespace aster
