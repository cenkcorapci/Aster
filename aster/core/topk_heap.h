#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace aster {

// Keeps the k best (score, ordinal) pairs seen so far; higher score is better
// and equal scores prefer the lower ordinal. The order is total, so splitting a
// scan into chunks and merging their heaps gives the same result as one scan.
class TopKHeap {
 public:
  struct Entry {
    float score;
    uint32_t ordinal;
  };

  explicit TopKHeap(uint32_t k) : k_(k) {
    entries_.reserve(std::min(k, 4096u));
  }

  bool full() const { return entries_.size() >= k_; }
  size_t size() const { return entries_.size(); }
  // Worst kept score. Only meaningful when full() and k > 0.
  float threshold() const { return entries_.front().score; }

  void Push(float score, uint32_t ordinal) {
    // NaN (a stored or queried NaN) would break the ordering; rank it last.
    if (score != score) score = -std::numeric_limits<float>::infinity();
    const Entry e{score, ordinal};
    if (entries_.size() < k_) {
      entries_.push_back(e);
      std::push_heap(entries_.begin(), entries_.end(), Better);
    } else if (k_ > 0 && Better(e, entries_.front())) {
      std::pop_heap(entries_.begin(), entries_.end(), Better);
      entries_.back() = e;
      std::push_heap(entries_.begin(), entries_.end(), Better);
    }
  }

  void Merge(const TopKHeap& other) {
    for (const Entry& e : other.entries_) Push(e.score, e.ordinal);
  }

  // Best first. Leaves the heap empty.
  std::vector<Entry> TakeSorted() {
    std::sort_heap(entries_.begin(), entries_.end(), Better);
    return std::move(entries_);
  }

  static bool Better(const Entry& a, const Entry& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.ordinal < b.ordinal;
  }

 private:
  uint32_t k_;
  std::vector<Entry> entries_;  // min-heap: the worst kept entry is in front
};

}  // namespace aster
