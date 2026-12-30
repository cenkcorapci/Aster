#pragma once

// The storage modes of a collection and what each of them implies. Db reads
// the policy functions at the end; the mode itself is chosen through
// Db::Options, Db::SetStorageMode() or "storage_mode" in the HTTP API.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace aster {

// Collection storage cache modes.
//
// Semantics (the mode can be switched while the collection is in use):
//
//   HOT  — default. Local durable path only (RAM + SSD). No object-store I/O.
//   WARM — keep the searchable index local; also mirror segment/index objects
//          to the configured object store so a peer can recover without a
//          full resync. HNSW upper layers are pinned as for COLD. The block
//          cache is retained across searches.
//   COLD — prefer object-store-backed durability. Segment/index objects are
//          mirrored to S3; HNSW upper layers are pinned locally
//          (non-evictable). Each Search clears the S3 block cache to model a
//          cold worker while pins survive (docs/indexing.md §10.3.1).
enum class StorageMode : uint8_t {
  kHot = 0,
  kWarm = 1,
  kCold = 2,
};

inline constexpr const char* ToString(StorageMode mode) {
  switch (mode) {
    case StorageMode::kHot:
      return "HOT";
    case StorageMode::kWarm:
      return "WARM";
    case StorageMode::kCold:
      return "COLD";
  }
  return "HOT";
}

// Accepts the names above in upper or lower case, but not mixed.
inline std::optional<StorageMode> StorageModeFromString(std::string_view s) {
  if (s == "HOT" || s == "hot") return StorageMode::kHot;
  if (s == "WARM" || s == "warm") return StorageMode::kWarm;
  if (s == "COLD" || s == "cold") return StorageMode::kCold;
  return std::nullopt;
}

// Policy derived from a storage mode. Kept as free functions so tests can
// assert mode-switch behaviour without spinning up a full Db.
inline constexpr bool MirrorsToObjectStore(StorageMode mode) {
  return mode == StorageMode::kWarm || mode == StorageMode::kCold;
}

inline constexpr bool PinsHnswUpperLayers(StorageMode mode) {
  return mode == StorageMode::kCold || mode == StorageMode::kWarm;
}

inline constexpr bool ClearsBlockCacheOnSearch(StorageMode mode) {
  return mode == StorageMode::kCold;
}

inline constexpr bool KeepsLocalIndex(StorageMode mode) {
  // Every mode searches local files; the object store holds copies.
  (void)mode;
  return true;
}

}  // namespace aster
