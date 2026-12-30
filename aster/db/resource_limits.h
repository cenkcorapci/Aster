#pragma once

// Limits of one collection. Db enforces them: quotas and the memory budget in
// db_write.cc, max_qps in db_read.cc. The server stores them with a collection
// and lets clients change them.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace aster {

// Whether a collection shares its node with others.
//
//   SHARED    — default. Collection shares the node with other collections;
//               configured numeric limits are enforced.
//   DEDICATED — collection is marked for reserved capacity. The mark is stored
//               and reported, for whoever places collections on nodes; limits
//               are enforced in the same way.
enum class IsolationLevel : uint8_t {
  kShared = 0,
  kDedicated = 1,
};

inline constexpr const char* ToString(IsolationLevel level) {
  switch (level) {
    case IsolationLevel::kShared:
      return "SHARED";
    case IsolationLevel::kDedicated:
      return "DEDICATED";
  }
  return "SHARED";
}

inline std::optional<IsolationLevel> IsolationLevelFromString(
    std::string_view s) {
  if (s == "SHARED" || s == "shared") return IsolationLevel::kShared;
  if (s == "DEDICATED" || s == "dedicated") return IsolationLevel::kDedicated;
  return std::nullopt;
}

// Per-collection resource quotas. A request that exceeds one fails with
// ResourceExhausted.
// Numeric fields use 0 to mean unlimited.
struct ResourceLimits {
  // Reject Upsert of a new live id when live row count would exceed this.
  uint64_t max_vectors = 0;
  // Hard cap on write-path memory: the active memtable and those being
  // flushed. A write that would exceed it first waits for a flush.
  size_t memory_budget_bytes = 0;
  // Reject Search beyond this many queries within a window of one second. A
  // window begins with the first query after the last one has ended.
  uint32_t max_qps = 0;
  // Reject Upsert of a new live id when the estimated storage would exceed
  // this many bytes: live rows × dimension × 4, whatever the encoding, plus
  // the columns in segments.
  uint64_t storage_quota_bytes = 0;
  IsolationLevel isolation = IsolationLevel::kShared;

  bool unlimited() const {
    return max_vectors == 0 && memory_budget_bytes == 0 && max_qps == 0 &&
           storage_quota_bytes == 0;
  }
};

inline bool operator==(const ResourceLimits& a, const ResourceLimits& b) {
  return a.max_vectors == b.max_vectors &&
         a.memory_budget_bytes == b.memory_budget_bytes &&
         a.max_qps == b.max_qps &&
         a.storage_quota_bytes == b.storage_quota_bytes &&
         a.isolation == b.isolation;
}

inline bool operator!=(const ResourceLimits& a, const ResourceLimits& b) {
  return !(a == b);
}

// Whether a Db refuses what exceeds the limits by itself. True for both
// levels.
inline constexpr bool UsesHardLocalEnforcement(IsolationLevel level) {
  (void)level;
  return true;
}

}  // namespace aster
