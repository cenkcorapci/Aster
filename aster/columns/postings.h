#pragma once

// Inverted indexes of searchable columns: full-text search with BM25 and sparse
// vectors (docs/indexing.md, section 4.5). Built when a segment is written,
// merged with it, and stored as a stream of its column block.

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aster/columns/text_analyzer.h"
#include "aster/core/row_mask.h"
#include "aster/core/status.h"

namespace aster {

// What a search asks a searchable column for: indices of a sparse vector with
// their weights, or terms of a text, whose weight is how often the query has
// them.
struct QueryTerm {
  uint64_t key = 0;
  float weight = 1.0f;
};

// Turns the count of a term into a score (Okapi BM25). The frequencies are
// those of the collection, so that rows of all segments can be compared.
struct Bm25 {
  float k1 = 1.2f;
  float b = 0.75f;
  double rows = 0;            // that have the column
  double average_length = 1;  // of their texts, in words

  // How much a term counts: the rarer it is, the more. Never negative.
  static float Idf(double rows, double rows_with_term);
  // What a text of this length adds to a count in the denominator.
  float Norm(float length) const {
    return k1 * (1.0f - b + b * length / static_cast<float>(average_length));
  }
  float Score(float idf, float count, float norm) const {
    return idf * count * (k1 + 1.0f) / (count + norm);
  }
};

// Lengths of texts are kept in one byte, exact up to 40 and within 6% above.
uint8_t LengthCode(uint32_t length);
float LengthOfCode(uint8_t code);
inline constexpr uint32_t kMaxTermCount = 255;  // larger counts are cut

// Inverted index of a segment's column: for each sparse index or term, the rows
// that have it. Lists consist of blocks of 128 rows, as bit-packed gaps with
// the largest weight of each block in front, which lets a search leave out
// blocks that cannot matter. Read in place, usually from the mapped file.
class PostingIndex {
 public:
  PostingIndex() = default;
  // `payload` must outlive the index. Damaged lists are found when they are
  // read, and end there: the file has a checksum.
  static Result<PostingIndex> Parse(std::string_view payload, uint32_t rows);

  bool empty() const { return terms_ == 0; }
  bool text() const { return text_; }
  uint32_t terms() const { return terms_; }
  uint32_t rows_with_value() const { return rows_with_value_; }
  uint64_t total_length() const { return total_length_; }  // texts only

  // Terms are numbered from 0, in ascending order of their keys.
  uint64_t KeyAt(uint32_t term) const;
  // Rows that have the term; 0 if none.
  uint32_t RowsWith(uint64_t key) const;

  struct Request {
    std::vector<QueryTerm> terms;  // distinct keys. Text: weight = its Idf()
    bool all = false;              // only rows with all terms
    uint32_t top_k = 10;
    const RowMask* hidden = nullptr;   // rows to leave out
    const RowMask* allowed = nullptr;  // if given: the only ones to return
    Bm25 bm25;                         // texts only
    // Called now and then; true ends the search early.
    std::function<bool()> stopped;
  };
  // Exact, best first.
  std::vector<RowHit> Search(const Request& request) const;

  // Scores of these rows, ascending, for the same request: NaN for those that
  // do not match. top_k and the masks are ignored.
  std::vector<float> ScoreRows(const Request& request,
                               std::span<const uint32_t> rows) const;

  // Calls `visit` with each posting of a term, by row. Weights are those of
  // float16, or counts.
  void ForEach(
      uint32_t term,
      const std::function<void(uint32_t row, uint16_t weight)>& visit) const;
  // Texts only.
  uint8_t length_code(uint32_t row) const {
    return static_cast<uint8_t>(lengths_[row]);
  }

 private:
  class Cursor;
  static constexpr uint32_t kNone = 0xFFFFFFFFu;
  // Number of the term with this key, or kNone.
  uint32_t Locate(uint64_t key) const;
  std::string_view ListOf(uint32_t term) const;

  std::string_view lengths_;  // LengthCode() per row, texts only
  const uint8_t* keys_ = nullptr;
  const uint8_t* offsets_ = nullptr;
  std::string_view lists_;
  uint32_t rows_ = 0;
  uint32_t terms_ = 0;
  uint32_t rows_with_value_ = 0;
  uint64_t total_length_ = 0;
  bool text_ = false;
};

// Writes the payload of a PostingIndex, term by term.
class PostingWriter {
 public:
  PostingWriter(bool text, uint32_t rows) : text_(text), rows_(rows) {
    if (text) lengths_.assign(rows, '\0');
  }
  // For a row that has a value; `length_code` for texts. Before the terms of
  // that row, as the lists contain the smallest length of each block.
  void AddRow(uint32_t row, uint8_t length_code);
  // Keys, and rows within one, ascending.
  void BeginTerm(uint64_t key);
  void Add(uint32_t row, uint16_t weight);
  // Empty if no row had a value.
  std::string Finish() &&;

 private:
  void EndTerm();

  bool text_;
  uint32_t rows_;
  uint32_t rows_with_value_ = 0;
  double total_length_ = 0;
  std::string lengths_, keys_, offsets_, lists_;
  uint32_t terms_ = 0;
  uint64_t key_ = 0;
  std::vector<std::pair<uint32_t, uint16_t>> list_;
};

// Collects the values of rows, in any order of terms, for a new segment.
class PostingBuilder {
 public:
  PostingBuilder(bool text, uint32_t rows) : writer_(text, rows) {}
  void AddText(uint32_t row, const std::vector<TermCount>& terms,
               uint32_t length);
  // `value` as in SparseValue().
  void AddSparse(uint32_t row, std::string_view value);
  std::string Finish() &&;

 private:
  struct Posting {
    uint64_t key;
    uint32_t row;
    uint16_t weight;
  };
  PostingWriter writer_;
  std::vector<Posting> postings_;
};

// Index of a segment merged from others, without reading any text again.
// (*input.rows)[r]: what row r of that input is now, or kGone. `rows`: of the
// new segment.
struct PostingMergeInput {
  const PostingIndex* index;
  const std::vector<uint32_t>* rows;
  static constexpr uint32_t kGone = 0xFFFFFFFFu;
};
std::string MergePostings(bool text, uint32_t rows,
                          const std::vector<PostingMergeInput>& inputs);

// Score of a single row that is not in an index. `terms` ascending by key,
// `value` as in SparseValue(). *matched: how many of the terms the row has.
float SparseScore(const std::vector<QueryTerm>& terms, std::string_view value,
                  uint32_t* matched);

}  // namespace aster
