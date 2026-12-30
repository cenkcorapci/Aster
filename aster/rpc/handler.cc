// Each method translates Thrift types to those of the engine, checks ranges
// that Thrift's signed integers leave open, and calls the store.

#include "aster/rpc/handler.h"

#include <chrono>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"

namespace aster {
namespace rpc {
namespace {

// As in the HTTP API.
constexpr int32_t kMaxTopK = 1000;
constexpr int32_t kMaxEfSearch = 100'000;

[[noreturn]] void ThrowStatus(const Status& st) {
  AsterError err;
  err.__set_code(static_cast<int32_t>(st.code()));
  err.__set_message(st.message().empty() ? "error" : st.message());
  throw err;
}

void ThrowIfNotOk(const Status& st) {
  if (!st.ok()) ThrowStatus(st);
}

Metric ToMetric(DistanceMetric::type m) {
  switch (m) {
    case DistanceMetric::L2:
      return Metric::kL2;
    case DistanceMetric::DOT:
      return Metric::kDot;
    case DistanceMetric::COSINE:
      return Metric::kCosine;
  }
  ThrowStatus(Status::InvalidArgument("unknown distance metric"));
}

Consistency ToConsistency(ConsistencyLevel::type level) {
  switch (level) {
    case ConsistencyLevel::ONE:
      return Consistency::kOne;
    case ConsistencyLevel::LOCAL_ONE:
      return Consistency::kLocalOne;
    case ConsistencyLevel::QUORUM:
      return Consistency::kQuorum;
    case ConsistencyLevel::ALL:
      return Consistency::kAll;
    case ConsistencyLevel::LOCAL_QUORUM:
      return Consistency::kLocalQuorum;
    case ConsistencyLevel::EACH_QUORUM:
      return Consistency::kEachQuorum;
  }
  ThrowStatus(Status::InvalidArgument("unknown consistency level"));
}

// Vectors travel as raw float32 bytes, copied as they are.
std::vector<float> DecodeVector(const std::string& bytes) {
  if (bytes.size() % sizeof(float) != 0) {
    ThrowStatus(
        Status::InvalidArgument("vector byte length not multiple of 4"));
  }
  const size_t n = bytes.size() / sizeof(float);
  std::vector<float> out(n);
  if (n > 0) {
    std::memcpy(out.data(), bytes.data(), bytes.size());
  }
  return out;
}

std::string EncodeVector(const std::vector<float>& v) {
  std::string out(v.size() * sizeof(float), '\0');
  if (!v.empty()) {
    std::memcpy(out.data(), v.data(), out.size());
  }
  return out;
}

Timestamp NowMicros() {
  return static_cast<Timestamp>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

ConsistencyLevel::type FromConsistency(Consistency level) {
  switch (level) {
    case Consistency::kOne:
      return ConsistencyLevel::ONE;
    case Consistency::kQuorum:
      return ConsistencyLevel::QUORUM;
    case Consistency::kAll:
      return ConsistencyLevel::ALL;
    case Consistency::kLocalOne:
      return ConsistencyLevel::LOCAL_ONE;
    case Consistency::kLocalQuorum:
      return ConsistencyLevel::LOCAL_QUORUM;
    case Consistency::kEachQuorum:
      return ConsistencyLevel::EACH_QUORUM;
  }
  return ConsistencyLevel::QUORUM;
}

DatacenterCopies ReadDatacenters(const std::map<std::string, int32_t>& copies) {
  DatacenterCopies result;
  for (const auto& [datacenter, count] : copies) {
    if (count < 1 || count > 64) {
      ThrowStatus(Status::InvalidArgument("datacenter copies out of range"));
    }
    result.emplace(datacenter, static_cast<uint32_t>(count));
  }
  return result;
}

void Describe(const CollectionInfo& info, CollectionDescription* out) {
  const bool switched = info.resize_phase == ResizePhase::kSwitched ||
                        info.resize_phase == ResizePhase::kRetiring;
  out->__set_name(info.name);
  out->__set_virtualNodes(
      static_cast<int32_t>(switched ? info.next_nodes : info.virtual_nodes));
  if (switched || info.resize_phase == ResizePhase::kCopying) {
    out->__set_resizingTo(static_cast<int32_t>(info.next_nodes));
  }
  if (info.replication.factor != 0) {
    out->__set_replicationFactor(static_cast<int32_t>(info.replication.factor));
  }
  if (!info.replication.datacenters.empty()) {
    std::map<std::string, int32_t> datacenters(
        info.replication.datacenters.begin(),
        info.replication.datacenters.end());
    out->__set_datacenters(datacenters);
  }
  if (info.replication.write)
    out->__set_writeConsistency(FromConsistency(*info.replication.write));
  if (info.replication.read)
    out->__set_readConsistency(FromConsistency(*info.replication.read));
}

}  // namespace

AsterHandler::AsterHandler(CollectionStore* catalog) : catalog_(catalog) {}

void AsterHandler::createCollection(const std::string& name) {
  ThrowIfNotOk(catalog_->CreateCollectionCreated(name));
}

void AsterHandler::configureCollection(const CollectionConfig& config) {
  CollectionInfo info;
  info.name = config.name;
  if (config.vector.dimension <= 0) {
    ThrowStatus(Status::InvalidArgument("dimension must be > 0"));
  }
  info.dimension = static_cast<uint32_t>(config.vector.dimension);
  info.metric = ToMetric(config.vector.metric);
  if (config.__isset.storageMode) {
    switch (config.storageMode) {
      case StorageMode::HOT:
        info.storage_mode = aster::StorageMode::kHot;
        break;
      case StorageMode::WARM:
        info.storage_mode = aster::StorageMode::kWarm;
        break;
      case StorageMode::COLD:
        info.storage_mode = aster::StorageMode::kCold;
        break;
      default:
        ThrowStatus(Status::InvalidArgument("unknown storage mode"));
    }
  }
  if (config.__isset.replicationFactor) {
    if (config.replicationFactor < 1 || config.replicationFactor > 64) {
      ThrowStatus(Status::InvalidArgument("replicationFactor out of range"));
    }
    info.replication.factor = static_cast<uint32_t>(config.replicationFactor);
  }
  if (config.__isset.datacenters)
    info.replication.datacenters = ReadDatacenters(config.datacenters);
  if (config.__isset.writeConsistency)
    info.replication.write = ToConsistency(config.writeConsistency);
  if (config.__isset.readConsistency)
    info.replication.read = ToConsistency(config.readConsistency);
  if (config.__isset.resourceLimits) {
    const auto& lim = config.resourceLimits;
    if (lim.__isset.maxVectors) {
      if (lim.maxVectors < 0) {
        ThrowStatus(Status::InvalidArgument("maxVectors must be >= 0"));
      }
      info.resource_limits.max_vectors = static_cast<uint64_t>(lim.maxVectors);
    }
    if (lim.__isset.memoryBudgetBytes) {
      if (lim.memoryBudgetBytes < 0) {
        ThrowStatus(Status::InvalidArgument("memoryBudgetBytes must be >= 0"));
      }
      info.resource_limits.memory_budget_bytes =
          static_cast<size_t>(lim.memoryBudgetBytes);
    }
    if (lim.__isset.maxQps) {
      if (lim.maxQps < 0) {
        ThrowStatus(Status::InvalidArgument("maxQps must be >= 0"));
      }
      info.resource_limits.max_qps = static_cast<uint32_t>(lim.maxQps);
    }
    if (lim.__isset.storageQuotaBytes) {
      if (lim.storageQuotaBytes < 0) {
        ThrowStatus(Status::InvalidArgument("storageQuotaBytes must be >= 0"));
      }
      info.resource_limits.storage_quota_bytes =
          static_cast<uint64_t>(lim.storageQuotaBytes);
    }
    if (lim.__isset.isolation) {
      switch (lim.isolation) {
        case IsolationLevel::SHARED:
          info.resource_limits.isolation = aster::IsolationLevel::kShared;
          break;
        case IsolationLevel::DEDICATED:
          info.resource_limits.isolation = aster::IsolationLevel::kDedicated;
          break;
        default:
          ThrowStatus(Status::InvalidArgument("unknown isolation level"));
      }
    }
  }
  ThrowIfNotOk(catalog_->ConfigureCollection(info));
}

void AsterHandler::dropCollection(const std::string& name) {
  ThrowIfNotOk(catalog_->DropCollection(name));
}

void AsterHandler::updateCollection(CollectionDescription& _return,
                                    const std::string& name,
                                    const CollectionUpdate& changes) {
  CollectionChanges settings;
  if (changes.__isset.virtualNodes) {
    if (changes.virtualNodes < 1) {
      ThrowStatus(Status::InvalidArgument("virtualNodes must be >= 1"));
    }
    settings.virtual_nodes = static_cast<uint32_t>(changes.virtualNodes);
  }
  if (changes.__isset.datacenters)
    settings.datacenters = ReadDatacenters(changes.datacenters);
  if (changes.__isset.replicationFactor) {
    if (changes.replicationFactor < 1 || changes.replicationFactor > 64) {
      ThrowStatus(Status::InvalidArgument("replicationFactor out of range"));
    }
    settings.replication_factor =
        static_cast<uint32_t>(changes.replicationFactor);
  }
  if (changes.__isset.writeConsistency)
    settings.write_consistency = ToConsistency(changes.writeConsistency);
  if (changes.__isset.readConsistency)
    settings.read_consistency = ToConsistency(changes.readConsistency);
  if (!settings.virtual_nodes && !settings.datacenters &&
      !settings.replication_factor && !settings.write_consistency &&
      !settings.read_consistency) {
    ThrowStatus(Status::InvalidArgument("no setting to change"));
  }
  const auto updated = catalog_->UpdateCollection(name, settings);
  if (!updated.ok()) ThrowStatus(updated.status());
  Describe(updated.value(), &_return);
}

void AsterHandler::describeCollection(CollectionDescription& _return,
                                      const std::string& name) {
  const auto info = catalog_->Describe(name);
  if (!info.ok()) ThrowStatus(info.status());
  Describe(info.value(), &_return);
}

void AsterHandler::upsert(const std::string& collection, const Document& doc,
                          const ConsistencyLevel::type consistency) {
  const Timestamp now = NowMicros();
  Row row;
  row.id = doc.id;
  row.vector = DecodeVector(doc.vector);
  if (doc.__isset.metadata) row.metadata = doc.metadata;
  if (doc.__isset.tags) row.tags = doc.tags;
  if (doc.__isset.timestampMicros) {
    if (doc.timestampMicros < 0) {
      ThrowStatus(Status::InvalidArgument("timestampMicros must be >= 0"));
    }
    row.timestamp = static_cast<Timestamp>(doc.timestampMicros);
  } else {
    row.timestamp = now;
  }
  const auto shape = catalog_->Shape(collection);
  if (!shape.ok()) ThrowStatus(shape.status());
  row.expires_at = ExpiryOf(*shape.value(), std::nullopt, now);
  std::vector<Row> rows;
  rows.push_back(std::move(row));
  ThrowIfNotOk(catalog_->Write(collection, std::move(rows),
                               {ToConsistency(consistency), now}));
}

void AsterHandler::get(Document& _return, const std::string& collection,
                       const std::string& id,
                       const ConsistencyLevel::type consistency) {
  auto got = catalog_->Read(collection, id, ToConsistency(consistency));
  if (!got.ok()) ThrowStatus(got.status());
  if (!got.value().has_value()) {
    ThrowStatus(Status::NotFound("document not found"));
  }
  const auto shape = catalog_->Shape(collection);
  if (shape.ok() && shape.value()->vectors.named()) {
    ThrowStatus(Status::InvalidArgument(
        "collections with named vectors need the HTTP API"));
  }
  const Row& row = *got.value();
  _return.__set_id(row.id);
  _return.__set_vector(EncodeVector(row.vector));
  if (!row.metadata.empty()) _return.__set_metadata(row.metadata);
  if (!row.tags.empty()) _return.__set_tags(row.tags);
  _return.__set_timestampMicros(static_cast<int64_t>(row.timestamp));
}

void AsterHandler::remove(const std::string& collection, const std::string& id,
                          const ConsistencyLevel::type consistency) {
  const Timestamp now = NowMicros();
  ThrowIfNotOk(
      catalog_->Remove(collection, id, now, {ToConsistency(consistency), now}));
}

void AsterHandler::search(SearchResponse& _return, const SearchRequest& req) {
  ::aster::SearchRequest local;
  local.vector = DecodeVector(req.vector);
  if (req.__isset.topK) {
    if (req.topK <= 0 || req.topK > kMaxTopK) {
      ThrowStatus(Status::InvalidArgument("topK out of range"));
    }
    local.top_k = static_cast<uint32_t>(req.topK);
  }
  if (req.__isset.efSearch) {
    if (req.efSearch < 0 || req.efSearch > kMaxEfSearch) {
      ThrowStatus(Status::InvalidArgument("efSearch out of range"));
    }
    local.ef_search = static_cast<uint32_t>(req.efSearch);
  }
  if (req.__isset.tags) local.tags = req.tags;

  std::optional<Consistency> consistency;
  if (req.__isset.consistency) consistency = ToConsistency(req.consistency);
  auto hits = catalog_->Find(req.collection, local, consistency);
  if (!hits.ok()) ThrowStatus(hits.status());

  _return.hits.clear();
  _return.hits.reserve(hits.value().size());
  for (const auto& h : hits.value()) {
    SearchHit out;
    out.__set_id(h.id);
    out.__set_score(static_cast<double>(h.score));
    _return.hits.push_back(std::move(out));
  }
}

}  // namespace rpc
}  // namespace aster
