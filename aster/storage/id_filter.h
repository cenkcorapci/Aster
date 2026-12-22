#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace aster {

// In-memory "is this id certainly absent?" filter over 64-bit id hashes
// (Hash64). A Bloom filter whose bits for one key all lie in one word, so a
// lookup touches one cache line. 13 bits per key, about 1% false positives.
class IdFilter {
 public:
  IdFilter() = default;
  explicit IdFilter(size_t keys) : words_(keys / 5 + 1) {}

  void Insert(uint64_t hash) { words_[WordOf(hash)] |= BitsOf(hash); }
  bool MayContain(uint64_t hash) const {
    if (words_.empty()) return false;
    const uint64_t bits = BitsOf(hash);
    return (words_[WordOf(hash)] & bits) == bits;
  }

 private:
  size_t WordOf(uint64_t hash) const {
    return static_cast<size_t>(
        (hash >> 32) * static_cast<uint64_t>(words_.size()) >> 32);
  }
  static uint64_t BitsOf(uint64_t hash) {
    uint64_t bits = 0;
    for (int i = 0; i < 4; ++i, hash >>= 6) bits |= uint64_t{1} << (hash & 63);
    return bits;
  }

  std::vector<uint64_t> words_;
};

}  // namespace aster
