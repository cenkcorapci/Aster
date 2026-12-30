#pragma once

// The data model that all layers share: rows and their stamps, metrics, and the
// request and hits of a search (docs/design.md, "Data model"). Plain values
// without locks.

#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace aster {

// Row identifier: any bytes. UUIDs are kept in their text form.
using RowId = std::string;

// Microseconds since epoch. Used for last-write-wins conflict resolution.
using Timestamp = uint64_t;

// Monotonic per-row version counter, paired with Timestamp for LWW.
using Version = uint64_t;

// Non-owning view over a dense float32 vector.
using VectorView = std::span<const float>;

enum class Metric : uint8_t {
  kL2,       // Euclidean distance, squared
  kDot,      // dot product
  kCosine,   // cosine similarity
  kL1,       // sum of absolute differences
  kHamming,  // number of differing positions of bit vectors
  kJaccard,  // shared set bits / all set bits of bit vectors
};

// Metrics over vectors of zeros and ones, stored with one bit per dimension.
inline constexpr bool IsBitMetric(Metric m) {
  return m == Metric::kHamming || m == Metric::kJaccard;
}
// Metrics whose score is a negated distance; the others are similarities.
inline constexpr bool IsDistance(Metric m) {
  return m == Metric::kL2 || m == Metric::kL1 || m == Metric::kHamming;
}

// A single row, matching the data model in docs/design.md.
struct Row {
  RowId id;
  std::vector<float> vector;
  // Opaque per-row blob. Storage does not interpret contents; CBOR is the
  // recommended encoding (see aster/core/cbor.h and docs/sstable-format.md).
  std::string metadata;
  std::set<std::string> tags;
  Timestamp timestamp = 0;  // write time, LWW tiebreaker
  Version version = 0;
  bool tombstone = false;  // deletion marker; purged at compaction
  // Values of the collection's columns, encoded as in aster/columns/column.h.
  std::string fields = {};
  // When the row stops existing, in microseconds since the epoch; 0 = never.
  // From then on it is the same as a tombstone with this row's stamp.
  Timestamp expires_at = 0;
  // Of searchable columns, made by the Db; see aster/columns/search_terms.h.
  std::string terms = {};

  // Whether the row counts as deleted at `now`.
  bool dead(Timestamp now) const {
    return tombstone || (expires_at != 0 && expires_at <= now);
  }
};

// Ids and tags are stored with a 16-bit length.
inline constexpr size_t kMaxIdOrTagBytes = 65535;
inline bool HasStorableNames(const Row& row) {
  if (row.id.size() > kMaxIdOrTagBytes) return false;
  for (const std::string& tag : row.tags) {
    if (tag.size() > kMaxIdOrTagBytes) return false;
  }
  return true;
}

// When a row was written.
struct RowStamp {
  Timestamp timestamp = 0;
  Version version = 0;
};
inline RowStamp StampOf(const Row& row) { return {row.timestamp, row.version}; }

// LWW ordering: (timestamp, version) — higher wins.
inline bool NewerThan(const RowStamp& a, const RowStamp& b) {
  if (a.timestamp != b.timestamp) return a.timestamp > b.timestamp;
  return a.version > b.version;
}
inline bool NewerThan(const Row& a, const Row& b) {
  return NewerThan(StampOf(a), StampOf(b));
}

// Score of a row in one of its vector fields.
struct FieldScore {
  std::string field;
  float score = 0.0f;
};

// One approximate-nearest-neighbor hit.
struct SearchHit {
  RowId id;
  float score = 0.0f;  // higher is better, regardless of metric
  // Searches over several vector fields only: the row's score in each searched
  // field that it has a vector in.
  std::vector<FieldScore> field_scores = {};
  // The version of the row that was scored.
  RowStamp stamp = {};
  // Values of SearchRequest::columns, encoded like Row::fields.
  std::string fields = {};
};

// How a search over several vector fields ranks rows. Every candidate is
// scored in every searched field, whichever of them found it.
enum class Fusion : uint8_t {
  // Weighted sum of 1 / (60 + rank in the field). Needs no tuning, as it does
  // not depend on the scale of the scores.
  kRank,
  // Weighted mean of the scores, each mapped to 0..1 (NormalizedScore).
  kScore,
};

// One vector field taking part in a search.
struct FieldQuery {
  std::string field;
  std::vector<float> vector;  // left empty with SearchRequest::like
  float weight = 1.0f;
};

// One searchable column taking part in a search: by words, or by a sparse
// vector, depending on the column.
struct MatchQuery {
  std::string column;
  std::string text;
  std::vector<uint32_t> indices;  // sparse; any order
  std::vector<float> values;
  float weight = 1.0f;
  bool all = false;  // only rows with all words, or all indices
};

// One search in a collection. At least one of `vector`, `fields`, `like` and
// `match` says what to look for; the rest narrows down and shapes the answer.
struct SearchRequest {
  // What to search near: `vector`, for rows with a single unnamed vector;
  // `fields`, for rows with named vectors; or `like`, a stored row, which is
  // not returned itself. With `like`, `fields` may choose and weight fields;
  // by default every field that row has is searched.
  std::vector<float> vector;
  uint32_t top_k = 10;
  // Per-query recall/latency knob.
  // 0 means "collection/index default" (HNSW uses
  // HnswParams::ef_search_default).
  uint32_t ef_search = 0;
  std::set<std::string> tags;  // only rows that have all of them
  // By default the search among rows with `tags` is exact, and its time grows
  // with their number. This allows to use the HNSW graph where that is faster,
  // which like a search without tags may miss a row.
  bool fast_tags = false;
  std::vector<FieldQuery> fields;
  Fusion fusion = Fusion::kRank;
  RowId like;
  // A row to leave out. `like` is left out anyway.
  RowId exclude;
  // Same as ef_search for IVF indexes: how many lists to read. 0 = default.
  uint32_t probes = 0;
  // Leaves out this many of the best hits.
  uint32_t offset = 0;
  // Leaves out hits scoring lower.
  std::optional<float> min_score;
  // Searchable columns to look into, alone or together with vectors. Several
  // of them, or both, are combined by `fusion`.
  std::vector<MatchQuery> match;
  // That of `vector`, or of `like` without fields, next to `match`.
  float weight = 1.0f;
  // Columns to return in SearchHit::fields.
  std::vector<std::string> columns;
  // A search whose columns take more memory than this fails.
  uint64_t max_column_bytes = uint64_t{64} << 20;
  // Ends the search with kCancelled once true. Must outlive it.
  const std::atomic<bool>* cancel = nullptr;
  // Who asks, for the nodes of a cluster to stop their parts of it as well.
  std::string query_id;
  std::string client;
  // The generation of the collection's layout that the sender knows; see
  // WriteOptions::layout in aster/server/collection_store.h.
  uint32_t layout = 0;
};

}  // namespace aster
