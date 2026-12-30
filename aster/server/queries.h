#pragma once

// The requests that a server is working on, for GET and DELETE /v1/queries.
// Every CollectionStore has one registry; docs/tutorials/http-api.md, "See and
// stop searches", describes the API.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace aster {

// A request that a server is working on.
struct QueryInfo {
  std::string id;      // X-Request-Id, or made up
  std::string client;  // X-Aster-Client: who sent it, as far as is known
  std::string collection;
  std::string operation;  // "search", "upsert", ...
  uint64_t running_ms = 0;
  std::string node;  // of a cluster
};

// The requests under way, so that somebody can look at them and stop the
// searches among them. Thread-safe.
class QueryRegistry {
 private:
  struct Entry {
    QueryInfo info;
    std::chrono::steady_clock::time_point begin;
    bool part = false;
    bool can_stop = false;
    std::atomic<bool> stop{false};
  };

 public:
  // Registered as long as it lives. Must not outlive the registry.
  class Running {
   public:
    Running(QueryRegistry* registry, uint64_t key, Entry* entry)
        : registry_(registry), key_(key), entry_(entry) {}
    ~Running();
    Running(const Running&) = delete;
    Running& operator=(const Running&) = delete;
    // Becomes true when it should end. Valid as long as this object.
    const std::atomic<bool>* cancel() const { return &entry_->stop; }

   private:
    QueryRegistry* registry_;
    uint64_t key_;
    Entry* entry_;
  };

  // `can_stop`: whether the work looks at cancel(). `part`: work for a
  // search that another node of the cluster answers. It is stopped with it,
  // but neither listed nor counted.
  Running Begin(QueryInfo info, bool can_stop, bool part = false);
  // Of one client, or of all if empty. The longest running first.
  std::vector<QueryInfo> List(const std::string& client) const;
  // Those with this id, or if it is empty, of this client; none if both are
  // empty. Returns how many were asked to stop by this call.
  size_t Stop(const std::string& id, const std::string& client);

 private:
  mutable std::mutex mu_;
  uint64_t next_ = 0;
  std::map<uint64_t, std::unique_ptr<Entry>> entries_;  // in order of begin
};

}  // namespace aster
