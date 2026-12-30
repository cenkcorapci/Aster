// One function per kind of body. Each checks types and ranges and names the
// offending key in its error; whether the values suit the collection is mostly
// left to the schemas and the engine.

#include "aster/server/api_json.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string_view>
#include <utility>

#include "aster/server/column_json.h"
#include "aster/server/partitioned_store.h"

namespace aster::api {
namespace {

// Limits of what one request may ask for.
constexpr uint32_t kMaxTopK = 1000;
constexpr size_t kMaxDocIdLen = 512;
constexpr int64_t kMaxHnswM = 1024;
constexpr int64_t kMaxEfConstruction = 10'000;
constexpr int64_t kMaxEfSearch = 100'000;
constexpr int64_t kMaxIvfLists = 65'536;
constexpr int64_t kMaxOffset = 10'000;
constexpr int64_t kMaxReplicas = 64;
constexpr size_t kMaxNamed = VectorLayout::kMaxParts;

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

void AppendVector(std::string* out, VectorView vector) {
  *out += '[';
  for (size_t i = 0; i < vector.size(); ++i) {
    if (i > 0) *out += ',';
    json::AppendFloat(out, vector[i]);
  }
  *out += ']';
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
  if (!ReadSetting(body, "ivf_probes", 1, kMaxIvfLists, &changes->ivf_probes)) {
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
  if (body.Has("datacenters")) {
    const auto datacenters = body.GetObject("datacenters");
    if (!datacenters) return JsonStatus(400, "datacenters must be an object");
    changes->datacenters.emplace();
    for (const auto& [name, _] : datacenters->members()) {
      const auto count = datacenters->GetInt(name);
      if (!count || *count < 1 || *count > kMaxReplicas) {
        return JsonStatus(400, "datacenter copies must be between 1 and 64");
      }
      changes->datacenters->emplace(name, static_cast<uint32_t>(*count));
    }
  }
  for (const auto& [key, level] :
       {std::pair{"write_consistency", &changes->write_consistency},
        std::pair{"read_consistency", &changes->read_consistency}}) {
    if (!body.Has(key)) continue;
    const auto parsed =
        Catalog::ConsistencyFromString(body.GetString(key).value_or(""));
    if (!parsed.ok()) {
      return JsonStatus(400,
                        std::string(key) + ": " + parsed.status().message());
    }
    *level = parsed.value();
  }
  bool found = changes->ttl_seconds || changes->replication_factor ||
               changes->datacenters || changes->write_consistency ||
               changes->read_consistency || changes->max_vectors ||
               changes->memory_budget_bytes || changes->max_qps ||
               changes->storage_quota_bytes || changes->isolation ||
               changes->ivf_probes;
#if ASTER_ENABLE_HNSW
  // Two names for the same setting; if both are given, the second wins.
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
    const auto metric =
        Catalog::MetricFromString(name.empty() ? "cosine" : name);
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

}  // namespace

bool ValidDocId(const std::string& id) {
  if (id.empty() || id.size() > kMaxDocIdLen) return false;
  // Ids are segments of a URL path, where these and slashes have a meaning.
  if (id == "." || id == "..") return false;
  for (char c : id) {
    if (c == '/' || c == '\\' || c == '\0') return false;
  }
  return true;
}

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

std::string DescribeDocument(const Row& row, const CollectionShape& shape) {
  const VectorSchema& vectors = shape.vectors;
  std::string out = "{\"id\":\"" + json::Escape(row.id) + "\",";
  if (vectors.none()) {
    // Only columns.
  } else if (vectors.named()) {
    out += "\"vectors\":{";
    for (const auto& [field, vector] : vectors.Split(row.vector)) {
      if (out.back() != '{') out += ',';
      out += '"' + json::Escape(field) + "\":";
      AppendVector(&out, vector);
    }
    out += "},";
  } else {
    out += "\"vector\":";
    AppendVector(&out, row.vector);
    out += ',';
  }
  if (!shape.columns.empty()) {
    out += "\"columns\":";
    AppendFields(row.fields, shape.columns, &out);
    out += ',';
  }
  if (row.expires_at != 0) {
    out += "\"expires_at\":" + std::to_string(row.expires_at) + ',';
  }
  out += "\"tags\":[";
  for (const std::string& tag : row.tags) {
    if (out.back() != '[') out += ',';
    out += '"' + json::Escape(tag) + '"';
  }
  out += "],\"timestamp\":" + std::to_string(row.timestamp) +
         ",\"metadata\":\"" + json::Escape(row.metadata) + "\"}";
  return out;
}

std::optional<HttpResponse> ParseNewCollection(const json::Object& body,
                                               CollectionInfo* info) {
  if (body.Has("vectors")) {
    for (const char* key : {"dimension", "metric", "encoding", "index"}) {
      if (body.Has(key)) {
        return JsonStatus(400,
                          std::string(key) + " belongs to each of the vectors");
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
      info->vectors.push_back(std::move(vector));
    }
  } else if (body.Has("dimension") || !body.Has("columns")) {
    VectorInfo vector;
    if (auto error = ParseVectorInfo(body, &vector)) return *error;
    info->dimension = vector.dimension;
    info->metric = vector.metric;
    info->encoding = vector.encoding;
    info->index = vector.index;
  }
  if (body.Has("columns")) {
    const auto columns = body.GetObject("columns");
    if (!columns || columns->members().empty()) {
      return JsonStatus(400, "columns must be an object of columns");
    }
    auto parsed = ParseColumns(*columns);
    if (!parsed.ok()) return FromStatus(parsed.status());
    info->columns = std::move(parsed).value();
  }
  if (body.Has("storage_mode")) {
    const std::string mode = body.GetString("storage_mode").value_or("");
    if (mode == "hot" || mode == "HOT") {
      info->storage_mode = StorageMode::kHot;
    } else if (mode == "warm" || mode == "WARM") {
      info->storage_mode = StorageMode::kWarm;
    } else if (mode == "cold" || mode == "COLD") {
      info->storage_mode = StorageMode::kCold;
    } else {
      return JsonStatus(400, "unknown storage_mode");
    }
  }
  CollectionChanges settings;
  if (auto error = ParseChanges(body, &settings)) return *error;
  // What a vector sets for itself stays.
  const std::vector<VectorInfo> vectors = info->vectors;
  settings.ApplyTo(info);
  constexpr int64_t kMaxNodes = PartitionedStore::kMaxVirtualNodes;
  std::optional<uint32_t> virtual_nodes;
  if (!ReadSetting(body, "virtual_nodes", 1, kMaxNodes, &virtual_nodes)) {
    return BadSetting("virtual_nodes", 1, kMaxNodes);
  }
  info->virtual_nodes = virtual_nodes.value_or(1);
  info->vectors = vectors;
#if ASTER_ENABLE_HNSW
  std::optional<uint32_t> m, ef_construction;
  if (!ReadSetting(body, "hnsw_m", 2, kMaxHnswM, &m)) {
    return BadSetting("hnsw_m", 2, kMaxHnswM);
  }
  if (!ReadSetting(body, "hnsw_ef_construction", 1, kMaxEfConstruction,
                   &ef_construction)) {
    return BadSetting("hnsw_ef_construction", 1, kMaxEfConstruction);
  }
  info->hnsw_m = m.value_or(0);
  info->hnsw_ef_construction = ef_construction.value_or(0);
#endif
  std::optional<uint32_t> lists;
  if (!ReadSetting(body, "ivf_lists", 1, kMaxIvfLists, &lists)) {
    return BadSetting("ivf_lists", 1, kMaxIvfLists);
  }
  info->ivf_lists = lists.value_or(0);
  return std::nullopt;
}

std::optional<HttpResponse> ParseUpdate(const json::Object& body,
                                        CollectionChanges* changes) {
  for (const char* key :
       {"dimension", "metric", "encoding", "index", "vectors", "columns",
        "storage_mode", "hnsw_m", "hnsw_ef_construction", "ivf_lists"}) {
    if (body.Has(key)) {
      return JsonStatus(
          400, std::string(key) + " is fixed when a collection is created");
    }
  }
  bool any = false;
  if (auto error = ParseChanges(body, changes, &any)) return error;
  constexpr int64_t kMaxNodes = PartitionedStore::kMaxVirtualNodes;
  if (!ReadSetting(body, "virtual_nodes", 1, kMaxNodes,
                   &changes->virtual_nodes)) {
    return BadSetting("virtual_nodes", 1, kMaxNodes);
  }
  if (!any && !changes->virtual_nodes) {
    return JsonStatus(400, "no setting to change");
  }
  return std::nullopt;
}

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
    // The older name, for clients that read it.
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
  // The number that reads use, and the one it is changing to.
  const bool switched = info.resize_phase == ResizePhase::kSwitched ||
                        info.resize_phase == ResizePhase::kRetiring;
  os << ",\"ttl_seconds\":" << info.ttl_seconds << ",\"virtual_nodes\":"
     << (switched ? info.next_nodes : info.virtual_nodes);
  if (switched || info.resize_phase == ResizePhase::kCopying) {
    os << ",\"resizing_to\":" << info.next_nodes;
  }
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
    if (!info.replication.datacenters.empty()) {
      os << ",\"datacenters\":{";
      bool first = true;
      for (const auto& [name, copies] : info.replication.datacenters) {
        if (!first) os << ',';
        first = false;
        os << '"' << json::Escape(name) << "\":" << copies;
      }
      os << '}';
    }
  }
  os << '}';
  return os.str();
}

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
  for (const Status& st : {whole("top_k", 1, kMaxTopK, &out->top_k),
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

Status ParseReturned(const json::Object& body, const ColumnSchema& schema,
                     std::vector<size_t>* out) {
  if (!body.Has("columns")) return Status::Ok();
  const auto names = body.GetStringArray("columns");
  if (!names)
    return Status::InvalidArgument("columns must be names of columns");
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

}  // namespace aster::api
