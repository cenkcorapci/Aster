#pragma once

// How far each collection may forget deletes. Set by repair.cc and replica.cc,
// read by the merges of the local Catalog. In a header of its own because only
// these need the definition.

#include <mutex>
#include <string>
#include <unordered_map>

#include "aster/cluster/cluster_catalog.h"

namespace aster::cluster {

// Per collection: deletes older than this are known to all replicas, so merges
// may forget them (tla/AsterTombstones.tla). Shared with the Catalog, which
// asks from the threads that merge.
struct ClusterCatalog::PurgeBounds {
  // In microseconds. 0, also for an unknown collection: forget nothing.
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
