#pragma once

// From the values of rows to what is searched: the words of a new row
// (Row::terms), and the column block of a segment written from a memtable.
// Merges use MergePostings() instead.

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "aster/columns/column.h"
#include "aster/columns/column_store.h"
#include "aster/columns/postings.h"
#include "aster/columns/text_analyzer.h"

namespace aster {

// The words of a row's text in one column, as found in Row::terms.
class RowTerms {
 public:
  // False if the row has no words there.
  static bool Find(std::string_view terms, size_t column, RowTerms* out);

  uint32_t length() const { return length_; }  // of the text, in words
  uint32_t size() const { return size_; }      // distinct terms
  uint64_t term(uint32_t i) const;             // ascending
  uint32_t count(uint32_t i) const;            // up to kMaxTermCount
  // How often a term is there; 0 if it is not.
  uint32_t CountOf(uint64_t term) const;

 private:
  const uint8_t* data_ = nullptr;
  uint32_t length_ = 0;
  uint32_t size_ = 0;
};

// The analyzers of a collection's searchable text columns. Thread-safe.
class SearchTerms {
 public:
  explicit SearchTerms(const ColumnSchema& schema);

  // Null for columns without full-text search.
  const TextAnalyzer* analyzer(size_t column) const {
    return column < analyzers_.size() ? analyzers_[column].get() : nullptr;
  }
  // Row::terms for a row's fields. Texts are cut into words once, when a row is
  // written; the memtable, and the index of the segment made from it, use the
  // result.
  std::string Of(std::string_view fields) const;

 private:
  std::vector<std::unique_ptr<TextAnalyzer>> analyzers_;
  bool any_ = false;
};

// Builds the columns of a segment, with their inverted indexes, from rows.
// Add() is called once for each of the `rows`, in their order in the segment.
class SegmentColumns {
 public:
  SegmentColumns(const ColumnSchema& schema, uint32_t rows);
  void Add(std::string_view fields, std::string_view terms,
           uint64_t expires_at);
  // For RowTableBuilder::SetColumns().
  std::string Finish() &&;

 private:
  ColumnStoreBuilder store_;
  uint32_t next_ = 0;
  std::vector<std::pair<size_t, PostingBuilder>> texts_, sparse_;
};

}  // namespace aster
