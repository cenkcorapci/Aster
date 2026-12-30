// TagIndex keeps the relation both ways: rows by tag, which are what is stored,
// and tags by row, derived from them by IndexRows().

#include "aster/index/tags.h"

#include <algorithm>
#include <bit>

namespace aster {
namespace {

// Marks a blob length that belongs to a list of rows instead of a bitset.
constexpr uint32_t kListFlag = 0x80000000u;

void AppendU16(std::string& out, uint16_t v) {
  out.push_back(static_cast<char>(v & 0xff));
  out.push_back(static_cast<char>((v >> 8) & 0xff));
}

void AppendU32(std::string& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
  }
}

uint16_t ReadU16(std::string_view b, size_t& off) {
  const uint16_t v =
      static_cast<uint8_t>(b[off]) |
      (static_cast<uint16_t>(static_cast<uint8_t>(b[off + 1])) << 8);
  off += 2;
  return v;
}

uint32_t ReadU32(std::string_view b, size_t& off) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) {
    v |= static_cast<uint32_t>(static_cast<uint8_t>(b[off++])) << (8 * i);
  }
  return v;
}

}  // namespace

void TagBitmap::Add(uint32_t ordinal) {
  if (ordinals_.empty() || ordinals_.back() < ordinal) {
    ordinals_.push_back(ordinal);
    return;
  }
  auto it = std::lower_bound(ordinals_.begin(), ordinals_.end(), ordinal);
  if (it == ordinals_.end() || *it != ordinal) {
    ordinals_.insert(it, ordinal);
  }
}

bool TagBitmap::Contains(uint32_t ordinal) const {
  return std::binary_search(ordinals_.begin(), ordinals_.end(), ordinal);
}

void TagBitmap::AndInPlace(const TagBitmap& other) {
  std::vector<uint32_t> out;
  out.reserve(std::min(ordinals_.size(), other.ordinals_.size()));
  std::set_intersection(ordinals_.begin(), ordinals_.end(),
                        other.ordinals_.begin(), other.ordinals_.end(),
                        std::back_inserter(out));
  ordinals_ = std::move(out);
}

TagBitmap TagBitmap::And(const TagBitmap& a, const TagBitmap& b) {
  TagBitmap out = a;
  out.AndInPlace(b);
  return out;
}

std::string TagBitmap::SerializeDense(uint32_t universe_size) const {
  const uint32_t nbytes = (universe_size + 7u) / 8u;
  std::string bits(nbytes, '\0');
  for (uint32_t o : ordinals_) {
    if (o >= universe_size) continue;
    bits[o / 8] =
        static_cast<char>(static_cast<uint8_t>(bits[o / 8]) | (1u << (o % 8)));
  }
  return bits;
}

TagBitmap TagBitmap::DeserializeDense(std::string_view blob,
                                      uint32_t universe_size) {
  TagBitmap bm;
  const auto limit = static_cast<uint32_t>(
      std::min<uint64_t>(universe_size, uint64_t{blob.size()} * 8));
  const auto byte = [&](uint32_t i) { return static_cast<uint8_t>(blob[i]); };
  const uint32_t bytes = (limit + 7) / 8;
  size_t count = 0;
  for (uint32_t i = 0; i < bytes; ++i) count += std::popcount(byte(i));
  bm.ordinals_.reserve(count);
  for (uint32_t i = 0; i < bytes; ++i) {
    // Each round takes the lowest set bit and clears it.
    for (unsigned bits = byte(i); bits != 0; bits &= bits - 1) {
      const uint32_t ordinal =
          i * 8 + static_cast<uint32_t>(std::countr_zero(bits));
      if (ordinal < limit) bm.ordinals_.push_back(ordinal);
    }
  }
  return bm;
}

void TagIndexBuilder::Add(std::string_view tag, uint32_t row) {
  auto it = tags_.find(tag);
  if (it == tags_.end())
    it = tags_.emplace(std::string(tag), TagBitmap{}).first;
  it->second.Add(row);
}

TagIndex TagIndexBuilder::Finish(uint32_t row_count) && {
  TagIndex index;
  index.row_count_ = row_count;
  index.tags_.reserve(tags_.size());
  while (!tags_.empty()) {
    auto node = tags_.extract(tags_.begin());
    node.mapped().ordinals_.shrink_to_fit();
    index.tags_.emplace_back(std::move(node.key()), std::move(node.mapped()));
  }
  index.IndexRows();
  return index;
}

void TagIndex::IndexRows() {
  if (tags_.empty()) return;
  row_begin_.assign(size_t{row_count_} + 1, 0);
  for (const auto& [_, rows] : tags_) {
    for (uint32_t row : rows.ordinals()) ++row_begin_[row + 1];
  }
  for (uint32_t i = 0; i < row_count_; ++i) row_begin_[i + 1] += row_begin_[i];
  row_tags_.resize(row_begin_.back());
  // Fills each row's range front to back; row_begin_ then points to its end,
  // which is the begin of the next one.
  for (uint32_t t = 0; t < tags_.size(); ++t) {
    for (uint32_t row : tags_[t].second.ordinals()) {
      row_tags_[row_begin_[row]++] = t;
    }
  }
  std::copy_backward(row_begin_.begin(), row_begin_.end() - 1,
                     row_begin_.end());
  row_begin_[0] = 0;
}

size_t TagIndex::MemoryUsage() const {
  size_t bytes =
      tags_.capacity() * sizeof(Tag) +
      (row_begin_.capacity() + row_tags_.capacity()) * sizeof(uint32_t);
  for (const auto& [_, rows] : tags_) {
    bytes += rows.ordinals().capacity() * sizeof(uint32_t);
  }
  return bytes;
}

TagIndex TagIndex::Build(const std::vector<Row>& rows) {
  TagIndexBuilder builder;
  for (uint32_t i = 0; i < rows.size(); ++i) {
    for (const std::string& tag : rows[i].tags) builder.Add(tag, i);
  }
  return std::move(builder).Finish(static_cast<uint32_t>(rows.size()));
}

const TagBitmap* TagIndex::Find(std::string_view tag) const {
  const auto it = std::lower_bound(
      tags_.begin(), tags_.end(), tag,
      [](const Tag& a, std::string_view key) { return a.first < key; });
  if (it == tags_.end() || it->first != tag) return nullptr;
  return &it->second;
}

TagIndex::Filter::Filter(const TagIndex& index,
                         const std::set<std::string>& wanted)
    : index_(index) {
  const std::vector<uint32_t>* rarest = nullptr;
  for (const std::string& tag : wanted) {
    const TagBitmap* rows = index.Find(tag);
    if (rows == nullptr) return;  // an estimate of 0
    const auto at =
        std::partition_point(index.tags_.begin(), index.tags_.end(),
                             [&](const Tag& t) { return t.first < tag; });
    tags_.push_back(static_cast<uint32_t>(at - index.tags_.begin()));
    if (rarest == nullptr || rows->Cardinality() < rarest->size()) {
      rarest = &rows->ordinals();
    }
  }
  if (rarest == nullptr) {
    estimate_ = index.row_count_;
    return;
  }
  estimate_ = static_cast<uint32_t>(rarest->size());
  if (tags_.size() == 1) return;
  // Rows with all tags are among those with the rarest one. Test about 512 of
  // those, evenly spaced, and scale up.
  constexpr size_t kSample = 512;
  const size_t step = std::max<size_t>(1, rarest->size() / kSample);
  uint64_t seen = 0, match = 0;
  for (size_t i = 0; i < rarest->size(); i += step, ++seen) {
    match += Matches((*rarest)[i]);
  }
  estimate_ = static_cast<uint32_t>(rarest->size() * match / seen);
}

bool TagIndex::Filter::Matches(uint32_t row) const {
  const auto begin = index_.row_tags_.begin();
  return std::includes(begin + index_.row_begin_[row],
                       begin + index_.row_begin_[row + 1], tags_.begin(),
                       tags_.end());
}

TagBitmap TagIndex::Matching(const std::set<std::string>& wanted) const {
  if (wanted.empty()) {
    TagBitmap all;
    for (uint32_t i = 0; i < row_count_; ++i) all.Add(i);
    return all;
  }
  TagBitmap result;
  bool first = true;
  for (const auto& tag : wanted) {
    const TagBitmap* bm = Find(tag);
    if (bm == nullptr) return TagBitmap{};
    if (first) {
      result = *bm;
      first = false;
    } else {
      result.AndInPlace(*bm);
    }
    if (result.empty()) return result;
  }
  return result;
}

double TagIndex::Selectivity(const std::set<std::string>& wanted) const {
  if (row_count_ == 0 || wanted.empty()) return 1.0;
  return static_cast<double>(MatchCount(wanted)) /
         static_cast<double>(row_count_);
}

size_t TagIndex::PayloadBytes(bool lists) const {
  if (tags_.empty()) return 0;
  const size_t dense = (size_t{row_count_} + 7) / 8;
  size_t bytes = 4;
  for (const auto& [tag, rows] : tags_) {
    const size_t list = size_t{rows.Cardinality()} * 4;
    bytes += 2 + tag.size() + 4 + (lists ? std::min(dense, list) : dense);
  }
  return bytes;
}

std::string TagIndex::SerializePayload(bool lists) const {
  if (tags_.empty()) return {};
  std::string payload;
  payload.reserve(PayloadBytes(lists));
  AppendU32(payload, static_cast<uint32_t>(tags_.size()));
  const size_t dense = (size_t{row_count_} + 7) / 8;
  for (const auto& [tag, rows] : tags_) {
    AppendU16(payload, static_cast<uint16_t>(tag.size()));
    payload.append(tag);
    const size_t list = size_t{rows.Cardinality()} * 4;
    if (lists && list < dense) {
      AppendU32(payload, kListFlag | static_cast<uint32_t>(list));
      for (uint32_t row : rows.ordinals()) AppendU32(payload, row);
    } else {
      const std::string bits = rows.SerializeDense(row_count_);
      AppendU32(payload, static_cast<uint32_t>(bits.size()));
      payload.append(bits);
    }
  }
  return payload;
}

bool TagIndex::ParseTag(std::string_view payload, size_t& off) {
  const auto left = [&] { return payload.size() - off; };
  if (left() < 2) return false;
  const uint16_t tag_len = ReadU16(payload, off);
  if (left() < size_t{tag_len} + 4) return false;
  std::string tag(payload.substr(off, tag_len));
  off += tag_len;
  if (!tags_.empty() && tag <= tags_.back().first) return false;
  const uint32_t word = ReadU32(payload, off);
  const uint32_t blob_len = word & ~kListFlag;
  if (left() < blob_len) return false;
  TagBitmap rows;
  if ((word & kListFlag) == 0) {
    rows =
        TagBitmap::DeserializeDense(payload.substr(off, blob_len), row_count_);
    off += blob_len;
  } else {
    if (blob_len % 4 != 0) return false;
    rows.ordinals_.resize(blob_len / 4);
    for (size_t i = 0; i < rows.ordinals_.size(); ++i) {
      const uint32_t row = ReadU32(payload, off);
      if (row >= row_count_ || (i > 0 && row <= rows.ordinals_[i - 1])) {
        return false;
      }
      rows.ordinals_[i] = row;
    }
  }
  tags_.emplace_back(std::move(tag), std::move(rows));
  return true;
}

TagIndex TagIndex::ParsePayload(std::string_view payload, uint32_t row_count,
                                bool* damaged) {
  TagIndex index;
  index.row_count_ = row_count;
  if (damaged != nullptr) *damaged = false;
  if (payload.empty()) return index;
  size_t off = 0;
  bool ok = payload.size() >= 4;
  const uint32_t tag_count = ok ? ReadU32(payload, off) : 0;
  index.tags_.reserve(std::min<size_t>(tag_count, payload.size() / 6));
  for (uint32_t t = 0; t < tag_count && ok; ++t) {
    ok = index.ParseTag(payload, off);
  }
  if (!ok && damaged != nullptr) *damaged = true;
  index.IndexRows();
  return index;
}

}  // namespace aster
