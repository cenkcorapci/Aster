// Integers are written byte by byte, so the format is the same on every
// machine. Floats are copied in one piece where the machine is little-endian,
// which is the usual case.

#include "aster/db/row_codec.h"

#include <bit>
#include <cstdint>
#include <cstring>
#include <utility>

namespace aster {
namespace {

// In the place of the dimension; the real one follows. See row_codec.h.
constexpr uint32_t kExtended = 0xFFFFFFFF;

template <typename T>
void PutInt(std::string* out, T v) {
  char bytes[sizeof(T)];
  for (size_t i = 0; i < sizeof(T); ++i) {
    bytes[i] = static_cast<char>((v >> (8 * i)) & 0xff);
  }
  out->append(bytes, sizeof(T));
}

void PutBytes(std::string* out, std::string_view bytes) {
  PutInt(out, static_cast<uint32_t>(bytes.size()));
  out->append(bytes);
}

// Consumes a payload front to back. Every method returns false when too few
// bytes are left; `*v` is then unspecified.
class Reader {
 public:
  explicit Reader(std::string_view data) : data_(data) {}
  // Whether `v` comes next. If so, goes behind it.
  bool Skip(uint32_t v) {
    Reader ahead = *this;
    uint32_t got;
    if (!ahead.Int(&got) || got != v) return false;
    *this = ahead;
    return true;
  }

  template <typename T>
  bool Int(T* v) {
    if (data_.size() < sizeof(T)) return false;
    *v = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      *v = static_cast<T>(*v | static_cast<T>(static_cast<uint8_t>(data_[i]))
                                   << (8 * i));
    }
    data_.remove_prefix(sizeof(T));
    return true;
  }

  bool Bytes(std::string_view* v) {
    uint32_t size;
    if (!Int(&size) || data_.size() < size) return false;
    *v = data_.substr(0, size);
    data_.remove_prefix(size);
    return true;
  }

  bool Floats(std::vector<float>* v) {
    uint32_t count;
    // Checked by division before anything is allocated: a damaged count
    // must not ask for gigabytes.
    if (!Int(&count) || count > data_.size() / sizeof(float)) return false;
    v->resize(count);
    if constexpr (std::endian::native == std::endian::little) {
      if (count > 0)
        std::memcpy(v->data(), data_.data(), count * sizeof(float));
      data_.remove_prefix(count * sizeof(float));
    } else {
      for (float& f : *v) {
        uint32_t bits = 0;
        (void)Int(&bits);
        f = std::bit_cast<float>(bits);
      }
    }
    return true;
  }

 private:
  std::string_view data_;
};

}  // namespace

void EncodeRow(const Row& row, std::string* out) {
  PutBytes(out, row.id);
  PutInt(out, uint64_t{row.timestamp});
  PutInt(out, uint64_t{row.version});
  out->push_back(row.tombstone ? 1 : 0);
  const bool extended = !row.fields.empty() || row.expires_at != 0;
  if (extended) PutInt(out, kExtended);
  PutInt(out, static_cast<uint32_t>(row.vector.size()));
  if constexpr (std::endian::native == std::endian::little) {
    out->append(reinterpret_cast<const char*>(row.vector.data()),
                row.vector.size() * sizeof(float));
  } else {
    for (float f : row.vector) PutInt(out, std::bit_cast<uint32_t>(f));
  }
  PutBytes(out, row.metadata);
  PutInt(out, static_cast<uint32_t>(row.tags.size()));
  for (const std::string& tag : row.tags) PutBytes(out, tag);
  if (extended) {
    PutBytes(out, row.fields);
    PutInt(out, uint64_t{row.expires_at});
  }
}

Result<Row> DecodeRow(std::string_view payload) {
  Reader in(payload);
  Row row;
  std::string_view id, metadata;
  uint8_t tombstone;
  uint32_t tags;
  if (!in.Bytes(&id) || !in.Int(&row.timestamp) || !in.Int(&row.version) ||
      !in.Int(&tombstone)) {
    return Status::Corruption("wal row header truncated");
  }
  const bool extended = in.Skip(kExtended);
  if (!in.Floats(&row.vector))
    return Status::Corruption("wal vector truncated");
  if (!in.Bytes(&metadata)) return Status::Corruption("wal metadata truncated");
  if (!in.Int(&tags)) return Status::Corruption("wal tags count truncated");
  for (uint32_t i = 0; i < tags; ++i) {
    std::string_view tag;
    if (!in.Bytes(&tag)) return Status::Corruption("wal tag truncated");
    // Tags were written in the order of the set, so the end is the right
    // hint.
    row.tags.insert(row.tags.end(), std::string(tag));
  }
  if (extended) {
    std::string_view fields;
    if (!in.Bytes(&fields) || !in.Int(&row.expires_at)) {
      return Status::Corruption("wal columns truncated");
    }
    row.fields = fields;
  }
  row.id = id;
  row.metadata = metadata;
  row.tombstone = tombstone != 0;
  return row;
}

}  // namespace aster
