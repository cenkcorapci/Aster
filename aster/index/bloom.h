#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace aster {

// Bloom filter for SSTable negative lookups (docs/sstable-format.md §7.1), over
// the ids of a file. SstableReader uses it. An open Segment has a filter of its
// own instead (aster/storage/id_filter.h). A filter of 0 bits excludes nothing.
class BloomFilter {
 public:
  BloomFilter() = default;
  BloomFilter(uint32_t num_bits, uint32_t num_hashes, uint64_t seed = 0);

  static BloomFilter Build(const std::vector<std::string>& keys,
                           double fpp = 0.01);

  // Empty filter sized for `keys` additions, with at least 10 bits for each.
  // `fpp`, the wanted share of false positives, can only make it larger.
  static BloomFilter ForKeyCount(size_t keys, double fpp = 0.01);

  void Add(std::string_view key);
  // False only if the key was never added.
  bool MayContain(std::string_view key) const;

  uint32_t num_bits() const { return num_bits_; }
  uint32_t num_hashes() const { return num_hashes_; }
  uint64_t seed() const { return seed_; }
  const std::vector<uint8_t>& bits() const { return bits_; }

  // Reconstruct from stored bitset, which must have at least num_bits bits.
  static BloomFilter FromBits(uint32_t num_bits, uint32_t num_hashes,
                              uint64_t seed, std::vector<uint8_t> bits);

 private:
  uint32_t num_bits_ = 0;
  uint32_t num_hashes_ = 0;
  uint64_t seed_ = 0;
  std::vector<uint8_t> bits_;
};

}  // namespace aster
