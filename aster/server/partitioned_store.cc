// Documents are read and written in the part that their id belongs to;
// searches and maintenance go to every part, and the answers are joined. The
// shape of the collection, taken once per request, says which parts there are
// (PlanOf), and every request to a part says which generation of that the
// shape was: a part that knows a later one refuses, and the request starts
// over. The steps that change the number of parts are in Resize().

#include "aster/server/partitioned_store.h"

#include <algorithm>
#include <chrono>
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

using Layout = PartitionedStore::Layout;

constexpr char kSeparator = '~';
// How often a request starts over because the parts changed.
constexpr int kMaxAttempts = 8;
// About how many rows of a part are copied at a time.
constexpr size_t kPieceRows = 50'000;
constexpr uint32_t kMaxPieces = 4096;

std::string PartName(const std::string& name, const Layout& layout,
                     size_t part) {
  if (layout.epoch.empty()) return name;
  return name + kSeparator + layout.epoch + kSeparator + std::to_string(part);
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

// Whether the part may not have been made yet, or not on that node, or is
// gone.
bool Missing(const Status& status) {
  return status.code() == StatusCode::kNotFound &&
         status.message() == "collection not found";
}

// Whether the request has to start over with what the head says now.
bool Refused(const Status& status) {
  return status.code() == StatusCode::kAborted || Missing(status);
}

bool Resizing(ResizePhase phase) {
  return phase == ResizePhase::kCopying || phase == ResizePhase::kSwitched ||
         phase == ResizePhase::kRetiring;
}

// Which parts requests use, for every phase of a change (the table in
// docs/consistency.md). `write` is in the order in which they are written.
struct Plan {
  Layout read;
  std::vector<Layout> write;
  // The second layout of `write` is being left: once it refuses, it has all
  // that its readers may still see.
  bool leaving = false;
};

template <typename Settings>  // CollectionInfo or CollectionShape
Plan PlanOf(const Settings& head) {
  const Layout now{head.epoch, head.virtual_nodes};
  const Layout next{head.next_epoch, head.next_nodes};
  switch (head.resize_phase) {
    case ResizePhase::kCopying:
      return {now, {now, next}, false};
    case ResizePhase::kSwitched:
    case ResizePhase::kRetiring:
      return {next, {next, now}, true};
    case ResizePhase::kStable:
    case ResizePhase::kTidying:
      break;
  }
  return {now, {now}, false};
}

// Whether a part of `layout` that is missing may be made: the head must name
// the layout, and not be leaving it.
bool Belongs(const CollectionInfo& head, const Layout& layout) {
  const auto same = [&](const std::string& epoch, uint32_t nodes) {
    return epoch == layout.epoch && nodes == layout.nodes;
  };
  if (Resizing(head.resize_phase) && same(head.next_epoch, head.next_nodes)) {
    return true;
  }
  return (head.resize_phase == ResizePhase::kStable ||
          head.resize_phase == ResizePhase::kCopying ||
          head.resize_phase == ResizePhase::kTidying) &&
         same(head.epoch, head.virtual_nodes);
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
    : PartitionedStore(std::move(store), Options()) {}

PartitionedStore::PartitionedStore(std::unique_ptr<CollectionStore> store,
                                   Options options)
    : store_(std::move(store)), options_(std::move(options)) {
  if (options_.background) worker_ = std::thread([this] { WorkerLoop(); });
}

PartitionedStore::~PartitionedStore() {
  stopping_ = true;
  {
    std::lock_guard lock(wake_mu_);
    stop_ = true;
  }
  wake_.notify_all();
  if (worker_.joinable()) worker_.join();
}

ThreadPool& PartitionedStore::Pool() const {
  std::call_once(pool_made_, [this] {
    // Threads wait for other nodes most of the time, if there are any.
    const unsigned hardware = ThreadPool::HardwareThreads();
    pool_ = std::make_unique<ThreadPool>(
        store_->Cluster() ? std::max(32u, hardware) : hardware - 1);
  });
  return *pool_;
}

Status PartitionedStore::Retrying(
    const std::string& name,
    const std::function<Status(const CollectionShape&)>& work) const {
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    if (attempt > 0) {
      // The head changed, and this node may not have heard of it.
      std::this_thread::sleep_for(std::chrono::milliseconds(attempt));
      if (auto st = store_->CatchUp(); !st.ok()) return st;
    }
    const auto shape = store_->Shape(name);
    if (!shape.ok()) return shape.status();
    const Status st = work(*shape.value());
    if (!Refused(st)) return st;
  }
  return Status::Unavailable(
      "the parts of the collection are changing; try again");
}

Status PartitionedStore::ForEachPart(
    const std::string& name, const Layout& layout,
    const std::function<Status(size_t, const std::string&)>& work) const {
  const size_t n = layout.nodes;
  const auto one = [&](size_t i) {
    return OnPart(name, layout, i,
                  [&](const std::string& part) { return work(i, part); });
  };
  if (n == 1) return one(0);
  std::vector<Status> results(n);
  Pool().ParallelFor(n, 1, [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) results[i] = one(i);
  });
  for (const Status& status : results) {
    if (!status.ok()) return status;
  }
  return Status::Ok();
}

Status PartitionedStore::OnPart(
    const std::string& name, const Layout& layout, size_t part,
    const std::function<Status(const std::string&)>& work) const {
  const std::string part_name = PartName(name, layout, part);
  const Status status = work(part_name);
  if (layout.epoch.empty() || !Missing(status)) return status;
  // Whoever made the layout did not get this far, or it is gone: only what the
  // head says now can tell.
  if (auto st = store_->CatchUp(); !st.ok()) return st;
  const auto head = store_->Describe(name);
  if (!head.ok()) return head.status();
  if (!Belongs(head.value(), layout)) return status;
  const bool filling = head.value().epoch != layout.epoch;
  if (auto st = MakeParts(head.value(), layout, filling); !st.ok()) return st;
  return work(part_name);
}

Status PartitionedStore::MakeParts(const CollectionInfo& head,
                                   const Layout& layout, bool filling) const {
  for (size_t i = 0; i < layout.nodes; ++i) {
    CollectionInfo part = head;
    part.name = PartName(head.name, layout, i);
    part.virtual_nodes = layout.nodes;
    part.epoch = layout.epoch;
    part.next_nodes = 0;
    part.next_epoch.clear();
    // Until the change is over, the part gets copies of rows that may be older
    // than deletes it has.
    part.resize_phase = filling ? ResizePhase::kCopying : ResizePhase::kStable;
    part.replicas.clear();
    part.moving = false;
    const Status st = store_->CreatePart(head.name, part);
    // Somebody else may be making the same parts.
    if (!st.ok() && st.message().find("already") == std::string::npos) {
      return st;
    }
  }
  return Status::Ok();
}

Status PartitionedStore::SetOnParts(const std::string& name,
                                    const Layout& layout,
                                    const CollectionChanges& changes) const {
  for (size_t i = 0; i < layout.nodes; ++i) {
    const auto set =
        store_->UpdateCollection(PartName(name, layout, i), changes);
    if (!set.ok() && !Missing(set.status())) return set.status();
  }
  return Status::Ok();
}

Status PartitionedStore::ConfirmParts(const std::string& name,
                                      const Layout& layout,
                                      uint32_t generation) const {
  for (size_t i = 0; i < layout.nodes; ++i) {
    const auto st =
        store_->ConfirmLayout(PartName(name, layout, i), generation);
    if (!st.ok()) return st;
  }
  return Status::Ok();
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
  info.layout = 1;
  info.next_nodes = 0;
  info.next_epoch.clear();
  info.resize_phase = ResizePhase::kStable;
  // The head decides who creates the collection.
  if (auto st = store_->CreateCollection(info); !st.ok()) return st;
  if (info.virtual_nodes == 1) return Status::Ok();
  // Parts of an earlier collection of this name go.
  Wake();
  return MakeParts(info, {info.epoch, info.virtual_nodes}, /*filling=*/false);
}

Result<CollectionInfo> PartitionedStore::UpdateCollection(
    const std::string& name, const CollectionChanges& changes) {
  if (auto st = CheckName(name); !st.ok()) return st;
  // Only what users may set.
  CollectionChanges settings = changes;
  settings.virtual_nodes.reset();
  settings.expected_layout.reset();
  settings.layout.reset();
  settings.epoch.reset();
  settings.next_nodes.reset();
  settings.next_epoch.reset();
  settings.resize_phase.reset();
  bool any = settings.max_vectors || settings.memory_budget_bytes ||
             settings.max_qps || settings.storage_quota_bytes ||
             settings.isolation || settings.ivf_probes ||
             settings.ttl_seconds || settings.replication_factor ||
             settings.datacenters || settings.write_consistency ||
             settings.read_consistency;
#if ASTER_ENABLE_HNSW
  any = any || settings.hnsw_ef_search_default;
#endif
  if (changes.virtual_nodes) {
    if (*changes.virtual_nodes < 1 ||
        *changes.virtual_nodes > kMaxVirtualNodes) {
      return Status::InvalidArgument("virtual_nodes must be between 1 and 64");
    }
    if (!any) {
      if (auto st = BeginResize(name, *changes.virtual_nodes); !st.ok()) {
        return st;
      }
      return Describe(name);
    }
  }
  auto updated = store_->UpdateCollection(name, settings);
  if (!updated.ok()) return updated;
  // The parts copy the settings. Again if they changed meanwhile: new ones may
  // have been made with the old settings.
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    const auto shape = store_->Shape(name);
    if (!shape.ok()) return shape.status();
    for (const Layout& layout : PlanOf(*shape.value()).write) {
      if (layout.epoch.empty()) continue;
      const Status st =
          ForEachPart(name, layout, [&](size_t, const std::string& part) {
            return store_->UpdateCollection(part, settings).status();
          });
      if (!st.ok() && !Refused(st)) return st;
    }
    const auto after = store_->Shape(name);
    if (!after.ok()) return after.status();
    if (after.value()->layout == shape.value()->layout) break;
  }
  if (changes.virtual_nodes) {
    if (auto st = BeginResize(name, *changes.virtual_nodes); !st.ok()) {
      return st;
    }
  }
  return Describe(name);
}

Status PartitionedStore::DropCollection(const std::string& name) {
  if (auto st = CheckName(name); !st.ok()) return st;
  const auto shape = store_->Shape(name);
  if (auto st = store_->DropCollection(name); !st.ok()) return st;
  if (!shape.ok()) return Status::Ok();
  // It is gone. What fails here is left to the worker.
  for (const Layout& layout : PlanOf(*shape.value()).write) {
    if (layout.epoch.empty()) continue;
    Pool().ParallelFor(layout.nodes, 1, [&](size_t begin, size_t end) {
      for (size_t i = begin; i < end; ++i) {
        (void)store_->DropCollection(PartName(name, layout, i));
      }
    });
  }
  Wake();
  return Status::Ok();
}

std::vector<CollectionInfo> PartitionedStore::Combine(
    std::vector<CollectionInfo> all) {
  std::vector<CollectionInfo> out;
  std::unordered_map<std::string, size_t> split;  // name~epoch -> position
  // First the collections themselves, under the prefixes that their parts
  // share; then what those parts add.
  for (CollectionInfo& info : all) {
    if (IsPart(info.name)) continue;
    if (!info.epoch.empty()) {
      split[info.name + kSeparator + info.epoch] = out.size();
    }
    if (!info.next_epoch.empty()) {
      split[info.name + kSeparator + info.next_epoch] = out.size();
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
  return Combine(store_->ListCollections());
}

Result<CollectionInfo> PartitionedStore::Describe(
    const std::string& name) const {
  if (auto st = CheckName(name); !st.ok()) return st;
  auto info = store_->Describe(name);
  if (!info.ok() ||
      (info.value().epoch.empty() && info.value().next_epoch.empty())) {
    return info;
  }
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

Status PartitionedStore::Retired(const std::string& name,
                                 const CollectionShape& shape,
                                 const Status& refusal) const {
  if (auto st = store_->CatchUp(); !st.ok()) return st;
  const auto now = store_->Shape(name);
  if (!now.ok()) return now.status();
  return now.value()->layout == shape.layout ? Status::Ok() : refusal;
}

Status PartitionedStore::Write(const std::string& collection,
                               std::vector<Row> rows,
                               const WriteOptions& options) {
  if (auto st = CheckName(collection); !st.ok()) return st;
  return Retrying(collection, [&](const CollectionShape& shape) {
    return WriteRows(collection, shape, rows, options);
  });
}

Status PartitionedStore::WriteRows(const std::string& name,
                                   const CollectionShape& shape,
                                   const std::vector<Row>& rows,
                                   const WriteOptions& options) const {
  const Plan plan = PlanOf(shape);
  const bool split =
      std::any_of(plan.write.begin(), plan.write.end(),
                  [](const Layout& layout) { return layout.nodes > 1; });
  // The parts check their own. If one refused, others would have written
  // theirs.
  for (const Row& row : rows) {
    if (!split || rows.size() == 1) break;
    if (!HasStorableNames(row)) {
      return Status::InvalidArgument("id or tag too long");
    }
    if (row.tombstone) continue;
    if (auto st = shape.vectors.Check(row.vector); !st.ok()) return st;
    if (auto st = shape.columns.Check(row.fields); !st.ok()) return st;
  }
  // A store may give rows a timestamp of its own. The second layout gets the
  // rows as the first one has them, so that the same write wins in both.
  std::vector<Timestamp> stamps(rows.size());
  for (size_t i = 0; i < rows.size(); ++i) stamps[i] = rows[i].timestamp;
  std::mutex stamps_mu;
  for (size_t k = 0; k < plan.write.size(); ++k) {
    const Layout& layout = plan.write[k];
    WriteOptions to = options;
    to.layout = shape.layout;
    if (k > 0) to.now = 0;
    std::vector<std::vector<size_t>> by_part(layout.nodes);
    for (size_t i = 0; i < rows.size(); ++i) {
      by_part[PartOf(rows[i].id, layout.nodes)].push_back(i);
    }
    const auto write = [&](size_t part, const std::string& part_name) {
      const std::vector<size_t>& mine = by_part[part];
      if (mine.empty() && !rows.empty()) return Status::Ok();
      std::vector<Row> some;
      some.reserve(mine.size());
      for (const size_t i : mine) {
        some.push_back(rows[i]);
        some.back().timestamp = stamps[i];
      }
      Timestamp given = to.now;
      WriteOptions mine_to = to;
      mine_to.timed = &given;
      const Status st = store_->Write(part_name, std::move(some), mine_to);
      if (st.ok() && given != to.now) {
        std::lock_guard lock(stamps_mu);
        for (const size_t i : mine) {
          if (rows[i].timestamp == to.now) stamps[i] = given;
        }
      }
      return st;
    };
    Status st;
    if (rows.size() == 1) {
      const size_t part = PartOf(rows[0].id, layout.nodes);
      st = OnPart(name, layout, part, [&](const std::string& part_name) {
        return write(part, part_name);
      });
    } else {
      st = ForEachPart(name, layout, write);
    }
    if (st.ok()) continue;
    if (k == 0 || !plan.leaving || !Refused(st)) return st;
    if (st = Retired(name, shape, st); !st.ok()) return st;
  }
  return Status::Ok();
}

Status PartitionedStore::Remove(const std::string& collection, const RowId& id,
                                Timestamp timestamp,
                                const WriteOptions& options) {
  if (auto st = CheckName(collection); !st.ok()) return st;
  return Retrying(collection, [&](const CollectionShape& shape) {
    const Plan plan = PlanOf(shape);
    Timestamp stamp = timestamp;  // as in WriteRows
    for (size_t k = 0; k < plan.write.size(); ++k) {
      const Layout& layout = plan.write[k];
      WriteOptions to = options;
      to.layout = shape.layout;
      if (k > 0) to.now = 0;
      Timestamp given = to.now;
      to.timed = &given;
      Status st = OnPart(collection, layout, PartOf(id, layout.nodes),
                         [&](const std::string& part) {
                           return store_->Remove(part, id, stamp, to);
                         });
      if (st.ok()) {
        if (stamp == to.now) stamp = given;
        continue;
      }
      if (k == 0 || !plan.leaving || !Refused(st)) return st;
      if (st = Retired(collection, shape, st); !st.ok()) return st;
    }
    return Status::Ok();
  });
}

Result<std::optional<Row>> PartitionedStore::Read(
    const std::string& collection, const RowId& id,
    std::optional<Consistency> consistency, uint32_t) const {
  if (auto st = CheckName(collection); !st.ok()) return st;
  std::optional<Row> row;
  const Status st = Retrying(collection, [&](const CollectionShape& shape) {
    const Layout layout = PlanOf(shape).read;
    return OnPart(collection, layout, PartOf(id, layout.nodes),
                  [&](const std::string& part) {
                    auto read =
                        store_->Read(part, id, consistency, shape.layout);
                    if (!read.ok()) return read.status();
                    row = std::move(read).value();
                    return Status::Ok();
                  });
  });
  if (!st.ok()) return st;
  return row;
}

Result<std::vector<SearchHit>> PartitionedStore::Find(
    const std::string& collection, const SearchRequest& requested,
    std::optional<Consistency> consistency) const {
  if (auto st = CheckName(collection); !st.ok()) return st;
  std::vector<SearchHit> hits;
  const Status st = Retrying(collection, [&](const CollectionShape& shape) {
    auto found = FindIn(collection, shape, requested, consistency);
    if (!found.ok()) return found.status();
    hits = std::move(found).value();
    return Status::Ok();
  });
  if (!st.ok()) return st;
  return hits;
}

Result<std::vector<SearchHit>> PartitionedStore::FindIn(
    const std::string& collection, const CollectionShape& shape,
    const SearchRequest& requested,
    std::optional<Consistency> consistency) const {
  const Layout layout = PlanOf(shape).read;
  SearchRequest request = requested;
  request.layout = shape.layout;
  if (layout.nodes == 1) {
    std::vector<SearchHit> hits;
    const Status st =
        OnPart(collection, layout, 0, [&](const std::string& part) {
          auto found = store_->Find(part, request, consistency);
          if (!found.ok()) return found.status();
          hits = std::move(found).value();
          return Status::Ok();
        });
    if (!st.ok()) return st;
    return hits;
  }
  // The row `like` is in one part only, so read it here and search the parts
  // by its vectors.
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
      request.max_column_bytes / layout.nodes * 2, uint64_t{1} << 20);
  // Fused scores depend on the other candidates, so they are known last.
  if (fused) request.min_score.reset();

  std::vector<std::vector<SearchHit>> found(layout.nodes);
  const Status st =
      ForEachPart(collection, layout, [&](size_t i, const std::string& part) {
        auto hits = store_->Find(part, request, consistency);
        if (!hits.ok()) return hits.status();
        found[i] = std::move(hits).value();
        return Status::Ok();
      });
  if (!st.ok()) return st;
  extra_searches_ += layout.nodes - 1;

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

Status PartitionedStore::Export(const std::string&, uint32_t, uint32_t,
                                uint32_t, const RowSink&) const {
  return Status::InvalidArgument("not supported");
}

Status PartitionedStore::Flush(const std::string& collection,
                               CatalogFlushStats* stats) {
  if (auto st = CheckName(collection); !st.ok()) return st;
  return Retrying(collection, [&](const CollectionShape& shape) {
    for (const Layout& layout : PlanOf(shape).write) {
      std::vector<CatalogFlushStats> each(layout.nodes);
      const Status st =
          ForEachPart(collection, layout, [&](size_t i, const std::string& p) {
            return store_->Flush(p, &each[i]);
          });
      for (const CatalogFlushStats& s : each) {
        if (stats == nullptr) break;
        stats->memtable_flush_seconds =
            std::max(stats->memtable_flush_seconds, s.memtable_flush_seconds);
        stats->index_build_seconds =
            std::max(stats->index_build_seconds, s.index_build_seconds);
      }
      if (!st.ok()) return st;
    }
    return Status::Ok();
  });
}

Status PartitionedStore::Compact(const std::string& collection) {
  if (auto st = CheckName(collection); !st.ok()) return st;
  return Retrying(collection, [&](const CollectionShape& shape) {
    // One after the other: a merge uses all cores already.
    for (const Layout& layout : PlanOf(shape).write) {
      for (size_t i = 0; i < layout.nodes; ++i) {
        const Status st = OnPart(
            collection, layout, i,
            [&](const std::string& part) { return store_->Compact(part); });
        if (!st.ok()) return st;
      }
    }
    return Status::Ok();
  });
}

UsageStats PartitionedStore::Usage() const {
  UsageStats usage = store_->Usage();
  usage.searches -= std::min(usage.searches, extra_searches_.load());
  return usage;
}

Result<CollectionStats> PartitionedStore::Statistics(
    const std::string& collection) const {
  if (auto st = CheckName(collection); !st.ok()) return st;
  CollectionStats sum;
  const Status st = Retrying(collection, [&](const CollectionShape& shape) {
    const Layout layout = PlanOf(shape).read;
    std::vector<CollectionStats> each(layout.nodes);
    const Status got =
        ForEachPart(collection, layout, [&](size_t i, const std::string& part) {
          auto stats = store_->Statistics(part);
          if (!stats.ok()) return stats.status();
          each[i] = std::move(stats).value();
          return Status::Ok();
        });
    if (!got.ok()) return got;
    sum = std::move(each[0]);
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
    return Status::Ok();
  });
  if (!st.ok()) return st;
  return sum;
}

// ---------------------------------------------------------------------------
// Changing the number of virtual nodes
// ---------------------------------------------------------------------------

Status PartitionedStore::BeginResize(const std::string& name, uint32_t nodes) {
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    if (auto st = store_->CatchUp(); !st.ok()) return st;
    const auto got = store_->Describe(name);
    if (!got.ok()) return got.status();
    const CollectionInfo& head = got.value();
    if (!head.configured()) {
      return Status::Unavailable("collection not configured");
    }
    CollectionChanges change;
    change.expected_layout = head.layout;
    change.layout = head.layout + 1;
    switch (head.resize_phase) {
      case ResizePhase::kStable:
        if (nodes == head.virtual_nodes) return Status::Ok();
        change.next_nodes = nodes;
        change.next_epoch = NewEpoch();
        change.resize_phase = ResizePhase::kCopying;
        break;
      case ResizePhase::kCopying:
        if (nodes == head.next_nodes) return Status::Ok();
        if (nodes != head.virtual_nodes) {
          return Status::Aborted("virtual_nodes is changing to " +
                                 std::to_string(head.next_nodes) + " already");
        }
        // Back to where it came from: nothing reads the new parts yet.
        change.next_nodes = 0;
        change.next_epoch = std::string();
        change.resize_phase = ResizePhase::kStable;
        break;
      case ResizePhase::kSwitched:
      case ResizePhase::kRetiring:
        if (nodes == head.next_nodes) return Status::Ok();
        return Status::Aborted("virtual_nodes is changing to " +
                               std::to_string(head.next_nodes) +
                               ", which cannot be stopped any more");
      case ResizePhase::kTidying:
        if (nodes == head.virtual_nodes) return Status::Ok();
        return Status::Aborted(
            "virtual_nodes has just changed, and the old parts are still "
            "being removed; try again");
    }
    const auto changed = store_->UpdateCollection(name, change);
    if (changed.status().code() == StatusCode::kAborted) continue;
    if (!changed.ok()) return changed.status();
    if (head.resize_phase == ResizePhase::kCopying) {
      // What fails here is left to the worker.
      (void)Tidy(store_->ListCollections(), name);
    }
    Wake();
    return Status::Ok();
  }
  return Status::Aborted("the collection is being changed; try again");
}

// The steps, in the order of docs/consistency.md. Each is a compare-and-set of
// the head or can be repeated, so after a crash, or next to another node that
// does the same, this goes on from what the head says. g is the generation of
// the head; requests that know an older one are refused by the parts and by
// the head.
//
//   head says      g    writes go to      reads use
//   stable         g    old               old
//   copying        g+1  old and new       old
//   switched       g+2  new, old if it    new
//                       still takes them
//   retiring       *    same as switched new
//   tidying             new               new
//   stable              new               new
// * The unsplit head uses an extra generation to fence its own replicas.
Status PartitionedStore::Resize(const std::string& name) {
  const auto reached = [&](int step) {
    return !stopping_ &&
           (!options_.before_step || options_.before_step(name, step));
  };
  const Status paused = Status::Cancelled("the change of virtual nodes waits");
  for (;;) {
    if (auto st = store_->CatchUp(); !st.ok()) return st;
    const auto got = store_->Describe(name);
    if (Missing(got.status())) return Status::Ok();  // dropped
    if (!got.ok()) return got.status();
    const CollectionInfo& head = got.value();
    const Layout old{head.epoch, head.virtual_nodes};
    const Layout next{head.next_epoch, head.next_nodes};
    const uint32_t g = head.layout;
    CollectionChanges change;  // of the head
    change.expected_layout = g;
    change.layout = g + 1;
    CollectionChanges fence;  // of parts
    switch (head.resize_phase) {
      case ResizePhase::kStable:
        return Status::Ok();
      case ResizePhase::kCopying: {
        // 1. The new parts, which the writes of this phase need.
        if (!reached(1)) return paused;
        if (auto st = MakeParts(head, next, /*filling=*/true); !st.ok()) {
          return st;
        }
        // 2. No request that knows less than this phase can write to the old
        // parts any more: such a write would go to them alone. Of a
        // collection that is not split, the head's own generation does that.
        if (!reached(2)) return paused;
        if (!old.epoch.empty()) {
          if (auto st = MakeParts(head, old, /*filling=*/false); !st.ok()) {
            return st;
          }
          fence.layout = g;
          if (auto st = SetOnParts(name, old, fence); !st.ok()) return st;
        }
        // 3. Every row to the part of its id, as it is stored. Writes go to
        // both layouts meanwhile, and the newer version wins.
        if (!reached(3)) return paused;
        if (auto st = Copy(name, old, next, g); !st.ok()) return st;
        // 4. Reads change over. Those that do not know yet still find
        // everything in the old parts.
        if (!reached(4)) return paused;
        change.resize_phase = ResizePhase::kSwitched;
        break;
      }
      case ResizePhase::kSwitched:
      case ResizePhase::kRetiring: {
        // 5. Reads that do not know of the switch are refused, and with them
        // the writes to the old parts.
        if (!reached(5)) return paused;
        uint32_t retired_at = g + 1;
        if (old.epoch.empty()) {
          // The unsplit head was itself the old layout. Propagate its fence
          // while coordinators still write to both layouts.
          if (head.resize_phase == ResizePhase::kSwitched) {
            change.resize_phase = ResizePhase::kRetiring;
            break;
          }
          retired_at = g;
        } else {
          fence.layout = retired_at;
          if (auto st = SetOnParts(name, old, fence); !st.ok()) return st;
        }
        // A metadata vote alone does not teach the data replicas the fence.
        if (auto st = ConfirmParts(name, old, retired_at); !st.ok()) return st;
        // 6. The new layout is the only one.
        if (!reached(6)) return paused;
        change.virtual_nodes = next.nodes;
        change.epoch = next.epoch;
        change.next_nodes = 0;
        change.next_epoch = std::string();
        change.resize_phase = ResizePhase::kTidying;
        break;
      }
      case ResizePhase::kTidying: {
        // 7. The parts are full: copies that are still on their way are
        // refused from now on, and deletes may be forgotten again.
        if (!reached(7)) return paused;
        fence.layout = g;
        fence.resize_phase = ResizePhase::kStable;
        if (auto st = SetOnParts(name, old, fence); !st.ok()) return st;
        // 8. What the old layout had.
        if (!reached(8)) return paused;
        if (auto st = EmptyHead(name, g); !st.ok()) return st;
        if (!reached(9)) return paused;
        if (auto st = Tidy(store_->ListCollections(), name); !st.ok()) {
          return st;
        }
        if (!reached(10)) return paused;
        change.resize_phase = ResizePhase::kStable;
        break;
      }
    }
    const auto changed = store_->UpdateCollection(name, change);
    // Aborted: somebody else took the step.
    if (!changed.ok() && changed.status().code() != StatusCode::kAborted) {
      return changed.status();
    }
  }
}

Status PartitionedStore::Copy(const std::string& name, const Layout& from,
                              const Layout& to, uint32_t generation) const {
  WriteOptions raw;
  raw.raw = true;
  raw.layout = generation;
  raw.consistency = Consistency::kEachQuorum;
  const RowSink sink = [&](std::vector<Row> rows) {
    if (stopping_) return Status::Cancelled("shutting down");
    std::vector<std::vector<Row>> by_part(to.nodes);
    for (Row& row : rows) {
      by_part[PartOf(row.id, to.nodes)].push_back(std::move(row));
    }
    for (size_t i = 0; i < to.nodes; ++i) {
      if (by_part[i].empty()) continue;
      const Status st = OnPart(name, to, i, [&](const std::string& part) {
        return store_->Write(part, by_part[i], raw);
      });
      if (!st.ok()) return st;
    }
    return Status::Ok();
  };
  for (size_t i = 0; i < from.nodes; ++i) {
    const std::string part = PartName(name, from, i);
    const auto stats = store_->Statistics(part);
    if (!stats.ok()) return stats.status();
    const auto pieces = static_cast<uint32_t>(std::min<size_t>(
        stats.value().vectors_estimate / kPieceRows + 1, kMaxPieces));
    for (uint32_t piece = 0; piece < pieces; ++piece) {
      const Status st = store_->Export(part, piece, pieces, generation, sink);
      if (!st.ok()) return st;
    }
  }
  // With their indexes built, so that searches are not slower after the
  // switch. Only that: what fails here does no harm.
  (void)ForEachPart(name, to, [&](size_t, const std::string& part) {
    return store_->Flush(part);
  });
  return Status::Ok();
}

Status PartitionedStore::EmptyHead(const std::string& name,
                                   uint32_t generation) const {
  const auto stats = store_->Statistics(name);
  if (!stats.ok()) return stats.status();
  if (stats.value().vectors_estimate == 0) return Status::Ok();
  WriteOptions raw;
  raw.raw = true;
  raw.layout = generation;
  raw.consistency = Consistency::kEachQuorum;
  const RowSink sink = [&](std::vector<Row> rows) {
    if (stopping_) return Status::Cancelled("shutting down");
    std::vector<Row> deletes;
    for (const Row& row : rows) {
      if (row.tombstone) continue;
      // Newer than the row, and the same whoever does this.
      Row& gone = deletes.emplace_back();
      gone.id = row.id;
      gone.timestamp = row.timestamp;
      gone.version = ~Version{0};
      gone.tombstone = true;
    }
    return deletes.empty() ? Status::Ok()
                           : store_->Write(name, std::move(deletes), raw);
  };
  const auto pieces = static_cast<uint32_t>(std::min<size_t>(
      stats.value().vectors_estimate / kPieceRows + 1, kMaxPieces));
  for (uint32_t piece = 0; piece < pieces; ++piece) {
    const Status st = store_->Export(name, piece, pieces, generation, sink);
    if (!st.ok()) return st;
  }
  // Frees the room. The deletes are final without it.
  (void)store_->Compact(name);
  return Status::Ok();
}

Status PartitionedStore::Tidy(const std::vector<CollectionInfo>& all,
                              const std::string& only) const {
  std::map<std::string, const CollectionInfo*> heads;
  for (const CollectionInfo& info : all) {
    if (!IsPart(info.name)) heads[info.name] = &info;
  }
  for (const CollectionInfo& part : all) {
    if (!IsPart(part.name)) continue;
    const std::string name = part.name.substr(0, part.name.find(kSeparator));
    if (!only.empty() && name != only) continue;
    const std::string rest = part.name.substr(name.size() + 1);
    const std::string epoch = rest.substr(0, rest.find(kSeparator));
    const auto named = [&](const CollectionInfo& head) {
      return head.epoch == epoch || head.next_epoch == epoch;
    };
    if (const auto it = heads.find(name);
        it != heads.end() && named(*it->second)) {
      continue;
    }
    // The list may lack what is new. A head names an epoch before its parts
    // are made, so without it nobody will need this one. Only if that is
    // really so, and not just what this node has heard.
    if (auto st = store_->CatchUp(); !st.ok()) return st;
    const auto now = store_->Describe(name);
    const bool gone =
        now.ok() ? now.value().layout >= part.layout && !named(now.value())
                 : Missing(now.status());
    if (gone) (void)store_->DropCollection(part.name);
  }
  return Status::Ok();
}

bool PartitionedStore::Leads() const {
  const auto cluster = store_->Cluster();
  if (!cluster) return true;
  // The same node for everybody who sees the same nodes; if two think that it
  // is them, both do the same steps.
  const std::string* lowest = nullptr;
  for (const NodeState& node : cluster->nodes) {
    if (node.up && (lowest == nullptr || node.id < *lowest)) lowest = &node.id;
  }
  return lowest != nullptr && *lowest == cluster->node_id;
}

Status PartitionedStore::Work() {
  std::lock_guard one(work_mu_);
  if (!Leads()) return Status::Ok();
  const std::vector<CollectionInfo> all = store_->ListCollections();
  Status first;
  for (const CollectionInfo& info : all) {
    if (IsPart(info.name) || info.resize_phase == ResizePhase::kStable) {
      continue;
    }
    const Status st = Resize(info.name);
    if (!st.ok() && first.ok()) first = st;
  }
  // Again: the list above may be older than the steps just taken.
  const Status st = Tidy(store_->ListCollections());
  return first.ok() ? st : first;
}

void PartitionedStore::Wake() const {
  {
    std::lock_guard lock(wake_mu_);
    work_waiting_ = true;
  }
  wake_.notify_all();
}

void PartitionedStore::WorkerLoop() {
  for (;;) {
    (void)Work();
    std::unique_lock lock(wake_mu_);
    wake_.wait_for(lock, std::chrono::milliseconds(options_.poll_ms),
                   [&] { return stop_ || work_waiting_; });
    if (stop_) return;
    work_waiting_ = false;
  }
}

}  // namespace aster
