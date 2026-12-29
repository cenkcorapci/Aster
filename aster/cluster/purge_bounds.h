#pragma once

#include <mutex>
#include <string>
#include <unordered_map>

#include "aster/cluster/cluster_catalog.h"

namespace aster::cluster {

// Per collection: deletes older than this are known to all replicas, so merges
// may forget them (tla/AsterTombstones.tla). Shared with the Catalog, which
// asks from the threads that merge.
struct ClusterCatalog::PurgeBounds {
  Timestamp Get(const std::string& name) const {
    std::lock_guard lock(mu);
    const auto it = bounds.find(name);
    return it == bounds.end() ? 0 : it->second;
  }
  void Set(const std::string& name, Timestamp bound) {
    std::lock_guard lock(mu);
    bounds[name] = bound;
  }

  mutable std::mutex mu;
  std::unordered_map<std::string, Timestamp> bounds;
};

}  // namespace aster::cluster
