// The builder appends records in the format of docs/sstable-format.md
// section 7.3. The table finds them again with one offset per row.

#include "aster/index/row_table.h"

#include <limits>
#include <utility>

namespace aster {
namespace {

template <typename T>
void Append(std::string& out, T v) {
  for (size_t i = 0; i < sizeof(T); ++i) {
    out.push_back(static_cast<char>(static_cast<uint8_t>(v >> (8 * i))));
  }
}

constexpr size_t kMaxBlockBytes = std::numeric_limits<uint32_t>::max();

}  // namespace

Result<std::shared_ptr<const RowTable>> RowTable::FromRows(
    std::vector<Row> rows) {
  RowTableBuilder builder;
  builder.Reserve(rows.size());
  for (Row& row : rows) {
    builder.Add(row.id, StampOf(row), row.tombstone, row.metadata);
    for (const std::string& tag : row.tags) builder.AddTag(tag);
    if (!row.vector.empty()) builder.SetVector(std::move(row.vector));
  }
  return std::move(builder).Finish();
}

Result<std::shared_ptr<const RowTable>> RowTable::FromEncoded(
    std::string_view records, std::string_view metadata, uint32_t row_count,
    TagIndex tags, std::shared_ptr<const void> keep_alive,
    std::string_view columns) {
  const Status bad = Status::Corruption("row records do not fit their block");
  if (records.size() > kMaxBlockBytes ||
      records.size() / (2 + kFieldBytes) < row_count) {
    return bad;
  }
  std::shared_ptr<RowTable> table(new RowTable());
  table->records_ = records;
  table->metadata_ = metadata;
  table->offsets_.reserve(row_count);
  // Lengths come from a file. Check here that every record and its metadata lie
  // inside the blocks, so that the accessors need not.
  size_t offset = 0;
  for (uint32_t i = 0; i < row_count; ++i) {
    if (records.size() - offset < 2 + kFieldBytes) return bad;
    table->offsets_.push_back(static_cast<uint32_t>(offset));
    const size_t size = 2 + table->id(i).size() + kFieldBytes;
    if (records.size() - offset < size) return bad;
    const uint8_t* p = table->Fields(i);
    if (uint64_t{Load<uint32_t>(p + 22)} + Load<uint32_t>(p + 26) >
        metadata.size()) {
      return bad;
    }
    if (!table->tombstone(i)) ++table->live_;
    offset += size;
  }
  if (offset != records.size()) return bad;
  table->tags_ = std::move(tags);
  table->keep_alive_ = std::move(keep_alive);
  if (auto st = table->SetColumns(columns); !st.ok()) return st;
  return std::shared_ptr<const RowTable>(std::move(table));
}

Status RowTable::SetColumns(std::string_view payload) {
  auto columns = ColumnStore::Parse(payload, size());
  if (!columns.ok()) return columns.status();
  columns_ = std::move(columns).value();
  has_expiry_ = columns_.Has(ColumnStore::kExpiry);
  for (size_t i = 0; i < kMaxColumns; ++i) {
    const std::string_view postings = columns_.Postings(i);
    if (postings.empty()) continue;
    auto index = PostingIndex::Parse(postings, size());
    if (!index.ok()) return index.status();
    postings_.emplace_back(static_cast<uint8_t>(i), std::move(index).value());
  }
  return Status::Ok();
}

Row RowTable::Materialize(uint32_t row) const {
  Row out;
  out.id = std::string(id(row));
  out.metadata = std::string(metadata(row));
  tags_.ForEachTagOf(row, [&](const std::string& tag) {
    out.tags.insert(out.tags.end(), tag);
  });
  const RowStamp written = stamp(row);
  out.timestamp = written.timestamp;
  out.version = written.version;
  out.tombstone = tombstone(row);
  const VectorView v = vector(row);
  out.vector.assign(v.begin(), v.end());
  if (!columns_.empty()) out.fields = columns_.Fields(row);
  out.expires_at = expires_at(row);
  return out;
}

uint32_t RowTable::Find(std::string_view key) const {
  uint32_t begin = 0;
  uint32_t end = size();
  while (begin < end) {
    const uint32_t middle = begin + (end - begin) / 2;
    if (id(middle) < key) {
      begin = middle + 1;
    } else {
      end = middle;
    }
  }
  return begin < size() && id(begin) == key ? begin : kNoRow;
}

size_t RowTable::HeapBytesUsed() const {
  size_t bytes = owned_bytes_ + offsets_.capacity() * sizeof(uint32_t) +
                 tags_.MemoryUsage() +
                 vectors_.capacity() * sizeof(std::vector<float>);
  for (const auto& v : vectors_) bytes += v.capacity() * sizeof(float);
  return bytes;
}

void RowTableBuilder::Add(std::string_view id, RowStamp stamp, bool tombstone,
                          std::string_view metadata) {
  // 64 is more than a record takes besides the id.
  if (id.size() > std::numeric_limits<uint16_t>::max() ||
      records_.size() + id.size() + 64 > kMaxBlockBytes ||
      metadata_.size() + metadata.size() > kMaxBlockBytes ||
      offsets_.size() >= RowTable::kNoRow) {
    too_large_ = true;
  }
  if (too_large_) return;
  const auto ordinal = static_cast<uint32_t>(offsets_.size());
  offsets_.push_back(static_cast<uint32_t>(records_.size()));
  Append(records_, static_cast<uint16_t>(id.size()));
  records_.append(id);
  Append(records_, static_cast<uint8_t>(tombstone ? 1 : 0));
  Append(records_, uint8_t{0});
  Append(records_, uint64_t{stamp.timestamp});
  Append(records_, uint64_t{stamp.version});
  Append(records_, tombstone ? RowTable::kNoSlot : live_++);
  Append(records_, static_cast<uint32_t>(metadata_.size()));
  Append(records_, static_cast<uint32_t>(metadata.size()));
  Append(records_, ordinal);
  metadata_.append(metadata);
}

void RowTableBuilder::AddTag(std::string_view tag) {
  if (tag.size() > std::numeric_limits<uint16_t>::max()) too_large_ = true;
  if (too_large_) return;
  tags_.Add(tag, static_cast<uint32_t>(offsets_.size() - 1));
}

void RowTableBuilder::SetVector(std::vector<float> vector) {
  if (too_large_) return;
  vectors_.resize(offsets_.size());
  vectors_.back() = std::move(vector);
}

Result<std::shared_ptr<const RowTable>> RowTableBuilder::Finish() && {
  if (too_large_) {
    return Status::InvalidArgument("rows exceed the segment size limit");
  }
  struct Owned {
    std::string records;
    std::string metadata;
    std::string columns;
  };
  auto owned = std::make_shared<Owned>(
      Owned{std::move(records_), std::move(metadata_), std::move(columns_)});
  owned->records.shrink_to_fit();
  owned->metadata.shrink_to_fit();
  owned->columns.shrink_to_fit();
  if (owned->columns.size() > kMaxBlockBytes) {
    return Status::InvalidArgument("columns exceed the segment size limit");
  }
  offsets_.shrink_to_fit();
  if (!vectors_.empty()) {
    vectors_.resize(offsets_.size());
    vectors_.shrink_to_fit();
  }

  std::shared_ptr<RowTable> table(new RowTable());
  table->records_ = owned->records;
  table->metadata_ = owned->metadata;
  table->owned_bytes_ = owned->records.capacity() + owned->metadata.capacity() +
                        owned->columns.capacity();
  table->tags_ =
      std::move(tags_).Finish(static_cast<uint32_t>(offsets_.size()));
  table->offsets_ = std::move(offsets_);
  table->vectors_ = std::move(vectors_);
  table->live_ = live_;
  if (auto st = table->SetColumns(owned->columns); !st.ok()) return st;
  table->keep_alive_ = std::move(owned);
  return std::shared_ptr<const RowTable>(std::move(table));
}

}  // namespace aster
