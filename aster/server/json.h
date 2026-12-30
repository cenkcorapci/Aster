#pragma once

// Reading and writing JSON for the HTTP API, without a dependency. Reading
// does not build a tree: an Object finds the text of its members, and each is
// parsed when it is asked for. That keeps large arrays of numbers cheap.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aster {
namespace json {

// Texts are string_views into the request. Reading numbers looks one character
// past the value, so what they point into must end with a NUL.

// The content of a JSON string, without the quotes around it. Bytes that are
// not UTF-8 become U+FFFD.
std::string Escape(const std::string& s);

bool IsUtf8(std::string_view s);

// Appends the shortest text that reads back as the same float. JSON has no
// infinities or NaN: those become the largest float and null.
void AppendFloat(std::string* out, float value);

// The members of one JSON object, without those of objects inside it. Text
// that is not one complete object has none. When a key comes twice, the first
// one counts.
class Object {
 public:
  // Points into `text`, which must be followed by a NUL as strings are.
  explicit Object(const std::string& text) : Object(std::string_view(text)) {}
  explicit Object(std::string&& text) = delete;
  explicit Object(std::string_view text);

  // Values that are null count as missing.
  bool Has(std::string_view key) const { return !Raw(key).empty(); }
  // Empty when missing, else the text of the value.
  std::string_view Raw(std::string_view key) const;
  // In the order they have in the text.
  const std::vector<std::pair<std::string, std::string_view>>& members() const {
    return members_;
  }

  // nullopt when missing or of another type.
  std::optional<std::string> GetString(std::string_view key) const;
  // Whole numbers only; those out of range become the nearest int64.
  std::optional<int64_t> GetInt(std::string_view key) const;
  std::optional<double> GetNumber(std::string_view key) const;
  std::optional<std::vector<float>> GetFloatArray(std::string_view key) const;
  std::optional<std::vector<std::string>> GetStringArray(
      std::string_view key) const;
  std::optional<Object> GetObject(std::string_view key) const;
  // The raw text of each object in an array of objects.
  std::optional<std::vector<std::string_view>> GetObjectArray(
      std::string_view key) const;

 private:
  std::vector<std::pair<std::string, std::string_view>> members_;
};

// An array of finite numbers; `text` as Object::Raw() gives it.
std::optional<std::vector<float>> ParseFloatArray(std::string_view text);
std::optional<double> ParseNumber(std::string_view text);
// Whole numbers of 32 bits.
std::optional<std::vector<uint32_t>> ParseIndexArray(std::string_view text);
// `text` begins with the opening quote.
std::string ParseString(std::string_view text);
// The text of each value in an array.
std::optional<std::vector<std::string_view>> ParseArray(std::string_view text);

// Whether `text` is exactly one JSON value, nested at most 64 deep. The rest of
// this file is less strict.
bool IsValid(std::string_view text);

// Shorthands for reading a single member.
std::optional<std::string> GetString(const std::string& obj, const char* key);
std::optional<int64_t> GetInt(const std::string& obj, const char* key);
std::optional<double> GetNumber(const std::string& obj, const char* key);
std::optional<std::vector<float>> GetFloatArray(const std::string& obj,
                                                const char* key);
std::optional<std::vector<std::string>> GetStringArray(const std::string& obj,
                                                       const char* key);
std::optional<std::vector<std::string>> GetObjectArray(const std::string& obj,
                                                       const char* key);

}  // namespace json
}  // namespace aster
