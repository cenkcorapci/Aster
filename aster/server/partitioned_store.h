#pragma once

// Virtual nodes: the layer between the APIs and a Catalog or ClusterCatalog
// that splits large collections, and changes into how many parts while they
// are in use. Collections that were never split go straight through. See
// docs/cluster.md, "Virtual nodes", and docs/consistency.md, "Why changing the
// number of virtual nodes loses nothing".

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "aster/core/thread_pool.h"
#include "aster/server/collection_store.h"

namespace aster {

// Splits collections into virtual nodes: each has a part of the documents,
// chosen by the hash of their ids, and is a collection of its own in the store
// below. In a cluster every part finds its own nodes, so that all nodes share
// the work, and when one comes or goes, a little moves from everywhere.
//
// The collection of the name itself is the head: it has the settings, and the
// documents too if the collection was never split. Else they are in the parts
// NAME~EPOCH~0, ~1, ..., which copy the settings. EPOCH is random, so that what
// a crash leaves behind is never taken for a part of a collection that is made
// again under the same name, and names the parts of one layout: to change
// their number, parts of a new epoch are filled and then take over (Resize()
// in the .cc file). Parts that are missing are made by whoever needs them.
// Nobody above sees these names.
class PartitionedStore : public CollectionStore {
 public:
  // Every part is a Db with threads and a write buffer of its own, and a
  // change has those of both layouts open.
  static constexpr uint32_t kMaxVirtualNodes = 64;

  struct Options {
    // How often the worker looks for changes that other nodes began, and for
    // what crashes left behind.
    uint32_t poll_ms = 2000;
    // For tests. Without `background` there is no worker thread: call Work().
    bool background = true;
    // Asked before every step of a change, with its number in Resize(). False
    // ends the pass there, as a crash would.
    std::function<bool(const std::string& collection, int step)> before_step;
  };

  explicit PartitionedStore(std::unique_ptr<CollectionStore> store);
  PartitionedStore(std::unique_ptr<CollectionStore> store, Options options);
  ~PartitionedStore() override;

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
  Result<std::optional<Row>> Read(const std::string& collection,
                                  const RowId& id,
                                  std::optional<Consistency> consistency,
                                  uint32_t layout = 0) const override;
  Result<std::vector<SearchHit>> Find(
      const std::string& collection, const SearchRequest& request,
      std::optional<Consistency> consistency) const override;

  // Not of split collections: nothing needs it.
  Status Export(const std::string& collection, uint32_t piece, uint32_t pieces,
                uint32_t layout, const RowSink& sink) const override;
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
  Status RemoveNode(const std::string& id, bool force) override {
    return store_->RemoveNode(id, force);
  }
  QueryRegistry& queries() const override { return store_->queries(); }
  std::vector<QueryInfo> Queries(const std::string& client) const override {
    return store_->Queries(client);
  }
  size_t StopQueries(const std::string& id,
                     const std::string& client) const override {
    return store_->StopQueries(id, client);
  }

  // One pass of the worker: continues the changes of virtual nodes that are
  // under way, if that is this node's task, and removes what crashes left
  // behind. Returns the first failure; the next pass tries again.
  Status Work();

  // The parts of an epoch. Without one: the head alone.
  struct Layout {
    std::string epoch;
    uint32_t nodes = 1;
  };

 private:
  // Runs `work` with what the head says, and again with what it says then
  // when a part refuses the generation or is gone.
  Status Retrying(
      const std::string& name,
      const std::function<Status(const CollectionShape& shape)>& work) const;
  // Runs `work` with the name of every part, side by side, and those that were
  // missing again once they are there. Returns the first failure.
  Status ForEachPart(
      const std::string& name, const Layout& layout,
      const std::function<Status(size_t part, const std::string& name)>& work)
      const;
  // The same for one of them.
  Status OnPart(
      const std::string& name, const Layout& layout, size_t part,
      const std::function<Status(const std::string& name)>& work) const;
  // Makes the parts of `layout` that are not there, with the head's settings.
  // `filling`: they will get copies of rows (CollectionInfo::resize_phase).
  Status MakeParts(const CollectionInfo& head, const Layout& layout,
                   bool filling) const;
  // Changes settings of all parts. Those that are gone do not count.
  Status SetOnParts(const std::string& name, const Layout& layout,
                    const CollectionChanges& changes) const;
  Status ConfirmParts(const std::string& name, const Layout& layout,
                      uint32_t generation) const;
  Status WriteRows(const std::string& name, const CollectionShape& shape,
                   const std::vector<Row>& rows,
                   const WriteOptions& options) const;
  // Ok if the head is still at the generation of `shape`, which makes a
  // refusal by the layout that it is leaving final. Else `refusal`.
  Status Retired(const std::string& name, const CollectionShape& shape,
                 const Status& refusal) const;
  Result<std::vector<SearchHit>> FindIn(
      const std::string& name, const CollectionShape& shape,
      const SearchRequest& request,
      std::optional<Consistency> consistency) const;

  // Begins the change to `nodes` parts, or ends it if that is the number it
  // changes from.
  Status BeginResize(const std::string& name, uint32_t nodes);
  // Continues the change from where the head says it is.
  Status Resize(const std::string& name);
  Status Copy(const std::string& name, const Layout& from, const Layout& to,
              uint32_t generation) const;
  // Deletes the rows of a head whose collection has parts now.
  Status EmptyHead(const std::string& name, uint32_t generation) const;
  // Drops parts that no head names, and lets the parts of finished changes
  // forget deletes again. With a name: of that collection only.
  Status Tidy(const std::vector<CollectionInfo>& all,
              const std::string& only = {}) const;
  // Whether changes of virtual nodes are this node's to continue.
  bool Leads() const;
  void WorkerLoop();
  // Makes the worker look for work at once.
  void Wake() const;
  // One description out of those of all parts.
  static std::vector<CollectionInfo> Combine(std::vector<CollectionInfo> parts);
  ThreadPool& Pool() const;

  const std::unique_ptr<CollectionStore> store_;
  const Options options_;
  // Searches that the store below counted beyond the first part's, to report
  // each search of a client once.
  mutable std::atomic<uint64_t> extra_searches_{0};
  mutable std::once_flag pool_made_;
  mutable std::unique_ptr<ThreadPool> pool_;  // may wait for other nodes

  std::mutex work_mu_;                 // one pass at a time
  std::atomic<bool> stopping_{false};  // ends a pass early
  mutable std::mutex wake_mu_;
  mutable std::condition_variable wake_;
  bool stop_ = false;                  // needs wake_mu_
  mutable bool work_waiting_ = false;  // needs wake_mu_
  std::thread worker_;                 // last: uses the rest
};

}  // namespace aster
