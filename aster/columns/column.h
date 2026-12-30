#pragma once

// The columns of a collection (docs/columns.md): their types and settings, the
// bytes that hold a row's values in memtables, the WAL and requests between
// nodes, and arithmetic on exact decimal numbers. Segments keep the values in
// another form, see column_store.h.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aster/core/status.h"

namespace aster {

// Typed values that rows carry besides their vectors (docs/columns.md).
enum class ColumnType : uint8_t {
  kInt = 1,        // int64
  kFloat = 2,      // double
  kBigNumber = 3,  // decimal number of up to 100 digits, exact
  kString = 4,     // up to 256 characters
  kText = 5,       // up to 2000 characters
  kJson = 6,       // up to 64 KiB; the caller checks the syntax
  kSparse = 7,     // sparse vector: always searchable
};

inline constexpr size_t kMaxColumns = 64;
inline constexpr size_t kMaxStringChars = 256;
inline constexpr size_t kMaxTextChars = 2000;
inline constexpr size_t kMaxJsonBytes = size_t{64} << 10;
inline constexpr size_t kMaxNumberDigits = 100;
inline constexpr size_t kMaxSparseValues = 65535;

// How a string or text column is cut into terms for full-text search.
struct TextOptions {
  enum class Tokenizer : uint8_t {
    kWord = 0,        // letters and digits; each CJK character is a word
    kWhitespace = 1,  // whatever is between spaces
    kPrefix = 2,      // like kWord, and finds words by how they begin
  };
  enum class Stemmer : uint8_t { kNone = 0, kEnglish = 1 };

  Tokenizer tokenizer = Tokenizer::kWord;
  Stemmer stemmer = Stemmer::kNone;
  bool lowercase = true;
  bool fold_accents = true;  // é = e
  bool turkish = false;      // I and İ are the capitals of ı and i
  uint32_t min_length = 1;   // of words, in characters
  uint32_t max_length = 40;
  uint32_t min_prefix = 2;  // Tokenizer::kPrefix
  uint32_t max_prefix = 12;
  float k1 = 1.2f;  // BM25
  float b = 0.75f;
  std::string stopwords_name;          // of a built-in list, or empty
  std::vector<std::string> stopwords;  // more of them

  bool operator==(const TextOptions&) const = default;
};

// One column as the user configured it.
struct ColumnInfo {
  std::string name;
  ColumnType type = ColumnType::kString;
  bool search = false;  // full-text search; string and text only
  TextOptions text = {};

  // Has an inverted index.
  bool searchable() const { return search || type == ColumnType::kSparse; }
  bool operator==(const ColumnInfo&) const = default;
};

// A sparse vector: ascending indices with their weights. Stored with weights
// of 16 bits (vector_encoding.h, float16), in memtables as well, so that a
// score does not change when rows move into a segment.
struct SparseVector {
  std::vector<uint32_t> indices;
  std::vector<float> values;
};

// ---------------------------------------------------------------------------
// Row::fields holds a row's values: [u8 column][varint length][value], in the
// order of the columns. A value is, by type:
//   int, float           8 bytes, little-endian
//   bignumber            canonical decimal text, see CanonicalNumber()
//   string, text, json   UTF-8
//   sparse               varint count, varint index deltas, float16 weights
// ---------------------------------------------------------------------------

void AppendVarint(uint64_t v, std::string* out);
// False when `*in` does not begin with one; removes it from `*in` otherwise.
bool ReadVarint(std::string_view* in, uint64_t* v);

// Appends one value. Call in the order of the columns. The functions below turn
// values into bytes and back.
void AppendField(size_t column, std::string_view value, std::string* fields);
std::string IntValue(int64_t v);
std::string FloatValue(double v);
int64_t IntOf(std::string_view value);
double FloatOf(std::string_view value);
// Sorts by index. Fails on duplicates, too many values, or weights that are not
// finite or too large.
Result<std::string> SparseValue(const SparseVector& vector);
// kCorruption if the bytes are not what SparseValue() writes.
Result<SparseVector> SparseOf(std::string_view value);

// Walks over Row::fields. Values point into `fields`.
class FieldReader {
 public:
  explicit FieldReader(std::string_view fields) : rest_(fields) {}
  bool Next(size_t* column, std::string_view* value);
  // Whether Next() ended because of damaged data.
  bool damaged() const { return damaged_; }

 private:
  std::string_view rest_;
  bool damaged_ = false;
};
// The value of one column, or nullopt if the row has none.
std::optional<std::string_view> FindField(std::string_view fields,
                                          size_t column);

// "007.50" -> "7.5". nullopt unless it is a plain decimal number of at most
// kMaxNumberDigits digits.
std::optional<std::string> CanonicalNumber(std::string_view text);
// Both canonical. <0, 0, >0.
int CompareNumbers(std::string_view a, std::string_view b);
// Exact. The sum may have more than kMaxNumberDigits digits.
std::string AddNumbers(std::string_view a, std::string_view b);

// Order of two values of a column: <0, 0, >0. Strings, json and sparse by their
// bytes.
int CompareValues(ColumnType type, std::string_view a, std::string_view b);

// Characters of UTF-8 text, or nullopt if it is not valid.
std::optional<size_t> CountCharacters(std::string_view utf8);

// The columns of a collection. Fixed when it is created.
class ColumnSchema {
 public:
  ColumnSchema() = default;
  // Checks names, types and settings; kInvalidArgument says what is wrong.
  static Result<ColumnSchema> Make(std::vector<ColumnInfo> columns);

  const std::vector<ColumnInfo>& columns() const { return columns_; }
  bool empty() const { return columns_.empty(); }
  static constexpr size_t kNone = static_cast<size_t>(-1);
  // kNone if there is no such column.
  size_t IndexOf(std::string_view name) const;
  bool has_searchable() const { return has_searchable_; }

  // Whether `fields` can be stored: known columns in order, with values of the
  // right form and size.
  Status Check(std::string_view fields) const;

 private:
  std::vector<ColumnInfo> columns_;
  bool has_searchable_ = false;
};

const char* ColumnTypeName(ColumnType type);
std::optional<ColumnType> ParseColumnType(std::string_view name);

}  // namespace aster
