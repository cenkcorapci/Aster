// Documents are read and written in the part that their id belongs to;
// searches and maintenance go to every part, and the answers are joined. The
// shape of the collection, taken once per request, says how many parts there
// are and what they are called.

#include "aster/server/partitioned_store.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <unordered_map>
#include <utility>

#include "aster/core/hash.h"
#include "aster/query/fusion.h"
#include "aster/server/catalog.h"

namespace aster {
namespace {

constexpr char kSeparator = '~';

std::string PartName(const std::string& name, const std::string& epoch,
                     size_t part) {
  if (part == 0) return name;
  return name + kSeparator + epoch + kSeparator + std::to_string(part);
}

bool IsPart(const std::string& name) {
  return name.find(kSeparator) != std::string::npos;
}

size_t PartOf(const RowId& id, uint32_t parts) {
  // Not the hash that anything else uses. Changing it would send reads to
  // the wrong parts.
  constexpr uint64_t kSeed = 0x7061727469746E73;
  return parts <= 1 ? 0 : static_cast<size_t>(Hash64(id, kSeed) % parts);
}

std::string NewEpoch() {
  std::random_device device;
  char text[17];
  std::snprintf(text, sizeof(text), "%08x%08x", device(), device());
  return text;
}

Status CheckName(const std::string& name) {
  return IsPart(name) ? Status::NotFound("collection not found") : Status::Ok();
}

// Whether the part may not have been made yet, or not on that node.
bool Missing(const Status& status) {
  return status.code() == StatusCode::kNotFound &&
         status.message() == "collection not found";
}

// What scores are of; as in Db.
std::vector<FusionField> FieldsOf(const SearchRequest& request,
                                  const CollectionShape& shape) {
  std::vector<FusionField> fields;
  for (const MatchQuery& match : request.match) {
    fields.push_back({match.column, match.weight, {}, 0});
  }
  const VectorSchema& schema = shape.vectors;
  if (!request.vector.empty() && !schema.metrics().empty()) {
    fields.push_back({"vector", request.weight, schema.metrics()[0],
                      static_cast<uint32_t>(request.vector.size())});
  }
  for (const FieldQuery& field : request.fields) {
    const size_t index = schema.IndexOf(field.field);
    if (index == VectorSchema::kNone) continue;  // the parts refuse it
    fields.push_back({field.field, field.weight, schema.metrics()[index],
                      static_cast<uint32_t>(field.vector.size())});
  }
  return fields;
}

}  // namespace

PartitionedStore::PartitionedStore(std::unique_ptr<CollectionStore> store)
    : store_(std::move(store)) {}

ThreadPool& PartitionedStore::Pool() const {
  std::call_once(pool_made_, [this] {
    // Threads wait for other nodes most of the time, if there are any.
    const unsigned hardware = ThreadPool::HardwareThreads();
    pool_ = std::make_unique<ThreadPool>(
        store_->Cluster() ? std::max(32u, hardware) : hardware - 1);
  });
  return *pool_;
}

Status PartitionedStore::ForEachPart(
    const std::string& name, const CollectionShape& shape,
    const std::function<Status(size_t, const std::string&)>& work) const {
  const size_t n = shape.virtual_nodes;
  if (n == 1) return work(0, name);
  std::vector<Status> results(n);
  Pool().ParallelFor(n, 1, [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) {
      results[i] = OnPart(name, shape, i, [&](const std::string& part) {
        return work(i, part);
      });
    }
  });
  for (const Status& status : results) {
    if (!status.ok()) return status;
  }
  return Status::Ok();
}

Status PartitionedStore::OnPart(
    const std::string& name, const CollectionShape& shape, size_t part,
    const std::function<Status(const std::string&)>& work) const {
  const std::string part_name = PartName(name, shape.epoch, part);
  const Status status = work(part_name);
  if (part == 0 || !Missing(status)) return status;
  // Whoever created the collection did not get this far, or it is gone.
  if (auto st = MakeParts(name); !st.ok()) return st;
  // The request's shape may be that of a collection dropped since; its parts
  // must not be mistaken for those of the present one.
  const auto now = store_->Shape(name);
  if (!now.ok()) return now.status();
  if (now.value()->epoch != shape.epoch) {
    return Status::Unavailable("the collection was made again meanwhile");
  }
  return work(part_name);
}

Status PartitionedStore::MakeParts(const std::string& name) const {
  const auto info = store_->Describe(name);
  if (!info.ok()) return info.status();
  for (size_t i = 1; i < info.value().virtual_nodes; ++i) {
    CollectionInfo part = info.value();
    part.name = PartName(name, part.epoch, i);
    part.replicas.clear();
    part.moving = false;
    const Status st = store_->CreateCollection(part);
    // Somebody else may be making the same parts.
    if (!st.ok() && st.message().find("already") == std::string::npos) {
      return st;
    }
  }
  return Status::Ok();
}

void PartitionedStore::Sweep() const {
  std::map<std::string, std::string> epochs;  // of what there is
  std::vector<std::string> parts;
  for (const CollectionInfo& info : store_->ListCollections()) {
    if (IsPart(info.name)) {
      parts.push_back(info.name);
    } else {
      epochs[info.name] = info.epoch;
    }
  }
  for (const std::string& part : parts) {
    const std::string name = part.substr(0, part.find(kSeparator));
    const std::string rest = part.substr(name.size() + 1);
    const std::string epoch = rest.substr(0, rest.find(kSeparator));
    if (const auto it = epochs.find(name);
        it != epochs.end() && it->second == epoch) {
      continue;
    }
    // The list may lack what is new. The first part is made before the others,
    // so without it, or with another epoch, nobody will need this one. Only if
    // that is really so, and not just what this node has heard.
    if (!store_->CatchUp().ok()) return;
    const auto now = store_->Describe(name);
    const bool gone = now.ok() ? now.value().epoch != epoch
                               : now.status().code() == StatusCode::kNotFound;
    if (gone) (void)store_->DropCollection(part);
  }
}

Status PartitionedStore::CreateCollectionCreated(const std::string& name) {
  if (IsPart(name)) return Status::InvalidArgument("invalid collection name");
  return store_->CreateCollectionCreated(name);
}

Status PartitionedStore::ConfigureCollection(const CollectionInfo& info) {
  if (IsPart(info.name))
    return Status::InvalidArgument("invalid collection name");
  return info.virtual_nodes == 1 ? store_->ConfigureCollection(info)
                                 : CreateCollection(info);
}

Status PartitionedStore::CreateCollection(const CollectionInfo& requested) {
  if (IsPart(requested.name)) {
    return Status::InvalidArgument("invalid collection name");
  }
  CollectionInfo info = requested;
  if (info.virtual_nodes < 1 || info.virtual_nodes > kMaxVirtualNodes) {
    return Status::InvalidArgument("virtual_nodes must be between 1 and 64");
  }
  info.epoch = info.virtual_nodes > 1 ? NewEpoch() : std::string();
  // The first part decides who creates the collection.
  if (auto st = store_->CreateCollection(info); !st.ok()) return st;
  if (info.virtual_nodes > 1) {
    if (auto st = MakeParts(info.name); !st.ok()) return st;
    Sweep();
  }
  return Status::Ok();
}

Result<CollectionInfo> PartitionedStore::UpdateCollection(
    const std::string& name, const CollectionChanges& changes) {
  if (auto st = CheckName(name); !st.ok()) return st;
  auto updated = store_->UpdateCollection(name, changes);
  if (!updated.ok() || updated.value().virtual_nodes == 1) return updated;
  const auto shape = store_->Shape(name);
  if (!shape.ok()) return shape.status();
  const Status st = ForEachPart(
      name, *shape.value(), [&](size_t part, const std::string& part_name) {
        return part == 0
                   ? Status::Ok()
                   : store_->UpdateCollection(part_name, changes).status();
      });
  if (!st.ok()) return st;
  return Describe(name);
}

Status PartitionedStore::DropCollection(const std::string& name) {
  if (auto st = CheckName(name); !st.ok()) return st;
  const auto shape = store_->Shape(name);
  if (auto st = store_->DropCollection(name); !st.ok()) return st;
  if (shape.ok() && shape.value()->virtual_nodes > 1) {
    // It is gone. What fails here is left to a later Sweep().
    Pool().ParallelFor(shape.value()->virtual_nodes - 1, 1,
                       [&](size_t begin, size_t end) {
                         for (size_t i = begin; i < end; ++i) {
                           (void)store_->DropCollection(
                               PartName(name, shape.value()->epoch, i + 1));
                         }
                       });
  }
  return Status::Ok();
}

std::vector<CollectionInfo> PartitionedStore::Combine(
    std::vector<CollectionInfo> all) {
  std::vector<CollectionInfo> out;
  std::unordered_map<std::string, size_t> split;  // first part -> position
  // First the collections themselves, under the prefix that their other
  // parts share; then what those parts add.
  for (CollectionInfo& info : all) {
    if (IsPart(info.name)) continue;
    if (info.virtual_nodes > 1) {
      split[info.name + kSeparator + info.epoch] = out.size();
    }
    out.push_back(std::move(info));
  }
  for (const CollectionInfo& part : all) {
    const size_t end = part.name.rfind(kSeparator);
    if (end == std::string::npos) continue;
    const auto it = split.find(part.name.substr(0, end));
    if (it == split.end()) continue;
    CollectionInfo& info = out[it->second];
    info.moving = info.moving || part.moving;
    std::set<std::string> replicas(info.replicas.begin(), info.replicas.end());
    replicas.insert(part.replicas.begin(), part.replicas.end());
    info.replicas.assign(replicas.begin(), replicas.end());
  }
  return out;
}

std::vector<CollectionInfo> PartitionedStore::ListCollections() const {
  if (!swept_.load() && store_->Ready() && !swept_.exchange(true)) Sweep();
  return Combine(store_->ListCollections());
}

Result<CollectionInfo> PartitionedStore::Describe(
    const std::string& name) const {
  if (auto st = CheckName(name); !st.ok()) return st;
  auto info = store_->Describe(name);
  if (!info.ok() || info.value().virtual_nodes == 1) return info;
  for (CollectionInfo& other : Combine(store_->ListCollections())) {
    if (other.name == name) return std::move(other);
  }
  return info;
}

Result<std::shared_ptr<const CollectionShape>> PartitionedStore::Shape(
    const std::string& collection) const {
  if (auto st = CheckName(collection); !st.ok()) return st;
  return store_->Shape(collection);
}

Status PartitionedStore::Write(const std::string& collection,
                               std::vector<Row> rows,
                               const WriteOptions& options) {
  const auto got = Shape(collection);
  if (!got.ok()) return got.status();
  const CollectionShape& shape = *got.value();
  const uint32_t n = shape.virtual_nodes;
  if (n == 1) return store_->Write(collection, std::move(rows), options);
  if (rows.size() == 1) {
    return OnPart(collection, shape, PartOf(rows[0].id, n),
                  [&](const std::string& part) {
                    return store_->Write(part, rows, options);
                  });
  }
  // The parts check their own. If one refused, others would have written
  // theirs.
  for (const Row& row : rows) {
    if (!HasStorableNames(row)) {
      return Status::InvalidArgument("id or tag too long");
    }
    if (row.tombstone) continue;
    if (auto st = shape.vectors.Check(row.vector); !st.ok()) return st;
    if (auto st = shape.columns.Check(row.fields); !st.ok()) return st;
  }
  std::vector<std::vector<Row>> by_part(n);
  for (Row& row : rows) {
    by_part[PartOf(row.id, n)].push_back(std::move(row));
  }
  return ForEachPart(collection, shape, [&](size_t i, const std::string& part) {
    if (by_part[i].empty()) return Status::Ok();
    return store_->Write(part, by_part[i], options);
  });
}

Status PartitionedStore::Remove(const std::string& collection, const RowId& id,
                                Timestamp timestamp,
                                const WriteOptions& options) {
  const auto got = Shape(collection);
  if (!got.ok()) return got.status();
  return OnPart(collection, *got.value(),
                PartOf(id, got.value()->virtual_nodes),
                [&](const std::string& part) {
                  return store_->Remove(part, id, timestamp, options);
                });
}

Result<std::optional<Row>> PartitionedStore::Read(
    const std::string& collection, const RowId& id,
    std::optional<Consistency> consistency) const {
  const auto got = Shape(collection);
  if (!got.ok()) return got.status();
  std::optional<Row> row;
  const Status st =
      OnPart(collection, *got.value(), PartOf(id, got.value()->virtual_nodes),
             [&](const std::string& part) {
               auto read = store_->Read(part, id, consistency);
               if (!read.ok()) return read.status();
               row = std::move(read).value();
               return Status::Ok();
             });
  if (!st.ok()) return st;
  return row;
}

Result<std::vector<SearchHit>> PartitionedStore::Find(
    const std::string& collection, const SearchRequest& requested,
    std::optional<Consistency> consistency) const {
  const auto got = Shape(collection);
  if (!got.ok()) return got.status();
  const CollectionShape& shape = *got.value();
  if (shape.virtual_nodes == 1) {
    return store_->Find(collection, requested, consistency);
  }
  // The row `like` is in one part only, so read it here and search the parts
  // by its vectors.
  SearchRequest request = requested;
  if (!request.like.empty()) {
    auto row = Read(collection, request.like, consistency);
    if (!row.ok()) return row.status();
    if (!row.value()) return Status::NotFound("document not found");
    if (auto st = ResolveLike(shape, std::move(row.value()->vector), &request);
        !st.ok()) {
      return st;
    }
  }
  const std::vector<FusionField> fields = FieldsOf(request, shape);
  const bool fused = fields.size() > 1;
  const uint32_t top_k = request.top_k;
  const uint32_t offset = request.offset;
  // Any part may have all of the best hits, so each is asked for the whole
  // page and what comes before it.
  request.top_k += offset;
  request.offset = 0;
  // Documents are spread evenly, so twice the share of a part is plenty.
  request.max_column_bytes = std::max<uint64_t>(
      request.max_column_bytes / shape.virtual_nodes * 2, uint64_t{1} << 20);
  // Fused scores depend on the other candidates, so they are known last.
  if (fused) request.min_score.reset();

  std::vector<std::vector<SearchHit>> found(shape.virtual_nodes);
  const Status st =
      ForEachPart(collection, shape, [&](size_t i, const std::string& part) {
        auto hits = store_->Find(part, request, consistency);
        if (!hits.ok()) return hits.status();
        found[i] = std::move(hits).value();
        return Status::Ok();
      });
  if (!st.ok()) return st;
  extra_searches_ += shape.virtual_nodes - 1;

  std::vector<SearchHit> hits;
  for (std::vector<SearchHit>& some : found) {
    hits.insert(hits.end(), std::make_move_iterator(some.begin()),
                std::make_move_iterator(some.end()));
  }
  if (fused) {
    FuseHits(request.fusion, fields, request.top_k, &hits);
    if (requested.min_score) {
      std::erase_if(hits, [&](const SearchHit& hit) {
        return !(hit.score >= *requested.min_score);
      });
    }
  } else {
    // Equal ones stay in the order of the parts: the next page has to begin
    // where this one ends, and each part goes on where it was.
    std::stable_sort(hits.begin(), hits.end(),
                     [](const SearchHit& a, const SearchHit& b) {
                       return a.score > b.score;
                     });
  }
  hits.erase(hits.begin(),
             hits.begin() + static_cast<std::ptrdiff_t>(
                                std::min<size_t>(offset, hits.size())));
  if (hits.size() > top_k) hits.resize(top_k);
  return hits;
}

Status PartitionedStore::Flush(const std::string& collection,
                               CatalogFlushStats* stats) {
  const auto shape = Shape(collection);
  if (!shape.ok()) return shape.status();
  std::vector<CatalogFlushStats> each(shape.value()->virtual_nodes);
  const Status st = ForEachPart(collection, *shape.value(),
                                [&](size_t i, const std::string& part) {
                                  return store_->Flush(part, &each[i]);
                                });
  for (const CatalogFlushStats& s : each) {
    if (stats == nullptr) break;
    stats->memtable_flush_seconds =
        std::max(stats->memtable_flush_seconds, s.memtable_flush_seconds);
    stats->index_build_seconds =
        std::max(stats->index_build_seconds, s.index_build_seconds);
  }
  return st;
}

Status PartitionedStore::Compact(const std::string& collection) {
  const auto shape = Shape(collection);
  if (!shape.ok()) return shape.status();
  // One after the other: a merge uses all cores already.
  for (size_t i = 0; i < shape.value()->virtual_nodes; ++i) {
    const Status st =
        OnPart(collection, *shape.value(), i,
               [&](const std::string& part) { return store_->Compact(part); });
    if (!st.ok()) return st;
  }
  return Status::Ok();
}

UsageStats PartitionedStore::Usage() const {
  UsageStats usage = store_->Usage();
  usage.searches -= std::min(usage.searches, extra_searches_.load());
  return usage;
}

Result<CollectionStats> PartitionedStore::Statistics(
    const std::string& collection) const {
  const auto shape = Shape(collection);
  if (!shape.ok()) return shape.status();
  std::vector<CollectionStats> each(shape.value()->virtual_nodes);
  const Status st = ForEachPart(collection, *shape.value(),
                                [&](size_t i, const std::string& part) {
                                  auto stats = store_->Statistics(part);
                                  if (!stats.ok()) return stats.status();
                                  each[i] = std::move(stats).value();
                                  return Status::Ok();
                                });
  if (!st.ok()) return st;
  CollectionStats sum = std::move(each[0]);
  for (size_t i = 1; i < each.size(); ++i) {
    sum.vectors_estimate += each[i].vectors_estimate;
    sum.segments += each[i].segments;
    sum.memtable_rows += each[i].memtable_rows;
    sum.write_memory_bytes += each[i].write_memory_bytes;
    sum.compaction_backlog += each[i].compaction_backlog;
    sum.column_bytes += each[i].column_bytes;
    sum.idle_merge_pending =
        sum.idle_merge_pending || each[i].idle_merge_pending;
  }
  return sum;
}

}  // namespace aster
