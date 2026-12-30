#pragma once

// The encoding of messages between nodes (transport.h) and of the CLUSTER file
// (schema.cc). Not used by clients.

#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace aster::cluster {

// What nodes send each other: little-endian numbers, and strings after their
// length.
class Writer {
 public:
  void U8(uint8_t v) { out_ += static_cast<char>(v); }
  void Bool(bool v) { U8(v ? 1 : 0); }
  void U32(uint32_t v) { Number(v); }
  void U64(uint64_t v) { Number(v); }
  void F32(float v) { Number(std::bit_cast<uint32_t>(v)); }
  void Bytes(std::string_view v) {
    U32(static_cast<uint32_t>(v.size()));
    out_ += v;
  }

  // Without a length: for what is encoded already.
  void Raw(std::string_view v) { out_ += v; }

  const std::string& str() const { return out_; }
  std::string Take() { return std::move(out_); }
  size_t size() const { return out_.size(); }

 private:
  template <typename T>
  void Number(T v) {
    char bytes[sizeof(T)];
    for (size_t i = 0; i < sizeof(T); ++i) {
      bytes[i] = static_cast<char>((v >> (8 * i)) & 0xFF);
    }
    out_.append(bytes, sizeof(T));
  }

  std::string out_;
};

// Reads what a Writer wrote. Past the end, or after a length that cannot be,
// everything reads as 0 or empty and ok() is false.
class Reader {
 public:
  // `in` is not copied. It must outlive the reader and what Bytes() returns.
  explicit Reader(std::string_view in) : in_(in) {}

  uint8_t U8() { return Number<uint8_t>(); }
  bool Bool() { return U8() != 0; }
  uint32_t U32() { return Number<uint32_t>(); }
  uint64_t U64() { return Number<uint64_t>(); }
  float F32() { return std::bit_cast<float>(U32()); }
  std::string_view Bytes() { return Raw(U32()); }
  std::string String() { return std::string(Bytes()); }
  // The number of things that follow, each of at least `min_bytes`.
  uint32_t Count(size_t min_bytes) {
    const uint32_t n = U32();
    if (uint64_t{n} * min_bytes <= in_.size()) return n;
    ok_ = false;
    in_ = {};
    return 0;
  }

  bool ok() const { return ok_; }
  // Whether there is something left: later releases may add to the end.
  bool More() const { return !in_.empty(); }
  std::string_view rest() const { return in_; }
  void Skip(size_t n) { (void)Raw(n); }
  // Whether that was all, and well-formed.
  bool Done() const { return ok_ && in_.empty(); }

 private:
  std::string_view Raw(size_t n) {
    if (n > in_.size()) {
      ok_ = false;
      in_ = {};
      return {};
    }
    const std::string_view out = in_.substr(0, n);
    in_.remove_prefix(n);
    return out;
  }
  template <typename T>
  T Number() {
    const std::string_view bytes = Raw(sizeof(T));
    T v = 0;
    for (size_t i = 0; i < bytes.size(); ++i) {
      v = static_cast<T>(
          v | static_cast<T>(static_cast<T>(static_cast<uint8_t>(bytes[i]))
                             << (8 * i)));
    }
    return v;
  }

  std::string_view in_;
  bool ok_ = true;
};

}  // namespace aster::cluster
