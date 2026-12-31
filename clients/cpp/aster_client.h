#pragma once

// C++20 client for the Aster vector database, over the HTTP JSON API of
// `aster serve`. This header is all of it: no library to build or link. POSIX
// systems only.
//
//   using namespace aster::client;
//
//   Client aster = Client::Builder().Url("http://127.0.0.1:8080").Build();
//   Collection products =
//   aster.NewCollection("products").Dimension(3).Create();
//
//   products.Upsert(Document::Builder("sku-1").Vector({0.1f, 0.2f,
//   0.3f}).Tag("sale").Build()); for (const Hit& hit : products.Query({0.1f,
//   0.2f, 0.3f}).TopK(5).Tag("sale").Run())
//     std::cout << hit.id << ' ' << hit.score << '\n';
//
// Every operation has an Async twin that returns a std::future:
//
//   std::future<std::vector<Hit>> hits = products.Query(vector).RunAsync();
//
// https:// URLs need TLS, which C++ does not have. Define ASTER_CLIENT_TLS
// before including this header and link OpenSSL (-lssl -lcrypto).
//
// Not to be confused with aster::Db (aster/db/db.h), the engine itself.

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <clocale>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#if defined(ASTER_CLIENT_TLS)
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <csignal>
#endif

namespace aster::client {

// Thrown by every call that fails. status() is the HTTP status, or 0 when no
// answer arrived or the request could not be sent.
class Error : public std::runtime_error {
 public:
  Error(int status, const std::string& message)
      : std::runtime_error(message), status_(status) {}
  int status() const { return status_; }

 private:
  int status_;
};

struct ClientOptions {
  std::string host = "127.0.0.1";
  uint16_t port = 8080;
  std::string api_key;
  // Longest wait for one send or receive to make progress.
  uint32_t timeout_ms = 30'000;
  bool tls = false;
  std::string name = {};  // who is asking, see Client::Queries
};

class DocumentBuilder;

using NamedVectors = std::map<std::string, std::vector<float>>;

// Weights by index; all others are 0.
using SparseVector = std::map<uint32_t, float>;
// A value of a json column, as JSON text.
struct RawJson {
  std::string text;
  bool operator==(const RawJson&) const = default;
};

// A value in a column of a document, or what an aggregate has found.
class Value {
 public:
  Value(std::nullptr_t = nullptr) {}
  Value(bool v) : v_(v) {}
  template <std::integral T>
    requires(!std::same_as<T, bool>)
  Value(T v) : v_(static_cast<int64_t>(v)) {}
  Value(double v) : v_(v) {}
  Value(float v) : v_(static_cast<double>(v)) {}
  Value(std::string v) : v_(std::move(v)) {}  // bignumbers too
  Value(const char* v) : v_(std::string(v)) {}
  Value(SparseVector v) : v_(std::move(v)) {}
  Value(RawJson v) : v_(std::move(v)) {}

  bool IsNull() const { return std::holds_alternative<std::monostate>(v_); }
  // These throw std::bad_variant_access if the value is something else.
  int64_t Int() const { return std::get<int64_t>(v_); }
  double Float() const {  // of any number: 20.0 arrives as 20
    if (const int64_t* i = std::get_if<int64_t>(&v_))
      return static_cast<double>(*i);
    return std::get<double>(v_);
  }
  const std::string& Text() const { return std::get<std::string>(v_); }
  const SparseVector& Sparse() const { return std::get<SparseVector>(v_); }
  const std::string& Json() const { return std::get<RawJson>(v_).text; }

  bool operator==(const Value&) const = default;
  const auto& variant() const { return v_; }  // for std::visit

 private:
  std::variant<std::monostate, bool, int64_t, double, std::string, SparseVector,
               RawJson>
      v_;
};

using Values = std::map<std::string, Value>;

// A stored vector, or several named ones in `vectors`.
struct Document {
  std::string id;
  std::vector<float> vector;  // empty if the document has named vectors
  std::vector<std::string> tags;
  int64_t timestamp = 0;  // microseconds, newest wins; 0 = now
  std::string metadata;
  NamedVectors vectors = {};
  Values columns = {};
  // Vanishes after this time. Not given: what the collection says. 0: never.
  std::optional<std::chrono::seconds> ttl = {};
  // Of a document from the server: when it vanishes, in microseconds; 0 =
  // never.
  int64_t expires_at = 0;

  static DocumentBuilder Builder(std::string id);
};

class DocumentBuilder {
 public:
  explicit DocumentBuilder(std::string id) { doc_.id = std::move(id); }
  DocumentBuilder& Vector(std::vector<float> values) {
    doc_.vector = std::move(values);
    return *this;
  }
  // Adds a named vector, for a collection that has them.
  DocumentBuilder& Vector(std::string name, std::vector<float> values) {
    doc_.vectors.insert_or_assign(std::move(name), std::move(values));
    return *this;
  }
  // Adds a tag.
  DocumentBuilder& Tag(std::string tag) {
    doc_.tags.push_back(std::move(tag));
    return *this;
  }
  // Sets the value of a column.
  DocumentBuilder& Column(std::string name, Value value) {
    doc_.columns.insert_or_assign(std::move(name), std::move(value));
    return *this;
  }
  // The document vanishes after this time; 0: never.
  DocumentBuilder& Ttl(std::chrono::seconds ttl) {
    doc_.ttl = ttl;
    return *this;
  }
  // Free text stored with the vector.
  DocumentBuilder& Metadata(std::string text) {
    doc_.metadata = std::move(text);
    return *this;
  }
  DocumentBuilder& Timestamp(int64_t microseconds) {
    doc_.timestamp = microseconds;
    return *this;
  }
  Document Build() const { return doc_; }

 private:
  Document doc_;
};

inline DocumentBuilder Document::Builder(std::string id) {
  return DocumentBuilder(std::move(id));
}

struct SearchOptions {
  uint32_t top_k = 10;
  uint32_t ef_search = 0;  // 0 = collection default
  std::vector<std::string> tags;
  uint32_t offset = 0;                   // how many of the best to leave out
  std::optional<double> min_score = {};  // leaves out hits that score lower
  uint32_t probes = 0;     // of an "ivf" index; 0 = collection default
  bool fast_tags = false;  // see Query::FastTags
};

struct Hit {
  std::string id;
  double score = 0.0;  // higher is better for every metric
  // The score in each searched named vector that the document has.
  std::map<std::string, double> scores = {};
  Values columns = {};  // those that Query::Select asked for
};

// Hits with the same value in the column of Query::GroupBy.
struct Group {
  Value value;  // of that column
  std::vector<Hit> hits;
  int64_t count = 0;  // of all candidates in it, not only these hits
  Values aggregates;  // by the names given in Query::Aggregate
};

// A search that the server is working on.
struct RunningQuery {
  std::string id;
  std::string client;  // ClientBuilder::Name of who asked
  std::string collection;
  std::string operation;
  std::chrono::milliseconds running{0};
  std::string node;  // in a cluster
};

struct MatchOptions {
  double weight = 1;  // beside vectors and other columns
  bool all = false;   // only documents with every word
};

// For `auto& [id, score] = hit`, which leaves out `scores`.
template <size_t I, typename H>
  requires std::same_as<std::remove_cvref_t<H>, Hit>
auto&& get(H&& hit) {
  if constexpr (I == 0) {
    return std::forward<H>(hit).id;
  } else {
    return std::forward<H>(hit).score;
  }
}

// A named vector of a collection. When creating one, empty and 0 stand for the
// default. In CollectionInfo, 0 is a setting that its index does not have, or
// that is left to the server.
struct VectorSettings {
  uint32_t dimension = 0;
  std::string metric = {};
  std::string index = {};
  std::string encoding = {};
  uint32_t hnsw_m = 0;
  uint32_t hnsw_ef_construction = 0;
  uint32_t hnsw_ef_search = 0;
  uint32_t ivf_lists = 0;
  uint32_t ivf_probes = 0;

  bool operator==(const VectorSettings&) const = default;
};

// A column of a collection: "int", "float", "bignumber", "string", "text",
// "json" or "sparse". The rest is for strings and texts that are searched;
// empty means the default of the server.
struct ColumnSettings {
  std::string type;
  bool search = false;
  std::optional<std::string> tokenizer = {};  // "word", "whitespace", "prefix"
  std::optional<std::string> stemmer = {};    // "none", "english"
  std::vector<std::string> stopwords = {};  // "_english_" is the built-in list
  std::optional<bool> lowercase = {};
  std::optional<bool> fold_accents = {};
  std::optional<bool> turkish = {};
  std::optional<uint32_t> min_length = {};
  std::optional<uint32_t> max_length = {};
  std::optional<uint32_t> min_prefix = {};
  std::optional<uint32_t> max_prefix = {};
  std::optional<double> k1 = {};
  std::optional<double> b = {};

  bool operator==(const ColumnSettings&) const = default;
};

// The configuration of a collection. A limit of 0 means unlimited. Aster Cloud
// and servers before 1.6.0 do not report the settings, which are then 0.
struct CollectionInfo {
  std::string name;
  uint32_t dimension = 0;  // the sum of all named vectors
  std::string metric;      // empty with named vectors, like index and encoding
  uint32_t hnsw_m = 0;
  uint32_t hnsw_ef_construction = 0;
  uint32_t hnsw_ef_search = 0;  // of searches that give none
  int64_t max_vectors = 0;
  int64_t memory_budget_bytes = 0;  // for writes that are not on disk yet
  int64_t max_qps = 0;              // searches per second
  int64_t storage_quota_bytes = 0;  // count x dimension x 4 bytes
  // Servers before 1.7.0 have only these two, and do not report them.
  std::string index = "hnsw";
  std::string encoding = "float32";
  uint32_t ivf_lists = 0;  // 0 = left to the server
  uint32_t ivf_probes =
      0;  // of searches that give none; 0 = left to the server
  std::map<std::string, VectorSettings> vectors = {};
  std::map<std::string, ColumnSettings> columns = {};
  int64_t ttl_seconds = 0;  // of documents that do not say; 0 = they stay
  uint32_t virtual_nodes = 1;
  // The rest is reported by clusters only.
  uint32_t replication_factor = 0;     // how many nodes have a copy
  std::string write_consistency = {};  // "one", "quorum" or "all"
  std::string read_consistency = {};
  std::vector<std::string> replicas = {};  // the nodes that have a copy
  bool moving = false;  // copies are being moved to other nodes
  std::optional<uint32_t> resizing_to =
      {};  // target part count during a resize
  std::map<std::string, uint32_t> datacenters = {};

  bool operator==(const CollectionInfo&) const = default;
};

// A node of a cluster, as the node that was asked sees it.
struct ClusterNode {
  std::string id;
  std::string address;
  bool up = false;
  bool ready = false;  // takes requests
  std::string error;   // what is wrong, or empty
  std::string datacenter = {};
  std::string rack = {};
  std::string state = {};
  bool voter = false;
};

// The state of a cluster. A single server is not `enabled` and has no nodes.
struct ClusterState {
  bool enabled = false;
  std::string node_id;  // the node that answered
  std::vector<ClusterNode> nodes;
  uint64_t epoch = 0;
  bool settled = false;
};

// Live numbers of a collection. Aster Cloud reports only the first two.
struct CollectionStats {
  int64_t vectors = 0;  // with deleted and replaced documents until compacted
  int64_t segments = 0;
  int64_t buffered_documents = 0;  // not in a segment yet
  int64_t write_memory_bytes = 0;
  int64_t compaction_backlog = 0;  // segments above the number aimed for
  bool merge_pending = false;      // segments will be merged once writes pause
};

// Totals of a server. The operations are counted since it started.
struct ServerUsage {
  int64_t collections = 0;
  int64_t vectors = 0;
  int64_t upserts = 0;
  int64_t deletes = 0;
  int64_t searches = 0;
  int64_t gets = 0;
};

namespace detail {

// ---- JSON -----------------------------------------------------------------

inline void AppendString(std::string& out, std::string_view s) {
  out += '"';
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
      out += buf;
    } else {
      out += c;
    }
  }
  out += '"';
}

inline void AppendNumber(std::string& out, double value, int digits,
                         const char* what) {
  if (!std::isfinite(value))
    throw Error(0, std::string(what) + " contains NaN or infinity");
  char buf[32];
  int n = std::snprintf(buf, sizeof(buf), "%.*g", digits, value);
  // Some locales write a decimal comma.
  std::replace(buf, buf + n, ',', '.');
  out.append(buf, static_cast<size_t>(n));
}

inline void AppendVector(std::string& out, std::span<const float> vector) {
  out += '[';
  for (const float v : vector) {
    if (out.back() != '[') out += ',';
    AppendNumber(out, static_cast<double>(v), 9,
                 "vector");  // nine digits identify every float
  }
  out += ']';
}

// An object; `append` writes a value.
template <typename T, typename F>
void AppendMembers(std::string& out, const std::map<std::string, T>& members,
                   F append) {
  out += '{';
  for (const auto& [name, value] : members) {
    if (out.back() != '{') out += ',';
    AppendString(out, name);
    out += ':';
    append(out, value);
  }
  out += '}';
}

inline void AppendVectors(std::string& out, const NamedVectors& vectors) {
  AppendMembers(out, vectors,
                [](std::string& o, const auto& v) { AppendVector(o, v); });
}

inline void AppendSettings(std::string& out, const VectorSettings& settings) {
  out += "{\"dimension\":" + std::to_string(settings.dimension);
  for (const auto& [key, name] : {std::pair("metric", &settings.metric),
                                  {"index", &settings.index},
                                  {"encoding", &settings.encoding}}) {
    if (name->empty()) continue;
    out += std::string(",\"") + key + "\":";
    AppendString(out, *name);
  }
  for (const auto& [key, value] :
       {std::pair("hnsw_m", settings.hnsw_m),
        {"hnsw_ef_construction", settings.hnsw_ef_construction},
        {"hnsw_ef_search", settings.hnsw_ef_search},
        {"ivf_lists", settings.ivf_lists},
        {"ivf_probes", settings.ivf_probes}}) {
    if (value != 0)
      out += std::string(",\"") + key + "\":" + std::to_string(value);
  }
  out += '}';
}

inline void AppendTags(std::string& out, const std::vector<std::string>& tags) {
  out += '[';
  for (size_t i = 0; i < tags.size(); ++i) {
    if (i > 0) out += ',';
    AppendString(out, tags[i]);
  }
  out += ']';
}

inline void AppendSparse(std::string& out, const SparseVector& sparse) {
  std::vector<float> values;
  out += "{\"indices\":[";
  for (const auto& [index, value] : sparse) {
    if (!values.empty()) out += ',';
    out += std::to_string(index);
    values.push_back(value);
  }
  out += "],\"values\":";
  AppendVector(out, values);
  out += '}';
}

inline void AppendValue(std::string& out, const Value& value) {
  std::visit(
      [&out](const auto& v) {
        using T = std::remove_cvref_t<decltype(v)>;
        if constexpr (std::same_as<T, std::monostate>) {
          out += "null";
        } else if constexpr (std::same_as<T, bool>) {
          out += v ? "true" : "false";
        } else if constexpr (std::same_as<T, int64_t>) {
          out += std::to_string(v);
        } else if constexpr (std::same_as<T, double>) {
          AppendNumber(out, v, 17, "column");
        } else if constexpr (std::same_as<T, std::string>) {
          AppendString(out, v);
        } else if constexpr (std::same_as<T, SparseVector>) {
          AppendSparse(out, v);
        } else {
          out += v.text;
        }
      },
      value.variant());
}

inline void AppendColumn(std::string& out, const ColumnSettings& c) {
  out += "{\"type\":";
  AppendString(out, c.type);
  const auto key = [&out](const char* name) {
    out += std::string(",\"") + name + "\":";
  };
  if (c.search) key("search"), out += "true";
  for (const auto& [name, text] :
       {std::pair("tokenizer", &c.tokenizer), {"stemmer", &c.stemmer}}) {
    if (*text) key(name), AppendString(out, **text);
  }
  if (!c.stopwords.empty()) key("stopwords"), AppendTags(out, c.stopwords);
  for (const auto& [name, flag] : {std::pair("lowercase", c.lowercase),
                                   {"fold_accents", c.fold_accents},
                                   {"turkish", c.turkish}}) {
    if (flag) key(name), out += *flag ? "true" : "false";
  }
  for (const auto& [name, number] : {std::pair("min_length", c.min_length),
                                     {"max_length", c.max_length},
                                     {"min_prefix", c.min_prefix},
                                     {"max_prefix", c.max_prefix}}) {
    if (number) key(name), out += std::to_string(*number);
  }
  if (c.k1) key("k1"), AppendNumber(out, *c.k1, 9, "k1");
  if (c.b) key("b"), AppendNumber(out, *c.b, 9, "b");
  out += '}';
}

inline void AppendDocument(std::string& out, const Document& d) {
  out += "{\"id\":";
  AppendString(out, d.id);
  // The server refuses a document with both.
  if (!d.vector.empty() || (d.vectors.empty() && d.columns.empty())) {
    out += ",\"vector\":";
    AppendVector(out, d.vector);
  }
  if (!d.vectors.empty()) {
    out += ",\"vectors\":";
    AppendVectors(out, d.vectors);
  }
  if (!d.columns.empty()) {
    out += ",\"columns\":";
    AppendMembers(out, d.columns, AppendValue);
  }
  if (d.ttl) out += ",\"ttl_seconds\":" + std::to_string(d.ttl->count());
  out += ",\"tags\":";
  AppendTags(out, d.tags);
  if (d.timestamp != 0) out += ",\"timestamp\":" + std::to_string(d.timestamp);
  out += ",\"metadata\":";
  AppendString(out, d.metadata);
  out += '}';
}

// A parsed value. Numbers keep their text, so that 64-bit integers stay exact.
struct Json {
  enum class Kind { kNull, kBool, kNumber, kString, kArray, kObject };
  Kind kind = Kind::kNull;
  std::string text;  // a string; a number or bool as it was written
  std::vector<std::string> keys;  // of an object, one for each item
  std::vector<Json> items;

  const Json* Find(std::string_view key) const {
    for (size_t i = 0; i < keys.size(); ++i) {
      if (keys[i] == key) return &items[i];
    }
    return nullptr;
  }
  // Text of a string member, or empty.
  std::string String(std::string_view key) const {
    const Json* v = Find(key);
    return v != nullptr && v->kind == Kind::kString ? v->text : std::string();
  }
  // Whether a member is true.
  bool True(std::string_view key) const {
    const Json* v = Find(key);
    return v != nullptr && v->kind == Kind::kBool && v->text == "true";
  }
  double Number() const {
    std::string s = text;
    // strtod() expects what the locale would write.
    const char* point = std::localeconv()->decimal_point;
    if (const size_t dot = s.find('.');
        dot != std::string::npos && *point != '.') {
      s.replace(dot, 1, point);
    }
    return std::strtod(s.c_str(), nullptr);
  }
  // An integer member, or 0 if there is none.
  int64_t Integer(std::string_view key) const {
    const Json* v = Find(key);
    return v != nullptr && v->kind == Kind::kNumber ? v->Integer() : 0;
  }
  int64_t Integer() const {
    int64_t v = 0;
    std::from_chars(text.data(), text.data() + text.size(), v);
    return v;
  }
  // The numbers of an array.
  std::vector<float> Floats() const {
    std::vector<float> out;
    out.reserve(items.size());
    for (const Json& x : items) out.push_back(static_cast<float>(x.Number()));
    return out;
  }
  // The members of an object member, or nothing if there is none.
  template <typename F>
  auto Map(std::string_view key, F read) const {
    std::map<std::string, std::invoke_result_t<F, const Json&>> out;
    if (const Json* v = Find(key); v != nullptr) {
      for (size_t i = 0; i < v->keys.size(); ++i)
        out.emplace(v->keys[i], read(v->items[i]));
    }
    return out;
  }
};

inline void AppendJson(std::string& out, const Json& json) {
  switch (json.kind) {
    case Json::Kind::kNull:
      out += "null";
      break;
    case Json::Kind::kBool:
    case Json::Kind::kNumber:
      out += json.text;
      break;
    case Json::Kind::kString:
      AppendString(out, json.text);
      break;
    case Json::Kind::kArray:
    case Json::Kind::kObject: {
      const bool object = json.kind == Json::Kind::kObject;
      out += object ? '{' : '[';
      for (size_t i = 0; i < json.items.size(); ++i) {
        if (i > 0) out += ',';
        if (object) AppendString(out, json.keys[i]), out += ':';
        AppendJson(out, json.items[i]);
      }
      out += object ? '}' : ']';
    }
  }
}

inline Value ReadValue(const Json& json) {
  switch (json.kind) {
    case Json::Kind::kNull:
      return nullptr;
    case Json::Kind::kBool:
      return json.text == "true";
    case Json::Kind::kString:
      return json.text;
    case Json::Kind::kNumber: {
      int64_t v = 0;
      const char* const last = json.text.data() + json.text.size();
      const auto [end, error] = std::from_chars(json.text.data(), last, v);
      return error == std::errc() && end == last ? Value(v)
                                                 : Value(json.Number());
    }
    default:
      break;
  }
  // Json that looks the same as a sparse vector is taken for one.
  const Json* indices = json.Find("indices");
  const Json* values = json.Find("values");
  if (indices != nullptr && values != nullptr && json.keys.size() == 2 &&
      indices->items.size() == values->items.size()) {
    SparseVector sparse;
    const std::vector<float> weights = values->Floats();
    for (size_t i = 0; i < weights.size(); ++i) {
      sparse.emplace(static_cast<uint32_t>(indices->items[i].Integer()),
                     weights[i]);
    }
    return sparse;
  }
  RawJson raw;
  AppendJson(raw.text, json);
  return raw;
}

inline ColumnSettings ReadColumn(const Json& json) {
  ColumnSettings c{.type = json.String("type"), .search = json.True("search")};
  const auto number = [&json](const char* key, auto& out) {
    if (const Json* v = json.Find(key)) {
      out = static_cast<std::remove_cvref_t<decltype(*out)>>(v->Number());
    }
  };
  for (const auto& [key, out] :
       {std::pair("tokenizer", &c.tokenizer), {"stemmer", &c.stemmer}}) {
    if (json.Find(key) != nullptr) *out = json.String(key);
  }
  if (const Json* words = json.Find("stopwords")) {
    for (const Json& word : words->items) c.stopwords.push_back(word.text);
  }
  for (const auto& [key, out] : {std::pair("lowercase", &c.lowercase),
                                 {"fold_accents", &c.fold_accents},
                                 {"turkish", &c.turkish}}) {
    if (json.Find(key) != nullptr) *out = json.True(key);
  }
  number("min_length", c.min_length);
  number("max_length", c.max_length);
  number("min_prefix", c.min_prefix);
  number("max_prefix", c.max_prefix);
  number("k1", c.k1);
  number("b", c.b);
  return c;
}

// Reads one JSON value; nullopt if there is anything else. Accepts a little
// more than the standard allows, since it only reads answers of the server.
class JsonParser {
 public:
  static std::optional<Json> Parse(std::string_view text) {
    JsonParser p{text};
    Json value;
    if (!p.Value(value, 0)) return std::nullopt;
    p.Space();
    if (!p.rest_.empty()) return std::nullopt;
    return value;
  }

 private:
  explicit JsonParser(std::string_view text) : rest_(text) {}

  void Space() {
    rest_.remove_prefix(
        std::min(rest_.find_first_not_of(" \t\r\n"), rest_.size()));
  }
  bool Eat(std::string_view token) {
    Space();
    if (!rest_.starts_with(token)) return false;
    rest_.remove_prefix(token.size());
    return true;
  }
  bool Value(Json& out, int depth) {
    // The parser is recursive; this bounds the stack.
    if (depth > 64) return false;
    Space();
    if (rest_.empty()) return false;
    if (Eat("{")) {
      out.kind = Json::Kind::kObject;
      while (!Eat("}")) {
        if (!out.items.empty() && !Eat(",")) return false;
        Space();
        if (!String(out.keys.emplace_back()) || !Eat(":")) return false;
        if (!Value(out.items.emplace_back(), depth + 1)) return false;
      }
      return true;
    }
    if (Eat("[")) {
      out.kind = Json::Kind::kArray;
      while (!Eat("]")) {
        if (!out.items.empty() && !Eat(",")) return false;
        if (!Value(out.items.emplace_back(), depth + 1)) return false;
      }
      return true;
    }
    if (rest_[0] == '"') {
      out.kind = Json::Kind::kString;
      return String(out.text);
    }
    for (const std::string_view word : {"true", "false"}) {
      if (Eat(word)) {
        out.kind = Json::Kind::kBool;
        out.text = word;
        return true;
      }
    }
    if (Eat("null")) return true;
    const size_t n =
        std::min(rest_.find_first_not_of("0123456789+-.eE"), rest_.size());
    out.kind = Json::Kind::kNumber;
    out.text = rest_.substr(0, n);
    rest_.remove_prefix(n);
    return n > 0;
  }
  bool Hex(uint32_t& out) {
    if (rest_.size() < 4) return false;
    const auto [end, error] =
        std::from_chars(rest_.data(), rest_.data() + 4, out, 16);
    const bool ok = error == std::errc() && end == rest_.data() + 4;
    rest_.remove_prefix(4);
    return ok;
  }
  static void AppendUtf8(std::string& out, uint32_t c) {
    if (c < 0x80) {
      out += static_cast<char>(c);
      return;
    }
    const int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    static constexpr unsigned char kLead[] = {0, 0xC0, 0xE0, 0xF0};
    out += static_cast<char>(kLead[more] | (c >> (6 * more)));
    for (int i = more - 1; i >= 0; --i) {
      out += static_cast<char>(0x80 | ((c >> (6 * i)) & 0x3F));
    }
  }
  bool String(std::string& out) {
    if (rest_.empty() || rest_[0] != '"') return false;
    rest_.remove_prefix(1);
    for (;;) {
      const size_t plain = rest_.find_first_of("\"\\");
      if (plain == std::string_view::npos) return false;
      out += rest_.substr(0, plain);
      const bool end = rest_[plain] == '"';
      rest_.remove_prefix(plain + 1);
      if (end) return true;
      if (rest_.empty()) return false;
      const char escape = rest_[0];
      rest_.remove_prefix(1);
      static constexpr std::string_view kFrom = "ntrbf\"\\/",
                                        kTo = "\n\t\r\b\f\"\\/";
      if (const size_t i = kFrom.find(escape); i != std::string_view::npos) {
        out += kTo[i];
        continue;
      }
      uint32_t c = 0;
      if (escape != 'u' || !Hex(c)) return false;
      // Characters above U+FFFF come as two halves, high and low.
      if (c >= 0xD800 && c < 0xE000) {
        uint32_t low = 0;
        if (c >= 0xDC00 || !rest_.starts_with("\\u")) return false;
        rest_.remove_prefix(2);
        if (!Hex(low) || low < 0xDC00 || low >= 0xE000) return false;
        c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
      }
      AppendUtf8(out, c);
    }
  }

  std::string_view rest_;
};

// ---- HTTP -----------------------------------------------------------------

inline bool IsAlnum(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
         (c >= 'A' && c <= 'Z');
}

inline std::string Lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

inline std::string EscapePath(std::string_view segment) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const char c : segment) {
    if (IsAlnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
      out += c;
    } else {
      out += '%';
      out += kHex[static_cast<unsigned char>(c) >> 4];
      out += kHex[static_cast<unsigned char>(c) & 15];
    }
  }
  return out;
}

struct Answer {
  int status = 0;
  std::string body;
  bool keep = false;
};

// The server went away, as opposed to answering nonsense or too late.
struct Disconnected {};

// One keep-alive connection.
class Connection {
 public:
  explicit Connection(const ClientOptions& options) {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (::getaddrinfo(options.host.c_str(),
                      std::to_string(options.port).c_str(), &hints,
                      &found) != 0) {
      throw Error(0, "cannot resolve " + options.host);
    }
    for (const addrinfo* a = found; a != nullptr && fd_ < 0; a = a->ai_next) {
      fd_ = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd_ < 0) continue;
      timeval timeout{};
      timeout.tv_sec = options.timeout_ms / 1000;
      timeout.tv_usec = static_cast<int>(options.timeout_ms % 1000) * 1000;
      const int yes = 1;
      ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#if defined(SO_NOSIGPIPE)
      ::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
      if (::connect(fd_, a->ai_addr, a->ai_addrlen) != 0) {
        ::close(fd_);
        fd_ = -1;
      }
    }
    ::freeaddrinfo(found);
    if (fd_ < 0) {
      throw Error(0, "cannot connect to " + options.host + ':' +
                         std::to_string(options.port));
    }
#if defined(ASTER_CLIENT_TLS)
    if (options.tls) {
      try {
        StartTls(options.host);
      } catch (...) {
        CloseAll();
        throw;
      }
    }
#endif
  }
  ~Connection() { CloseAll(); }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // Throws Disconnected if the connection is of no use any more.
  Answer Exchange(std::string_view request) {
    while (!request.empty()) request.remove_prefix(Send(request));
    buffer_.clear();
    for (;;) {
      Answer answer = ReadAnswer();
      if (answer.status >= 200) return answer;  // 1xx announces another one
    }
  }

 private:
  void CloseAll() {
#if defined(ASTER_CLIENT_TLS)
    if (ssl_ != nullptr) SSL_free(ssl_);
    ssl_ = nullptr;
#endif
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  // After a failed send or receive, by errno.
  [[noreturn]] static void Fail() {
    if (errno == EAGAIN || errno == EWOULDBLOCK) throw Error(0, "timed out");
    throw Disconnected{};
  }

  size_t Send(std::string_view data) {
#if defined(ASTER_CLIENT_TLS)
    if (ssl_ != nullptr) {
      IgnoreSigpipe quiet;
      const int part = static_cast<int>(std::min<size_t>(data.size(), 1 << 20));
      errno = 0;
      const int sent = SSL_write(ssl_, data.data(), part);
      if (sent <= 0) Fail();
      return static_cast<size_t>(sent);
    }
#endif
#if defined(MSG_NOSIGNAL)
    constexpr int kFlags = MSG_NOSIGNAL;  // no SIGPIPE if the server is gone
#else
    constexpr int kFlags = 0;
#endif
    ssize_t n;
    do {
      n = ::send(fd_, data.data(), data.size(), kFlags);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) Fail();
    return static_cast<size_t>(n);
  }

  // Appends to buffer_; false at the end of the stream.
  bool Receive() {
    char buf[16 * 1024];
#if defined(ASTER_CLIENT_TLS)
    if (ssl_ != nullptr) {
      errno = 0;
      const int got = SSL_read(ssl_, buf, sizeof(buf));
      if (got > 0) {
        buffer_.append(buf, static_cast<size_t>(got));
        return true;
      }
      if (SSL_get_error(ssl_, got) == SSL_ERROR_ZERO_RETURN) return false;
      Fail();
    }
#endif
    ssize_t n;
    do {
      n = ::recv(fd_, buf, sizeof(buf), 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0) Fail();
    buffer_.append(buf, static_cast<size_t>(n));
    return n > 0;
  }

  std::string Line() {
    size_t end;
    while ((end = buffer_.find('\n')) == std::string::npos) {
      if (buffer_.size() > 64 * 1024) throw Error(0, "not an HTTP answer");
      if (!Receive()) throw Disconnected{};
    }
    std::string line = buffer_.substr(0, end);
    buffer_.erase(0, end + 1);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return line;
  }

  void Take(size_t length, std::string& body) {
    while (buffer_.size() < length) {
      if (!Receive()) throw Disconnected{};
    }
    body.append(buffer_, 0, length);
    buffer_.erase(0, length);
  }

  static size_t Size(std::string_view digits, int base) {
    size_t value = 0;
    const auto [end, error] = std::from_chars(
        digits.data(), digits.data() + digits.size(), value, base);
    if (error != std::errc() || end == digits.data())
      throw Error(0, "not an HTTP answer");
    return value;
  }

  Answer ReadAnswer() {
    Answer answer;
    const std::string first = Line();
    if (!first.starts_with("HTTP/1.") || first.size() < 12) {
      throw Error(0, "not an HTTP answer");
    }
    answer.status = std::atoi(first.c_str() + 9);
    if (answer.status < 100) throw Error(0, "not an HTTP answer");
    answer.keep = first[7] == '1';
    std::optional<size_t> length;
    bool chunked = false;
    for (std::string line; !(line = Line()).empty();) {
      const size_t colon = std::min(line.find(':'), line.size());
      const std::string name = Lower(line.substr(0, colon));
      std::string value = Lower(line.substr(std::min(colon + 1, line.size())));
      value.erase(0, std::min(value.find_first_not_of(" \t"), value.size()));
      if (name == "content-length") length = Size(value, 10);
      if (name == "transfer-encoding")
        chunked = value.find("chunked") != std::string::npos;
      if (name == "connection" && value.starts_with("close"))
        answer.keep = false;
    }
    if (answer.status < 200 || answer.status == 204 || answer.status == 304)
      return answer;
    if (chunked) {
      while (const size_t size = Size(Line(), 16)) {
        Take(size, answer.body);
        Line();
      }
      while (!Line().empty()) {
      }  // trailers
    } else if (length) {
      Take(*length, answer.body);
    } else {
      // Without a length, the body ends with the connection.
      while (Receive()) {
      }
      answer.body = std::move(buffer_);
      answer.keep = false;
    }
    return answer;
  }

#if defined(ASTER_CLIENT_TLS)
  // OpenSSL writes to the socket itself, so MSG_NOSIGNAL is out of reach.
  // Blocks SIGPIPE on this thread and takes back one that came meanwhile, but
  // none that was pending before.
  class IgnoreSigpipe {
   public:
    IgnoreSigpipe() {
      sigemptyset(&pipe_);
      sigaddset(&pipe_, SIGPIPE);
      sigset_t pending;
      sigpending(&pending);
      was_pending_ = sigismember(&pending, SIGPIPE) == 1;
      pthread_sigmask(SIG_BLOCK, &pipe_, &before_);
    }
    ~IgnoreSigpipe() {
      const int saved = errno;
      sigset_t pending;
      sigpending(&pending);
      if (!was_pending_ && sigismember(&pending, SIGPIPE) == 1) {
        int signal;
        sigwait(&pipe_, &signal);
      }
      pthread_sigmask(SIG_SETMASK, &before_, nullptr);
      errno = saved;
    }

   private:
    sigset_t pipe_, before_;
    bool was_pending_;
  };

  static SSL_CTX* Context() {
    static SSL_CTX* const context = [] {
      SSL_CTX* c = SSL_CTX_new(TLS_client_method());
      if (c != nullptr) {
        SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
        SSL_CTX_set_default_verify_paths(c);
        SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
      }
      return c;
    }();
    if (context == nullptr) throw Error(0, "cannot start TLS");
    return context;
  }

  void StartTls(const std::string& host) {
    ssl_ = SSL_new(Context());
    if (ssl_ == nullptr) throw Error(0, "cannot start TLS");
    // An address is checked against the certificate's addresses, not its names.
    if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_), host.c_str()) !=
        1) {
      ERR_clear_error();
      if (SSL_set1_host(ssl_, host.c_str()) != 1 ||
          SSL_set_tlsext_host_name(ssl_, host.c_str()) != 1) {
        throw Error(0, "cannot start TLS");
      }
    }
    IgnoreSigpipe quiet;
    if (SSL_set_fd(ssl_, fd_) != 1 || SSL_connect(ssl_) != 1) {
      const long verify = SSL_get_verify_result(ssl_);
      ERR_clear_error();
      throw Error(0, "TLS handshake with " + host + " failed" +
                         (verify == X509_V_OK
                              ? std::string()
                              : std::string(": ") +
                                    X509_verify_cert_error_string(verify)));
    }
  }

  SSL* ssl_ = nullptr;
#endif
  int fd_ = -1;
  std::string buffer_;
};

// Connection pool, shared by a client and its collections.
class Transport {
 public:
  Transport(ClientOptions options, std::string prefix)
      : options_(std::move(options)), prefix_(std::move(prefix)) {
#if !defined(ASTER_CLIENT_TLS)
    if (options_.tls) {
      throw Error(0, "https:// needs ASTER_CLIENT_TLS; see aster_client.h");
    }
#endif
    for (const std::string* s :
         {&options_.host, &options_.api_key, &options_.name, &prefix_}) {
      for (const char c : *s) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
          throw Error(0, "control character in the URL, API key or name");
        }
      }
    }
    const bool ipv6 = options_.host.find(':') != std::string::npos;
    head_ = " HTTP/1.1\r\nHost: " +
            (ipv6 ? '[' + options_.host + ']' : options_.host) + ':' +
            std::to_string(options_.port) +
            "\r\nContent-Type: application/json\r\n";
    if (!options_.api_key.empty())
      head_ += "X-API-Key: " + options_.api_key + "\r\n";
    if (!options_.name.empty())
      head_ += "X-Aster-Client: " + options_.name + "\r\n";
  }

  // The parsed body; throws Error for any other outcome than 2xx.
  Json Call(const char* method, const std::string& path,
            const std::string& body = {}) {
    return Decode(Ask(method, path, body));
  }

  // The body of a successful answer, which need not be JSON.
  std::string Text(const char* method, const std::string& path) {
    return Raw(Ask(method, path, {}));
  }

 private:
  friend class Fleet;

  static Json Decode(const Answer& answer) {
    std::optional<Json> json = JsonParser::Parse(answer.body);
    if (answer.status >= 200 && answer.status < 300) {
      if (!json) throw Error(0, "unexpected answer");
      return *std::move(json);
    }
    throw Rejected(answer, json);
  }

  static std::string Raw(const Answer& answer) {
    if (answer.status >= 200 && answer.status < 300) return answer.body;
    throw Rejected(answer, JsonParser::Parse(answer.body));
  }

  static Error Rejected(const Answer& answer, const std::optional<Json>& json) {
    const std::string message = json ? json->String("error") : std::string();
    return Error(answer.status, message.empty() ? answer.body : message);
  }

  // Throws Error with status 0 if the server cannot be reached.
  Answer Ask(const char* method, const std::string& path,
             const std::string& body) {
    const std::string request =
        method + (' ' + prefix_) + path + head_ +
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    return Exchange(request);
  }

  // Uses an idle connection if there is one. Ends, since every failed one
  // leaves the pool.
  Answer Exchange(const std::string& request) {
    for (;;) {
      std::unique_ptr<Connection> connection;
      {
        std::lock_guard lock(mu_);
        if (!idle_.empty()) {
          connection = std::move(idle_.back());
          idle_.pop_back();
        }
      }
      const bool reused = connection != nullptr;
      if (!reused) connection = std::make_unique<Connection>(options_);
      try {
        Answer answer = connection->Exchange(request);
        std::lock_guard lock(mu_);
        if (answer.keep && idle_.size() < 64)
          idle_.push_back(std::move(connection));
        return answer;
      } catch (const Disconnected&) {
        // The server had closed an idle connection. Every request can safely
        // be sent twice.
        if (!reused) throw Error(0, "connection lost");
      }
    }
  }

  const ClientOptions options_;
  const std::string prefix_;
  std::string head_;
  std::mutex mu_;
  std::vector<std::unique_ptr<Connection>> idle_;
};

// Several addresses. The first is used, and the rest are tried in order if a
// connection fails. An HTTP error is not retried.
class Fleet {
 public:
  explicit Fleet(std::vector<std::shared_ptr<Transport>> ends)
      : ends_(std::move(ends)) {
    if (ends_.empty()) throw Error(0, "the client needs a URL");
  }

  Json Call(const char* method, const std::string& path,
            const std::string& body = {}) const {
    return Transport::Decode(Reach(method, path, body));
  }

  std::string Text(const char* method, const std::string& path) const {
    return Transport::Raw(Reach(method, path, {}));
  }

 private:
  // An HTTP answer stays with the address that gave it. Only a failed
  // connection tries the next one.
  Answer Reach(const char* method, const std::string& path,
               const std::string& body) const {
    for (size_t i = 0; i < ends_.size(); ++i) {
      try {
        return ends_[i]->Ask(method, path, body);
      } catch (const Error& error) {
        if (error.status() != 0 || i + 1 == ends_.size()) throw;
      }
    }
    throw Error(0, "the client needs a URL");
  }

  std::vector<std::shared_ptr<Transport>> ends_;
};

// The part that a collection and a named vector have in common.
template <typename T>
void ReadSettings(const Json& json, T& out) {
  const auto number = [&](const char* key) {
    return static_cast<uint32_t>(json.Integer(key));
  };
  out.dimension = number("dimension");
  out.metric = json.String("metric");
  out.hnsw_m = number("hnsw_m");
  out.hnsw_ef_construction = number("hnsw_ef_construction");
  out.hnsw_ef_search = number("hnsw_ef_search");
  out.ivf_lists = number("ivf_lists");
  out.ivf_probes = number("ivf_probes");
}

inline CollectionInfo ReadInfo(const Json& json) {
  CollectionInfo info;
  info.name = json.String("name");
  ReadSettings(json, info);
  info.max_vectors = json.Integer("max_vectors");
  info.memory_budget_bytes = json.Integer("memory_budget_bytes");
  info.max_qps = json.Integer("max_qps");
  info.storage_quota_bytes = json.Integer("storage_quota_bytes");
  info.vectors = json.Map("vectors", [](const Json& v) {
    VectorSettings settings;
    ReadSettings(v, settings);
    settings.index = v.String("index");
    settings.encoding = v.String("encoding");
    return settings;
  });
  if (!info.vectors.empty() || json.Find("index") != nullptr) {
    info.index = json.String("index");
    info.encoding = json.String("encoding");
  }
  info.columns = json.Map("columns", ReadColumn);
  info.ttl_seconds = json.Integer("ttl_seconds");
  info.virtual_nodes = static_cast<uint32_t>(
      std::max<int64_t>(json.Integer("virtual_nodes"), 1));
  if (const int64_t target = json.Integer("resizing_to"); target > 0) {
    info.resizing_to = static_cast<uint32_t>(target);
  }
  info.replication_factor =
      static_cast<uint32_t>(json.Integer("replication_factor"));
  info.write_consistency = json.String("write_consistency");
  info.read_consistency = json.String("read_consistency");
  if (const Json* replicas = json.Find("replicas"); replicas != nullptr) {
    for (const Json& replica : replicas->items)
      info.replicas.push_back(replica.text);
  }
  info.moving = json.True("moving");
  info.datacenters = json.Map("datacenters", [](const Json& value) {
    return static_cast<uint32_t>(value.Integer());
  });
  return info;
}

// The settings that can change while a collection is in use, for the builder
// T. Limits default to 0, which means unlimited; requests over a limit fail
// with status 429.
template <typename T>
class SettingsBuilder {
 public:
  // EfSearch of searches that give none. Default 64.
  T& HnswEfSearch(uint32_t ef) { return Set("hnsw_ef_search", ef); }
  // Probes of searches that give none. Default a tenth of the lists, at
  // least 8.
  T& IvfProbes(uint32_t lists) { return Set("ivf_probes", lists); }
  // The number of copies in a cluster.
  T& ReplicationFactor(uint32_t copies) {
    return Set("replication_factor", copies);
  }
  // The number of copies per data center. An empty map clears the policy.
  T& Datacenters(const std::map<std::string, uint32_t>& copies) {
    std::string json;
    AppendMembers(json, copies, [](std::string& out, uint32_t count) {
      out += std::to_string(count);
    });
    return SetJson("datacenters", std::move(json));
  }
  // In a cluster, how many copies a write waits for. Default "quorum".
  T& WriteConsistency(std::string_view level) {
    return Set("write_consistency", level);
  }
  // The same for reads and searches.
  T& ReadConsistency(std::string_view level) {
    return Set("read_consistency", level);
  }
  // Most documents the collection may hold.
  T& MaxVectors(int64_t count) { return Set("max_vectors", count); }
  // Most memory for writes that are not on disk yet.
  T& MemoryBudgetBytes(int64_t bytes) {
    return Set("memory_budget_bytes", bytes);
  }
  // Most searches per second.
  T& MaxQps(int64_t searches) { return Set("max_qps", searches); }
  // Largest size of the vectors: count x dimension x 4 bytes.
  T& StorageQuotaBytes(int64_t bytes) {
    return Set("storage_quota_bytes", bytes);
  }
  // Documents written from now on vanish after this time unless they say
  // otherwise (server 1.9.0 or newer). Default 0: never.
  T& Ttl(std::chrono::seconds ttl) { return Set("ttl_seconds", ttl.count()); }

 protected:
  T& Set(std::string_view name, int64_t value) {
    return SetJson(name, std::to_string(value));
  }
  T& Set(std::string_view name, std::string_view value) {
    std::string json;
    AppendString(json, value);
    return SetJson(name, std::move(json));
  }
  // Without braces: "a":1,"b":2
  std::string Settings() const {
    std::string out;
    for (const auto& [name, value] : settings_) {
      if (!out.empty()) out += ',';
      AppendString(out, name);
      out += ':' + value;
    }
    return out;
  }

 private:
  T& SetJson(std::string_view name, std::string value) {
    std::erase_if(settings_, [&](const auto& s) { return s.first == name; });
    settings_.emplace_back(name, std::move(value));
    return static_cast<T&>(*this);
  }

  std::vector<std::pair<std::string_view, std::string>>
      settings_;  // with the JSON of each
};

template <typename F>
auto Async(F f) {
  return std::async(std::launch::async, std::move(f));
}

}  // namespace detail

class Query;
class Configuration;

// Handle to one collection. Cheap to copy, safe for concurrent use. The Async
// functions copy their arguments. Like every future of std::async, theirs wait
// for the operation when they are destroyed.
class Collection {
 public:
  // The same collection, whose reads, writes and searches wait for "one"
  // replica, a "quorum" or "all", whatever it is set to (server 1.8.0 or
  // newer): products.WithConsistency("all").Get("sku-1").
  Collection WithConsistency(std::string_view level) const {
    Collection copy = *this;
    copy.query_ = "?consistency=" + detail::EscapePath(level);
    return copy;
  }

  void Upsert(const Document& document) const {
    std::string body;
    detail::AppendDocument(body, document);
    transport_->Call("PUT", Doc(document.id), body);
  }
  std::future<void> UpsertAsync(Document document) const {
    return detail::Async(
        [self = *this, d = std::move(document)] { self.Upsert(d); });
  }

  // One request for many documents (server 1.2.0 or newer). Limited to 16 MiB
  // and 10,000 documents with distinct ids.
  void UpsertBatch(std::span<const Document> documents) const {
    std::string body = "{\"docs\":[";
    for (size_t i = 0; i < documents.size(); ++i) {
      if (i > 0) body += ',';
      detail::AppendDocument(body, documents[i]);
    }
    transport_->Call("POST", path_ + "/docs" + query_, body + "]}");
  }
  std::future<void> UpsertBatchAsync(std::vector<Document> documents) const {
    return detail::Async(
        [self = *this, d = std::move(documents)] { self.UpsertBatch(d); });
  }

  std::optional<Document> Get(const std::string& id) const {
    detail::Json json;
    try {
      json = transport_->Call("GET", Doc(id));
    } catch (const Error& e) {
      if (e.status() == 404) return std::nullopt;
      throw;
    }
    Document d;
    d.id = json.String("id");
    d.metadata = json.String("metadata");
    if (const auto* v = json.Find("vector"); v != nullptr)
      d.vector = v->Floats();
    d.vectors =
        json.Map("vectors", [](const detail::Json& v) { return v.Floats(); });
    if (const auto* v = json.Find("tags"); v != nullptr) {
      for (const auto& x : v->items) d.tags.push_back(x.text);
    }
    if (const auto* v = json.Find("timestamp"); v != nullptr)
      d.timestamp = v->Integer();
    d.columns = json.Map("columns", detail::ReadValue);
    d.expires_at = json.Integer("expires_at");
    return d;
  }
  std::future<std::optional<Document>> GetAsync(std::string id) const {
    return detail::Async(
        [self = *this, id = std::move(id)] { return self.Get(id); });
  }

  void Delete(const std::string& id) const {
    transport_->Call("DELETE", Doc(id));
  }
  std::future<void> DeleteAsync(std::string id) const {
    return detail::Async(
        [self = *this, id = std::move(id)] { self.Delete(id); });
  }

  // Starts a search: Query(vector).TopK(5).Run().
  client::Query Query(std::vector<float> vector) const;
  // Starts a search in a named vector (server 1.7.0 or newer). Add others to
  // find what is near in all of them: Query("title", t).Vector("image",
  // i).Run().
  client::Query Query(std::string name, std::vector<float> vector) const;
  // Starts a search for documents near a stored one, which is not among the
  // hits (server 1.7.0 or newer). Fails with status 404 if there is no such
  // document.
  client::Query Like(std::string id) const;

  // Starts a search for the words of a text in a column that is made for it, or
  // for a sparse vector (server 1.9.0 or newer).
  client::Query Match(std::string column, std::string text,
                      MatchOptions options = {}) const;
  client::Query Match(std::string column, const SparseVector& sparse,
                      MatchOptions options = {}) const;

  // Query in one call: the nearest documents, best first.
  std::vector<Hit> Search(std::span<const float> vector,
                          const SearchOptions& options = {}) const {
    std::string body = "{\"vector\":";
    detail::AppendVector(body, vector);
    return Find(std::move(body), options);
  }

  // Seals recent writes and waits for their index.
  void Flush() const { transport_->Call("POST", path_ + "/flush"); }
  std::future<void> FlushAsync() const {
    return detail::Async([self = *this] { self.Flush(); });
  }

  CollectionInfo Info() const {
    return detail::ReadInfo(transport_->Call("GET", path_));
  }
  std::future<CollectionInfo> InfoAsync() const {
    return detail::Async([self = *this] { return self.Info(); });
  }
  // Starts a change of the running collection's settings (server 1.6.0 or
  // newer): Configure().MaxVectors(2'000'000).HnswEfSearch(128).Apply(). Those
  // not given stay as they are.
  Configuration Configure() const;
  CollectionStats Stats() const {
    const detail::Json json = transport_->Call("GET", path_ + "/stats");
    return {.vectors = json.Integer("vectors_estimate"),
            .segments = json.Integer("segment_count"),
            .buffered_documents = json.Integer("memtable_rows"),
            .write_memory_bytes = json.Integer("write_memory_bytes"),
            .compaction_backlog = json.Integer("compaction_backlog"),
            .merge_pending = json.True("idle_merge_pending")};
  }
  std::future<CollectionStats> StatsAsync() const {
    return detail::Async([self = *this] { return self.Stats(); });
  }
  // Merges all segments and reclaims the space of deleted documents. Flush
  // first to include recent ones. Raise the client's timeout for large
  // collections; after a timeout the server still finishes the work.
  void Compact() const { transport_->Call("POST", path_ + "/compact"); }
  std::future<void> CompactAsync() const {
    return detail::Async([self = *this] { self.Compact(); });
  }
  // Deletes the collection and its data.
  void Drop() const { transport_->Call("DELETE", path_); }
  std::future<void> DropAsync() const {
    return detail::Async([self = *this] { self.Drop(); });
  }

 private:
  friend class Client;
  friend class CollectionBuilder;
  friend class Configuration;
  friend class client::Query;
  Collection(std::shared_ptr<detail::Fleet> transport, const std::string& name)
      : transport_(std::move(transport)),
        path_("/v1/collections/" + detail::EscapePath(name)) {}

  std::string Doc(const std::string& id) const {
    return path_ + "/docs/" + detail::EscapePath(id) + query_;
  }

  // `body` has what to search for, and the options are still to come.
  std::vector<Hit> Find(std::string body, const SearchOptions& options) const {
    return Hits(Ask(std::move(body), options));
  }
  detail::Json Ask(std::string body, const SearchOptions& options) const {
    body += ",\"top_k\":" + std::to_string(options.top_k);
    if (options.offset != 0)
      body += ",\"offset\":" + std::to_string(options.offset);
    if (options.ef_search != 0)
      body += ",\"ef_search\":" + std::to_string(options.ef_search);
    if (options.probes != 0)
      body += ",\"probes\":" + std::to_string(options.probes);
    if (options.min_score) {
      body += ",\"min_score\":";
      detail::AppendNumber(body, *options.min_score, 17, "min_score");
    }
    if (!options.tags.empty()) {
      body += ",\"tags\":";
      detail::AppendTags(body, options.tags);
    }
    if (options.fast_tags) body += ",\"fast_tags\":true";
    return transport_->Call("POST", path_ + "/search" + query_, body + '}');
  }
  static std::vector<Hit> Hits(const detail::Json& answer) {
    const detail::Json* found = answer.Find("hits");
    if (found == nullptr) throw Error(0, "unexpected answer to a search");
    std::vector<Hit> hits;
    hits.reserve(found->items.size());
    for (const detail::Json& hit : found->items) {
      const detail::Json* score = hit.Find("score");
      hits.push_back(
          {hit.String("id"), score != nullptr ? score->Number() : 0.0,
           hit.Map("scores", [](const detail::Json& v) { return v.Number(); }),
           hit.Map("columns", detail::ReadValue)});
    }
    return hits;
  }

  std::shared_ptr<detail::Fleet> transport_;
  std::string path_;
  std::string query_;  // of requests about documents
};

// What Query::Where asks of documents, from comparisons of columns:
// Column("price") < 60 && (Column("brand") == "acme" || Column("sold") ==
// nullptr)
class Condition {
 public:
  friend Condition operator||(Condition a, const Condition& b) {
    a.any_.insert(a.any_.end(), b.any_.begin(), b.any_.end());
    return a;
  }
  // Conditions are kept as an "or" of "and"s, as the server takes them, so this
  // combines every part of one with every part of the other.
  friend Condition operator&&(const Condition& a, const Condition& b) {
    Condition out;
    for (const All& x : a.any_) {
      for (const All& y : b.any_) {
        All both = x;
        for (const auto& [column, tests] : y) {
          for (const auto& [test, json] : tests) {
            const auto [at, added] = both[column].emplace(test, json);
            if (!added && at->second != json) {
              throw Error(
                  0, "column " + column + " is compared twice with " + test);
            }
          }
        }
        out.any_.push_back(std::move(both));
      }
    }
    return out;
  }

 private:
  friend class Column;
  friend class Query;
  // Column -> operator -> JSON of the value.
  using All = std::map<std::string, std::map<std::string, std::string>>;

  Condition() = default;
  Condition(const std::string& column, const char* test, std::string json) {
    any_.emplace_back()[column].emplace(test, std::move(json));
  }
  void AppendTo(std::string& out) const {
    out += '[';
    for (const All& all : any_) {
      if (out.back() != '[') out += ',';
      detail::AppendMembers(out, all, [](std::string& o, const auto& tests) {
        detail::AppendMembers(
            o, tests,
            [](std::string& p, const std::string& json) { p += json; });
      });
    }
    out += ']';
  }

  std::vector<All> any_;  // one of these must hold
};

// Names a column in a Condition.
class Column {
 public:
  explicit Column(std::string name) : name_(std::move(name)) {}

  // With nullptr: whether the document has no value there.
  friend Condition operator==(const Column& c, const Value& v) {
    return c.Test("eq", v);
  }
  friend Condition operator!=(const Column& c, const Value& v) {
    return c.Test("ne", v);
  }
  friend Condition operator<(const Column& c, const Value& v) {
    return c.Test("lt", v);
  }
  friend Condition operator<=(const Column& c, const Value& v) {
    return c.Test("lte", v);
  }
  friend Condition operator>(const Column& c, const Value& v) {
    return c.Test("gt", v);
  }
  friend Condition operator>=(const Column& c, const Value& v) {
    return c.Test("gte", v);
  }
  Condition In(const std::vector<Value>& values) const {
    return Test("in", values);
  }
  Condition NotIn(const std::vector<Value>& values) const {
    return Test("not_in", values);
  }
  // For strings and texts, exactly as they are written.
  Condition StartsWith(std::string_view text) const {
    return Test("prefix", std::string(text));
  }
  Condition Contains(std::string_view text) const {
    return Test("contains", std::string(text));
  }

 private:
  Condition Test(const char* test, const Value& value) const {
    std::string json;
    detail::AppendValue(json, value);
    return {name_, test, std::move(json)};
  }
  Condition Test(const char* test, const std::vector<Value>& values) const {
    std::string json = "[";
    for (const Value& value : values) {
      if (json.size() > 1) json += ',';
      detail::AppendValue(json, value);
    }
    return {name_, test, json + ']'};
  }

  std::string name_;
};

// A search under construction. Copy it to keep a common base.
class Query {
 public:
  Query(Collection collection, std::vector<float> vector)
      : collection_(std::move(collection)), vector_(std::move(vector)) {}

  // How many documents to return. Default 10.
  Query& TopK(uint32_t count) {
    options_.top_k = count;
    return *this;
  }
  // Leaves out this many of the best, to get the next page.
  Query& Offset(uint32_t count) {
    options_.offset = count;
    return *this;
  }
  // Only documents that score at least this much.
  Query& MinScore(double score) {
    options_.min_score = score;
    return *this;
  }
  // Higher finds more of the true neighbours and takes longer.
  Query& EfSearch(uint32_t ef) {
    options_.ef_search = ef;
    return *this;
  }
  // Same as EfSearch for an "ivf" index: how many lists to read.
  Query& Probes(uint32_t lists) {
    options_.probes = lists;
    return *this;
  }
  // Only documents with this tag, and all others given.
  Query& Tag(std::string tag) {
    options_.tags.push_back(std::move(tag));
    return *this;
  }

  // With Tag: may use the "hnsw" index where that is faster (server 1.10.0 or
  // newer). That is when many documents carry the tags. Like a search without
  // tags it may then miss one; the default is exact.
  Query& FastTags(bool on = true) {
    options_.fast_tags = on;
    return *this;
  }

  // Adds a named vector to search for.
  Query& Vector(std::string name, std::vector<float> values) {
    vectors_.insert_or_assign(std::move(name), std::move(values));
    return *this;
  }
  // After Like: compares only this named vector, and all others given. Default
  // all that the document has.
  Query& Field(std::string name) {
    fields_.push_back(std::move(name));
    return *this;
  }
  // How much a named vector counts. Default 1.
  Query& Weight(std::string name, double weight) {
    weights_.insert_or_assign(std::move(name), weight);
    return *this;
  }
  // How the scores in several named vectors become one: "rank" (default, by the
  // position in each) or "score" (by their weighted mean).
  Query& Fusion(std::string method) {
    fusion_ = std::move(method);
    return *this;
  }

  // How much the unnamed vector counts beside what is matched. Default 1.
  Query& Weight(double weight) {
    weight_ = weight;
    return *this;
  }

  // Also searches a column for the words of a text, or for a sparse vector.
  Query& Match(std::string_view column, std::string_view text,
               MatchOptions options = {}) {
    std::string json;
    detail::AppendString(json, text);
    return Match(column, "text", json, options);
  }
  Query& Match(std::string_view column, const SparseVector& sparse,
               MatchOptions options = {}) {
    std::string json;
    detail::AppendSparse(json, sparse);
    return Match(column, "sparse", json, options);
  }
  // The columns that hits have; "*" is all of them.
  Query& Select(std::vector<std::string> columns) {
    select_ = std::move(columns);
    return *this;
  }

  // The following choose from the best candidates of the search.

  // How many, up to 10,000. Default: until there are enough.
  Query& Candidates(uint32_t count) {
    return Refine("candidates", std::to_string(count));
  }
  // Only documents for which this holds: Where(Column("price") < 60).
  Query& Where(const Condition& condition) {
    std::string json;
    condition.AppendTo(json);
    return Refine("where", std::move(json));
  }
  // By columns instead of the score: {"price"}, {"-price"} for the highest
  // first, {"brand", "score"}.
  Query& SortBy(const std::vector<std::string>& keys) {
    std::string json;
    detail::AppendTags(json, keys);
    return Refine("sort", std::move(json));
  }
  // At most `size` documents with the same value. TopK then counts groups. See
  // RunGroups.
  Query& GroupBy(std::string_view column, uint32_t size = 1) {
    std::string json;
    detail::AppendString(json, column);
    return Refine("group_by", std::move(json))
        .Refine("group_size", std::to_string(size));
  }
  // A number of every group, or of all candidates: "count", or "min", "max",
  // "sum" or "avg" of a column. Aggregate("cheapest", "min", "price").
  Query& Aggregate(std::string name, std::string_view function,
                   std::string_view column = {}) {
    std::string json;
    if (column.empty()) {
      detail::AppendString(json, function);
    } else {
      json = '{';
      detail::AppendString(json, function);
      json += ':';
      detail::AppendString(json, column);
      json += '}';
    }
    aggregates_.insert_or_assign(std::move(name), std::move(json));
    return *this;
  }

  // The nearest documents, best first.
  std::vector<Hit> Run() const { return Collection::Hits(Ask()); }
  std::future<std::vector<Hit>> RunAsync() const {
    return detail::Async([self = *this] { return self.Run(); });
  }
  // After GroupBy or Aggregate: the hits by group, with what was summed up.
  // Without GroupBy, there is one group.
  std::vector<Group> RunGroups() const {
    const detail::Json answer = Ask();
    std::vector<Hit> hits = Collection::Hits(answer);
    std::vector<Group> groups;
    const detail::Json* found = answer.Find("groups");
    if (found == nullptr) return groups;
    auto next = hits.begin();
    for (const detail::Json& item : found->items) {
      Group group;
      if (const detail::Json* value = item.Find("value"))
        group.value = detail::ReadValue(*value);
      group.count = item.Integer("count");
      group.aggregates = item.Map("aggregates", detail::ReadValue);
      const auto end = next + std::clamp<int64_t>(item.Integer("hits"), 0,
                                                  hits.end() - next);
      group.hits.assign(std::make_move_iterator(next),
                        std::make_move_iterator(end));
      next = end;
      groups.push_back(std::move(group));
    }
    return groups;
  }
  std::future<std::vector<Group>> RunGroupsAsync() const {
    return detail::Async([self = *this] { return self.RunGroups(); });
  }

 private:
  friend class Collection;
  explicit Query(Collection collection) : collection_(std::move(collection)) {}

  Query& Refine(const char* key, std::string json) {
    refine_.insert_or_assign(key, std::move(json));
    return *this;
  }
  Query& Match(std::string_view column, const char* kind,
               const std::string& what, MatchOptions options) {
    std::string& out = matches_.emplace_back("{\"column\":");
    detail::AppendString(out, column);
    out += std::string(",\"") + kind + "\":" + what;
    if (options.weight != 1) {
      out += ",\"weight\":";
      detail::AppendNumber(out, options.weight, 17, "weight");
    }
    if (options.all) out += ",\"all\":true";
    out += '}';
    return *this;
  }

  detail::Json Ask() const {
    std::string body = "{";
    const auto member = [&body](std::string_view key) {
      if (body.size() > 1) body += ',';
      detail::AppendString(body, key);
      body += ':';
    };
    if (vector_) {
      member("vector");
      detail::AppendVector(body, *vector_);
    }
    if (!vectors_.empty()) {
      member("vectors");
      detail::AppendVectors(body, vectors_);
    }
    if (like_) {
      member("like");
      detail::AppendString(body, *like_);
    }
    if (!fields_.empty()) {
      member("fields");
      detail::AppendTags(body, fields_);
    }
    if (!weights_.empty()) {
      member("weights");
      detail::AppendMembers(body, weights_,
                            [](std::string& out, double weight) {
                              detail::AppendNumber(out, weight, 17, "weight");
                            });
    }
    if (!fusion_.empty()) {
      member("fusion");
      detail::AppendString(body, fusion_);
    }
    if (weight_) {
      member("weight");
      detail::AppendNumber(body, *weight_, 17, "weight");
    }
    if (!matches_.empty()) {
      member("match");
      body += '[';
      for (const std::string& match : matches_) {
        if (body.back() != '[') body += ',';
        body += match;
      }
      body += ']';
    }
    if (!select_.empty()) {
      member("columns");
      detail::AppendTags(body, select_);
    }
    if (!refine_.empty() || !aggregates_.empty()) {
      const auto append = [](std::string& out, const std::string& json) {
        out += json;
      };
      std::map<std::string, std::string> refine = refine_;
      if (!aggregates_.empty())
        detail::AppendMembers(refine["aggregate"], aggregates_, append);
      member("refine");
      detail::AppendMembers(body, refine, append);
    }
    return collection_.Ask(std::move(body), options_);
  }

  Collection collection_;
  // What to search for: one of these three, and `matches_`.
  std::optional<std::vector<float>> vector_;
  NamedVectors vectors_;
  std::optional<std::string> like_;
  std::vector<std::string> fields_;
  std::map<std::string, double> weights_;
  std::string fusion_;
  std::optional<double> weight_;
  std::vector<std::string> matches_;  // the JSON of each
  std::vector<std::string> select_;
  std::map<std::string, std::string> refine_;  // with the JSON of each
  std::map<std::string, std::string> aggregates_;
  SearchOptions options_;
};

inline Query Collection::Query(std::vector<float> vector) const {
  return client::Query(*this, std::move(vector));
}
inline Query Collection::Query(std::string name,
                               std::vector<float> vector) const {
  client::Query query(*this);
  query.Vector(std::move(name), std::move(vector));
  return query;
}
inline Query Collection::Like(std::string id) const {
  client::Query query(*this);
  query.like_ = std::move(id);
  return query;
}

inline Query Collection::Match(std::string column, std::string text,
                               MatchOptions options) const {
  return client::Query(*this).Match(column, text, options);
}
inline Query Collection::Match(std::string column, const SparseVector& sparse,
                               MatchOptions options) const {
  return client::Query(*this).Match(column, sparse, options);
}

// Changes to a running collection, from Collection::Configure.
class Configuration : public detail::SettingsBuilder<Configuration> {
 public:
  // Starts a resize to this many parts.
  Configuration& VirtualNodes(uint32_t count) {
    return Set("virtual_nodes", count);
  }
  // Applies the changes and returns the new configuration.
  CollectionInfo Apply() const {
    return detail::ReadInfo(collection_.transport_->Call(
        "PATCH", collection_.path_, '{' + Settings() + '}'));
  }
  std::future<CollectionInfo> ApplyAsync() const {
    return detail::Async([self = *this] { return self.Apply(); });
  }

 private:
  friend class Collection;
  explicit Configuration(Collection collection)
      : collection_(std::move(collection)) {}

  Collection collection_;
};

inline Configuration Collection::Configure() const {
  return Configuration(*this);
}

class CollectionBuilder : public detail::SettingsBuilder<CollectionBuilder> {
 public:
  CollectionBuilder& Dimension(uint32_t dimension) {
    dimension_ = dimension;
    return *this;
  }
  // "cosine" (default), "l2", "dot" or "l1", or for vectors of only 0 and 1
  // "hamming" or "jaccard".
  CollectionBuilder& Metric(std::string metric) {
    metric_ = std::move(metric);
    return *this;
  }
  // "hnsw" (default, fastest), "ivf" (least memory, quick to build) or "flat"
  // (exact, reads every vector).
  CollectionBuilder& Index(std::string index) {
    index_ = std::move(index);
    return *this;
  }
  // How vectors are stored: "float32" (default, exact), "float16", "int10"
  // (server 1.10.0 or newer), "int8" or "binary", each smaller and less
  // precise.
  CollectionBuilder& Encoding(std::string encoding) {
    encoding_ = std::move(encoding);
    return *this;
  }
  // Adds a named vector that documents can have, instead of Dimension, Metric,
  // Index and Encoding (server 1.7.0 or newer):
  // Vector("image", {.dimension = 512, .metric = "l2", .index = "ivf"}). Its
  // HNSW and IVF settings default to those of the collection.
  CollectionBuilder& Vector(std::string name, VectorSettings settings) {
    vectors_.insert_or_assign(std::move(name), std::move(settings));
    return *this;
  }
  // Links per node of the search graph. Default 16. Fixed once the collection
  // exists.
  CollectionBuilder& HnswM(uint32_t links) { return Set("hnsw_m", links); }
  // Effort of building the search graph. Default 128. Fixed once the collection
  // exists.
  CollectionBuilder& HnswEfConstruction(uint32_t ef) {
    return Set("hnsw_ef_construction", ef);
  }
  // Groups that an "ivf" index has per segment. Default the square root of the
  // number of vectors. Fixed once the collection exists.
  CollectionBuilder& IvfLists(uint32_t lists) {
    return Set("ivf_lists", lists);
  }
  // In a cluster: splits the collection into so many parts, up to 64, that each
  // find their own nodes. Default 1.
  CollectionBuilder& VirtualNodes(uint32_t count) {
    return Set("virtual_nodes", count);
  }
  // Adds a column that documents can have a value in (server 1.9.0 or newer):
  // Column("price", "float"), or for words that Match finds
  // Column("title", {.type = "string", .search = true, .stemmer = "english"}).
  // With columns, a collection needs no vectors.
  CollectionBuilder& Column(std::string name, ColumnSettings settings) {
    columns_.insert_or_assign(std::move(name), std::move(settings));
    return *this;
  }
  CollectionBuilder& Column(std::string name, std::string type) {
    return Column(std::move(name), ColumnSettings{.type = std::move(type)});
  }
  // Creates the collection, or returns the existing one of that name unchanged.
  Collection Create() const {
    std::string body;
    const bool only_columns =
        vectors_.empty() && !dimension_ && !columns_.empty();
    if (only_columns) {
      body = "{\"columns\":";
    } else if (vectors_.empty()) {
      body = "{\"dimension\":" + std::to_string(dimension_.value_or(0));
    } else {
      body = "{\"vectors\":";
      detail::AppendMembers(body, vectors_, detail::AppendSettings);
      if (dimension_) body += ",\"dimension\":" + std::to_string(*dimension_);
    }
    if (!only_columns && !columns_.empty()) body += ",\"columns\":";
    if (!columns_.empty())
      detail::AppendMembers(body, columns_, detail::AppendColumn);
    const std::string metric =
        metric_.value_or(vectors_.empty() && !only_columns ? "cosine" : "");
    for (const auto& [key, name] : {std::pair("metric", &metric),
                                    {"index", &index_},
                                    {"encoding", &encoding_}}) {
      if (name->empty()) continue;
      body += std::string(",\"") + key + "\":";
      detail::AppendString(body, *name);
    }
    if (const std::string settings = Settings(); !settings.empty())
      body += ',' + settings;
    collection_.transport_->Call("PUT", collection_.path_, body + '}');
    return collection_;
  }
  std::future<Collection> CreateAsync() const {
    return detail::Async([self = *this] { return self.Create(); });
  }

 private:
  friend class Client;
  explicit CollectionBuilder(Collection collection)
      : collection_(std::move(collection)) {}

  Collection collection_;
  std::optional<uint32_t> dimension_;
  std::optional<std::string> metric_;
  std::string index_;
  std::string encoding_;
  std::map<std::string, VectorSettings> vectors_;
  std::map<std::string, ColumnSettings> columns_;
};

class ClientBuilder;

// Cheap to copy, safe for concurrent use. Connections are kept and reused.
class Client {
 public:
  static ClientBuilder Builder();
  explicit Client(ClientOptions options = {})
      : Client(std::move(options), "") {}

  // Throws unless the server answers.
  void Health() const { transport_->Call("GET", "/health"); }

  CollectionBuilder NewCollection(const std::string& name) const {
    return CollectionBuilder(OpenCollection(name));
  }
  // Creates a collection, or returns the existing one of that name.
  Collection CreateCollection(const std::string& name, uint32_t dimension,
                              const std::string& metric = "cosine") const {
    return NewCollection(name).Dimension(dimension).Metric(metric).Create();
  }
  // Describes every collection.
  std::vector<CollectionInfo> ListCollections() const {
    const detail::Json json = transport_->Call("GET", "/v1/collections");
    std::vector<CollectionInfo> out;
    if (const detail::Json* found = json.Find("collections");
        found != nullptr) {
      for (const detail::Json& item : found->items)
        out.push_back(detail::ReadInfo(item));
    }
    return out;
  }
  // Totals of the server.
  ServerUsage Usage() const {
    const detail::Json json = transport_->Call("GET", "/v1/usage");
    return {.collections = json.Integer("collections"),
            .vectors = json.Integer("vectors_estimate"),
            .upserts = json.Integer("upserts"),
            .deletes = json.Integer("deletes"),
            .searches = json.Integer("searches"),
            .gets = json.Integer("gets")};
  }
  // The nodes of the cluster and their state (server 1.8.0 or newer).
  ClusterState Cluster() const {
    const detail::Json json = transport_->Call("GET", "/v1/cluster");
    ClusterState out{.enabled = json.True("enabled"),
                     .node_id = json.String("node_id"),
                     .nodes = {},
                     .epoch = static_cast<uint64_t>(json.Integer("epoch")),
                     .settled = json.True("settled")};
    if (const detail::Json* nodes = json.Find("nodes"); nodes != nullptr) {
      for (const detail::Json& node : nodes->items) {
        out.nodes.push_back({.id = node.String("id"),
                             .address = node.String("address"),
                             .up = node.True("up"),
                             .ready = node.True("ready"),
                             .error = node.String("error"),
                             .datacenter = node.String("datacenter"),
                             .rack = node.String("rack"),
                             .state = node.String("state"),
                             .voter = node.True("voter")});
      }
    }
    return out;
  }
  // Starts removing a node. Force skips draining the node first.
  void RemoveNode(std::string_view id, bool force = false) const {
    transport_->Call("DELETE", "/v1/cluster/nodes/" + detail::EscapePath(id) +
                                   (force ? "?force=true" : ""));
  }
  // The searches that are running, longest first (server 1.9.0 or newer). With
  // a name, only those of clients that have it (ClientBuilder::Name).
  std::vector<RunningQuery> Queries(std::string_view name = {}) const {
    const detail::Json json = transport_->Call("GET", QueriesOf(name));
    std::vector<RunningQuery> out;
    if (const detail::Json* queries = json.Find("queries");
        queries != nullptr) {
      for (const detail::Json& q : queries->items) {
        out.push_back(
            {.id = q.String("id"),
             .client = q.String("client"),
             .collection = q.String("collection"),
             .operation = q.String("operation"),
             .running = std::chrono::milliseconds(q.Integer("running_ms")),
             .node = q.String("node")});
      }
    }
    return out;
  }
  // Stops one of them. Whoever waits for it gets an Error with status 499.
  void StopQuery(std::string_view id) const {
    transport_->Call("DELETE", "/v1/queries/" + detail::EscapePath(id));
  }
  // Stops all searches of the clients with this name. Returns how many.
  int64_t StopQueries(std::string_view name) const {
    if (name.empty()) throw Error(0, "whose queries to stop?");
    return transport_->Call("DELETE", QueriesOf(name)).Integer("stopped");
  }
  // Flushes every collection, for example before a shutdown. Returns how many.
  int64_t FlushAll() const {
    return transport_->Call("POST", "/v1/admin/drain")
        .Integer("collections_flushed");
  }
  // Raw Prometheus text from /metrics.
  std::string Metrics() const { return transport_->Text("GET", "/metrics"); }
  std::future<std::string> MetricsAsync() const {
    return detail::Async([self = *this] { return self.Metrics(); });
  }
  // Performs no I/O.
  Collection OpenCollection(const std::string& name) const {
    return {transport_, name};
  }

 private:
  friend class ClientBuilder;
  static std::string QueriesOf(std::string_view name) {
    return "/v1/queries" +
           (name.empty() ? "" : "?client=" + detail::EscapePath(name));
  }
  Client(ClientOptions options, std::string prefix)
      : transport_(std::make_shared<detail::Fleet>(
            std::vector<std::shared_ptr<detail::Transport>>{
                std::make_shared<detail::Transport>(std::move(options),
                                                    std::move(prefix))})) {}
  Client(std::vector<std::pair<ClientOptions, std::string>> ends)
      : transport_(Make(std::move(ends))) {}

  static std::shared_ptr<detail::Fleet> Make(
      std::vector<std::pair<ClientOptions, std::string>> ends) {
    std::vector<std::shared_ptr<detail::Transport>> transports;
    for (auto& [options, prefix] : ends) {
      transports.push_back(std::make_shared<detail::Transport>(
          std::move(options), std::move(prefix)));
    }
    return std::make_shared<detail::Fleet>(std::move(transports));
  }

  std::shared_ptr<detail::Fleet> transport_;
};

class ClientBuilder {
 public:
  // Such as "http://127.0.0.1:8080", which is the default.
  ClientBuilder& Url(std::string url) {
    urls_ = {std::move(url)};
    return *this;
  }
  // Several addresses of a cluster. The first is used, and the rest are tried
  // in order if a connection fails.
  ClientBuilder& Urls(std::vector<std::string> urls) {
    if (urls.empty()) throw Error(0, "the client needs a URL");
    urls_ = std::move(urls);
    return *this;
  }
  ClientBuilder& ApiKey(std::string key) {
    options_.api_key = std::move(key);
    return *this;
  }
  // Who is asking, such as the name of your service; see Client::Queries.
  ClientBuilder& Name(std::string name) {
    options_.name = std::move(name);
    return *this;
  }
  // Longest wait for the network to make progress.
  ClientBuilder& TimeoutMs(uint32_t timeout) {
    options_.timeout_ms = timeout;
    return *this;
  }
  // Throws if a URL cannot be used. Performs no I/O.
  Client Build() const {
    std::vector<std::pair<ClientOptions, std::string>> ends;
    for (const std::string& url : urls_) ends.push_back(Parse(url));
    return Client(std::move(ends));
  }

 private:
  std::pair<ClientOptions, std::string> Parse(const std::string& url) const {
    ClientOptions options = options_;
    std::string_view rest = url;
    options.tls = rest.starts_with("https://");
    if (!options.tls && !rest.starts_with("http://")) {
      throw Error(0, "the URL must start with http:// or https://");
    }
    rest.remove_prefix(options.tls ? 8 : 7);
    const size_t slash = std::min(rest.find('/'), rest.size());
    std::string prefix(rest.substr(slash));
    while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
    std::string_view host = rest.substr(0, slash);
    options.port = options.tls ? 443 : 80;
    const size_t colon = host.rfind(':');
    // The colons in "[::1]" do not start a port.
    if (colon != std::string_view::npos && host.back() != ']') {
      const std::string_view port = host.substr(colon + 1);
      const auto [end, error] =
          std::from_chars(port.data(), port.data() + port.size(), options.port);
      if (error != std::errc() || end != port.data() + port.size()) {
        throw Error(0, "the URL has a bad port");
      }
      host = host.substr(0, colon);
    }
    if (host.starts_with('[') && host.ends_with(']'))
      host = host.substr(1, host.size() - 2);
    if (host.empty() || url.find_first_of("@ ") != std::string::npos) {
      throw Error(0, "the URL has no valid host");
    }
    options.host = std::string(host);
    return {std::move(options), std::move(prefix)};
  }

  std::vector<std::string> urls_{"http://127.0.0.1:8080"};
  ClientOptions options_;
};

inline ClientBuilder Client::Builder() { return {}; }

}  // namespace aster::client

// Together with get() above, these make `auto& [id, score] = hit` work.
template <>
struct std::tuple_size<aster::client::Hit> : std::integral_constant<size_t, 2> {
};
template <>
struct std::tuple_element<0, aster::client::Hit> {
  using type = std::string;
};
template <>
struct std::tuple_element<1, aster::client::Hit> {
  using type = double;
};
