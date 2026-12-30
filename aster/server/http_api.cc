#include "aster/server/http_api.h"

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "aster/metrics/metrics.h"
#include "aster/query/refine.h"
#include "aster/server/column_json.h"
#include "aster/server/json.h"
#include "aster/server/partitioned_store.h"

namespace aster {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 16 * 1024 * 1024;  // 16 MiB JSON body cap
constexpr uint32_t kMaxTopK = 1000;
constexpr size_t kMaxDocIdLen = 512;
constexpr size_t kMaxBatchDocs = 10'000;
constexpr int64_t kMaxHnswM = 1024;
constexpr int64_t kMaxEfConstruction = 10'000;
constexpr int64_t kMaxEfSearch = 100'000;
constexpr int64_t kMaxIvfLists = 65'536;
constexpr int64_t kMaxOffset = 10'000;
constexpr int64_t kMaxReplicas = 64;
constexpr int kSocketTimeoutSec = 30;  // one send without progress
// A request must arrive within this time, plus that of its body at the lowest
// speed we put up with. Less when others wait for the connection's place.
constexpr std::chrono::seconds kRequestTime{30};
constexpr std::chrono::seconds kCrowdedRequestTime{3};
constexpr size_t kMinBytesPerSecond = 64 * 1024;
constexpr size_t kMaxNamed = VectorLayout::kMaxParts;

bool ConstantTimeEqual(const std::string& a, const std::string& b) {
  // Length leak is acceptable for API keys; avoid early-exit on content.
  const size_t n = a.size() > b.size() ? a.size() : b.size();
  unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
  for (size_t i = 0; i < n; ++i) {
    const unsigned char ac = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
    const unsigned char bc = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
    diff = static_cast<unsigned char>(diff | (ac ^ bc));
  }
  return diff == 0;
}

bool ValidDocId(const std::string& id) {
  if (id.empty() || id.size() > kMaxDocIdLen) return false;
  if (id == "." || id == "..") return false;
  for (char c : id) {
    if (c == '/' || c == '\\' || c == '\0') return false;
  }
  return true;
}

HttpResponse JsonStatus(int code, const std::string& msg) {
  HttpResponse r;
  r.status = code;
  r.body = std::string("{\"error\":\"") + json::Escape(msg) + "\"}";
  return r;
}

HttpResponse FromStatus(const Status& st) {
  int code = 500;
  switch (st.code()) {
    case StatusCode::kOk:
      code = 200;
      break;
    case StatusCode::kNotFound:
      code = 404;
      break;
    case StatusCode::kInvalidArgument:
      code = 400;
      break;
    case StatusCode::kIoError:
      code = 500;
      break;
    case StatusCode::kCorruption:
      code = 500;
      break;
    case StatusCode::kResourceExhausted:
      code = 429;
      break;
    case StatusCode::kUnavailable:
      code = 503;
      break;
    case StatusCode::kCancelled:
      code = 499;
      break;
    default:
      code = 500;
      break;
  }
  return JsonStatus(code, st.message().empty() ? "error" : st.message());
}

std::string QueryParam(const std::string& query, const char* key) {
  const std::string prefix = std::string(key) + "=";
  size_t i = 0;
  while (i < query.size()) {
    size_t amp = query.find('&', i);
    if (amp == std::string::npos) amp = query.size();
    const std::string part = query.substr(i, amp - i);
    if (part.rfind(prefix, 0) == 0) return part.substr(prefix.size());
    i = amp + 1;
  }
  return {};
}

std::string NewQueryId() {
  static const uint64_t start = std::random_device{}();
  static std::atomic<uint64_t> next{0};
  std::ostringstream id;
  id << "q-" << std::hex << start << '-' << ++next;
  return id.str();
}

Timestamp NowMicros() {
  return static_cast<Timestamp>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

// Reads the vectors of a document or search by name. False when they are
// malformed.
bool ParseNamedVectors(const json::Object& vectors, NamedVectors* out) {
  if (vectors.members().size() > kMaxNamed) return false;
  for (const auto& [name, text] : vectors.members()) {
    auto vector = json::ParseFloatArray(text);
    if (!vector || !out->emplace(name, std::move(*vector)).second) return false;
  }
  return !out->empty();
}

// Finds out what a collection's documents look like, once.
class ShapeOf {
 public:
  ShapeOf(const CollectionStore* catalog, const std::string& collection)
      : catalog_(catalog), collection_(collection) {}
  Status Get(const CollectionShape** out) {
    if (shape_ == nullptr) {
      auto shape = catalog_->Shape(collection_);
      if (!shape.ok()) return shape.status();
      shape_ = std::move(shape).value();
    }
    *out = shape_.get();
    return Status::Ok();
  }

 private:
  const CollectionStore* catalog_;
  const std::string& collection_;
  std::shared_ptr<const CollectionShape> shape_;
};

// Reads everything but the id of a document. `now`: its timestamp if it has
// none.
Status ParseDocument(const json::Object& doc, Timestamp now, ShapeOf& shape,
                     Row* row) {
  const CollectionShape* known = nullptr;
  if (auto st = shape.Get(&known); !st.ok()) return st;
  if (doc.Has("vectors")) {
    if (doc.Has("vector")) {
      return Status::InvalidArgument("give either vector or vectors");
    }
    const auto object = doc.GetObject("vectors");
    NamedVectors vectors;
    if (!object || !ParseNamedVectors(*object, &vectors)) {
      return Status::InvalidArgument(
          "vectors must be an object of number arrays");
    }
    if (auto st = known->vectors.Join(vectors, &row->vector); !st.ok()) {
      return st;
    }
  } else if (doc.Has("vector")) {
    auto vector = doc.GetFloatArray("vector");
    if (!vector) {
      return Status::InvalidArgument("vector must be an array of numbers");
    }
    row->vector = std::move(*vector);
  } else if (known->columns.empty() ||
             (!known->vectors.named() && !known->vectors.none())) {
    return Status::InvalidArgument("vector required");
  }
  if (doc.Has("columns")) {
    const auto columns = doc.GetObject("columns");
    if (!columns) return Status::InvalidArgument("columns must be an object");
    auto fields = ParseFields(*columns, known->columns);
    if (!fields.ok()) return fields.status();
    row->fields = std::move(fields).value();
  }
  std::optional<uint64_t> ttl;
  if (doc.Has("ttl_seconds")) {
    const auto seconds = doc.GetInt("ttl_seconds");
    if (!seconds || *seconds < 0 ||
        static_cast<uint64_t>(*seconds) > kMaxTtlSeconds) {
      return Status::InvalidArgument(
          "ttl_seconds must be a whole number, 0 for a document that stays");
    }
    ttl = static_cast<uint64_t>(*seconds);
  }
  row->expires_at = ExpiryOf(*known, ttl, now);
  if (doc.Has("tags")) {
    const auto tags = doc.GetStringArray("tags");
    if (!tags) return Status::InvalidArgument("tags must be strings");
    row->tags.insert(tags->begin(), tags->end());
  }
  if (doc.Has("metadata")) {
    auto metadata = doc.GetString("metadata");
    if (!metadata) return Status::InvalidArgument("metadata must be a string");
    row->metadata = std::move(*metadata);
  }
  row->timestamp = now;
  if (doc.Has("timestamp")) {
    const auto timestamp = doc.GetInt("timestamp");
    if (!timestamp || *timestamp < 0) {
      return Status::InvalidArgument("timestamp must be a whole number >= 0");
    }
    row->timestamp = static_cast<Timestamp>(*timestamp);
  }
  return Status::Ok();
}

void AppendVector(std::string* out, VectorView vector) {
  *out += '[';
  for (size_t i = 0; i < vector.size(); ++i) {
    if (i > 0) *out += ',';
    json::AppendFloat(out, vector[i]);
  }
  *out += ']';
}

std::string Lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

// Reads an optional integer setting. False when it is not one within
// [min, max].
template <typename T>
bool ReadSetting(const json::Object& body, const char* key, int64_t min,
                 int64_t max, std::optional<T>* out) {
  if (!body.Has(key)) return true;
  const auto value = body.GetInt(key);
  if (!value || *value < min || *value > max) return false;
  *out = static_cast<T>(*value);
  return true;
}

HttpResponse BadSetting(const char* key, int64_t min, int64_t max) {
  return JsonStatus(400, std::string(key) + " must be between " +
                             std::to_string(min) + " and " +
                             std::to_string(max));
}

// Reads the settings that can change while a collection is in use, for both
// creating and changing one. Returns the answer for an invalid one. `any` tells
// whether there was one.
std::optional<HttpResponse> ParseChanges(const json::Object& body,
                                         CollectionChanges* changes,
                                         bool* any = nullptr) {
  constexpr int64_t kMax64 = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMax32 = std::numeric_limits<uint32_t>::max();
  if (!ReadSetting(body, "max_vectors", 0, kMax64, &changes->max_vectors)) {
    return BadSetting("max_vectors", 0, kMax64);
  }
  if (!ReadSetting(body, "memory_budget_bytes", 0, kMax64,
                   &changes->memory_budget_bytes)) {
    return BadSetting("memory_budget_bytes", 0, kMax64);
  }
  if (!ReadSetting(body, "max_qps", 0, kMax32, &changes->max_qps)) {
    return BadSetting("max_qps", 0, kMax32);
  }
  if (!ReadSetting(body, "storage_quota_bytes", 0, kMax64,
                   &changes->storage_quota_bytes)) {
    return BadSetting("storage_quota_bytes", 0, kMax64);
  }
  if (body.Has("isolation")) {
    changes->isolation =
        IsolationLevelFromString(body.GetString("isolation").value_or(""));
    if (!changes->isolation) return JsonStatus(400, "unknown isolation");
  }
  if (!ReadSetting(body, "ivf_probes", 1, kMaxIvfLists,
                   &changes->ivf_probes)) {
    return BadSetting("ivf_probes", 1, kMaxIvfLists);
  }
  constexpr int64_t kMaxTtl = static_cast<int64_t>(kMaxTtlSeconds);
  if (!ReadSetting(body, "ttl_seconds", 0, kMaxTtl, &changes->ttl_seconds)) {
    return BadSetting("ttl_seconds", 0, kMaxTtl);
  }
  if (!ReadSetting(body, "replication_factor", 1, kMaxReplicas,
                   &changes->replication_factor)) {
    return BadSetting("replication_factor", 1, kMaxReplicas);
  }
  for (const auto& [key, level] :
       {std::pair{"write_consistency", &changes->write_consistency},
        std::pair{"read_consistency", &changes->read_consistency}}) {
    if (!body.Has(key)) continue;
    const auto parsed =
        Catalog::ConsistencyFromString(body.GetString(key).value_or(""));
    if (!parsed.ok()) {
      return JsonStatus(400, std::string(key) + " must be one, quorum or all");
    }
    *level = parsed.value();
  }
  bool found = changes->ttl_seconds || changes->replication_factor || changes->write_consistency ||
               changes->read_consistency || changes->max_vectors || changes->memory_budget_bytes ||
               changes->max_qps || changes->storage_quota_bytes ||
               changes->isolation || changes->ivf_probes;
#if ASTER_ENABLE_HNSW
  // The second name is the older one.
  for (const char* key : {"hnsw_ef_search", "hnsw_ef_search_default"}) {
    if (!ReadSetting(body, key, 1, kMaxEfSearch,
                     &changes->hnsw_ef_search_default)) {
      return BadSetting(key, 1, kMaxEfSearch);
    }
  }
  found = found || changes->hnsw_ef_search_default;
#endif
  if (any != nullptr) *any = found;
  return std::nullopt;
}

// Reads metric, encoding and index of a vector and, if it is a named one, its
// dimension and parameters. Returns the answer for an invalid one.
std::optional<HttpResponse> ParseVectorInfo(const json::Object& body,
                                            VectorInfo* out) {
  const std::string prefix = out->name.empty() ? "" : out->name + ": ";
  const auto fail = [&](const std::string& what) {
    return JsonStatus(400, prefix + what);
  };
  const auto dimension = body.GetInt("dimension");
  if (!dimension || *dimension <= 0) return fail("dimension required");
  if (*dimension > static_cast<int64_t>(Catalog::kMaxDimension)) {
    return fail("dimension too large");
  }
  out->dimension = static_cast<uint32_t>(*dimension);
  if (body.Has("metric")) {
    const std::string name = body.GetString("metric").value_or("?");
    const auto metric = Catalog::MetricFromString(name.empty() ? "cosine" : name);
    if (!metric.ok()) return fail(metric.status().message());
    out->metric = metric.value();
  }
  if (body.Has("encoding")) {
    const auto encoding =
        Catalog::EncodingFromString(body.GetString("encoding").value_or(""));
    if (!encoding.ok()) return fail(encoding.status().message());
    out->encoding = encoding.value();
  }
  if (body.Has("index")) {
    const auto index =
        Catalog::IndexFromString(body.GetString("index").value_or(""));
    if (!index.ok()) return fail(index.status().message());
    out->index = index.value();
  }
  if (out->name.empty()) return std::nullopt;
  const struct {
    const char* key;
    int64_t min, max;
    uint32_t* value;
  } settings[] = {
      {"hnsw_m", 2, kMaxHnswM, &out->hnsw_m},
      {"hnsw_ef_construction", 1, kMaxEfConstruction,
       &out->hnsw_ef_construction},
      {"hnsw_ef_search", 1, kMaxEfSearch, &out->hnsw_ef_search_default},
      {"ivf_lists", 1, kMaxIvfLists, &out->ivf_lists},
      {"ivf_probes", 1, kMaxIvfLists, &out->ivf_probes},
  };
  for (const auto& setting : settings) {
    std::optional<uint32_t> value;
    if (!ReadSetting(body, setting.key, setting.min, setting.max, &value)) {
      return fail(std::string(setting.key) + " must be between " +
                  std::to_string(setting.min) + " and " +
                  std::to_string(setting.max));
    }
    *setting.value = value.value_or(0);
  }
  return std::nullopt;
}

// Metric, encoding and index of a vector, as members of an object.
void DescribeVector(std::ostream& os, Metric metric, VectorEncoding encoding,
                    IndexKind index) {
  os << "\"metric\":\"" << Catalog::MetricToString(metric)
     << "\",\"encoding\":\"" << Catalog::EncodingToString(encoding)
     << "\",\"index\":\"" << Catalog::IndexToString(index) << "\"";
}

// The configuration in effect, with the names that PUT and PATCH take.
std::string DescribeCollection(const CollectionInfo& info) {
  const ResourceLimits& limits = info.resource_limits;
  std::ostringstream os;
  os << "{\"name\":\"" << json::Escape(info.name)
     << "\",\"dimension\":" << info.dimension;
  const auto or_default = [](uint32_t value, uint32_t fallback) {
    return value > 0 ? value : fallback;
  };
  const auto ivf = [&](uint32_t lists, uint32_t probes) {
    // Without a number, that depends on how many vectors there are.
    if (lists > 0) os << ",\"ivf_lists\":" << lists;
    if (probes > 0) os << ",\"ivf_probes\":" << probes;
  };
  const HnswParams defaults;
  if (info.vectors.empty() && info.dimension == 0) {
    // Only columns.
  } else if (info.vectors.empty()) {
    os << ',';
    DescribeVector(os, info.metric, info.encoding, info.index);
  } else {
    os << ",\"vectors\":{";
    for (size_t i = 0; i < info.vectors.size(); ++i) {
      const VectorInfo& v = info.vectors[i];
      os << (i > 0 ? "," : "") << '"' << json::Escape(v.name)
         << "\":{\"dimension\":" << v.dimension << ',';
      DescribeVector(os, v.metric, v.encoding, v.index);
      if (v.index == IndexKind::kHnsw) {
        os << ",\"hnsw_m\":"
           << or_default(v.hnsw_m, or_default(info.hnsw_m, defaults.m))
           << ",\"hnsw_ef_construction\":"
           << or_default(v.hnsw_ef_construction,
                         or_default(info.hnsw_ef_construction,
                                    defaults.ef_construction))
           << ",\"hnsw_ef_search\":"
           << or_default(v.hnsw_ef_search_default,
                         or_default(info.hnsw_ef_search_default,
                                    defaults.ef_search_default));
      } else if (v.index == IndexKind::kIvf) {
        ivf(or_default(v.ivf_lists, info.ivf_lists),
            or_default(v.ivf_probes, info.ivf_probes));
      }
      os << '}';
    }
    os << '}';
  }
  os << ",\"storage_mode\":\"" << Lower(ToString(info.storage_mode)) << "\"";
  if (info.vectors.empty() && info.dimension > 0) {
    os << ",\"hnsw_m\":" << or_default(info.hnsw_m, defaults.m)
       << ",\"hnsw_ef_construction\":"
       << or_default(info.hnsw_ef_construction, defaults.ef_construction)
       << ",\"hnsw_ef_search\":"
       << or_default(info.hnsw_ef_search_default, defaults.ef_search_default);
    // The name before 1.6.0.
    if (info.hnsw_ef_search_default > 0) {
      os << ",\"hnsw_ef_search_default\":" << info.hnsw_ef_search_default;
    }
    ivf(info.ivf_lists, info.ivf_probes);
  }
  if (!info.columns.empty()) {
    std::string columns;
    AppendColumns(info.columns, &columns);
    os << ",\"columns\":" << columns;
  }
  os << ",\"ttl_seconds\":" << info.ttl_seconds
     << ",\"virtual_nodes\":" << info.virtual_nodes;
  os << ",\"max_vectors\":" << limits.max_vectors
     << ",\"memory_budget_bytes\":" << limits.memory_budget_bytes
     << ",\"max_qps\":" << limits.max_qps
     << ",\"storage_quota_bytes\":" << limits.storage_quota_bytes
     << ",\"isolation\":\"" << Lower(ToString(limits.isolation)) << "\"";
  if (!info.replicas.empty()) {
    const auto level = [](const std::optional<Consistency>& c) {
      return Catalog::ConsistencyToString(c.value_or(Consistency::kQuorum));
    };
    os << ",\"replication_factor\":" << info.replication.factor
       << ",\"write_consistency\":\"" << level(info.replication.write)
       << "\",\"read_consistency\":\"" << level(info.replication.read)
       << "\",\"replicas\":[";
    for (size_t i = 0; i < info.replicas.size(); ++i) {
      os << (i > 0 ? "," : "") << '"' << json::Escape(info.replicas[i]) << '"';
    }
    os << "],\"moving\":" << (info.moving ? "true" : "false");
  }
  os << '}';
  return os.str();
}

// Reads what to search for and how. InvalidArgument when it makes no sense.
Status ParseSearch(const json::Object& body, SearchRequest* out) {
  const auto bad = [](const char* what) {
    return Status::InvalidArgument(what);
  };
  const auto whole = [&](const char* key, int64_t min, int64_t max,
                         uint32_t* value) {
    if (!body.Has(key)) return Status::Ok();
    const auto got = body.GetInt(key);
    if (!got || *got < min || *got > max) {
      return Status::InvalidArgument(std::string(key) + " out of range");
    }
    *value = static_cast<uint32_t>(*got);
    return Status::Ok();
  };
  for (const Status& st :
       {whole("top_k", 1, kMaxTopK, &out->top_k),
        whole("ef_search", 0, kMaxEfSearch, &out->ef_search),
        whole("probes", 0, kMaxIvfLists, &out->probes),
        whole("offset", 0, kMaxOffset, &out->offset)}) {
    if (!st.ok()) return st;
  }
  if (body.Has("min_score")) {
    const auto score = body.GetNumber("min_score");
    if (!score) return bad("min_score must be a number");
    out->min_score = static_cast<float>(*score);
  }
  if (body.Has("tags")) {
    const auto tags = body.GetStringArray("tags");
    if (!tags) return bad("tags must be strings");
    out->tags.insert(tags->begin(), tags->end());
  }
  if (body.Has("fast_tags")) {
    const std::string_view fast = body.Raw("fast_tags");
    if (fast != "true" && fast != "false") {
      return bad("fast_tags must be true or false");
    }
    out->fast_tags = fast == "true";
  }

  if (body.Has("match")) {
    if (auto st = ParseMatch(body.Raw("match"), &out->match); !st.ok()) {
      return st;
    }
  }
  if (body.Has("weight")) {
    const auto weight = body.GetNumber("weight");
    if (!weight || *weight < 0 || *weight > 1e6) {
      return bad("weight must be a number from 0 to 1000000");
    }
    out->weight = static_cast<float>(*weight);
  }
  const int given = int{body.Has("vector")} + int{body.Has("vectors")} +
                    int{body.Has("like")};
  if (given > 1 || (given == 0 && out->match.empty())) {
    return bad(
        "vector required (or vectors, or like; only one of them), or match");
  }
  if (body.Has("vector")) {
    auto vector = body.GetFloatArray("vector");
    if (!vector) return bad("vector must be an array of numbers");
    out->vector = std::move(*vector);
  } else if (body.Has("vectors")) {
    const auto object = body.GetObject("vectors");
    NamedVectors vectors;
    if (!object || !ParseNamedVectors(*object, &vectors)) {
      return bad("vectors must be an object of number arrays");
    }
    for (auto& [name, vector] : vectors) {
      out->fields.push_back({name, std::move(vector), 1.0f});
    }
  } else if (body.Has("like")) {
    auto id = body.GetString("like");
    if (!id || !ValidDocId(*id)) return bad("like must be a document id");
    out->like = std::move(*id);
  }
  if (body.Has("fields")) {
    const auto names = body.GetStringArray("fields");
    if (!names || names->empty() || names->size() > kMaxNamed) {
      return bad("fields must be names of vectors");
    }
    if (out->like.empty()) {
      return bad("fields goes with like; vectors already names them");
    }
    for (const std::string& name : *names) {
      out->fields.push_back({name, {}, 1.0f});
    }
  }
  if (body.Has("weights")) {
    const auto weights = body.GetObject("weights");
    if (!weights || weights->members().size() > kMaxNamed) {
      return bad("weights must be an object of numbers, one for each vector");
    }
    // With like alone, the weights tell the fields.
    const bool names = out->fields.empty() && !out->like.empty();
    for (const auto& [name, text] : weights->members()) {
      const auto weight = json::ParseNumber(text);
      if (!weight || *weight < 0 || *weight > 1e6) {
        return bad("weights must be numbers from 0 to 1000000");
      }
      if (names) out->fields.push_back({name, {}, 1.0f});
      const auto field = std::find_if(
          out->fields.begin(), out->fields.end(),
          [&n = name](const FieldQuery& f) { return f.field == n; });
      if (field == out->fields.end()) {
        return Status::InvalidArgument("weight of a vector not searched: " +
                                       name);
      }
      field->weight = static_cast<float>(*weight);
    }
  }
  if (body.Has("fusion")) {
    const std::string fusion = body.GetString("fusion").value_or("");
    if (fusion != "rank" && fusion != "score") {
      return bad("fusion must be rank or score");
    }
    out->fusion = fusion == "rank" ? Fusion::kRank : Fusion::kScore;
  }
  return Status::Ok();
}

// Reads "columns" of a search: names, or "*" for all of them.
Status ParseReturned(const json::Object& body, const ColumnSchema& schema,
                     std::vector<size_t>* out) {
  if (!body.Has("columns")) return Status::Ok();
  const auto names = body.GetStringArray("columns");
  if (!names) return Status::InvalidArgument("columns must be names of columns");
  std::vector<bool> chosen(schema.columns().size(), false);
  for (const std::string& name : *names) {
    if (name == "*") {
      chosen.assign(chosen.size(), true);
      continue;
    }
    const size_t column = schema.IndexOf(name);
    if (column == ColumnSchema::kNone) {
      return Status::InvalidArgument("unknown column: " + name);
    }
    chosen[column] = true;
  }
  for (size_t i = 0; i < chosen.size(); ++i) {
    if (chosen[i]) out->push_back(i);
  }
  return Status::Ok();
}

// Searches for as many candidates as it takes to fill the result.
Result<RefinedHits> Search(const CollectionStore& store,
                           const std::string& collection, SearchRequest search,
                           const Refinement& refinement,
                           const CollectionShape* shape,
                           std::optional<Consistency> consistency) {
  RefinedHits out;
  if (!refinement.active()) {
    auto hits = store.Find(collection, search, consistency);
    if (!hits.ok()) return hits.status();
    out.hits = std::move(hits).value();
    return out;
  }
  const uint32_t limit = search.top_k;
  const uint32_t offset = search.offset;
  constexpr uint64_t kMinCandidates = 100;
  // A group takes a few rows to show up.
  const uint64_t wanted = uint64_t{limit} + offset;
  uint64_t candidates =
      refinement.candidates > 0
          ? refinement.candidates
          : std::clamp<uint64_t>(wanted * refinement.group_size * 4,
                                 kMinCandidates, kMaxCandidates);
  search.offset = 0;
  for (;;) {
    search.top_k = static_cast<uint32_t>(candidates);
    auto hits = store.Find(collection, search, consistency);
    if (!hits.ok()) return hits.status();
    const bool more = hits.value().size() >= candidates;
    out = Refine(refinement, shape->columns, std::move(hits).value(), offset,
                 limit, search.cancel);
    if (search.cancel != nullptr && *search.cancel) {
      return Status::Cancelled("query stopped");
    }
    if (out.full || !more || refinement.candidates > 0 ||
        candidates == kMaxCandidates) {
      return out;
    }
    candidates = std::min<uint64_t>(candidates * 4, kMaxCandidates);
  }
}

void AppendHits(const RefinedHits& found, const Refinement& refinement,
                const CollectionShape* shape,
                const std::vector<size_t>& returned, std::string* out) {
  *out += "{\"hits\":[";
  std::string fields;
  for (const SearchHit& hit : found.hits) {
    if (out->back() == '}') *out += ',';
    *out += "{\"id\":\"" + json::Escape(hit.id) + "\",\"score\":";
    json::AppendFloat(out, hit.score + 0.0f);  // no "-0"
    if (!hit.field_scores.empty()) {
      *out += ",\"scores\":{";
      for (const FieldScore& field : hit.field_scores) {
        if (out->back() != '{') *out += ',';
        *out += '"' + json::Escape(field.field) + "\":";
        json::AppendFloat(out, field.score + 0.0f);
      }
      *out += '}';
    }
    if (!returned.empty()) {
      fields.clear();
      FieldReader reader(hit.fields);
      size_t column;
      std::string_view value;
      while (reader.Next(&column, &value)) {
        if (std::binary_search(returned.begin(), returned.end(), column)) {
          AppendField(column, value, &fields);
        }
      }
      *out += ",\"columns\":";
      AppendFields(fields, shape->columns, out);
    }
    *out += '}';
  }
  *out += ']';
  if (refinement.group_by || !refinement.aggregates.empty()) {
    *out += ",\"groups\":[";
    for (const HitGroup& group : found.groups) {
      if (out->back() == '}') *out += ',';
      *out += '{';
      if (refinement.group_by) {
        *out += "\"value\":";
        if (group.value) {
          AppendValue(shape->columns.columns()[*refinement.group_by].type,
                      *group.value, out);
        } else {
          *out += "null";
        }
        *out += ',';
      }
      *out += "\"hits\":" + std::to_string(group.hits) +
              ",\"count\":" + std::to_string(group.count);
      if (!group.aggregates.empty()) {
        *out += ",\"aggregates\":{";
        for (size_t i = 0; i < group.aggregates.size(); ++i) {
          if (i > 0) *out += ',';
          *out += '"' + json::Escape(refinement.aggregates[i].name) + "\":";
          const HitGroup::Number& number = group.aggregates[i];
          if (number.value) {
            AppendValue(number.type, *number.value, out);
          } else {
            *out += "null";
          }
        }
        *out += '}';
      }
      *out += '}';
    }
    *out += ']';
  }
  *out += '}';
}

// Decodes %XX escapes (invalid escapes are kept verbatim). '+' is left as-is
// because this is applied to path segments, not form data.
std::string PercentDecode(const std::string& in) {
  auto hexval = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size() && hexval(in[i + 1]) >= 0 &&
        hexval(in[i + 2]) >= 0) {
      out += static_cast<char>(hexval(in[i + 1]) * 16 + hexval(in[i + 2]));
      i += 2;
    } else {
      out += in[i];
    }
  }
  return out;
}

std::vector<std::string> SplitPath(const std::string& path) {
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') ++i;
    if (i >= path.size()) break;
    size_t j = i;
    while (j < path.size() && path[j] != '/') ++j;
    parts.push_back(PercentDecode(path.substr(i, j - i)));
    i = j;
  }
  return parts;
}

// accept() on a listening socket is not woken by shutdown() on Darwin.
// A short self-connect unblocks it without closing the descriptor out from
// under Serve(), which would race a concurrent accept().
void WakeListenSocket(const std::string& host, uint16_t port) {
  if (port == 0) return;
  std::string dest = host;
  if (dest.empty() || dest == "0.0.0.0") dest = "127.0.0.1";
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return;
  sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, dest.c_str(), &addr.sin_addr) == 1) {
    ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  }
  ::close(fd);
}

bool SendAll(int fd, std::string_view bytes) {
  while (!bytes.empty()) {
    const ssize_t n = ::send(fd, bytes.data(), bytes.size(), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    bytes.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

struct RequestHead {
  HttpRequest request;  // without the body
  size_t body_bytes = 0;
  bool keep_alive = true;
  bool expects_continue = false;
  bool has_transfer_encoding = false;
};

// Parses the request line and headers, without the final blank line. Returns 0,
// or the status to refuse the request with.
int ParseHead(std::string_view text, RequestHead* head) {
  const auto next_line = [&text] {
    const size_t end = text.find("\r\n");
    const std::string_view line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 2);
    return line;
  };

  HttpRequest& req = head->request;
  std::string_view line = next_line();
  const size_t method_end = line.find(' ');
  if (method_end == std::string_view::npos) return 400;
  req.method = line.substr(0, method_end);
  line.remove_prefix(method_end + 1);
  const size_t target_end = line.find(' ');
  const std::string_view target = line.substr(0, target_end);
  if (target.empty() || target.size() > 2048) return 400;
  const size_t q = target.find('?');
  req.path = target.substr(0, q);
  if (q != std::string_view::npos) req.query = target.substr(q + 1);
  head->keep_alive = target_end != std::string_view::npos &&
                     line.substr(target_end + 1) == "HTTP/1.1";

  bool saw_length = false;
  while (!text.empty()) {
    line = next_line();
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) return 400;
    const std::string key = Lower(line.substr(0, colon));
    // A proxy might read "Content-Length :" where we do not.
    if (key.empty() || key.find_first_of(" \t") != std::string::npos) {
      return 400;
    }
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
      val.remove_prefix(1);
    }
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) {
      val.remove_suffix(1);
    }
    if (key == "content-length") {
      if (val.empty() || val.size() > 10) return 400;
      size_t want = 0;
      for (char c : val) {
        if (c < '0' || c > '9') return 400;
        want = want * 10 + static_cast<size_t>(c - '0');
      }
      if (want > kMaxBodyBytes) return 413;
      // Two lengths would leave it open where the next request starts.
      if (saw_length && want != head->body_bytes) return 400;
      saw_length = true;
      head->body_bytes = want;
    } else if (key == "transfer-encoding") {
      head->has_transfer_encoding = true;
    } else if (key == "connection") {
      const std::string options = Lower(val);
      if (options.find("close") != std::string::npos) {
        head->keep_alive = false;
      } else if (options.find("keep-alive") != std::string::npos) {
        head->keep_alive = true;
      }
    } else if (key == "expect") {
      head->expects_continue = Lower(val) == "100-continue";
    } else if (key == "x-api-key") {
      if (val.size() > 512) return 400;
      req.api_key = val;
    } else if (key == "x-aster-client" || key == "x-request-id") {
      if (val.size() > 256 || !json::IsUtf8(val)) return 400;
      (key == "x-request-id" ? req.request_id : req.client) = val;
    } else if (key == "authorization" && val.starts_with("Bearer ")) {
      if (val.size() > 512 + 7) return 400;
      req.api_key = val.substr(7);
    }
  }
  return 0;
}

const char* ReasonPhrase(int status) {
  switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Content Too Large";
    case 429: return "Too Many Requests";
    case 499: return "Query Stopped";
    case 503: return "Service Unavailable";
    default: return "Error";
  }
}

bool SendResponse(int fd, const HttpResponse& resp, bool keep_alive,
                  bool with_body = true) {
  std::string out;
  out.reserve(resp.body.size() + 160);
  out += "HTTP/1.1 ";
  out += std::to_string(resp.status);
  out += ' ';
  out += ReasonPhrase(resp.status);
  out += "\r\nContent-Type: ";
  out += resp.content_type;
  out += "\r\nContent-Length: ";
  out += std::to_string(resp.body.size());
  out += keep_alive ? "\r\nConnection: keep-alive\r\n\r\n"
                    : "\r\nConnection: close\r\n\r\n";
  if (with_body) out += resp.body;
  return SendAll(fd, out);
}

}  // namespace

ApiHandler::ApiHandler(CollectionStore* catalog, std::string expected_api_key)
    : catalog_(catalog), expected_api_key_(std::move(expected_api_key)) {}

bool ApiHandler::Authorized(const HttpRequest& req) const {
  return expected_api_key_.empty() ||
         ConstantTimeEqual(req.api_key, expected_api_key_);
}

HttpResponse ApiHandler::Handle(const HttpRequest& request) const {
  if (request.method == "HEAD") {
    HttpRequest get = request;
    get.method = "GET";
    return Handle(get);
  }
  const HttpRequest& req = request;
  if (req.method == "GET" && req.path == "/health") {
    return {200, "application/json", "{\"ok\":true}"};
  }

  // For load balancers and rolling restarts, which have no key.
  if (req.method == "GET" && req.path == "/ready") {
    const bool ready = catalog_->Ready();
    return {ready ? 200 : 503, "application/json",
            ready ? "{\"ready\":true}" : "{\"ready\":false}"};
  }

  if (!Authorized(req)) return JsonStatus(401, "unauthorized");
  if (!json::IsUtf8(req.body)) return JsonStatus(400, "body is not UTF-8");

  if (req.method == "GET" && req.path == "/metrics") {
    const auto u = catalog_->Usage();
    auto& reg = MetricsRegistry::Instance();
    reg.Gauge("collection_count").Set(static_cast<int64_t>(u.collections));
    reg.Gauge("vectors_estimate")
        .Set(static_cast<int64_t>(u.vectors_estimate));
    reg.Gauge("segment_count").Set(static_cast<int64_t>(u.segments));
    reg.Gauge("memtable_rows").Set(static_cast<int64_t>(u.memtable_rows));
    reg.Gauge("compaction_backlog")
        .Set(static_cast<int64_t>(u.compaction_backlog));
    HttpResponse r;
    r.status = 200;
    r.content_type = "text/plain; version=0.0.4; charset=utf-8";
    r.body = reg.RenderPrometheus();
    r.body += "# HELP aster_build_info Build information (value is always 1)\n";
    r.body += "# TYPE aster_build_info gauge\n";
    r.body += "aster_build_info{version=\"" + json::Escape(version_) +
              "\"} 1\n";
    return r;
  }
  if (req.method == "GET" && req.path == "/v1/usage") {
    const auto u = catalog_->Usage();
    std::ostringstream os;
    os << "{\"collections\":" << u.collections
       << ",\"vectors_estimate\":" << u.vectors_estimate
       << ",\"upserts\":" << u.upserts << ",\"deletes\":" << u.deletes
       << ",\"searches\":" << u.searches << ",\"gets\":" << u.gets << "}";
    return {200, "application/json", os.str()};
  }

  if (req.method == "GET" && req.path == "/v1/cluster") {
    const auto cluster = catalog_->Cluster();
    if (!cluster) {
      return {200, "application/json", "{\"enabled\":false,\"nodes\":[]}"};
    }
    std::string out = "{\"enabled\":true,\"node_id\":\"" +
                      json::Escape(cluster->node_id) + "\",\"nodes\":[";
    for (const NodeState& node : cluster->nodes) {
      if (out.back() == '}') out += ',';
      out += "{\"id\":\"" + json::Escape(node.id) + "\",\"address\":\"" +
             json::Escape(node.address) + "\",\"up\":" +
             (node.up ? "true" : "false") + ",\"ready\":" +
             (node.ready ? "true" : "false");
      if (!node.error.empty()) {
        out += ",\"error\":\"" + json::Escape(node.error) + '"';
      }
      out += '}';
    }
    return {200, "application/json", out + "]}"};
  }

  // Durable scale-down hook: flush every collection so WAL is sealed before
  // the pod is killed (preStop / drain). Idempotent.
  if (req.method == "POST" && req.path == "/v1/admin/drain") {
    size_t flushed = 0;
    if (auto st = catalog_->FlushAll(&flushed); !st.ok()) {
      return JsonStatus(500, "drain flush failed: " + st.message());
    }
    std::ostringstream os;
    os << "{\"status\":\"drained\",\"collections_flushed\":" << flushed << "}";
    MetricsRegistry::Instance().Counter("drain_total").Inc();
    return {200, "application/json", os.str()};
  }

  const auto parts = SplitPath(req.path);
  // /v1/collections
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "collections") {
    if (req.method == "GET") {
      std::ostringstream os;
      os << "{\"collections\":[";
      bool first = true;
      for (const auto& c : catalog_->ListCollections()) {
        if (!first) os << ',';
        first = false;
        os << DescribeCollection(c);
      }
      os << "]}";
      return {200, "application/json", os.str()};
    }
    return JsonStatus(405, "method not allowed");
  }

  // /v1/queries, /v1/queries/{id}
  if ((parts.size() == 2 || parts.size() == 3) && parts[0] == "v1" &&
      parts[1] == "queries") {
    const std::string client = PercentDecode(QueryParam(req.query, "client"));
    if (req.method == "GET" && parts.size() == 2) {
      std::string out = "{\"queries\":[";
      for (const QueryInfo& query : catalog_->Queries(client)) {
        if (out.back() == '}') out += ',';
        out += "{\"id\":\"" + json::Escape(query.id) + "\",\"client\":\"" +
               json::Escape(query.client) + "\",\"collection\":\"" +
               json::Escape(query.collection) + "\",\"operation\":\"" +
               json::Escape(query.operation) +
               "\",\"running_ms\":" + std::to_string(query.running_ms);
        if (!query.node.empty()) {
          out += ",\"node\":\"" + json::Escape(query.node) + '"';
        }
        out += '}';
      }
      return {200, "application/json", out + "]}"};
    }
    if (req.method == "DELETE") {
      const std::string id = parts.size() == 3 ? parts[2] : std::string();
      if (id.empty() && client.empty()) {
        return JsonStatus(400, "tell which queries: /v1/queries/{id}, or "
                               "/v1/queries?client=...");
      }
      const size_t stopped = catalog_->StopQueries(id, client);
      if (!id.empty() && stopped == 0) {
        return JsonStatus(404, "no such query, or it cannot be stopped");
      }
      return {200, "application/json",
              "{\"stopped\":" + std::to_string(stopped) + "}"};
    }
    return JsonStatus(405, "method not allowed");
  }

  // /v1/collections/{name}
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "collections") {
    const std::string& name = parts[2];
    if (req.method == "GET") {
      const auto info = catalog_->Describe(name);
      if (!info.ok()) return FromStatus(info.status());
      return {200, "application/json", DescribeCollection(info.value())};
    }
    if (req.method == "PATCH") {
      const json::Object body(req.body);
      for (const char* key :
           {"dimension", "metric", "encoding", "index", "vectors", "columns",
            "replication_factor", "write_consistency", "read_consistency",
            "virtual_nodes",
            "storage_mode", "hnsw_m", "hnsw_ef_construction", "ivf_lists"}) {
        if (body.Has(key)) {
          return JsonStatus(400, std::string(key) +
                                     " is fixed when a collection is created");
        }
      }
      CollectionChanges changes;
      bool any = false;
      if (auto error = ParseChanges(body, &changes, &any)) return *error;
      if (!any) return JsonStatus(400, "no setting to change");
      auto updated = catalog_->UpdateCollection(name, changes);
      if (!updated.ok()) return FromStatus(updated.status());
      return {200, "application/json", DescribeCollection(updated.value())};
    }
    if (req.method == "PUT") {
      CollectionInfo info;
      info.name = name;
      const json::Object body(req.body);
      if (body.Has("vectors")) {
        for (const char* key : {"dimension", "metric", "encoding", "index"}) {
          if (body.Has(key)) {
            return JsonStatus(400, std::string(key) +
                                       " belongs to each of the vectors");
          }
        }
        const auto vectors = body.GetObject("vectors");
        if (!vectors || vectors->members().empty()) {
          return JsonStatus(400, "vectors must be an object of vector settings");
        }
        if (vectors->members().size() > kMaxNamed) {
          return JsonStatus(400, "too many vectors");
        }
        for (const auto& [vector_name, text] : vectors->members()) {
          if (vector_name.empty()) {
            return JsonStatus(400, "invalid vector name");
          }
          VectorInfo vector;
          vector.name = vector_name;
          if (auto error = ParseVectorInfo(json::Object(text), &vector)) {
            return *error;
          }
          info.vectors.push_back(std::move(vector));
        }
      } else if (body.Has("dimension") || !body.Has("columns")) {
        VectorInfo vector;
        if (auto error = ParseVectorInfo(body, &vector)) return *error;
        info.dimension = vector.dimension;
        info.metric = vector.metric;
        info.encoding = vector.encoding;
        info.index = vector.index;
      }
      if (body.Has("columns")) {
        const auto columns = body.GetObject("columns");
        if (!columns || columns->members().empty()) {
          return JsonStatus(400, "columns must be an object of columns");
        }
        auto parsed = ParseColumns(*columns);
        if (!parsed.ok()) return FromStatus(parsed.status());
        info.columns = std::move(parsed).value();
      }
      if (body.Has("storage_mode")) {
        const std::string mode = body.GetString("storage_mode").value_or("");
        if (mode == "hot" || mode == "HOT") {
          info.storage_mode = StorageMode::kHot;
        } else if (mode == "warm" || mode == "WARM") {
          info.storage_mode = StorageMode::kWarm;
        } else if (mode == "cold" || mode == "COLD") {
          info.storage_mode = StorageMode::kCold;
        } else {
          return JsonStatus(400, "unknown storage_mode");
        }
      }
      CollectionChanges settings;
      if (auto error = ParseChanges(body, &settings)) return *error;
      // What a vector sets for itself stays.
      const std::vector<VectorInfo> vectors = info.vectors;
      settings.ApplyTo(&info);
      constexpr int64_t kMaxNodes = PartitionedStore::kMaxVirtualNodes;
      std::optional<uint32_t> virtual_nodes;
      if (!ReadSetting(body, "virtual_nodes", 1, kMaxNodes, &virtual_nodes)) {
        return BadSetting("virtual_nodes", 1, kMaxNodes);
      }
      info.virtual_nodes = virtual_nodes.value_or(1);
      info.vectors = vectors;
#if ASTER_ENABLE_HNSW
      std::optional<uint32_t> m, ef_construction;
      if (!ReadSetting(body, "hnsw_m", 2, kMaxHnswM, &m)) {
        return BadSetting("hnsw_m", 2, kMaxHnswM);
      }
      if (!ReadSetting(body, "hnsw_ef_construction", 1, kMaxEfConstruction,
                       &ef_construction)) {
        return BadSetting("hnsw_ef_construction", 1, kMaxEfConstruction);
      }
      info.hnsw_m = m.value_or(0);
      info.hnsw_ef_construction = ef_construction.value_or(0);
#endif
      std::optional<uint32_t> lists;
      if (!ReadSetting(body, "ivf_lists", 1, kMaxIvfLists, &lists)) {
        return BadSetting("ivf_lists", 1, kMaxIvfLists);
      }
      info.ivf_lists = lists.value_or(0);
      auto st = catalog_->CreateCollection(info);
      if (!st.ok()) {
        const std::string& msg = st.message();
        if (msg.find("already exists") != std::string::npos ||
            msg.find("already configured") != std::string::npos) {
          return {200, "application/json",
                  std::string("{\"name\":\"") + json::Escape(name) +
                      "\",\"status\":\"exists\"}"};
        }
        return FromStatus(st);
      }
      return {201, "application/json",
              std::string("{\"name\":\"") + json::Escape(name) +
                  "\",\"status\":\"created\"}"};
    }
    if (req.method == "DELETE") {
      auto st = catalog_->DropCollection(name);
      if (!st.ok()) return FromStatus(st);
      return {200, "application/json", "{\"status\":\"dropped\"}"};
    }
    return JsonStatus(405, "method not allowed");
  }

  const auto running = [&](const std::string& collection, const char* what,
                           bool can_stop = false) {
    return catalog_->queries().Begin(
        {request.request_id.empty() ? NewQueryId() : request.request_id,
         request.client, collection, what, 0, {}},
        can_stop);
  };

  // For this request only; else the collection's setting counts.
  std::optional<Consistency> consistency;
  if (const std::string level = QueryParam(req.query, "consistency");
      !level.empty()) {
    const auto parsed = Catalog::ConsistencyFromString(level);
    if (!parsed.ok()) return FromStatus(parsed.status());
    consistency = parsed.value();
  }

  // /v1/collections/{name}/docs|flush|compact|search|stats
  if (parts.size() == 4 && parts[0] == "v1" && parts[1] == "collections") {
    const std::string& name = parts[2];
    const std::string& action = parts[3];
    if (action == "stats" && req.method == "GET") {
      const auto got = catalog_->Statistics(name);
      if (!got.ok()) return FromStatus(got.status());
      const CollectionStats* stats = &got.value();
      std::ostringstream os;
      os << "{\"name\":\"" << json::Escape(name)
         << "\",\"dimension\":" << stats->dimension;
      if (stats->vectors.empty() && stats->dimension > 0) {
        os << ",\"metric\":\"" << Catalog::MetricToString(stats->metric)
           << "\"";
      }
      os << ",\"vectors_estimate\":" << stats->vectors_estimate
         << ",\"segment_count\":" << stats->segments
         << ",\"memtable_rows\":" << stats->memtable_rows
         << ",\"write_memory_bytes\":" << stats->write_memory_bytes
         << ",\"compaction_backlog\":" << stats->compaction_backlog
         << ",\"column_bytes\":" << stats->column_bytes
         << ",\"idle_merge_pending\":"
         << (stats->idle_merge_pending ? "true" : "false") << "}";
      return {200, "application/json", os.str()};
    }
    if (action == "docs" && req.method == "POST") {
      const auto docs = json::Object(req.body).GetObjectArray("docs");
      if (!docs) return JsonStatus(400, "docs must be an array of objects");
      if (docs->size() > kMaxBatchDocs) {
        return JsonStatus(400, "too many docs in one batch");
      }
      const Timestamp now = NowMicros();
      std::vector<Row> rows;
      rows.reserve(docs->size());
      std::unordered_set<std::string> ids;
      ShapeOf shape(catalog_, name);
      for (size_t i = 0; i < docs->size(); ++i) {
        const auto fail = [i](const std::string& what) {
          return JsonStatus(400, "docs[" + std::to_string(i) + "]: " + what);
        };
        const json::Object doc((*docs)[i]);
        Row row;
        if (auto id = doc.GetString("id")) row.id = std::move(*id);
        if (!ValidDocId(row.id)) return fail("invalid document id");
        if (!ids.insert(row.id).second) return fail("duplicate document id");
        if (auto st = ParseDocument(doc, now, shape, &row); !st.ok()) {
          return st.code() == StatusCode::kInvalidArgument ? fail(st.message())
                                                           : FromStatus(st);
        }
        rows.push_back(std::move(row));
      }
      const size_t n = rows.size();
      const auto query = running(name, "upsert");
      const auto t0 = std::chrono::steady_clock::now();
      const auto st = catalog_->Write(name, std::move(rows), {consistency, now});
      const auto ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
      MetricsRegistry::Instance().Histogram("write_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      MetricsRegistry::Instance().Counter("upserts_total").Inc(n);
      return {200, "application/json",
              "{\"status\":\"ok\",\"upserted\":" + std::to_string(n) + "}"};
    }
    if (action == "flush" && req.method == "POST") {
      const auto query = running(name, "flush");
      const auto t0 = std::chrono::steady_clock::now();
      CatalogFlushStats flush_stats;
      auto st = catalog_->Flush(name, &flush_stats);
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("flush_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      std::ostringstream os;
      os << "{\"status\":\"flushed\""
         << ",\"memtable_flush_seconds\":" << flush_stats.memtable_flush_seconds
         << ",\"index_build_seconds\":" << flush_stats.index_build_seconds
         << "}";
      return {200, "application/json", os.str()};
    }
    if (action == "compact" && req.method == "POST") {
      const auto query = running(name, "compact");
      auto st = catalog_->Compact(name);
      if (!st.ok()) return FromStatus(st);
      return {200, "application/json", "{\"status\":\"compacted\"}"};
    }
    if (action == "search" && req.method == "POST") {
      SearchRequest search;
      const json::Object body(req.body);
      if (auto st = ParseSearch(body, &search); !st.ok()) {
        return FromStatus(st);
      }
      std::shared_ptr<const CollectionShape> shape;
      Refinement refinement;
      std::vector<size_t> returned;  // columns
      if (body.Has("columns") || body.Has("refine")) {
        auto got = catalog_->Shape(name);
        if (!got.ok()) return FromStatus(got.status());
        shape = std::move(got).value();
        const ColumnSchema& schema = shape->columns;
        if (body.Has("refine")) {
          const auto refine = body.GetObject("refine");
          if (!refine) return JsonStatus(400, "refine must be an object");
          if (auto st = ParseRefinement(*refine, schema, &refinement);
              !st.ok()) {
            return FromStatus(st);
          }
        }
        if (auto st = ParseReturned(body, schema, &returned); !st.ok()) {
          return FromStatus(st);
        }
        std::vector<size_t> needed = refinement.Columns();
        needed.insert(needed.end(), returned.begin(), returned.end());
        for (const size_t column : needed) {
          search.columns.push_back(schema.columns()[column].name);
        }
      }
      search.query_id =
          request.request_id.empty() ? NewQueryId() : request.request_id;
      search.client = request.client;
      const auto query = catalog_->queries().Begin(
          {search.query_id, search.client, name, "search", 0, {}},
          /*can_stop=*/true);
      search.cancel = query.cancel();
      const auto t0 = std::chrono::steady_clock::now();
      auto found = Search(*catalog_, name, search, refinement, shape.get(),
                          consistency);
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("read_latency_ms").Observe(ms);
      MetricsRegistry::Instance()
          .Histogram("hnsw_search_latency")
          .Observe(ms);
      if (!found.ok()) return FromStatus(found.status());
      MetricsRegistry::Instance().Counter("searches_total").Inc();
      std::string out;
      AppendHits(found.value(), refinement, shape.get(), returned, &out);
      return {200, "application/json", std::move(out)};
    }
    return JsonStatus(404, "not found");
  }

  // /v1/collections/{name}/docs/{id}
  if (parts.size() == 5 && parts[0] == "v1" && parts[1] == "collections" &&
      parts[3] == "docs") {
    const std::string& name = parts[2];
    const std::string& id = parts[4];
    if (!ValidDocId(id)) return JsonStatus(400, "invalid document id");
    if (req.method == "GET") {
      const auto query = running(name, "get");
      auto row = catalog_->Read(name, id, consistency);
      if (!row.ok()) return FromStatus(row.status());
      MetricsRegistry::Instance().Counter("gets_total").Inc();
      if (!row.value()) return JsonStatus(404, "document not found");
      const Row& r = *row.value();
      auto shape = catalog_->Shape(name);
      if (!shape.ok()) return FromStatus(shape.status());
      const VectorSchema& vectors = shape.value()->vectors;
      std::string out = "{\"id\":\"" + json::Escape(r.id) + "\",";
      if (vectors.none()) {
        // Only columns.
      } else if (vectors.named()) {
        out += "\"vectors\":{";
        for (const auto& [field, vector] : vectors.Split(r.vector)) {
          if (out.back() != '{') out += ',';
          out += '"' + json::Escape(field) + "\":";
          AppendVector(&out, vector);
        }
        out += "},";
      } else {
        out += "\"vector\":";
        AppendVector(&out, r.vector);
        out += ',';
      }
      if (!shape.value()->columns.empty()) {
        out += "\"columns\":";
        AppendFields(r.fields, shape.value()->columns, &out);
        out += ',';
      }
      if (r.expires_at != 0) {
        out += "\"expires_at\":" + std::to_string(r.expires_at) + ',';
      }
      out += "\"tags\":[";
      for (const std::string& tag : r.tags) {
        if (out.back() != '[') out += ',';
        out += '"' + json::Escape(tag) + '"';
      }
      out += "],\"timestamp\":" + std::to_string(r.timestamp) +
             ",\"metadata\":\"" + json::Escape(r.metadata) + "\"}";
      return {200, "application/json", std::move(out)};
    }
    if (req.method == "PUT") {
      if (!json::IsUtf8(id)) return JsonStatus(400, "invalid document id");
      const Timestamp now = NowMicros();
      Row row;
      row.id = id;
      {
        ShapeOf shape(catalog_, name);
        if (auto st = ParseDocument(json::Object(req.body), now, shape, &row);
            !st.ok()) {
          return FromStatus(st);
        }
      }
      const auto query = running(name, "upsert");
      const auto t0 = std::chrono::steady_clock::now();
      std::vector<Row> rows;
      rows.push_back(std::move(row));
      auto st = catalog_->Write(name, std::move(rows), {consistency, now});
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("write_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      MetricsRegistry::Instance().Counter("upserts_total").Inc();
      return {200, "application/json", "{\"status\":\"ok\"}"};
    }
    if (req.method == "DELETE") {
      const Timestamp now = NowMicros();
      Timestamp ts = now;
      const std::string param = QueryParam(req.query, "timestamp");
      const json::Object body(req.body);
      if (!param.empty() || body.Has("timestamp")) {
        int64_t given = -1;
        if (param.empty()) {
          given = body.GetInt("timestamp").value_or(-1);
        } else if (const auto [end, error] = std::from_chars(
                       param.data(), param.data() + param.size(), given);
                   error != std::errc() || end != param.data() + param.size()) {
          given = -1;
        }
        if (given < 0) {
          return JsonStatus(400, "timestamp must be a whole number >= 0");
        }
        ts = static_cast<Timestamp>(given);
      }
      const auto query = running(name, "delete");
      const auto t0 = std::chrono::steady_clock::now();
      auto st = catalog_->Remove(name, id, ts, {consistency, now});
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("delete_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      MetricsRegistry::Instance().Counter("deletes_total").Inc();
      return {200, "application/json", "{\"status\":\"deleted\"}"};
    }
    return JsonStatus(405, "method not allowed");
  }

  return JsonStatus(404, "not found");
}

HttpServer::HttpServer(Options options, ApiHandler handler)
    : options_(std::move(options)), handler_(std::move(handler)) {}

HttpServer::~HttpServer() {
  Stop();
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
}

Status HttpServer::Listen() {
  // A client disconnecting mid-response must not kill the process.
  std::signal(SIGPIPE, SIG_IGN);
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) return Status::IoError("socket failed");
  int yes = 1;
  ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(options_.port);
  if (::inet_pton(AF_INET, options_.host.c_str(), &addr.sin_addr) != 1) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return Status::InvalidArgument("bad host");
  }
  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) <
      0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return Status::IoError("bind failed");
  }
  if (::listen(listen_fd_, 512) < 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return Status::IoError("listen failed");
  }
  sockaddr_in bound {};
  socklen_t len = sizeof(bound);
  if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &len) ==
      0) {
    bound_port_ = ntohs(bound.sin_port);
  } else {
    bound_port_ = options_.port;
  }
  return Status::Ok();
}

void HttpServer::Stop() {
  stop_.store(true);
  // Serve() snapshots listen_fd_ and may still be blocked in accept().
  // The self-connect wakes it; the descriptor stays open until the destructor,
  // after the caller has joined the serve thread.
  WakeListenSocket(options_.host, bound_port_);
}

bool HttpServer::Crowded() const {
  std::lock_guard lock(mu_);
  return !waiting_.empty() && workers_.size() >= options_.max_connections;
}

// Waits for the first byte of the next request.
bool HttpServer::WaitForRequest(int fd) const {
  constexpr int kSliceMs = 250;
  for (int waited = 0; waited < options_.idle_timeout_ms; waited += kSliceMs) {
    pollfd p{fd, POLLIN, 0};
    const int n = ::poll(&p, 1, kSliceMs);
    if (n > 0) return true;
    if (n < 0 && errno != EINTR) return false;
    if (stop_.load() || Crowded()) return false;
  }
  return false;
}

// Appends what the socket has to *in. False on EOF or error, and when there is
// nothing until `begin` plus the time allowed for `bytes`.
bool HttpServer::Receive(int fd, std::chrono::steady_clock::time_point begin,
                         size_t bytes, std::string* in) const {
  constexpr int kSliceMs = 250;
  const std::chrono::seconds transfer(bytes / kMinBytesPerSecond);
  for (;;) {
    const auto allowed =
        transfer + (Crowded() ? kCrowdedRequestTime : kRequestTime);
    if (std::chrono::steady_clock::now() - begin > allowed) return false;
    pollfd p{fd, POLLIN, 0};
    const int ready = ::poll(&p, 1, kSliceMs);
    if (ready < 0 && errno != EINTR) return false;
    if (ready <= 0) continue;
    char buf[16 * 1024];
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    in->append(buf, static_cast<size_t>(n));
    return true;
  }
}

void HttpServer::HandleClient(int fd) {
  const int yes = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
  timeval timeout{};
  timeout.tv_sec = kSocketTimeoutSec;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  std::string in;  // received but not consumed; may hold pipelined requests
  // Answers a request that cannot be read further, so nor can later ones.
  const auto refuse = [&](int status, const char* message) {
    SendResponse(fd, JsonStatus(status, message), false);
    // Closing with unread input would reset the connection, answer and all.
    ::shutdown(fd, SHUT_WR);
    const auto begin = std::chrono::steady_clock::now();
    for (size_t read = 0; read < kMaxBodyBytes; read += in.size()) {
      in.clear();
      if (std::chrono::steady_clock::now() - begin > kCrowdedRequestTime ||
          !Receive(fd, begin, 0, &in)) {
        return;
      }
    }
  };
  while (!stop_.load()) {
    if (in.empty() && !WaitForRequest(fd)) return;

    const auto begin = std::chrono::steady_clock::now();
    size_t head_end;
    size_t scanned = 0;
    while ((head_end = in.find("\r\n\r\n", scanned)) == std::string::npos) {
      if (in.size() > kMaxHeaderBytes) return refuse(400, "headers too long");
      scanned = in.size() < 3 ? 0 : in.size() - 3;
      if (!Receive(fd, begin, 0, &in)) return;
    }
    RequestHead head;
    if (const int status =
            ParseHead(std::string_view(in).substr(0, head_end), &head);
        status != 0) {
      return refuse(status, status == 413 ? "body too large"
                                          : "malformed request");
    }
    if (head.has_transfer_encoding) {
      return refuse(411, "Content-Length required");
    }
    // Strangers do not get to fill the memory with a body.
    if (head.body_bytes > kMaxHeaderBytes &&
        !handler_.Authorized(head.request)) {
      return refuse(401, "unauthorized");
    }
    const size_t body_begin = head_end + 4;
    const size_t end = body_begin + head.body_bytes;
    if (in.size() < end) {
      if (head.expects_continue &&
          !SendAll(fd, "HTTP/1.1 100 Continue\r\n\r\n")) {
        return;
      }
      in.reserve(end);
      while (in.size() < end) {
        if (!Receive(fd, begin, head.body_bytes, &in)) return;
      }
    }
    if (in.size() == end) {  // the usual case: no copy
      in.erase(0, body_begin);
      head.request.body = std::move(in);
      in = std::string();
    } else {
      head.request.body = in.substr(body_begin, head.body_bytes);
      in.erase(0, end);
    }

    HttpResponse resp;
    try {
      resp = handler_.Handle(head.request);
    } catch (const std::exception& e) {
      resp = JsonStatus(500, e.what());
    }
    const bool keep = head.keep_alive && !stop_.load() && !Crowded();
    if (!SendResponse(fd, resp, keep, head.request.method != "HEAD") || !keep) {
      return;
    }
  }
}

void HttpServer::Work() {
  std::unique_lock lock(mu_);
  for (;;) {
    ++idle_workers_;
    work_ready_.wait(lock, [&] { return !waiting_.empty() || stop_.load(); });
    --idle_workers_;
    if (waiting_.empty()) return;
    const int fd = waiting_.front();
    waiting_.pop_front();
    open_.insert(fd);
    lock.unlock();
    HandleClient(fd);
    lock.lock();
    open_.erase(fd);  // before close(): the number may be reused at once
    ::close(fd);
  }
}

void HttpServer::Dispatch(int fd) {
  std::lock_guard lock(mu_);
  waiting_.push_back(fd);
  if (idle_workers_ < waiting_.size() &&
      workers_.size() < std::max<size_t>(1, options_.max_connections)) {
    try {
      workers_.emplace_back([this] { Work(); });
    } catch (const std::system_error&) {
      // Out of threads: existing workers get to it. Without any, refuse.
      if (workers_.empty()) {
        waiting_.pop_back();
        ::close(fd);
      }
    }
  }
  work_ready_.notify_one();
}

void HttpServer::Serve() {
  const int listen_fd = listen_fd_;
  while (!stop_.load() && listen_fd >= 0) {
    const int fd = ::accept(listen_fd, nullptr, nullptr);
    if (fd < 0) {
      if (stop_.load()) break;
      if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
        // Nothing to accept with until a connection closes; do not spin.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      continue;
    }
    if (stop_.load()) {
      ::close(fd);
      break;
    }
    Dispatch(fd);
  }

  std::vector<std::thread> workers;
  {
    std::lock_guard lock(mu_);
    for (int fd : waiting_) ::close(fd);
    waiting_.clear();
    // Wakes workers blocked in recv(); responses can still be sent.
    for (int fd : open_) ::shutdown(fd, SHUT_RD);
    workers.swap(workers_);
  }
  work_ready_.notify_all();
  for (std::thread& t : workers) t.join();
}

}  // namespace aster
