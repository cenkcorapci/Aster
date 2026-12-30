#pragma once

// Which rows of a segment have which tags, in memory and as the tag block of an
// SSTable (docs/sstable-format.md section 7.6). Used for filtered search:
// docs/indexing.md section 7.

#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aster/core/types.h"

namespace aster {

// Set of row ordinals. A sorted list in memory, despite the name; a bitset or a
// list in files.
class TagBitmap {
 public:
  TagBitmap() = default;

  // Constant time in ascending order; otherwise moves what comes after it.
  void Add(uint32_t ordinal);
  bool Contains(uint32_t ordinal) const;
  uint32_t Cardinality() const {
    return static_cast<uint32_t>(ordinals_.size());
  }
  bool empty() const { return ordinals_.empty(); }

  // In-place intersection (AND). Empty ∩ X = empty.
  void AndInPlace(const TagBitmap& other);
  static TagBitmap And(const TagBitmap& a, const TagBitmap& b);

  const std::vector<uint32_t>& ordinals() const { return ordinals_; }

  // Dense little-endian bitset over [0, universe_size), as in SSTables.
  // Ordinals beyond that are left out, both ways.
  std::string SerializeDense(uint32_t universe_size) const;
  static TagBitmap DeserializeDense(std::string_view blob,
                                    uint32_t universe_size);

 private:
  friend class TagIndex;
  friend class TagIndexBuilder;
  std::vector<uint32_t> ordinals_;  // sorted, unique
};

// Per-segment tag index (docs/indexing.md §7, docs/design.md): the rows of each
// tag and the tags of each row.
class TagIndex {
 public:
  using Tag = std::pair<std::string, TagBitmap>;

  TagIndex() = default;

  static TagIndex Build(const std::vector<Row>& rows);

  uint32_t row_count() const { return row_count_; }
  bool empty() const { return tags_.empty(); }

  const TagBitmap* Find(std::string_view tag) const;

  // AND of all requested tags. Missing tag ⇒ empty bitmap (no matches).
  // Empty `wanted` ⇒ full [0, row_count) universe.
  TagBitmap Matching(const std::set<std::string>& wanted) const;

  uint32_t MatchCount(const std::set<std::string>& wanted) const {
    return Matching(wanted).Cardinality();
  }

  // Tells for single rows whether they have all of some tags, without listing
  // the rows that do. The index must outlive it. `wanted` must not be empty,
  // and Matches() may only be called when estimate() is not 0.
  class Filter {
   public:
    Filter(const TagIndex& index, const std::set<std::string>& wanted);
    bool Matches(uint32_t row) const;
    // Matching rows: exact for one tag, from a sample for several. So 0 may
    // also mean that matches are rare.
    uint32_t estimate() const { return estimate_; }

   private:
    const TagIndex& index_;
    std::vector<uint32_t> tags_;  // positions, sorted
    uint32_t estimate_ = 0;
  };

  // σ = |matching| / row_count. Returns 1.0 when no filter or empty segment.
  double Selectivity(const std::set<std::string>& wanted) const;

  // Sorted by tag.
  const std::vector<Tag>& tags() const { return tags_; }

  // Calls fn(const std::string&) for each tag of a row, in sorted order.
  template <typename Fn>
  void ForEachTagOf(uint32_t row, Fn&& fn) const {
    if (row >= row_count_ || tags_.empty()) return;
    for (uint32_t i = row_begin_[row]; i < row_begin_[row + 1]; ++i) {
      fn(tags_[row_tags_[i]].first);
    }
  }

  // Heap bytes held by the index.
  size_t MemoryUsage() const;

  // SSTable §7.6 uncompressed payload (tag_count + tag + blob…). `lists` says
  // whether the rows of a tag may be stored as a list where that is smaller
  // than a bitset.
  std::string SerializePayload(bool lists = false) const;
  size_t PayloadBytes(bool lists) const;
  // Stops at the first damaged tag and sets `*damaged` when there is one.
  static TagIndex ParsePayload(std::string_view payload, uint32_t row_count,
                               bool* damaged = nullptr);

 private:
  friend class TagIndexBuilder;
  // Reads the next tag; false when damaged.
  bool ParseTag(std::string_view payload, size_t& off);
  void IndexRows();

  uint32_t row_count_ = 0;
  std::vector<Tag> tags_;
  // Tags of row r: row_tags_[row_begin_[r] .. row_begin_[r + 1]), positions in
  // tags_. Empty without tags.
  std::vector<uint32_t> row_begin_;
  std::vector<uint32_t> row_tags_;
};

// Collects a TagIndex row by row; rows must come in ascending order.
class TagIndexBuilder {
 public:
  void Add(std::string_view tag, uint32_t row);
  TagIndex Finish(uint32_t row_count) &&;

 private:
  std::map<std::string, TagBitmap, std::less<>> tags_;
};

// How many candidates the embedded Db asks each source for when a search has
// tags; sigma is the share of rows that match:
//   fetch_k ← clamp(k / max(σ, σ_min), 2k+16, max(ef_search, 2k+16))
// Unfiltered callers should use BaseFetchK(k) (= 2k+16).
inline uint32_t BaseFetchK(uint32_t k) { return k * 2u + 16u; }

inline uint32_t AdaptiveFetchK(uint32_t k, uint32_t ef_search, double sigma,
                               double sigma_min = 0.01) {
  if (k == 0) return 0;
  const uint32_t floor = BaseFetchK(k);
  const double s = sigma > sigma_min ? sigma : sigma_min;
  if (!(s > 0.0)) return floor;
  const double desired = static_cast<double>(k) / s;
  uint32_t fetch = static_cast<uint32_t>(std::ceil(desired));
  if (fetch < floor) fetch = floor;
  const uint32_t ceiling = ef_search > floor ? ef_search : floor;
  if (fetch > ceiling) fetch = ceiling;
  return fetch;
}

}  // namespace aster
