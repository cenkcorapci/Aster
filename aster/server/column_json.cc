// Settings and conditions are read member by member, so that an unknown key is
// an error and not silently ignored. Errors name the column that they are
// about.

#include "aster/server/column_json.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <span>
#include <utility>

namespace aster {
namespace {

// Limits of what one request may ask for.
constexpr size_t kMaxMatches = 16;
constexpr size_t kMaxQueryBytes = 8192;
constexpr size_t kMaxQuerySparse = 4096;
constexpr size_t kMaxConditions = 64;
constexpr size_t kMaxListed = 1000;
constexpr size_t kMaxSortKeys = 8;
constexpr size_t kMaxAggregates = 16;
constexpr uint32_t kMaxGroupSize = 100;

struct Named {
  const char* name;
  int value;
};
constexpr Named kTokenizers[] = {
    {"word", static_cast<int>(TextOptions::Tokenizer::kWord)},
    {"whitespace", static_cast<int>(TextOptions::Tokenizer::kWhitespace)},
    {"prefix", static_cast<int>(TextOptions::Tokenizer::kPrefix)}};
constexpr Named kStemmers[] = {
    {"none", static_cast<int>(TextOptions::Stemmer::kNone)},
    {"english", static_cast<int>(TextOptions::Stemmer::kEnglish)}};

Status Bad(const std::string& why) { return Status::InvalidArgument(why); }

std::optional<bool> ParseBool(std::string_view text) {
  if (text == "true") return true;
  if (text == "false") return false;
  return std::nullopt;
}

std::optional<std::string> ParseString(std::string_view text) {
  if (text.empty() || text[0] != '"') return std::nullopt;
  return json::ParseString(text);
}

Status ParseColumn(const std::string& name, std::string_view text,
                   ColumnInfo* out) {
  out->name = name;
  const std::string where = "column " + name + ": ";
  const auto type_of = [&](const std::optional<std::string>& word) {
    const auto type = ParseColumnType(word.value_or(""));
    if (!type) {
      return Bad(where +
                 "type must be int, float, bignumber, string, text, json or "
                 "sparse");
    }
    out->type = *type;
    return Status::Ok();
  };
  if (text.empty()) return Bad(where + "expected a type or an object");
  if (text[0] == '"') return type_of(ParseString(text));
  if (text[0] != '{') return Bad(where + "expected a type or an object");
  const json::Object body(text);
  if (auto st = type_of(body.GetString("type")); !st.ok()) return st;
  TextOptions& options = out->text;
  bool uses_text = false;
  for (const auto& [key, value] : body.members()) {
    if (key == "type" || value == "null") continue;
    const auto expected = [&](const char* what) {
      return Bad(where + key + " must be " + what);
    };
    const auto choose = [&, &k = key](auto& choices, auto* choice) {
      const auto word = body.GetString(k);
      for (const Named& known : choices) {
        if (word && *word == known.name) {
          *choice = static_cast<std::remove_reference_t<decltype(*choice)>>(
              known.value);
          return true;
        }
      }
      return false;
    };
    if (key == "search") {
      const auto on = ParseBool(value);
      if (!on) return expected("true or false");
      out->search = *on;
      continue;
    }
    uses_text = true;
    if (key == "tokenizer") {
      if (!choose(kTokenizers, &options.tokenizer)) {
        return expected("word, whitespace or prefix");
      }
    } else if (key == "stemmer") {
      if (!choose(kStemmers, &options.stemmer)) {
        return expected("none or english");
      }
    } else if (key == "lowercase" || key == "fold_accents" ||
               key == "turkish") {
      const auto on = ParseBool(value);
      if (!on) return expected("true or false");
      (key == "lowercase" ? options.lowercase
       : key == "turkish" ? options.turkish
                          : options.fold_accents) = *on;
    } else if (key == "min_length" || key == "max_length" ||
               key == "min_prefix" || key == "max_prefix") {
      const auto length = body.GetInt(key);
      if (!length || *length < 1 || *length > 256) {
        return expected("between 1 and 256");
      }
      (key == "min_length"   ? options.min_length
       : key == "max_length" ? options.max_length
       : key == "min_prefix" ? options.min_prefix
                             : options.max_prefix) =
          static_cast<uint32_t>(*length);
    } else if (key == "k1" || key == "b") {
      const auto number = body.GetNumber(key);
      if (!number) return expected("a number");
      (key == "k1" ? options.k1 : options.b) = static_cast<float>(*number);
    } else if (key == "stopwords") {
      // The name of a list, words, or both: ["_english_", "foo"].
      if (value[0] == '"') {
        options.stopwords_name = *ParseString(value);
        if (options.stopwords_name == "none") options.stopwords_name.clear();
        continue;
      }
      auto words = body.GetStringArray(key);
      if (!words) return expected("the name of a list or an array of words");
      for (std::string& word : *words) {
        if (word.size() > 2 && word.front() == '_' && word.back() == '_') {
          if (!options.stopwords_name.empty()) {
            return Bad(where + "only one list of stopwords can be named");
          }
          options.stopwords_name = word.substr(1, word.size() - 2);
        } else if (!word.empty()) {
          options.stopwords.push_back(std::move(word));
        }
      }
    } else {
      return Bad(where + "unknown setting " + key);
    }
  }
  if (uses_text && !out->search) {
    return Bad(where + "settings for full-text search need \"search\": true");
  }
  return Status::Ok();
}

const char* NameOf(std::span<const Named> choices, int value) {
  for (const Named& known : choices) {
    if (known.value == value) return known.name;
  }
  return "";
}

void AppendDouble(double value, std::string* out) {
  char buffer[32];
  const auto end = std::to_chars(buffer, buffer + sizeof(buffer), value).ptr;
  out->append(buffer, end);
  // So that clients with a type for whole numbers can tell a float.
  if (std::abs(value) >= 1e15 && std::find_if(buffer, end, [](char c) {
                                   return c == 'e' || c == '.';
                                 }) == end) {
    *out += ".0";
  }
}

Status ParseSparse(std::string_view text, const std::string& where,
                   SparseVector* out) {
  if (text.empty() || text[0] != '{') {
    return Bad(where + "expected {\"indices\": [...], \"values\": [...]}");
  }
  const json::Object body(text);
  auto indices = json::ParseIndexArray(body.Raw("indices"));
  auto values = body.GetFloatArray("values");
  if (!indices || !values || indices->size() != values->size()) {
    return Bad(where +
               "needs indices (whole numbers from 0 to 4294967295) and as many "
               "values");
  }
  out->indices = std::move(*indices);
  out->values = std::move(*values);
  return Status::Ok();
}

std::optional<int64_t> ParseWhole(std::string_view text) {
  int64_t value = 0;
  const char* const end = text.data() + text.size();
  const auto [stop, error] = std::from_chars(text.data(), end, value);
  if (error == std::errc() && stop == end) return value;
  // 1e3 and 100.0, as long as doubles count exactly: up to 2^53.
  const auto number = json::ParseNumber(text);
  if (!number || *number != std::trunc(*number) ||
      std::abs(*number) > 9007199254740992.0) {
    return std::nullopt;
  }
  return static_cast<int64_t>(*number);
}

// A value in the form that rows store. `text` is not null.
Result<std::string> ParseValue(const ColumnInfo& column,
                               std::string_view text) {
  const auto bad = [&](const char* what) {
    return Bad(column.name + " must be " + what);
  };
  // Numbers may come as strings: not all languages have them that large.
  if (text.empty()) return bad("a value");
  std::string unquoted;
  if (text[0] == '"') unquoted = *ParseString(text);
  const std::string_view number = text[0] == '"' ? unquoted : text;
  switch (column.type) {
    case ColumnType::kInt: {
      const auto value = ParseWhole(number);
      if (!value) return bad("a whole number of 64 bits");
      return IntValue(*value);
    }
    case ColumnType::kFloat: {
      const auto value = json::ParseNumber(text);
      if (!value) return bad("a number");
      return FloatValue(*value);
    }
    case ColumnType::kBigNumber: {
      const auto value = CanonicalNumber(number);
      if (!value) return bad("a decimal number of at most 100 digits");
      return *value;
    }
    case ColumnType::kString:
    case ColumnType::kText:
      if (text[0] != '"') return bad("a string");
      return unquoted;
    case ColumnType::kJson:
      if (!json::IsValid(text)) return bad("JSON, nested at most 64 deep");
      return std::string(text);
    case ColumnType::kSparse: {
      SparseVector sparse;
      if (auto st = ParseSparse(text, column.name + " ", &sparse); !st.ok()) {
        return st;
      }
      auto value = SparseValue(sparse);
      if (!value.ok()) {
        return Bad(column.name + ": " + value.status().message());
      }
      return value;
    }
  }
  return bad("of a known type");
}

Result<size_t> ColumnNamed(const ColumnSchema& schema,
                           const std::string& name) {
  const size_t column = schema.IndexOf(name);
  if (column == ColumnSchema::kNone) return Bad("unknown column: " + name);
  return column;
}

// Of a column that has an order.
Result<size_t> ComparableColumn(const ColumnSchema& schema,
                                const std::string& name) {
  const auto column = ColumnNamed(schema, name);
  if (!column.ok()) return column;
  const ColumnType type = schema.columns()[column.value()].type;
  if (type == ColumnType::kJson || type == ColumnType::kSparse) {
    return Bad("column " + name + " cannot be compared: it is " +
               ColumnTypeName(type));
  }
  return column;
}

// The conditions on one column.
Status ParseConditions(const ColumnSchema& schema, size_t index,
                       std::string_view text,
                       std::vector<Refinement::Condition>* out) {
  using Op = Refinement::Op;
  const ColumnInfo& column = schema.columns()[index];
  if (text.empty()) return Bad(column.name + ": expected a condition");
  const auto add = [&](Op op, std::string_view value) -> Status {
    Refinement::Condition condition{index, op};
    if (value != "null") {  // which can be asked of any column
      const auto comparable = ComparableColumn(schema, column.name);
      if (!comparable.ok()) return comparable.status();
    }
    if (op == Op::kIn || op == Op::kNotIn) {
      const auto list = json::ParseArray(value);
      if (!list || list->size() > kMaxListed) {
        return Bad(column.name + ": expected an array of at most 1000 values");
      }
      for (const std::string_view item : *list) {
        if (item == "null") {
          return Bad(column.name + ": null cannot be in a list");
        }
        auto parsed = ParseValue(column, item);
        if (!parsed.ok()) return parsed.status();
        condition.values.push_back(std::move(parsed).value());
      }
    } else if (value == "null") {
      if (op != Op::kEq && op != Op::kNe) {
        return Bad(column.name + ": null is only possible with eq and ne");
      }
      condition.op = op == Op::kEq ? Op::kMissing : Op::kPresent;
    } else {
      if ((op == Op::kPrefix || op == Op::kContains) &&
          column.type != ColumnType::kString &&
          column.type != ColumnType::kText) {
        return Bad(column.name +
                   ": prefix and contains are for string and text columns");
      }
      auto parsed = ParseValue(column, value);
      if (!parsed.ok()) return parsed.status();
      condition.values.push_back(std::move(parsed).value());
    }
    out->push_back(std::move(condition));
    return Status::Ok();
  };
  if (text[0] == '[') return add(Op::kIn, text);
  if (text[0] != '{') return add(Op::kEq, text);
  static constexpr std::pair<const char*, Op> kOps[] = {
      {"eq", Op::kEq},         {"ne", Op::kNe},
      {"lt", Op::kLt},         {"lte", Op::kLe},
      {"gt", Op::kGt},         {"gte", Op::kGe},
      {"in", Op::kIn},         {"not_in", Op::kNotIn},
      {"prefix", Op::kPrefix}, {"contains", Op::kContains}};
  const json::Object body(text);
  if (body.members().empty()) return Bad(column.name + ": empty condition");
  for (const auto& [name, value] : body.members()) {
    const auto known =
        std::find_if(std::begin(kOps), std::end(kOps),
                     [&n = name](const auto& op) { return n == op.first; });
    if (known == std::end(kOps)) {
      return Bad(column.name + ": unknown condition " + name);
    }
    if (auto st = add(known->second, value); !st.ok()) return st;
  }
  return Status::Ok();
}

}  // namespace

Result<std::vector<ColumnInfo>> ParseColumns(const json::Object& columns) {
  std::vector<ColumnInfo> out;
  if (columns.members().size() > kMaxColumns) {
    return Bad("at most " + std::to_string(kMaxColumns) +
               " columns are possible");
  }
  for (const auto& [name, text] : columns.members()) {
    if (auto st = ParseColumn(name, text, &out.emplace_back()); !st.ok()) {
      return st;
    }
  }
  return out;
}

void AppendColumns(const std::vector<ColumnInfo>& columns, std::string* out) {
  *out += '{';
  for (const ColumnInfo& column : columns) {
    if (out->back() != '{') *out += ',';
    *out += '"' + json::Escape(column.name) + "\":{\"type\":\"" +
            ColumnTypeName(column.type) + '"';
    if (column.search) {
      const TextOptions& text = column.text;
      const auto flag = [&](const char* name, bool on) {
        *out += std::string(",\"") + name + "\":" + (on ? "true" : "false");
      };
      const auto number = [&](const char* name, uint32_t value) {
        *out += std::string(",\"") + name + "\":" + std::to_string(value);
      };
      flag("search", true);
      *out += std::string(",\"tokenizer\":\"") +
              NameOf(kTokenizers, static_cast<int>(text.tokenizer)) +
              "\",\"stemmer\":\"" +
              NameOf(kStemmers, static_cast<int>(text.stemmer)) + '"';
      flag("lowercase", text.lowercase);
      flag("fold_accents", text.fold_accents);
      flag("turkish", text.turkish);
      number("min_length", text.min_length);
      number("max_length", text.max_length);
      if (text.tokenizer == TextOptions::Tokenizer::kPrefix) {
        number("min_prefix", text.min_prefix);
        number("max_prefix", text.max_prefix);
      }
      *out += ",\"k1\":";
      json::AppendFloat(out, text.k1);
      *out += ",\"b\":";
      json::AppendFloat(out, text.b);
      *out += ",\"stopwords\":[";
      if (!text.stopwords_name.empty()) {
        *out += "\"_" + json::Escape(text.stopwords_name) + "_\"";
      }
      for (const std::string& word : text.stopwords) {
        if (out->back() != '[') *out += ',';
        *out += '"' + json::Escape(word) + '"';
      }
      *out += ']';
    }
    *out += '}';
  }
  *out += '}';
}

Result<std::string> ParseFields(const json::Object& values,
                                const ColumnSchema& schema) {
  std::vector<std::pair<size_t, std::string>> parsed;
  for (const auto& [name, text] : values.members()) {
    const auto column = ColumnNamed(schema, name);
    if (!column.ok()) return column.status();
    if (text == "null") continue;
    auto value = ParseValue(schema.columns()[column.value()], text);
    if (!value.ok()) return value.status();
    parsed.emplace_back(column.value(), std::move(value).value());
  }
  // Row::fields has the columns in ascending order.
  std::sort(parsed.begin(), parsed.end());
  std::string fields;
  for (size_t i = 0; i < parsed.size(); ++i) {
    if (i > 0 && parsed[i].first == parsed[i - 1].first) {
      return Bad(schema.columns()[parsed[i].first].name + " given twice");
    }
    AppendField(parsed[i].first, parsed[i].second, &fields);
  }
  if (auto st = schema.Check(fields); !st.ok()) return st;
  return fields;
}

void AppendValue(ColumnType type, std::string_view value, std::string* out) {
  switch (type) {
    case ColumnType::kInt:
      *out += std::to_string(IntOf(value));
      return;
    case ColumnType::kFloat:
      AppendDouble(FloatOf(value), out);
      return;
    case ColumnType::kJson:
      *out += value;
      return;
    case ColumnType::kSparse: {
      const auto sparse = SparseOf(value);
      *out += "{\"indices\":[";
      if (sparse.ok()) {
        for (const uint32_t index : sparse.value().indices) {
          if (out->back() != '[') *out += ',';
          *out += std::to_string(index);
        }
      }
      *out += "],\"values\":[";
      if (sparse.ok()) {
        for (const float weight : sparse.value().values) {
          if (out->back() != '[') *out += ',';
          json::AppendFloat(out, weight);
        }
      }
      *out += "]}";
      return;
    }
    case ColumnType::kBigNumber:
    case ColumnType::kString:
    case ColumnType::kText:
      *out += '"' + json::Escape(std::string(value)) + '"';
      return;
  }
}

void AppendFields(std::string_view fields, const ColumnSchema& schema,
                  std::string* out) {
  *out += '{';
  FieldReader reader(fields);
  size_t column;
  std::string_view value;
  while (reader.Next(&column, &value)) {
    if (column >= schema.columns().size()) continue;
    if (out->back() != '{') *out += ',';
    const ColumnInfo& info = schema.columns()[column];
    *out += '"' + json::Escape(info.name) + "\":";
    AppendValue(info.type, value, out);
  }
  *out += '}';
}

Status ParseMatch(std::string_view match, std::vector<MatchQuery>* out) {
  std::vector<std::string_view> items;
  if (match.empty()) {
    return Bad("match must be an object, or an array of 1 to 16 of them");
  }
  if (match[0] == '{') {
    items.push_back(match);
  } else {
    const auto list = json::ParseArray(match);
    if (!list || list->empty() || list->size() > kMaxMatches) {
      return Bad("match must be an object, or an array of 1 to 16 of them");
    }
    items = *list;
  }
  for (const std::string_view item : items) {
    if (item[0] != '{') return Bad("match must be an object");
    const json::Object body(item);
    MatchQuery& query = out->emplace_back();
    const auto column = body.GetString("column");
    if (!column) return Bad("match needs a column");
    query.column = *column;
    const std::string where = "match of " + query.column + ": ";
    if (body.Has("text") == body.Has("sparse")) {
      return Bad(where + "give either text or sparse");
    }
    if (body.Has("text")) {
      auto text = body.GetString("text");
      if (!text) return Bad(where + "text must be a string");
      if (text->size() > kMaxQueryBytes) return Bad(where + "text too long");
      query.text = std::move(*text);
    } else {
      SparseVector sparse;
      if (auto st = ParseSparse(body.Raw("sparse"), where, &sparse); !st.ok()) {
        return st;
      }
      if (sparse.indices.size() > kMaxQuerySparse) {
        return Bad(where + "at most 4096 indices are possible");
      }
      query.indices = std::move(sparse.indices);
      query.values = std::move(sparse.values);
    }
    if (body.Has("weight")) {
      const auto weight = body.GetNumber("weight");
      if (!weight || *weight < 0 || *weight > 1e6) {
        return Bad(where + "weight must be a number from 0 to 1000000");
      }
      query.weight = static_cast<float>(*weight);
    }
    if (body.Has("all")) {
      const auto all = ParseBool(body.Raw("all"));
      if (!all) return Bad(where + "all must be true or false");
      query.all = *all;
    }
  }
  return Status::Ok();
}

Status ParseRefinement(const json::Object& refine, const ColumnSchema& schema,
                       Refinement* out) {
  std::set<std::string_view> seen;
  for (const auto& [key, value] : refine.members()) {
    // The limits below are for each key.
    if (!seen.insert(key).second) return Bad("refine: " + key + " given twice");
    if (value == "null") continue;
    const auto whole = [&, &k = key](uint32_t max, uint32_t* number) {
      const auto got = refine.GetInt(k);
      if (!got || *got < 1 || *got > max) {
        return Bad(k + " must be between 1 and " + std::to_string(max));
      }
      *number = static_cast<uint32_t>(*got);
      return Status::Ok();
    };
    if (key == "candidates") {
      if (auto st = whole(kMaxCandidates, &out->candidates); !st.ok())
        return st;
    } else if (key == "group_size") {
      if (auto st = whole(kMaxGroupSize, &out->group_size); !st.ok()) return st;
    } else if (key == "where") {
      std::vector<std::string_view> any{value};
      if (!value.empty() && value[0] == '[') {
        any = json::ParseArray(value).value_or(any);
      }
      if (any.empty()) return Bad("where must not be an empty array");
      size_t conditions = 0;
      for (const std::string_view all : any) {
        const json::Object body(all);
        if (body.members().empty()) {
          return Bad(
              "where must be an object with conditions for columns, or "
              "an array of them");
        }
        auto& list = out->where.emplace_back();
        for (const auto& [name, condition] : body.members()) {
          const auto column = ColumnNamed(schema, name);
          if (!column.ok()) return column.status();
          if (auto st =
                  ParseConditions(schema, column.value(), condition, &list);
              !st.ok()) {
            return st;
          }
        }
        conditions += list.size();
      }
      if (conditions > kMaxConditions) return Bad("too many conditions");
    } else if (key == "sort") {
      std::vector<std::string_view> keys{value};
      if (!value.empty() && value[0] == '[') {
        keys = json::ParseArray(value).value_or(keys);
      }
      if (keys.empty() || keys.size() > kMaxSortKeys) {
        return Bad("sort must have 1 to 8 columns");
      }
      for (const std::string_view item : keys) {
        // "price", "-price", or "score"; a column of that name is "+score".
        const auto name = ParseString(item);
        if (!name || name->empty()) {
          return Bad(
              "sort must name columns: \"price\", or \"-price\" to begin "
              "with the largest");
        }
        Refinement::SortKey sort;
        sort.descending = name->front() == '-';
        const bool sign = sort.descending || name->front() == '+';
        const std::string column = name->substr(sign ? 1 : 0);
        if (column == "score" &&
            schema.IndexOf("score") == ColumnSchema::kNone) {
          sort.descending = !sign || sort.descending;  // the best first
        } else {
          const auto found = ComparableColumn(schema, column);
          if (!found.ok()) return found.status();
          sort.column = found.value();
        }
        out->sort.push_back(sort);
      }
    } else if (key == "group_by") {
      const auto name = refine.GetString(key);
      if (!name) return Bad("group_by must be the name of a column");
      const auto column = ComparableColumn(schema, *name);
      if (!column.ok()) return column.status();
      out->group_by = column.value();
    } else if (key == "aggregate") {
      const auto body = refine.GetObject(key);
      if (!body || body->members().empty() ||
          body->members().size() > kMaxAggregates) {
        return Bad(
            "aggregate must be an object with 1 to 16 members, such as "
            "{\"cheapest\": {\"min\": \"price\"}}");
      }
      for (const auto& [name, text] : body->members()) {
        using Function = Refinement::Function;
        Refinement::Aggregate aggregate;
        aggregate.name = name;
        aggregate.column = Refinement::kNoColumn;
        if (text != "\"count\"") {
          static constexpr std::pair<const char*, Function> kFunctions[] = {
              {"count", Function::kCount},
              {"sum", Function::kSum},
              {"avg", Function::kAvg},
              {"min", Function::kMin},
              {"max", Function::kMax}};
          const json::Object what(text);
          const auto known = std::find_if(
              std::begin(kFunctions), std::end(kFunctions), [&](const auto& f) {
                return what.members().size() == 1 &&
                       what.members()[0].first == f.first;
              });
          const auto column_name = known == std::end(kFunctions)
                                       ? std::nullopt
                                       : what.GetString(known->first);
          if (!column_name) {
            return Bad(
                "aggregate " + name +
                ": expected \"count\", or count, sum, avg, min or max of "
                "a column");
          }
          aggregate.function = known->second;
          const auto column = ComparableColumn(schema, *column_name);
          if (!column.ok()) return column.status();
          aggregate.column = column.value();
          const ColumnType type = schema.columns()[column.value()].type;
          if ((aggregate.function == Function::kSum ||
               aggregate.function == Function::kAvg) &&
              (type == ColumnType::kString || type == ColumnType::kText)) {
            return Bad("aggregate " + name + ": " + *column_name +
                       " has no numbers");
          }
        }
        out->aggregates.push_back(std::move(aggregate));
      }
    } else {
      return Bad("refine: unknown setting " + key);
    }
  }
  if (out->group_size > 1 && !out->group_by) {
    return Bad("group_size goes with group_by");
  }
  return Status::Ok();
}

}  // namespace aster
