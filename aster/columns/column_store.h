#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "aster/columns/column.h"
#include "aster/core/status.h"

namespace aster {

// The columns of a segment's rows, one compressed stream per column
// (docs/sstable-format.md, column block). Everything is read in place, usually
// from the mapped file:
//   int          blocks of 1024 rows, as bit-packed distances to the smallest
//   float        the same for decimals such as 9.99, else float32 or float64
//   other types  a sorted dictionary when values repeat, else small chunks,
//                compressed with zstd
// Reading one value costs one block or chunk, whatever the size of the segment.
// Does not change after Parse(), so threads may share it.
class ColumnStore {
 public:
  // A stream that is no column.
  static constexpr size_t kExpiry = 255;  // int: Row::expires_at

  ColumnStore() = default;
  // `payload` must outlive the store. Fails when it is damaged.
  static Result<ColumnStore> Parse(std::string_view payload, uint32_t rows);

  bool empty() const { return streams_.empty(); }
  uint32_t rows() const { return rows_; }
  std::string_view payload() const { return payload_; }

  // Whether any row has a value in the column.
  bool Has(size_t column) const { return Find(column) != nullptr; }
  // Sets *value (column.h) and returns true if the row has one.
  bool Get(size_t column, uint32_t row, std::string* value) const;
  // The same for ints, without a string. 0 if the row has none.
  int64_t Int(size_t column, uint32_t row) const;
  // All values of a row, as in Row::fields.
  std::string Fields(uint32_t row) const;

  // Reads many rows, best in ascending order: then no chunk is unpacked twice.
  // For one thread.
  class Reader {
   public:
    explicit Reader(const ColumnStore& store)
        : store_(&store), chunks_(store.streams_.size()) {}
    std::string Fields(uint32_t row);
    // As ColumnStore::Get().
    bool Get(size_t column, uint32_t row, std::string* value);

   private:
    friend class ColumnStore;
    struct Chunk {
      // The packed chunk that `image` was made from; null if none.
      const char* of = nullptr;
      std::string image;
      // Per row where its value begins in `image`; kAbsent if it has none. Then
      // an entry for the end.
      std::vector<uint32_t> begins;
    };
    const ColumnStore* store_;
    std::vector<Chunk> chunks_;
  };

  // The inverted index of a column (postings.h), or empty.
  std::string_view Postings(size_t column) const;

  // About how many bytes of the payload the rows before `row` take.
  uint64_t BytesBefore(uint32_t row) const;
  // Bytes of a column's values; for statistics.
  size_t ColumnBytes(size_t column) const;

 private:
  friend class ColumnStoreBuilder;
  enum class Kind : uint8_t {
    kInts = 1,
    kDoubles,
    kDictionary,
    kChunks,
    kPostings
  };
  struct Stream {
    uint8_t column = 0;
    Kind kind = Kind::kInts;
    std::string_view bytes;
  };
  const Stream* Find(size_t column) const;
  // `kept`: where to keep the unpacked chunk for the next call, or null.
  bool GetFrom(const Stream& stream, uint32_t row, std::string* value,
               Reader::Chunk* kept = nullptr) const;
  // Unpacks a chunk of `rows` rows and finds where each value begins.
  static bool Unfold(std::string_view chunk, uint32_t rows, Reader::Chunk* out);
  // Whether reading any row stays inside the stream. Done once, so that the
  // read functions need no checks of their own for that.
  bool CheckStream(const Stream& stream) const;

  std::string_view payload_;
  uint32_t rows_ = 0;
  std::vector<Stream> streams_;
};

// Takes rows one by one and keeps only their compressed form.
class ColumnStoreBuilder {
 public:
  explicit ColumnStoreBuilder(std::vector<ColumnInfo> columns);
  ~ColumnStoreBuilder();
  ColumnStoreBuilder(ColumnStoreBuilder&&) noexcept;

  // `fields` as in Row::fields; empty for tombstones.
  void Add(std::string_view fields, uint64_t expires_at);
  // Adds an inverted index, after all rows.
  void AddPostings(size_t column, std::string payload);

  uint32_t rows() const { return rows_; }
  // The payload for ColumnStore::Parse(); empty if no row had anything.
  std::string Finish() &&;

 private:
  class NumberWriter;
  class BytesWriter;
  struct Writer;

  std::vector<Writer> writers_;
  std::vector<std::pair<uint8_t, std::string>> postings_;
  uint32_t rows_ = 0;
};

}  // namespace aster
