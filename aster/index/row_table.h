#pragma once

// Everything a segment knows of its rows besides their vectors. Segment holds
// one; the SSTable writer and reader exchange its blocks with files as they
// are.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "aster/columns/column_store.h"
#include "aster/columns/postings.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/tags.h"

namespace aster {

// The rows of an immutable segment, usually without their vectors.
//
// Ids, versions and metadata stay in the encoding of the SSTable id and
// metadata blocks (docs/sstable-format.md §7.3, §7.5) and are read in place,
// for a segment on disk straight from the mapped file. On the heap a row costs
// 4 bytes, plus 8 per tag and 4 more in a segment with tags. Views returned
// here live as long as the table, which never changes: any thread may read it.
// Methods with a `row` do not check that it is below size().
class RowTable {
 public:
  static constexpr uint32_t kNoRow = 0xFFFFFFFFu;
  static constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

  // Takes the rows' vectors along; see vector(). Leaves out Row::fields and
  // Row::expires_at, for which RowTableBuilder::SetColumns() is there. Fails
  // when the rows exceed what the encoding can hold.
  static Result<std::shared_ptr<const RowTable>> FromRows(
      std::vector<Row> rows);

  // Views of encoded rows. `keep_alive` owns the bytes. Fails when they do not
  // hold exactly `row_count` rows. The order of the ids is not checked.
  static Result<std::shared_ptr<const RowTable>> FromEncoded(
      std::string_view records, std::string_view metadata, uint32_t row_count,
      TagIndex tags, std::shared_ptr<const void> keep_alive,
      std::string_view columns = {});

  uint32_t size() const { return static_cast<uint32_t>(offsets_.size()); }
  // Rows that are not tombstones.
  uint32_t live_size() const { return live_; }

  std::string_view id(uint32_t row) const {
    const uint8_t* p = Record(row);
    return {reinterpret_cast<const char*>(p + 2), Load<uint16_t>(p)};
  }
  bool tombstone(uint32_t row) const { return (Fields(row)[0] & 1) != 0; }
  RowStamp stamp(uint32_t row) const {
    const uint8_t* p = Fields(row);
    return {Load<uint64_t>(p + 2), Load<uint64_t>(p + 10)};
  }
  // Position of the row's vector among the live rows, or kNoSlot.
  uint32_t slot(uint32_t row) const { return Load<uint32_t>(Fields(row) + 18); }
  std::string_view metadata(uint32_t row) const {
    const uint8_t* p = Fields(row);
    return metadata_.substr(Load<uint32_t>(p + 22), Load<uint32_t>(p + 26));
  }
  const TagIndex& tag_index() const { return tags_; }
  // Values of the rows' columns, and Row::expires_at.
  const ColumnStore& columns() const { return columns_; }
  bool has_expiry() const { return has_expiry_; }
  Timestamp expires_at(uint32_t row) const {
    return has_expiry_
               ? static_cast<Timestamp>(columns_.Int(ColumnStore::kExpiry, row))
               : 0;
  }
  // Inverted index of a searchable column; null if no row has a value there.
  const PostingIndex* postings(size_t column) const {
    for (const auto& [of, index] : postings_) {
      if (of == column) return &index;
    }
    return nullptr;
  }

  // Vector of a row that was given one; empty for all others, whose vectors
  // are in a CompactVectorStore.
  VectorView vector(uint32_t row) const {
    return vectors_.empty() ? VectorView{} : VectorView{vectors_[row]};
  }

  // Copy of a row, with vector(row).
  Row Materialize(uint32_t row) const;

  // Position of the row with this id, or kNoRow. Rows must be sorted by id.
  uint32_t Find(std::string_view id) const;

  // Encoded blocks, as in an SSTable.
  std::string_view records() const { return records_; }
  std::string_view metadata_block() const { return metadata_; }

  // Offset in records() of a row's record.
  uint32_t record_offset(uint32_t row) const { return offsets_[row]; }

  // Heap bytes held for rows. Leaves out whatever was given to FromEncoded(),
  // mapped or not, and the directories of columns.
  size_t HeapBytesUsed() const;

 private:
  friend class RowTableBuilder;
  RowTable() = default;

  // Little-endian and unaligned.
  template <typename T>
  static T Load(const uint8_t* p) {
    T v = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      v = static_cast<T>(v | static_cast<T>(static_cast<T>(p[i]) << (8 * i)));
    }
    return v;
  }
  const uint8_t* Record(uint32_t row) const {
    return reinterpret_cast<const uint8_t*>(records_.data()) + offsets_[row];
  }
  // What follows the id: flags u8, reserved u8, timestamp u64, version u64,
  // slot u32, metadata offset u32, metadata length u32, ordinal u32.
  static constexpr size_t kFieldBytes = 34;
  const uint8_t* Fields(uint32_t row) const {
    const uint8_t* p = Record(row);
    return p + 2 + Load<uint16_t>(p);
  }

  std::shared_ptr<const void> keep_alive_;
  std::string_view records_;
  std::string_view metadata_;
  size_t owned_bytes_ = 0;         // of all payloads, on the heap
  std::vector<uint32_t> offsets_;  // row -> its record
  TagIndex tags_;
  ColumnStore columns_;
  bool has_expiry_ = false;
  std::vector<std::pair<uint8_t, PostingIndex>> postings_;
  std::vector<std::vector<float>> vectors_;
  uint32_t live_ = 0;

  Status SetColumns(std::string_view payload);
};

// Encodes rows one by one, so that no second copy of them is needed. Add them
// in the order of their ids. Errors show in Finish(): once a row does not fit,
// the rest is ignored.
class RowTableBuilder {
 public:
  void Reserve(size_t rows) { offsets_.reserve(rows); }
  void Add(std::string_view id, RowStamp stamp, bool tombstone,
           std::string_view metadata);
  // For the row added last.
  void AddTag(std::string_view tag);
  void SetVector(std::vector<float> vector);
  // Of all rows: what a ColumnStoreBuilder made.
  void SetColumns(std::string payload) { columns_ = std::move(payload); }

  Result<std::shared_ptr<const RowTable>> Finish() &&;

 private:
  std::string records_;
  std::string metadata_;
  std::string columns_;
  std::vector<uint32_t> offsets_;
  TagIndexBuilder tags_;
  std::vector<std::vector<float>> vectors_;
  uint32_t live_ = 0;
  bool too_large_ = false;
};

}  // namespace aster
