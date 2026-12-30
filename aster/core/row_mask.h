#pragma once

// What searches inside one segment work with: rows known by their ordinal,
// their position in the segment.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace aster {

// One search result inside a segment: position in Segment::rows() and score.
struct RowHit {
  uint32_t ordinal = 0;
  float score = 0.0f;
};

// Set of row ordinals a search has to skip: rows of a segment replaced by a
// newer version stored elsewhere, or expired. Some searches take a second set,
// with the only rows they may return. Not for changes by several threads.
class RowMask {
 public:
  explicit RowMask(size_t rows) : words_((rows + 63) / 64) {}

  bool Contains(size_t row) const {
    return (words_[row / 64] >> (row % 64) & 1) != 0;
  }
  // False when the row was already in the set.
  bool Insert(size_t row) {
    uint64_t& word = words_[row / 64];
    const uint64_t bit = uint64_t{1} << (row % 64);
    if (word & bit) return false;
    word |= bit;
    ++count_;
    return true;
  }
  size_t count() const { return count_; }

 private:
  std::vector<uint64_t> words_;
  size_t count_ = 0;
};

}  // namespace aster
