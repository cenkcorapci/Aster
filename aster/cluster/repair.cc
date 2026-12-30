// What happens without anybody asking: heartbeats, joining, moving copies to
// other nodes, and comparing copies with each other. One thread per other node
// sends heartbeats, and one more does the rest (MaintenanceLoop). Moves follow
// tla/AsterCluster.tla and purging deletes tla/AsterTombstones.tla;
// docs/consistency.md explains both.

#include <algorithm>
#include <chrono>
#include <random>

#include "aster/cluster/cluster_catalog.h"
#include "aster/cluster/purge_bounds.h"
#include "aster/core/hash.h"
#include "aster/metrics/metrics.h"

namespace aster::cluster {
namespace {

constexpr auto kHeartbeat = std::chrono::seconds(1);
constexpr auto kHeartbeatTime = std::chrono::milliseconds(1500);
// Between two looks for work, unless Wake() ends it.
constexpr auto kPause = std::chrono::milliseconds(250);
// Rows to compare, and to send, at a time.
constexpr size_t kChunkRows = 100'000;
constexpr size_t kPushRows = 500;
constexpr size_t kPushBytes = size_t{4} << 20;
// Longer than any request lasts.
constexpr uint64_t kMaxTimeoutMs = 60'000;

size_t BucketOf(std::string_view id) {
  // The upper 12 bits: one of 4096 buckets, see kBuckets.
  return static_cast<size_t>(Hash64(id) >> 52);
}

}  // namespace

uint64_t WallMs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

uint64_t RandomBits() {
  thread_local std::mt19937_64 rng = [] {
    std::random_device device;
    std::seed_seq seed{device(), device(), device(), device()};
    return std::mt19937_64(seed);
  }();
  return rng();
}

std::vector<Bucket> DigestOf(const Db& db, Timestamp purge_before) {
  std::vector<Bucket> buckets(kBuckets);
  db.ForEachRow([&](std::string_view id, const RowStamp& stamp,
                    bool tombstone) {
    // Another replica may have forgotten it already.
    if (tombstone && stamp.timestamp < purge_before) return;
    Bucket& bucket = buckets[BucketOf(id)];
    const uint64_t numbers[] = {stamp.timestamp, stamp.version,
                                uint64_t{tombstone}};
    // Added up, so that the order of the rows does not matter.
    bucket.digest += Hash64(
        {reinterpret_cast<const char*>(numbers), sizeof(numbers)}, Hash64(id));
    ++bucket.rows;
  });
  return buckets;
}

std::unordered_map<RowId, RowVersion> VersionsOf(
    const Db& db, const std::vector<bool>& buckets, Timestamp purge_before) {
  std::unordered_map<RowId, RowVersion> versions;
  db.ForEachRow(
      [&](std::string_view id, const RowStamp& stamp, bool tombstone) {
        if (!buckets[BucketOf(id)]) return;
        versions[RowId(id)] = {stamp, tombstone,
                               tombstone && stamp.timestamp < purge_before};
      });
  return versions;
}

Result<NodeAddress> ParseNode(const std::string& text) {
  const auto bad = [&](const char* why) {
    return Status::InvalidArgument("cluster node \"" + text + "\": " + why);
  };
  const size_t equals = text.find('=');
  const size_t colon = text.rfind(':');
  if (equals == std::string::npos || colon == std::string::npos ||
      colon < equals) {
    return bad("expected id=host:port");
  }
  NodeAddress node;
  node.id = text.substr(0, equals);
  node.host = text.substr(equals + 1, colon - equals - 1);
  if (node.host.size() > 2 && node.host.front() == '[' &&
      node.host.back() == ']') {  // IPv6
    node.host = node.host.substr(1, node.host.size() - 2);
  }
  if (!Catalog::ValidateName(node.id).ok()) return bad("invalid id");
  if (node.host.empty()) return bad("host missing");
  const std::string port = text.substr(colon + 1);
  uint32_t number = 0;
  for (char c : port) {
    if (c < '0' || c > '9' || number > 65535) return bad("invalid port");
    number = number * 10 + static_cast<uint32_t>(c - '0');
  }
  if (port.empty() || number > 65535) return bad("invalid port");
  node.port = static_cast<uint16_t>(number);
  return node;
}

// ---------------------------------------------------------------------------
// Life cycle
// ---------------------------------------------------------------------------

ClusterCatalog::ClusterCatalog(ClusterOptions options)
    : options_(std::move(options)),
      self_(options_.node_id),
      bounds_(std::make_shared<PurgeBounds>()) {}

Result<std::unique_ptr<ClusterCatalog>> ClusterCatalog::Open(
    ClusterOptions options, Catalog::Options local) {
  const auto bad = [](const std::string& why) {
    return Status::InvalidArgument("cluster: " + why);
  };
  std::set<std::string> ids, addresses;
  bool found = false;
  for (const NodeAddress& node : options.nodes) {
    if (!ids.insert(node.id).second) return bad("node " + node.id + " twice");
    if (node.port != 0 &&
        !addresses.insert(node.host + ":" + std::to_string(node.port)).second) {
      return bad("two nodes with address " + node.host + ":" +
                 std::to_string(node.port));
    }
    found = found || node.id == options.node_id;
  }
  if (options.nodes.size() > 64) return bad("more than 64 nodes");
  if (options.node_id.empty()) return bad("node_id missing");
  if (!found) return bad("node " + options.node_id + " is not among the nodes");
  for (const std::string& node : options.leaving) {
    if (ids.erase(node) == 0) return bad("leaving node " + node + " unknown");
  }
  if (ids.empty()) return bad("all nodes are leaving");
  if (options.key.empty()) {
    return bad("an API key is required, the same on all nodes");
  }
  if (options.replication_factor < 1 || options.replication_factor > 64) {
    return bad("replication_factor must be between 1 and 64");
  }
  if (options.request_timeout_ms < 100 ||
      options.request_timeout_ms > kMaxTimeoutMs) {
    return bad("request_timeout_ms must be between 100 and 60000");
  }
  if (options.repair_interval_ms == 0) {
    return bad("the repair interval must not be 0");
  }
  std::unique_ptr<ClusterCatalog> catalog(
      new ClusterCatalog(std::move(options)));
  if (auto st = catalog->Start(std::move(local)); !st.ok()) return st;
  return catalog;
}

Status ClusterCatalog::Start(Catalog::Options local) {
  uint16_t port = 0;
  for (const NodeAddress& node : options_.nodes) {
    node_ids_.push_back(node.id);
    if (node.id == self_) port = node.port;
  }
  state_path_ = local.data_dir + "/CLUSTER";
  local.purge_tombstones_before = [bounds = bounds_](const std::string& name) {
    return bounds->Get(name);
  };
  auto opened = Catalog::Open(std::move(local));
  if (!opened.ok()) return opened.status();
  local_ = std::move(opened).value();
  if (auto st = Load(); !st.ok()) return st;
  // From its first start, the directory belongs to this node.
  if (auto st = Save(); !st.ok()) return st;

  InternodeServer::Options server;
  server.host = options_.host;
  server.port = port;
  server.node_id = self_;
  server.key = options_.key;
  server_ = std::make_unique<InternodeServer>(
      server, [this](uint8_t op, std::string_view payload) {
        return Handle(op, payload);
      });
  for (const NodeAddress& node : options_.nodes) {
    if (node.id == self_) continue;
    peers_.push_back(std::make_unique<Peer>(
        Peer::Options{self_, node.id, node.host, node.port, options_.key}));
    states_[node.id] = {node.id, peers_.back()->address(), false, false,
                        false,   "no contact yet"};
  }
  if (auto st = server_->Start(); !st.ok()) return st;
  for (const auto& peer : peers_) {
    threads_.emplace_back([this, p = peer.get()] {
      while (!Stopping()) {
        Heartbeat(*p);
        std::unique_lock lock(wake_mu_);
        wake_.wait_for(lock, kHeartbeat, [&] { return Stopping(); });
      }
    });
  }
  threads_.emplace_back([this] { MaintenanceLoop(); });
  return Status::Ok();
}

ClusterCatalog::~ClusterCatalog() {
  {
    std::lock_guard lock(wake_mu_);
    stop_.store(true);
  }
  wake_.notify_all();
  // Ends what is being waited for. No thread uses peers_ itself after this.
  for (const auto& peer : peers_) peer->set_up(false);
  for (std::thread& thread : threads_) thread.join();
  if (server_ != nullptr) server_->Stop();
  peers_.clear();
}

void ClusterCatalog::Wake() const {
  {
    std::lock_guard lock(wake_mu_);
    work_waiting_ = true;
  }
  wake_.notify_all();
}

bool ClusterCatalog::Ready() const {
  std::lock_guard lock(mu_);
  if (!joined_) return false;
  // Whoever restarts nodes one after the other goes on to the next when this
  // one is ready, so it must be of use to the others by then. Later on, it
  // stays ready without them, for requests that need no majority.
  if (met_.size() + 1 < node_ids_.size() &&
      (met_.size() + 1 < Quorum(node_ids_.size()) ||
       Clock::now() <
           started_ + std::chrono::milliseconds(options_.introduction_ms))) {
    return false;
  }
  for (const auto& [_, entry] : entries_) {
    const Record& record = *entry->known;
    if (record.dropped || !Contains(record.replicas, self_)) continue;
    if (!entry->copy.applied || !entry->copy.complete) return false;
  }
  return true;
}

std::optional<ClusterState> ClusterCatalog::Cluster() const {
  const bool ready = Ready();
  ClusterState state;
  state.node_id = self_;
  std::lock_guard lock(mu_);
  for (const NodeAddress& node : options_.nodes) {
    if (node.id != self_) {
      state.nodes.push_back(states_.at(node.id));
      continue;
    }
    state.nodes.push_back({node.id, node.host + ":" + std::to_string(node.port),
                           true, true, ready, join_error_});
  }
  return state;
}

// ---------------------------------------------------------------------------
// Heartbeats
// ---------------------------------------------------------------------------

void ClusterCatalog::Heartbeat(Peer& peer) {
  Reply reply;
  // A single lost answer does not make a node count as down.
  for (int attempt = 0; attempt < 2 && !Stopping(); ++attempt) {
    reply = peer.Call(kPing, {}, Clock::now() + kHeartbeatTime,
                      /*even_if_down=*/true);
    if (reply.ok()) break;
  }
  if (Stopping()) return;
  Reader in(reply.body);
  // All false and 0 if there was no answer.
  const bool joined = in.Bool();
  const bool ready = in.Bool();
  const uint64_t digest = in.U64();
  if (reply.ok()) peer.set_level(in.More() ? in.U32() : 0);
  bool was_up = false;
  bool behind = false;
  Writer payload;
  int64_t up = 1;
  {
    std::lock_guard lock(mu_);
    NodeState& state = states_[peer.id()];
    was_up = state.up;
    if (reply.ok()) met_.insert(peer.id());
    state.up = reply.ok();
    state.ready = reply.ok() && joined && ready;
    state.error = reply.ok() ? (joined ? "" : "joining the cluster")
                             : reply.status.message();
    for (const auto& [_, other] : states_) up += other.up ? 1 : 0;
    if (was_up && !reply.ok()) {
      // It misses writes from now on, whoever sends them.
      for (const auto& [_, entry] : entries_) {
        if (entry->known->Has(self_) && entry->known->Has(peer.id())) {
          entry->dirty.insert(peer.id());
        }
      }
    }
    const uint64_t mine = RecordsDigestLocked();
    behind = reply.ok() && joined && joined_ && digest != mine;
    payload.U64(mine);
    payload.Bool(false);
  }
  MetricsRegistry::Instance().Gauge("cluster_nodes_up").Set(up);
  peer.set_up(reply.ok());
  if (reply.ok() && !was_up) Wake();
  // The other node knows different records. Some may be news here.
  if (!behind) return;
  const Reply records = peer.Call(kRecords, payload.str(), Deadline());
  if (records.ok() && Reader(records.body).Bool()) LearnAll(records.body);
}

// ---------------------------------------------------------------------------
// Maintenance
// ---------------------------------------------------------------------------

void ClusterCatalog::MaintenanceLoop() {
  bool joined = false;
  {
    std::lock_guard lock(mu_);
    joined = joined_;
  }
  while (!Stopping()) {
    if (!joined) {
      joined = TryJoin();
      if (joined) continue;
    } else if (Maintain()) {
      continue;
    }
    std::unique_lock lock(wake_mu_);
    wake_.wait_for(lock, kPause, [&] { return Stopping() || work_waiting_; });
    work_waiting_ = false;
  }
}

bool ClusterCatalog::Maintain() {
  bool more = false;
  for (const EntryPtr& entry : Entries()) {
    if (Stopping()) return false;
    more = MaintainCollection(entry) || more;
  }
  return more;
}

// In this order, and only as far as each step allows:
//   1. make the files follow the record, if a crash or an error prevented it;
//   2. copy from enough others, if the copy here is not complete;
//   3. end a move whose new copies are ready, or that cannot succeed;
//   4. begin one if the collection belongs elsewhere;
//   5. compare with the other copies those that are marked or due.
// The record may change at any time. Each step checks that the stage is still
// the one it began with before it stores what it did.
bool ClusterCatalog::MaintainCollection(const EntryPtr& entry) {
  RecordPtr record;
  Copy copy;
  std::set<std::string> pulled;
  const auto look = [&] {
    std::lock_guard lock(mu_);
    record = entry->known;
    copy = entry->copy;
    pulled = entry->pulled;
  };
  look();
  if (record->seq == 0) return false;
  if (!copy.applied) {
    const Gate::Closed closed(entry->gate);
    if (!Apply(*entry).ok()) return false;  // tries again after a pause
    look();
  }
  if (!record->Has(self_) || !record->info.configured()) return false;
  const auto up = [&](const std::string& node) {
    if (node == self_) return true;
    const Peer* const peer = FindPeer(node);
    return peer != nullptr && peer->up();
  };
  const auto same_stage = [&] {  // needs mu_
    return !entry->known->LaterThan(*record);
  };

  if (record->moving() ? !copy.ready : !copy.complete) {
    // tla/AsterCluster.tla: Pull. From more nodes than needed if they are
    // there: a write with consistency "one" may be on a single one.
    //
    // Not yet if this node has just started. It may have lost its disk, and
    // with it a write that another node has yet to get but that counts what
    // was acknowledged here. By then such a write has failed.
    if (Clock::now() <
        started_ + std::chrono::milliseconds(options_.request_timeout_ms)) {
      return false;
    }
    bool waiting = false;
    for (const std::string& node : record->replicas) {
      if (Stopping()) return false;
      if (node == self_ || pulled.count(node) > 0 || !up(node)) continue;
      const Status st = Sync(entry, record, node, /*both=*/false);
      if (st.ok()) {
        pulled.insert(node);
      } else if (st.code() == StatusCode::kUnavailable) {
        waiting = true;
      }
    }
    const size_t quota = Quota(record->replicas.size());
    {
      std::lock_guard lock(mu_);
      if (!same_stage()) return true;
      entry->pulled = pulled;
      const size_t own = entry->copy.complete ? 1 : 0;
      if (waiting || pulled.size() + own < quota) return false;
      if (record->moving()) entry->copy.ready = true;
      if (Contains(record->replicas, self_) && pulled.size() >= quota) {
        entry->copy.complete = true;
      }
    }
    // Forgetting this in a crash only means copying again.
    (void)Save();
    look();
  }

  // One of the nodes that have it sees to moves. Several may think that it is
  // them; since records change by compare-and-set, only one succeeds.
  std::vector<std::string> members = record->Members();
  std::sort(members.begin(), members.end());
  const auto first_up = std::find_if(members.begin(), members.end(), up);
  const bool leads = first_up != members.end() && *first_up == self_;
  if (record->moving()) {
    if (!leads) return false;
    const bool lost = std::any_of(
        record->target.begin(), record->target.end(),
        [&](const std::string& node) { return !Contains(node_ids_, node); });
    const auto end_move = [&](bool give_up) {
      return Propose(record->name,
                     [&](const Record& current) -> Result<Record> {
                       if (!current.moving() || current.LaterThan(*record) ||
                           record->LaterThan(current)) {
                         return Status::Unavailable("changed meanwhile");
                       }
                       Record next = current;
                       if (!give_up) next.replicas = std::move(next.target);
                       next.target.clear();
                       ++next.stage;
                       return next;
                     })
          .ok();
    };
    // A node that was taken off the list will never have its copy. Later, the
    // collection moves to other nodes instead.
    if (lost) return end_move(/*give_up=*/true);
    Writer payload;
    Encode(*record, &payload);
    const std::vector<Answer> answers =
        AskAll(kState, payload.Take(), record->target, record->target.size(),
               Deadline(), [&](const std::vector<Answer>& got) {
                 return got.size() == record->target.size();
               });
    if (LearnFrom(answers)) return true;
    const bool all_ready =
        answers.size() == record->target.size() &&
        std::all_of(answers.begin(), answers.end(), [](const Answer& answer) {
          Reader in(answer.reply.body);
          (void)in.Bool();
          return answer.reply.ok() && in.Bool();
        });
    if (!all_ready) return false;
    return end_move(/*give_up=*/false);
  }
  if (Record next = *record; leads && Rearrange(&next).ok() && next.moving()) {
    return Propose(record->name,
                   [&](const Record& current) -> Result<Record> {
                     Record moved = current;
                     if (auto st = Rearrange(&moved); !st.ok()) return st;
                     if (!moved.moving() || current.moving()) {
                       return Status::Unavailable("changed meanwhile");
                     }
                     return moved;
                   })
        .ok();
  }

  if (!copy.complete) return false;
  for (const std::string& node : record->replicas) {
    if (Stopping()) return false;
    if (node == self_ || !up(node)) continue;
    {
      std::lock_guard lock(mu_);
      if (!same_stage()) return true;
      const auto last = entry->synced.find(node);
      if (entry->dirty.count(node) == 0 && last != entry->synced.end() &&
          WallMs() < last->second + options_.repair_interval_ms) {
        continue;
      }
      // What fails from now on marks it again.
      entry->dirty.erase(node);
    }
    // The time from before: rows that come during the comparison may not be in
    // it.
    const uint64_t begin = WallMs();
    const Status st = Sync(entry, record, node, /*both=*/true);
    std::lock_guard lock(mu_);
    if (!same_stage()) return true;
    if (st.ok()) {
      entry->synced[node] = begin;
    } else {
      entry->dirty.insert(node);
    }
  }
  UpdatePurgeBound(record->name, *entry);
  return false;
}

// tla/AsterTombstones.tla: a delete that this node had before it was compared
// with every other replica is on all of them.
void ClusterCatalog::UpdatePurgeBound(const std::string& name, Entry& entry) {
  std::lock_guard lock(mu_);
  const Record& record = *entry.known;
  uint64_t oldest = WallMs();
  bool all = entry.copy.complete && !record.moving() &&
             Contains(record.replicas, self_);
  for (const std::string& node : record.replicas) {
    if (node == self_) continue;
    const auto it = entry.synced.find(node);
    if (it == entry.synced.end()) {
      all = false;
      break;
    }
    oldest = std::min(oldest, it->second);
  }
  // Requests that are older than the delete must be over as well.
  all = all && entry.late_tombstone < oldest &&
        entry.late_tombstone +
                std::min(2 * kMaxTimeoutMs, options_.tombstone_margin_ms) <
            WallMs();
  bounds_->Set(name, all && oldest > options_.tombstone_margin_ms
                         ? (oldest - options_.tombstone_margin_ms) * 1000
                         : 0);
}

// Compares digests of buckets, lists the rows of buckets that differ, and
// copies the newer version of each. Works on some buckets at a time, so that
// the lists stay small. Rows that change meanwhile do no harm: only newer
// versions replace others.
Status ClusterCatalog::Sync(const EntryPtr& entry, const RecordPtr& record,
                            const std::string& node, bool both) {
  const auto deadline = [] {
    return Clock::now() + std::chrono::milliseconds(kMaxTimeoutMs);
  };
  const auto ask = [&](Op op, const Writer& payload,
                       std::string* body) -> Status {
    if (Stopping()) return Status::Unavailable("shutting down");
    Reply reply = Ask(node, op, payload.str(), deadline());
    if (reply.stale) {
      (void)LearnFrom({Answer{node, reply}});
      return Status::Unavailable("the collection moved");
    }
    *body = std::move(reply.body);
    return reply.status;
  };
  // Uses the copy here, as long as it belongs to `record`.
  const auto with_copy = [&](const std::function<Status(Db&)>& use) -> Status {
    Hold hold;
    Reply refused;
    if (!Admit(*record, &hold, &refused)) {
      return Status::Unavailable("the collection moved");
    }
    const auto db = local_->Open(record->name);
    if (!db.ok()) return Status::Unavailable(db.status().message());
    return use(*db.value());
  };
  const std::string& name = record->name;

  Writer about;
  Encode(*record, &about);
  std::string body;
  if (auto st = ask(kDigest, about, &body); !st.ok()) return st;
  Reader digest(body);
  if (!digest.Bool() && !both) {
    return Status::NotFound("node " + node + " is not complete either");
  }
  std::vector<Bucket> theirs(kBuckets);
  for (Bucket& bucket : theirs) {
    bucket.digest = digest.U64();
    bucket.rows = digest.U32();
  }
  if (!digest.Done()) return Status::Internal("malformed answer");
  std::vector<Bucket> mine;
  if (auto st = with_copy([&](Db& db) {
        mine = DigestOf(db, bounds_->Get(name));
        return Status::Ok();
      });
      !st.ok()) {
    return st;
  }

  // Takes buckets that differ until they have about kChunkRows rows.
  for (size_t next = 0; next < kBuckets;) {
    std::vector<bool> buckets(kBuckets);
    std::string bits(kBuckets / 8, '\0');
    size_t rows = 0;
    bool any = false;
    for (; next < kBuckets && rows < kChunkRows; ++next) {
      if (mine[next] == theirs[next]) continue;
      any = true;
      rows += std::max(mine[next].rows, theirs[next].rows);
      buckets[next] = true;
      bits[next / 8] = static_cast<char>(static_cast<uint8_t>(bits[next / 8]) |
                                         (1u << (next % 8)));
    }
    if (!any) break;
    Writer payload;
    Encode(*record, &payload);
    payload.Bytes(bits);
    if (auto st = ask(kList, payload, &body); !st.ok()) return st;
    std::unordered_map<RowId, RowVersion> there, here;
    Reader list(body);
    const uint32_t n = list.Count(22);
    for (uint32_t i = 0; i < n; ++i) {
      RowId id = list.String();
      RowVersion version;
      version.stamp.timestamp = list.U64();
      version.stamp.version = list.U64();
      version.tombstone = list.Bool();
      version.forgettable = list.Bool();
      there.emplace(std::move(id), version);
    }
    if (!list.Done()) return Status::Internal("malformed answer");
    if (auto st = with_copy([&](Db& db) {
          here = VersionsOf(db, buckets, bounds_->Get(name));
          return Status::Ok();
        });
        !st.ok()) {
      return st;
    }

    // A delete that all replicas know of is not brought back to one that has
    // forgotten it.
    std::vector<RowId> get, give;
    for (const auto& [id, version] : there) {
      const auto it = here.find(id);
      if (it == here.end() ? !version.forgettable
                           : NewerThan(version.stamp, it->second.stamp)) {
        get.push_back(id);
      }
    }
    for (const auto& [id, version] : here) {
      if (!both) break;
      const auto it = there.find(id);
      if (it == there.end() ? !version.forgettable
                            : NewerThan(version.stamp, it->second.stamp)) {
        give.push_back(id);
      }
    }
    MetricsRegistry::Instance()
        .Counter("repaired_rows_total")
        .Inc(get.size() + give.size());

    for (size_t i = 0; i < get.size(); i += kPushRows) {
      if (Stopping()) return Status::Unavailable("shutting down");
      const std::vector<RowId> ids(
          get.begin() + static_cast<std::ptrdiff_t>(i),
          get.begin() +
              static_cast<std::ptrdiff_t>(std::min(i + kPushRows, get.size())));
      auto fetched = FetchRows(*record, node, ids, deadline());
      if (!fetched.ok()) return fetched.status();
      Writer merge;
      Encode(*record, &merge);
      // No row was timed by this request; see ApplyRows.
      merge.U64(0);
      EncodeRows(fetched.value(), &merge);
      const Reply merged = Handle(kMerge, merge.str());
      if (!merged.ok()) {
        return merged.status.ok() ? Status::Unavailable("the collection moved")
                                  : merged.status;
      }
    }
    for (size_t i = 0; i < give.size();) {
      std::vector<Row> some;
      if (auto st = with_copy([&](Db& db) {
            for (size_t bytes = 0; i < give.size() && bytes < kPushBytes &&
                                   some.size() < kPushRows;
                 ++i) {
              Row row = db.GetRaw(give[i]);
              if (row.id.empty()) continue;
              bytes += row.vector.size() * sizeof(float) + row.metadata.size() +
                       row.fields.size();
              some.push_back(std::move(row));
            }
            return Status::Ok();
          });
          !st.ok()) {
        return st;
      }
      Writer merge;
      Encode(*record, &merge);
      merge.U64(0);
      EncodeRows(some, &merge);
      if (auto st = ask(kMerge, merge, &body); !st.ok()) return st;
    }
  }
  std::lock_guard lock(mu_);
  return entry->known->LaterThan(*record)
             ? Status::Unavailable("the collection moved")
             : Status::Ok();
}

}  // namespace aster::cluster
