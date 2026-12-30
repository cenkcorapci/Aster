// A tolerant scanner finds where values begin and end; the parsers of each
// type are strict about numbers. Arrays of floats have a fast path, as vectors
// are most of what clients send.

#include "aster/server/json.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <system_error>

namespace aster {
namespace json {
namespace {

size_t SkipWs(std::string_view s, size_t i) {
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return i;
}

// Position after the string whose opening quote is at i; npos if it has no end.
size_t SkipString(std::string_view s, size_t i) {
  for (++i; i < s.size(); ++i) {
    if (s[i] == '\\') {
      ++i;
    } else if (s[i] == '"') {
      return i + 1;
    }
  }
  return std::string_view::npos;
}

// Position after the value at i, which is only checked to be balanced; npos if
// it is not.
size_t SkipValue(std::string_view s, size_t i) {
  if (i >= s.size()) return std::string_view::npos;
  if (s[i] == '"') return SkipString(s, i);
  if (s[i] == '[') {
    // Vectors are long: do not look at every digit.
    const size_t end = s.find(']', i);
    if (end == std::string_view::npos) return end;
    const std::string_view inside = s.substr(i + 1, end - i - 1);
    if (inside.find('"') == std::string_view::npos &&
        inside.find('[') == std::string_view::npos &&
        inside.find('{') == std::string_view::npos) {
      return end + 1;
    }
  }
  if (s[i] == '[' || s[i] == '{') {
    // Brackets are counted without telling the two kinds apart; whoever
    // reads the value finds out.
    size_t depth = 0;
    while (i < s.size()) {
      switch (s[i]) {
        case '"':
          i = SkipString(s, i);
          continue;
        case '[':
        case '{':
          ++depth;
          break;
        case ']':
        case '}':
          if (--depth == 0) return i + 1;
          break;
      }
      ++i;
    }
    return std::string_view::npos;
  }
  const size_t begin = i;
  while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
         !std::isspace(static_cast<unsigned char>(s[i]))) {
    ++i;
  }
  const std::string_view word = s.substr(begin, i - begin);
  const bool known = word == "true" || word == "false" || word == "null" ||
                     ParseNumber(word).has_value();
  return known ? i : std::string_view::npos;
}

void AppendUtf8(std::string* out, uint32_t cp) {
  if (cp < 0x80) {
    *out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    *out += static_cast<char>(0xC0 | (cp >> 6));
    *out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    *out += static_cast<char>(0xE0 | (cp >> 12));
    *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    *out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    *out += static_cast<char>(0xF0 | (cp >> 18));
    *out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    *out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

bool ParseHex4(std::string_view s, size_t i, uint32_t* out) {
  if (i + 4 > s.size()) return false;
  uint32_t v = 0;
  for (size_t k = 0; k < 4; ++k) {
    const char c = s[i + k];
    v <<= 4;
    if (c >= '0' && c <= '9')
      v |= static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f')
      v |= static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      v |= static_cast<uint32_t>(c - 'A' + 10);
    else
      return false;
  }
  *out = v;
  return true;
}

// Parses a JSON string body starting just after the opening quote. Leaves
// *i on the closing quote (or at s.size() when unterminated).
std::string ParseStringBody(std::string_view s, size_t* i) {
  std::string out;
  while (*i < s.size() && s[*i] != '"') {
    if (s[*i] != '\\' || *i + 1 >= s.size()) {
      out += s[(*i)++];
      continue;
    }
    const char e = s[*i + 1];
    *i += 2;
    switch (e) {
      case 'n':
        out += '\n';
        break;
      case 'r':
        out += '\r';
        break;
      case 't':
        out += '\t';
        break;
      case 'b':
        out += '\b';
        break;
      case 'f':
        out += '\f';
        break;
      case 'u': {
        uint32_t cp = 0;
        if (!ParseHex4(s, *i, &cp)) {
          out += 'u';
          break;
        }
        *i += 4;
        if (cp >= 0xD800 && cp < 0xDC00 && *i + 6 <= s.size() &&
            s[*i] == '\\' && s[*i + 1] == 'u') {
          uint32_t lo = 0;
          if (ParseHex4(s, *i + 2, &lo) && lo >= 0xDC00 && lo < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            *i += 6;
          }
        }
        if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;  // half a pair
        AppendUtf8(&out, cp);
        break;
      }
      default:
        out += e;
        break;  // \" \\ \/ and unknown escapes
    }
  }
  return out;
}

// Parses the number at `p`, which must be inside a NUL-terminated buffer.
// Returns the end, or `p` if there is none. Gives the same float as strtof,
// which it defers to when it cannot prove its own rounding.
const char* ParseFloat(const char* p, float* out) {
  static constexpr double kPow10[] = {
      1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
      1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
  const auto slow = [&] {
    char* end = nullptr;
    *out = std::strtof(p, &end);
    return static_cast<const char*>(end);
  };
  const auto digit = [](char c) { return c >= '0' && c <= '9'; };

  const char* s = p;
  const bool negative = *s == '-';
  if (negative) ++s;
  uint64_t mantissa = 0;
  int digits = 0;  // significant ones; 19 always fit in 64 bits
  int exponent = 0;
  const char* const first = s;
  for (; digit(*s); ++s) {
    mantissa = mantissa * 10 + static_cast<uint64_t>(*s - '0');
    if (mantissa != 0 && ++digits > 19) return slow();
  }
  // strtof would take ".5", "1." and "01", which are not JSON either.
  if (s == first || (*first == '0' && digit(first[1]))) return p;
  if (*s == '.') {
    const char* const fraction = ++s;
    for (; digit(*s); ++s) {
      mantissa = mantissa * 10 + static_cast<uint64_t>(*s - '0');
      if (mantissa != 0 && ++digits > 19) return slow();
    }
    if (s == fraction) return p;
    exponent = -static_cast<int>(s - fraction);
  }
  if (*s == 'e' || *s == 'E') {
    const char* e = s + 1;
    const bool minus = *e == '-';
    if (*e == '-' || *e == '+') ++e;
    if (!digit(*e)) return slow();
    int value = 0;
    for (; digit(*e); ++e) {
      if (value > 1000) return slow();
      value = value * 10 + (*e - '0');
    }
    exponent += minus ? -value : value;
    s = e;
  }
  // What strtof might read further ("0x1p3") is not JSON.
  if (*s != ',' && *s != ']' && *s != '}' &&
      !std::isspace(static_cast<unsigned char>(*s))) {
    return p;
  }

  // Powers of ten up to 1e22 are exact as doubles, so one operation gives
  // the value, unless the mantissa was rounded as well.
  double value = 0.0;
  if (mantissa != 0) {
    if (exponent < -22 || exponent > 22) return slow();
    // Two roundings, so within two units in the last place of the exact
    // value. Outside the range of normal floats, leave it to strtof.
    value = static_cast<double>(mantissa);
    value = exponent < 0 ? value / kPow10[-exponent] : value * kPow10[exponent];
    if (value < 1.2e-38 || value > 3.4e38) return slow();
    // Rounding to float drops 29 bits. That is safe unless the exact value
    // might lie on the other side of the midpoint between two floats.
    constexpr uint64_t kHalf = uint64_t{1} << 28;
    const uint64_t dropped =
        std::bit_cast<uint64_t>(value) & ((uint64_t{1} << 29) - 1);
    // kHalf - 4 to kHalf + 4 in one comparison: below that the unsigned
    // difference wraps around and is huge.
    if (dropped - (kHalf - 4) <= 8) return slow();
  }
  *out = static_cast<float>(negative ? -value : value);
  return s;
}

}  // namespace

namespace {

// Bytes of the UTF-8 character at s[i], 0 if there is none.
size_t Utf8Length(std::string_view s, size_t i) {
  const auto byte = [&](size_t k) {
    return k < s.size() ? static_cast<unsigned char>(s[k]) : 0u;
  };
  const auto tail = [&](size_t k) { return (byte(k) & 0xC0) == 0x80; };
  const unsigned c = byte(i);
  if (c < 0x80) return 1;
  if (c >= 0xC2 && c < 0xE0) return tail(i + 1) ? 2 : 0;
  if (c >= 0xE0 && c < 0xF0) {
    if (!tail(i + 1) || !tail(i + 2)) return 0;
    if (c == 0xE0 && byte(i + 1) < 0xA0) return 0;   // could be shorter
    if (c == 0xED && byte(i + 1) >= 0xA0) return 0;  // half a pair
    return 3;
  }
  if (c >= 0xF0 && c < 0xF5) {
    if (!tail(i + 1) || !tail(i + 2) || !tail(i + 3)) return 0;
    if (c == 0xF0 && byte(i + 1) < 0x90) return 0;
    if (c == 0xF4 && byte(i + 1) >= 0x90) return 0;  // above U+10FFFF
    return 4;
  }
  return 0;
}

}  // namespace

bool IsUtf8(std::string_view s) {
  size_t i = 0;
  while (i < s.size()) {
    // Requests are nearly all ASCII: eight bytes at a time.
    uint64_t word;
    while (i + sizeof(word) <= s.size()) {
      std::memcpy(&word, s.data() + i, sizeof(word));
      if ((word & 0x8080808080808080u) != 0) break;
      i += sizeof(word);
    }
    if (i >= s.size()) break;
    const size_t length = Utf8Length(s, i);
    if (length == 0) return false;
    i += length;
  }
  return true;
}

std::string Escape(const std::string& s) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(s.size() + 8);
  for (size_t i = 0; i < s.size();) {
    const char c = s[i];
    const size_t length = Utf8Length(s, i);
    if (length > 1) {
      out.append(s, i, length);
      i += length;
      continue;
    }
    ++i;
    if (length == 0) {
      out += "\xEF\xBF\xBD";
      continue;
    }
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          out += "\\u00";
          out += kHex[(static_cast<unsigned char>(c) >> 4) & 0xF];
          out += kHex[static_cast<unsigned char>(c) & 0xF];
        } else {
          out += c;
        }
        break;
    }
  }
  return out;
}

void AppendFloat(std::string* out, float value) {
  if (std::isnan(value)) {
    *out += "null";
    return;
  }
  constexpr float kMax = std::numeric_limits<float>::max();
  char buf[32];
  const auto end =
      std::to_chars(buf, buf + sizeof(buf), std::clamp(value, -kMax, kMax));
  out->append(buf, end.ptr);
}

Object::Object(std::string_view s) {
  const auto parse = [&] {
    size_t i = SkipWs(s, 0);
    if (i >= s.size() || s[i] != '{') return false;
    i = SkipWs(s, i + 1);
    if (i < s.size() && s[i] == '}') return SkipWs(s, i + 1) == s.size();
    while (i < s.size() && s[i] == '"') {
      size_t end = i + 1;
      std::string key = ParseStringBody(s, &end);
      i = SkipWs(s, end + 1);
      if (i >= s.size() || s[i] != ':') return false;
      i = SkipWs(s, i + 1);
      const size_t after = SkipValue(s, i);
      if (after == std::string_view::npos || after > s.size()) return false;
      members_.emplace_back(std::move(key), s.substr(i, after - i));
      i = SkipWs(s, after);
      if (i < s.size() && s[i] == '}') return SkipWs(s, i + 1) == s.size();
      if (i >= s.size() || s[i] != ',') return false;
      i = SkipWs(s, i + 1);
    }
    return false;
  };
  if (!parse()) members_.clear();
}

std::string_view Object::Raw(std::string_view key) const {
  for (const auto& [name, value] : members_) {
    if (name == key) return value == "null" ? std::string_view() : value;
  }
  return {};
}

std::optional<std::string> Object::GetString(std::string_view key) const {
  const std::string_view raw = Raw(key);
  if (raw.empty() || raw[0] != '"') return std::nullopt;
  size_t i = 1;
  return ParseStringBody(raw, &i);
}

std::optional<int64_t> Object::GetInt(std::string_view key) const {
  const std::string_view raw = Raw(key);
  int64_t value = 0;
  const auto [end, error] =
      std::from_chars(raw.data(), raw.data() + raw.size(), value);
  if (!raw.empty() && end == raw.data() + raw.size()) {
    if (error == std::errc()) return value;
    if (error == std::errc::result_out_of_range) {
      return raw[0] == '-' ? std::numeric_limits<int64_t>::min()
                           : std::numeric_limits<int64_t>::max();
    }
  }
  // 1e3 and 100.0 are whole numbers too.
  const auto number = ParseNumber(raw);
  if (!number || *number != std::trunc(*number)) return std::nullopt;
  if (*number >= 9.2e18) return std::numeric_limits<int64_t>::max();
  if (*number <= -9.2e18) return std::numeric_limits<int64_t>::min();
  return static_cast<int64_t>(*number);
}

std::optional<double> Object::GetNumber(std::string_view key) const {
  return ParseNumber(Raw(key));
}

std::optional<std::vector<float>> Object::GetFloatArray(
    std::string_view key) const {
  return ParseFloatArray(Raw(key));
}

std::optional<std::vector<std::string>> Object::GetStringArray(
    std::string_view key) const {
  const std::string_view s = Raw(key);
  if (s.empty() || s[0] != '[') return std::nullopt;
  std::vector<std::string> out;
  size_t i = SkipWs(s, 1);
  if (i < s.size() && s[i] == ']') return out;
  while (i < s.size() && s[i] == '"') {
    ++i;
    out.push_back(ParseStringBody(s, &i));
    i = SkipWs(s, i + 1);
    if (i < s.size() && s[i] == ']') return out;
    if (i >= s.size() || s[i] != ',') return std::nullopt;
    i = SkipWs(s, i + 1);
  }
  return std::nullopt;
}

std::optional<Object> Object::GetObject(std::string_view key) const {
  const std::string_view raw = Raw(key);
  if (raw.empty() || raw[0] != '{') return std::nullopt;
  return Object(raw);
}

std::optional<std::vector<std::string_view>> Object::GetObjectArray(
    std::string_view key) const {
  const std::string_view s = Raw(key);
  if (s.empty() || s[0] != '[') return std::nullopt;
  std::vector<std::string_view> out;
  size_t i = SkipWs(s, 1);
  if (i < s.size() && s[i] == ']') return out;
  while (i < s.size() && s[i] == '{') {
    const size_t end = SkipValue(s, i);
    if (end == std::string_view::npos) return std::nullopt;
    out.push_back(s.substr(i, end - i));
    i = SkipWs(s, end);
    if (i < s.size() && s[i] == ']') return out;
    if (i >= s.size() || s[i] != ',') return std::nullopt;
    i = SkipWs(s, i + 1);
  }
  return std::nullopt;
}

std::optional<double> ParseNumber(std::string_view text) {
  // strtod also reads "nan", "inf" and hexadecimal, which are not JSON.
  if (text.empty() ||
      text.find_first_not_of("0123456789+-.eE") != std::string_view::npos) {
    return std::nullopt;
  }
  const auto digit = [&](size_t i) {
    return i < text.size() && text[i] >= '0' && text[i] <= '9';
  };
  const size_t first = text[0] == '-' ? 1 : 0;
  const size_t point = text.find('.');
  if (!digit(first) || (text[first] == '0' && digit(first + 1)) ||
      (point != std::string_view::npos && !digit(point + 1))) {
    return std::nullopt;
  }
  char* end = nullptr;
  const double value = std::strtod(text.data(), &end);
  if (end != text.data() + text.size() || !std::isfinite(value)) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::vector<float>> ParseFloatArray(std::string_view s) {
  if (s.empty() || s[0] != '[') return std::nullopt;
  std::vector<float> out;
  size_t i = SkipWs(s, 1);
  if (i < s.size() && s[i] == ']') return out;
  while (i < s.size()) {
    float v = 0.0f;
    const char* const begin = s.data() + i;
    if (*begin != '-' && !(*begin >= '0' && *begin <= '9')) return std::nullopt;
    const char* const end = ParseFloat(begin, &v);
    if (end == begin || !std::isfinite(v)) return std::nullopt;
    out.push_back(v);
    i = SkipWs(s, static_cast<size_t>(end - s.data()));
    if (i < s.size() && s[i] == ']') return out;
    if (i >= s.size() || s[i] != ',') return std::nullopt;
    i = SkipWs(s, i + 1);
  }
  return std::nullopt;
}

std::optional<std::vector<uint32_t>> ParseIndexArray(std::string_view s) {
  if (s.empty() || s[0] != '[') return std::nullopt;
  std::vector<uint32_t> out;
  size_t i = SkipWs(s, 1);
  if (i < s.size() && s[i] == ']') return out;
  while (i < s.size()) {
    uint32_t value = 0;
    const auto [end, error] =
        std::from_chars(s.data() + i, s.data() + s.size(), value);
    if (error != std::errc()) return std::nullopt;
    out.push_back(value);
    i = SkipWs(s, static_cast<size_t>(end - s.data()));
    if (i < s.size() && s[i] == ']') return out;
    if (i >= s.size() || s[i] != ',') return std::nullopt;
    i = SkipWs(s, i + 1);
  }
  return std::nullopt;
}

std::string ParseString(std::string_view text) {
  size_t i = 1;
  return ParseStringBody(text, &i);
}

std::optional<std::vector<std::string_view>> ParseArray(std::string_view s) {
  if (s.empty() || s[0] != '[') return std::nullopt;
  std::vector<std::string_view> out;
  size_t i = SkipWs(s, 1);
  if (i < s.size() && s[i] == ']') return out;
  while (i < s.size()) {
    const size_t end = SkipValue(s, i);
    if (end == std::string_view::npos || end > s.size()) return std::nullopt;
    out.push_back(s.substr(i, end - i));
    i = SkipWs(s, end);
    if (i < s.size() && s[i] == ']') return out;
    if (i >= s.size() || s[i] != ',') return std::nullopt;
    i = SkipWs(s, i + 1);
  }
  return std::nullopt;
}

namespace {

// Strict check of a whole value by recursive descent; what is stored in a JSON
// column is returned to clients as it is. The depth is limited, as each level
// takes stack.
class Validator {
 public:
  explicit Validator(std::string_view s) : s_(s) {}
  bool Run() {
    if (!Value(0)) return false;
    Space();
    return i_ == s_.size();
  }

 private:
  static constexpr int kMaxDepth = 64;

  char Peek() const { return i_ < s_.size() ? s_[i_] : '\0'; }
  bool Take(char c) {
    if (Peek() != c) return false;
    ++i_;
    return true;
  }
  void Space() {
    while (Peek() == ' ' || Peek() == '\t' || Peek() == '\n' ||
           Peek() == '\r') {
      ++i_;
    }
  }
  bool Word(std::string_view word) {
    if (!s_.substr(i_).starts_with(word)) return false;
    i_ += word.size();
    return true;
  }
  bool Digits() {
    const size_t begin = i_;
    while (Peek() >= '0' && Peek() <= '9') ++i_;
    return i_ > begin;
  }
  bool Number() {
    (void)Take('-');
    if (!Take('0') && !Digits()) return false;
    if (Take('.') && !Digits()) return false;
    if (Take('e') || Take('E')) {
      if (!Take('+')) (void)Take('-');
      return Digits();
    }
    return true;
  }
  bool String() {
    if (!Take('"')) return false;
    while (i_ < s_.size()) {
      const char c = s_[i_++];
      if (c == '"') return true;
      if (static_cast<unsigned char>(c) < 0x20) return false;
      if (c != '\\') continue;
      if (i_ >= s_.size()) return false;
      const char escaped = s_[i_++];
      if (escaped == 'u') {
        uint32_t unused = 0;
        if (!ParseHex4(s_, i_, &unused)) return false;
        i_ += 4;
      } else if (std::string_view("\"\\/bfnrt").find(escaped) ==
                 std::string_view::npos) {
        return false;
      }
    }
    return false;
  }
  bool Value(int depth) {
    Space();
    const char c = Peek();
    if (c == '"') return String();
    if (c == '-' || (c >= '0' && c <= '9')) return Number();
    if (c != '{' && c != '[') {
      return Word("true") || Word("false") || Word("null");
    }
    if (depth == kMaxDepth) return false;
    ++i_;
    const char end = c == '{' ? '}' : ']';
    Space();
    if (Take(end)) return true;
    do {
      if (c == '{') {
        Space();
        if (!String()) return false;
        Space();
        if (!Take(':')) return false;
      }
      if (!Value(depth + 1)) return false;
      Space();
    } while (Take(','));
    return Take(end);
  }

  std::string_view s_;
  size_t i_ = 0;
};

}  // namespace

bool IsValid(std::string_view text) { return Validator(text).Run(); }

std::optional<std::string> GetString(const std::string& obj, const char* key) {
  return Object(obj).GetString(key);
}
std::optional<int64_t> GetInt(const std::string& obj, const char* key) {
  return Object(obj).GetInt(key);
}
std::optional<double> GetNumber(const std::string& obj, const char* key) {
  return Object(obj).GetNumber(key);
}
std::optional<std::vector<float>> GetFloatArray(const std::string& obj,
                                                const char* key) {
  return Object(obj).GetFloatArray(key);
}
std::optional<std::vector<std::string>> GetStringArray(const std::string& obj,
                                                       const char* key) {
  return Object(obj).GetStringArray(key);
}
std::optional<std::vector<std::string>> GetObjectArray(const std::string& obj,
                                                       const char* key) {
  const auto views = Object(obj).GetObjectArray(key);
  if (!views) return std::nullopt;
  return std::vector<std::string>(views->begin(), views->end());
}

}  // namespace json
}  // namespace aster
