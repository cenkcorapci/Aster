#include "aster/server/json.h"

#include <bit>
#include <cctype>
#include <cstdint>
#include <cstdlib>

namespace aster {
namespace json {
namespace {

size_t SkipWs(const std::string& s, size_t i) {
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return i;
}

bool FindKey(const std::string& obj, const char* key, size_t* value_pos) {
  const std::string needle = std::string("\"") + key + "\"";
  size_t i = 0;
  while (true) {
    i = obj.find(needle, i);
    if (i == std::string::npos) return false;
    size_t j = SkipWs(obj, i + needle.size());
    if (j < obj.size() && obj[j] == ':') {
      *value_pos = SkipWs(obj, j + 1);
      return true;
    }
    i += needle.size();
  }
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

bool ParseHex4(const std::string& s, size_t i, uint32_t* out) {
  if (i + 4 > s.size()) return false;
  uint32_t v = 0;
  for (size_t k = 0; k < 4; ++k) {
    const char c = s[i + k];
    v <<= 4;
    if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
    else return false;
  }
  *out = v;
  return true;
}

// Parses a JSON string body starting just after the opening quote. Leaves
// *i on the closing quote (or at s.size() when unterminated).
std::string ParseStringBody(const std::string& s, size_t* i) {
  std::string out;
  while (*i < s.size() && s[*i] != '"') {
    if (s[*i] != '\\' || *i + 1 >= s.size()) {
      out += s[(*i)++];
      continue;
    }
    const char e = s[*i + 1];
    *i += 2;
    switch (e) {
      case 'n': out += '\n'; break;
      case 'r': out += '\r'; break;
      case 't': out += '\t'; break;
      case 'b': out += '\b'; break;
      case 'f': out += '\f'; break;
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
        AppendUtf8(&out, cp);
        break;
      }
      default: out += e; break;  // \" \\ \/ and unknown escapes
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
  if (s == first) return slow();
  if (*s == '.') {
    const char* const fraction = ++s;
    for (; digit(*s); ++s) {
      mantissa = mantissa * 10 + static_cast<uint64_t>(*s - '0');
      if (mantissa != 0 && ++digits > 19) return slow();
    }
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
  // Anything strtof might read further ("0x1p3") is its business.
  if (*s != ',' && *s != ']' && *s != '}' &&
      !std::isspace(static_cast<unsigned char>(*s))) {
    return slow();
  }

  double value = 0.0;
  if (mantissa != 0) {
    if (exponent < -22 || exponent > 22) return slow();
    // Two roundings, so within two units in the last place of the exact value.
    value = static_cast<double>(mantissa);
    value = exponent < 0 ? value / kPow10[-exponent] : value * kPow10[exponent];
    if (value < 1.2e-38 || value > 3.4e38) return slow();
    // Rounding to float drops 29 bits. That is safe unless the exact value
    // might lie on the other side of the midpoint between two floats.
    constexpr uint64_t kHalf = uint64_t{1} << 28;
    const uint64_t dropped =
        std::bit_cast<uint64_t>(value) & ((uint64_t{1} << 29) - 1);
    if (dropped - (kHalf - 4) <= 8) return slow();
  }
  *out = static_cast<float>(negative ? -value : value);
  return s;
}

}  // namespace

std::string Escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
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
          static const char kHex[] = "0123456789abcdef";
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

std::optional<std::string> GetString(const std::string& obj, const char* key) {
  size_t i = 0;
  if (!FindKey(obj, key, &i)) return std::nullopt;
  if (i >= obj.size() || obj[i] != '"') return std::nullopt;
  ++i;
  return ParseStringBody(obj, &i);
}

std::optional<int64_t> GetInt(const std::string& obj, const char* key) {
  size_t i = 0;
  if (!FindKey(obj, key, &i)) return std::nullopt;
  char* end = nullptr;
  const long long v = std::strtoll(obj.c_str() + i, &end, 10);
  if (end == obj.c_str() + i) return std::nullopt;
  return static_cast<int64_t>(v);
}

std::optional<double> GetNumber(const std::string& obj, const char* key) {
  size_t i = 0;
  if (!FindKey(obj, key, &i)) return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(obj.c_str() + i, &end);
  if (end == obj.c_str() + i) return std::nullopt;
  return v;
}

std::optional<std::vector<float>> GetFloatArray(const std::string& obj,
                                                const char* key) {
  size_t i = 0;
  if (!FindKey(obj, key, &i)) return std::nullopt;
  if (i >= obj.size() || obj[i] != '[') return std::nullopt;
  ++i;
  std::vector<float> out;
  while (i < obj.size()) {
    i = SkipWs(obj, i);
    if (i < obj.size() && obj[i] == ']') return out;
    float v = 0.0f;
    const char* const end = ParseFloat(obj.c_str() + i, &v);
    if (end == obj.c_str() + i) return std::nullopt;
    out.push_back(v);
    i = static_cast<size_t>(end - obj.c_str());
    i = SkipWs(obj, i);
    if (i < obj.size() && obj[i] == ',') {
      ++i;
      continue;
    }
    if (i < obj.size() && obj[i] == ']') return out;
    return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::vector<std::string>> GetStringArray(const std::string& obj,
                                                       const char* key) {
  size_t i = 0;
  if (!FindKey(obj, key, &i)) return std::nullopt;
  if (i >= obj.size() || obj[i] != '[') return std::nullopt;
  ++i;
  std::vector<std::string> out;
  while (i < obj.size()) {
    i = SkipWs(obj, i);
    if (i < obj.size() && obj[i] == ']') return out;
    if (i >= obj.size() || obj[i] != '"') return std::nullopt;
    ++i;
    std::string s = ParseStringBody(obj, &i);
    if (i >= obj.size()) return std::nullopt;
    ++i;
    out.push_back(std::move(s));
    i = SkipWs(obj, i);
    if (i < obj.size() && obj[i] == ',') {
      ++i;
      continue;
    }
    if (i < obj.size() && obj[i] == ']') return out;
    return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::vector<std::string>> GetObjectArray(const std::string& obj,
                                                       const char* key) {
  size_t i = 0;
  if (!FindKey(obj, key, &i)) return std::nullopt;
  if (i >= obj.size() || obj[i] != '[') return std::nullopt;
  std::vector<std::string> out;
  i = SkipWs(obj, i + 1);
  if (i < obj.size() && obj[i] == ']') return out;
  while (i < obj.size() && obj[i] == '{') {
    const size_t begin = i;
    size_t depth = 0;
    bool in_string = false;
    for (; i < obj.size(); ++i) {
      const char c = obj[i];
      if (in_string) {
        if (c == '\\') {
          ++i;
        } else if (c == '"') {
          in_string = false;
        }
      } else if (c == '"') {
        in_string = true;
      } else if (c == '{') {
        ++depth;
      } else if (c == '}' && --depth == 0) {
        break;
      }
    }
    if (i >= obj.size()) return std::nullopt;
    out.push_back(obj.substr(begin, ++i - begin));
    i = SkipWs(obj, i);
    if (i < obj.size() && obj[i] == ']') return out;
    if (i >= obj.size() || obj[i] != ',') return std::nullopt;
    i = SkipWs(obj, i + 1);
  }
  return std::nullopt;
}

}  // namespace json
}  // namespace aster
