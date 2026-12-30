// Values are compared and added as text where they are decimal numbers, so no
// digit is ever lost.

#include "aster/columns/column.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "aster/vector/vector_encoding.h"

namespace aster {
namespace {

std::string EightBytes(uint64_t v) {
  std::string out(8, '\0');
  for (int i = 0; i < 8; ++i) out[i] = static_cast<char>(v >> (8 * i));
  return out;
}

uint64_t FromEightBytes(std::string_view value) {
  uint64_t v = 0;
  for (size_t i = 0; i < std::min<size_t>(8, value.size()); ++i) {
    v |= uint64_t{static_cast<uint8_t>(value[i])} << (8 * i);
  }
  return v;
}

struct Number {
  bool negative = false;
  std::string_view whole, fraction;  // without zeros at the outer ends
};

Number Parse(std::string_view canonical) {
  Number n;
  if (!canonical.empty() && canonical[0] == '-') {
    n.negative = true;
    canonical.remove_prefix(1);
  }
  const size_t dot = canonical.find('.');
  n.whole = canonical.substr(0, dot);
  if (dot != std::string_view::npos) n.fraction = canonical.substr(dot + 1);
  if (n.whole == "0") n.whole = {};
  return n;
}

// Without the sign. There are no leading zeros, so more digits before the point
// mean a larger number.
int CompareMagnitudes(const Number& a, const Number& b) {
  if (a.whole.size() != b.whole.size()) {
    return a.whole.size() < b.whole.size() ? -1 : 1;
  }
  if (const int c = a.whole.compare(b.whole); c != 0) return c;
  // "5" < "51", as the missing digits are zeros.
  return a.fraction.compare(b.fraction);
}

}  // namespace

void AppendVarint(uint64_t v, std::string* out) {
  while (v >= 0x80) {
    out->push_back(static_cast<char>(v | 0x80));
    v >>= 7;
  }
  out->push_back(static_cast<char>(v));
}

// 7 bits per byte, lowest first; the upper bit says that more follow. 10 bytes
// are enough for 64 bits.
bool ReadVarint(std::string_view* in, uint64_t* v) {
  *v = 0;
  for (size_t i = 0; i < in->size() && i < 10; ++i) {
    const auto byte = static_cast<uint8_t>((*in)[i]);
    *v |= uint64_t{byte & 0x7fu} << (7 * i);
    if ((byte & 0x80) == 0) {
      in->remove_prefix(i + 1);
      return true;
    }
  }
  return false;
}

void AppendField(size_t column, std::string_view value, std::string* fields) {
  fields->push_back(static_cast<char>(column));
  AppendVarint(value.size(), fields);
  fields->append(value);
}

std::string IntValue(int64_t v) { return EightBytes(static_cast<uint64_t>(v)); }
std::string FloatValue(double v) {
  // One zero, so that equal numbers have equal bytes.
  return EightBytes(std::bit_cast<uint64_t>(v == 0.0 ? 0.0 : v));
}
int64_t IntOf(std::string_view value) {
  return static_cast<int64_t>(FromEightBytes(value));
}
double FloatOf(std::string_view value) {
  return std::bit_cast<double>(FromEightBytes(value));
}

Result<std::string> SparseValue(const SparseVector& vector) {
  const size_t n = vector.indices.size();
  if (vector.values.size() != n) {
    return Status::InvalidArgument(
        "sparse vector: as many indices as values expected");
  }
  if (n > kMaxSparseValues) {
    return Status::InvalidArgument("sparse vector: too many values");
  }
  // Indices may come in any order; they are stored ascending, as differences.
  std::vector<uint32_t> order(n);
  std::iota(order.begin(), order.end(), 0u);
  if (!std::is_sorted(vector.indices.begin(), vector.indices.end())) {
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      return vector.indices[a] < vector.indices[b];
    });
  }
  std::string indices, weights;
  uint64_t count = 0;
  uint64_t next = 0;  // smallest index allowed
  uint64_t last = 0;
  for (uint32_t i : order) {
    const uint64_t index = vector.indices[i];
    if (index < next) {
      return Status::InvalidArgument("sparse vector: duplicate index " +
                                     std::to_string(index));
    }
    next = index + 1;
    // Also false for NaN. Larger ones do not fit float16.
    if (!(std::fabs(vector.values[i]) <= 65504.0f)) {
      return Status::InvalidArgument(
          "sparse vector: values must be between -65504 and 65504");
    }
    const uint16_t weight = Float32ToFloat16Bits(vector.values[i]);
    if ((weight & 0x7fff) == 0) continue;  // adds nothing to any score
    AppendVarint(index - last, &indices);
    last = index;
    weights.push_back(static_cast<char>(weight));
    weights.push_back(static_cast<char>(weight >> 8));
    ++count;
  }
  std::string out;
  AppendVarint(count, &out);
  return out + indices + weights;
}

Result<SparseVector> SparseOf(std::string_view value) {
  const Status damaged = Status::Corruption("sparse vector damaged");
  uint64_t count = 0;
  if (!ReadVarint(&value, &count) || count > kMaxSparseValues) return damaged;
  SparseVector out;
  out.indices.reserve(count);
  out.values.reserve(count);
  uint64_t index = 0;
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t delta = 0;
    if (!ReadVarint(&value, &delta) || delta > 0xFFFFFFFFu) return damaged;
    index += delta;
    if (index > 0xFFFFFFFFu || (i > 0 && delta == 0)) return damaged;
    out.indices.push_back(static_cast<uint32_t>(index));
  }
  if (value.size() != 2 * count) return damaged;
  for (uint64_t i = 0; i < count; ++i) {
    const auto low = static_cast<uint8_t>(value[2 * i]);
    const auto high = static_cast<uint8_t>(value[2 * i + 1]);
    out.values.push_back(
        Float16BitsToFloat32(static_cast<uint16_t>(low | high << 8)));
  }
  return out;
}

bool FieldReader::Next(size_t* column, std::string_view* value) {
  if (rest_.empty()) return false;
  *column = static_cast<uint8_t>(rest_[0]);
  rest_.remove_prefix(1);
  uint64_t size = 0;
  if (!ReadVarint(&rest_, &size) || size > rest_.size()) {
    damaged_ = true;
    rest_ = {};
    return false;
  }
  *value = rest_.substr(0, size);
  rest_.remove_prefix(size);
  return true;
}

std::optional<std::string_view> FindField(std::string_view fields,
                                          size_t column) {
  FieldReader reader(fields);
  size_t at = 0;
  std::string_view value;
  while (reader.Next(&at, &value)) {
    if (at == column) return value;
    if (at > column) break;
  }
  return std::nullopt;
}

std::optional<std::string> CanonicalNumber(std::string_view text) {
  bool negative = false;
  if (!text.empty() && (text[0] == '-' || text[0] == '+')) {
    negative = text[0] == '-';
    text.remove_prefix(1);
  }
  const size_t dot = text.find('.');
  std::string_view whole = text.substr(0, dot);
  std::string_view fraction =
      dot == std::string_view::npos ? std::string_view() : text.substr(dot + 1);
  if (whole.empty() || (dot != std::string_view::npos && fraction.empty())) {
    return std::nullopt;
  }
  for (std::string_view part : {whole, fraction}) {
    for (char c : part) {
      if (c < '0' || c > '9') return std::nullopt;
    }
  }
  while (!whole.empty() && whole.front() == '0') whole.remove_prefix(1);
  while (!fraction.empty() && fraction.back() == '0') fraction.remove_suffix(1);
  if (whole.size() + fraction.size() > kMaxNumberDigits) return std::nullopt;
  if (whole.empty() && fraction.empty()) return "0";
  std::string out = negative ? "-" : "";
  out += whole.empty() ? "0" : whole;
  if (!fraction.empty()) {
    out += '.';
    out += fraction;
  }
  return out;
}

int CompareNumbers(std::string_view a, std::string_view b) {
  const Number x = Parse(a), y = Parse(b);
  if (x.negative != y.negative) return x.negative ? -1 : 1;
  const int c = CompareMagnitudes(x, y);
  return x.negative ? -c : c;
}

std::string AddNumbers(std::string_view a, std::string_view b) {
  Number x = Parse(a), y = Parse(b);
  const bool subtract = x.negative != y.negative;
  // With different signs the smaller magnitude is taken from the larger one,
  // whose sign the result has. Then no borrow is left at the end.
  if (subtract && CompareMagnitudes(x, y) < 0) std::swap(x, y);
  const size_t places = std::max(x.fraction.size(), y.fraction.size());
  const size_t digits = places + std::max(x.whole.size(), y.whole.size()) + 1;
  // Digit `i` counted from the last decimal place.
  const auto digit = [&](const Number& n, size_t i) -> int {
    if (i < places) {
      const size_t at = places - 1 - i;
      return at < n.fraction.size() ? n.fraction[at] - '0' : 0;
    }
    i -= places;
    return i < n.whole.size() ? n.whole[n.whole.size() - 1 - i] - '0' : 0;
  };
  std::string reversed;
  int carry = 0;
  for (size_t i = 0; i < digits; ++i) {
    int d = digit(x, i) + (subtract ? -digit(y, i) : digit(y, i)) + carry;
    // d is between -10 and 19.
    carry = d < 0 ? -1 : d / 10;
    d = (d + 10) % 10;
    if (i == places && places > 0) reversed.push_back('.');
    reversed.push_back(static_cast<char>('0' + d));
  }
  std::string out(reversed.rbegin(), reversed.rend());
  // Not CanonicalNumber(): sums may have more digits than single numbers.
  out.erase(0, std::min(out.find_first_not_of('0'), out.size()));
  if (places > 0) {
    out.erase(out.find_last_not_of('0') + 1);
    if (!out.empty() && out.back() == '.') out.pop_back();
  }
  if (out.empty()) return "0";
  if (out[0] == '.') out.insert(0, "0");
  return x.negative ? "-" + out : out;
}

int CompareValues(ColumnType type, std::string_view a, std::string_view b) {
  const auto order = [](auto x, auto y) { return x < y ? -1 : int{y < x}; };
  switch (type) {
    case ColumnType::kInt:
      return order(IntOf(a), IntOf(b));
    case ColumnType::kFloat:
      return order(FloatOf(a), FloatOf(b));
    case ColumnType::kBigNumber:
      return CompareNumbers(a, b);
    default:
      return a.compare(b);
  }
}

std::optional<size_t> CountCharacters(std::string_view utf8) {
  size_t count = 0;
  for (size_t i = 0; i < utf8.size(); ++count) {
    const auto c = static_cast<uint8_t>(utf8[i]);
    const size_t size = c < 0x80                ? 1
                        : c >= 0xC2 && c < 0xE0 ? 2
                        : c >= 0xE0 && c < 0xF0 ? 3
                        : c >= 0xF0 && c < 0xF5 ? 4
                                                : 0;
    if (size == 0 || i + size > utf8.size()) return std::nullopt;
    for (size_t k = 1; k < size; ++k) {
      if ((static_cast<uint8_t>(utf8[i + k]) & 0xC0) != 0x80) {
        return std::nullopt;
      }
    }
    if (size > 2) {
      const auto second = static_cast<uint8_t>(utf8[i + 1]);
      if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second > 0x9F) ||
          (c == 0xF0 && second < 0x90) || (c == 0xF4 && second > 0x8F)) {
        return std::nullopt;  // overlong, a surrogate, or beyond U+10FFFF
      }
    }
    i += size;
  }
  return count;
}

Result<ColumnSchema> ColumnSchema::Make(std::vector<ColumnInfo> columns) {
  if (columns.size() > kMaxColumns) {
    return Status::InvalidArgument("at most " + std::to_string(kMaxColumns) +
                                   " columns are possible");
  }
  ColumnSchema schema;
  for (size_t i = 0; i < columns.size(); ++i) {
    const ColumnInfo& column = columns[i];
    const std::string where = "column " + column.name + ": ";
    if (column.name.empty() || column.name.size() > 64 ||
        std::any_of(column.name.begin(), column.name.end(), [](char c) {
          return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '-');
        })) {
      return Status::InvalidArgument(
          "column names are 1 to 64 letters, digits, _ or -");
    }
    for (size_t k = 0; k < i; ++k) {
      if (columns[k].name == column.name) {
        return Status::InvalidArgument(where + "given twice");
      }
    }
    if (column.type < ColumnType::kInt || column.type > ColumnType::kSparse) {
      return Status::InvalidArgument(where + "unknown type");
    }
    if (column.search) {
      if (column.type != ColumnType::kString &&
          column.type != ColumnType::kText) {
        return Status::InvalidArgument(
            where + "only string and text columns have full-text search");
      }
      const TextOptions& text = column.text;
      if (text.min_length < 1 || text.max_length > 256 ||
          text.min_length > text.max_length || text.min_prefix < 1 ||
          text.max_prefix > 32 || text.min_prefix > text.max_prefix) {
        return Status::InvalidArgument(where + "invalid word lengths");
      }
      if (!(text.k1 >= 0.0f && text.k1 <= 100.0f) ||
          !(text.b >= 0.0f && text.b <= 1.0f)) {
        return Status::InvalidArgument(where + "invalid k1 or b");
      }
      size_t bytes = 0;
      for (const std::string& word : text.stopwords) bytes += word.size();
      if (text.stopwords.size() > 10'000 || bytes > size_t{256} << 10) {
        return Status::InvalidArgument(where + "too many stopwords");
      }
    }
    schema.has_searchable_ = schema.has_searchable_ || column.searchable();
  }
  schema.columns_ = std::move(columns);
  return schema;
}

size_t ColumnSchema::IndexOf(std::string_view name) const {
  for (size_t i = 0; i < columns_.size(); ++i) {
    if (columns_[i].name == name) return i;
  }
  return kNone;
}

Status ColumnSchema::Check(std::string_view fields) const {
  FieldReader reader(fields);
  size_t column = 0;
  size_t next = 0;
  std::string_view value;
  while (reader.Next(&column, &value)) {
    if (column < next || column >= columns_.size()) {
      return Status::InvalidArgument("the collection has no such column");
    }
    next = column + 1;
    const auto bad = [&](const std::string& why) {
      return Status::InvalidArgument("column " + columns_[column].name + ": " +
                                     why);
    };
    switch (columns_[column].type) {
      case ColumnType::kInt:
        if (value.size() != 8) return bad("not an int");
        break;
      case ColumnType::kFloat:
        if (value.size() != 8 || !std::isfinite(FloatOf(value))) {
          return bad("not a finite number");
        }
        break;
      case ColumnType::kBigNumber:
        if (CanonicalNumber(value) != value) return bad("not a number");
        break;
      case ColumnType::kString:
      case ColumnType::kText: {
        const size_t limit = columns_[column].type == ColumnType::kString
                                 ? kMaxStringChars
                                 : kMaxTextChars;
        const auto characters = CountCharacters(value);
        if (!characters) return bad("not valid UTF-8");
        if (*characters > limit) {
          return bad("longer than " + std::to_string(limit) + " characters");
        }
        break;
      }
      case ColumnType::kJson:
        if (value.size() > kMaxJsonBytes) return bad("larger than 64 KiB");
        if (!CountCharacters(value)) return bad("not valid UTF-8");
        break;
      case ColumnType::kSparse:
        if (auto sparse = SparseOf(value); !sparse.ok()) {
          return bad("not a sparse vector");
        }
        break;
    }
  }
  return reader.damaged() ? Status::InvalidArgument("malformed columns")
                          : Status::Ok();
}

namespace {
constexpr std::pair<ColumnType, const char*> kTypeNames[] = {
    {ColumnType::kInt, "int"},       {ColumnType::kFloat, "float"},
    {ColumnType::kString, "string"}, {ColumnType::kBigNumber, "bignumber"},
    {ColumnType::kText, "text"},     {ColumnType::kJson, "json"},
    {ColumnType::kSparse, "sparse"},
};
}  // namespace

const char* ColumnTypeName(ColumnType type) {
  for (const auto& [t, name] : kTypeNames) {
    if (t == type) return name;
  }
  return "unknown";
}

std::optional<ColumnType> ParseColumnType(std::string_view name) {
  for (const auto& [type, n] : kTypeNames) {
    if (name == n) return type;
  }
  return std::nullopt;
}

}  // namespace aster
