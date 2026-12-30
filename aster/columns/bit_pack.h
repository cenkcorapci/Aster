#pragma once

// Little-endian numbers and bit packing, shared by the column block
// (column_store.cc) and the inverted indexes (postings.cc).

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace aster {

// Little-endian numbers at any address.
template <typename T>
inline T LoadLe(const uint8_t* p) {
  T v;
  std::memcpy(&v, p, sizeof(T));
  if constexpr (std::endian::native == std::endian::big) {
    T swapped = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      swapped = static_cast<T>(swapped << 8 | ((v >> (8 * i)) & 0xff));
    }
    return swapped;
  }
  return v;
}

template <typename T>
inline void AppendLe(T v, std::string* out) {
  for (size_t i = 0; i < sizeof(T); ++i) {
    out->push_back(static_cast<char>(static_cast<uint64_t>(v) >> (8 * i)));
  }
}

// Numbers of `bits` (0 to 64) each, back to back. Readers look up to 8 bytes
// beyond the last one, so whoever stores them adds kPackPadding at the end.
inline constexpr size_t kPackPadding = 8;

inline unsigned BitsFor(uint64_t max) {
  return static_cast<unsigned>(std::bit_width(max));
}
inline size_t PackedBytes(size_t count, unsigned bits) {
  return (count * bits + 7) / 8;
}

// Appends numbers of a fixed width to a string. Finish() writes the last bits
// and must be called once, at the end.
class BitPacker {
 public:
  BitPacker(unsigned bits, std::string* out) : bits_(bits), out_(out) {}
  void Add(uint64_t v) {
    if (bits_ == 0) return;
    pending_ |= v << used_;
    if (used_ + bits_ < 64) {
      used_ += bits_;
      return;
    }
    // 64 bits are full. The upper bits of `v` that did not fit begin the next
    // word.
    AppendLe(pending_, out_);
    const unsigned taken = 64 - used_;
    pending_ = taken < 64 ? v >> taken : 0;
    used_ = bits_ - taken;
  }
  void Finish() {
    for (; used_ > 0; used_ -= used_ < 8 ? used_ : 8) {
      out_->push_back(static_cast<char>(pending_));
      pending_ >>= 8;
    }
  }

 private:
  unsigned bits_;
  std::string* out_;
  uint64_t pending_ = 0;
  unsigned used_ = 0;  // bits of pending_
};

// Number `i`. The first 8 bytes hold all of it unless it is wider than 57 bits
// and does not begin at a byte.
inline uint64_t PackedAt(const uint8_t* data, size_t i, unsigned bits) {
  if (bits == 0) return 0;
  const size_t bit = i * bits;
  const unsigned shift = bit % 8;
  uint64_t v = LoadLe<uint64_t>(data + bit / 8) >> shift;
  if (shift + bits > 64) v |= uint64_t{data[bit / 8 + 8]} << (64 - shift);
  return bits == 64 ? v : v & ((uint64_t{1} << bits) - 1);
}

}  // namespace aster
