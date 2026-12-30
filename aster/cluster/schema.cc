// Records of collections: what every node knows, how a majority agrees on
// changes, and how a node with an empty disk catches up.
//
// A change is one round of CASPaxos, with the name of the collection as the
// key: a majority promises to ignore earlier rounds and tells what it accepted
// last; the change is applied to the latest of that; a majority accepts the
// result. Nodes then learn it, from the proposer, from any request about the
// collection, or by comparing notes in heartbeats. See docs/consistency.md,
// "Why collections can move while in use".

#include <algorithm>
#include <fstream>
#include <random>
#include <sstream>

#include "aster/cluster/cluster_catalog.h"
#include "aster/core/hash.h"
#include "aster/storage/atomic_file.h"

namespace aster::cluster {
namespace {

constexpr std::string_view kStateHeader = "ASTER-CLUSTER-1\n";
// How long a change keeps trying while too few nodes answer.
constexpr auto kPatience = std::chrono::seconds(3);

bool EqualIgnoringCase(const std::string& a, const std::string& b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
    const auto lower = [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return lower(x) == lower(y);
  });
}

std::string Encoded(const Record& record) {
  Writer out;
  Encode(record, &out);
  return out.Take();
}

Status Joining() {
  return Status::Unavailable("this node is joining the cluster");
}

}  // namespace

ClusterCatalog::EntryPtr ClusterCatalog::GetEntry(
    const std::string& name) const {
  std::lock_guard lock(mu_);
  EntryPtr& entry = entries_[name];
  if (entry == nullptr) {
    entry = std::make_shared<Entry>();
    Record none;
    none.name = name;
    none.info.name = name;
    entry->known = std::make_shared<KnownRecord>(std::move(none));
  }
  return entry;
}

std::vector<ClusterCatalog::EntryPtr> ClusterCatalog::Entries() const {
  std::lock_guard lock(mu_);
  std::vector<EntryPtr> out;
  out.reserve(entries_.size());
  for (const auto& [_, entry] : entries_) out.push_back(entry);
  return out;
}

RecordPtr ClusterCatalog::Known(const std::string& name) const {
  std::lock_guard lock(mu_);
  const auto it = entries_.find(name);
  return it == entries_.end() ? nullptr : it->second->known;
}

Result<RecordPtr> ClusterCatalog::Lookup(const std::string& name) const {
  {
    std::lock_guard lock(mu_);
    if (!joined_) return Joining();
  }
  RecordPtr known = Known(name);
  // It may have been created on another node just now. A record that does exist
  // here may be outdated; the copies will say so.
  if (known == nullptr || !known->exists()) {
    if (auto st = Refresh(); !st.ok()) return st;
    known = Known(name);
  }
  if (known == nullptr || !known->exists()) {
    return Status::NotFound("collection not found");
  }
  return known;
}

uint64_t ClusterCatalog::RecordsDigestLocked() const {
  uint64_t digest = 0;
  for (const auto& [name, entry] : entries_) {
    if (entry->known->seq > 0) digest += Hash64(name, entry->known->seq);
  }
  return digest;
}

// [u64 digest of the asker][bool: acceptor states too]
// -> [bool joined][u64 digest][u32 n] then, unless the digests are the same,
//    n x [record][promised][accepted][bool value][record]
Reply ClusterCatalog::Records(std::string_view payload) const {
  Reader in(payload);
  const uint64_t theirs = in.U64();
  const bool all = in.Bool();
  std::lock_guard lock(mu_);
  const uint64_t digest = RecordsDigestLocked();
  Writer out;
  out.Bool(joined_);
  out.U64(digest);
  const bool same = digest == theirs && !all;
  out.U32(same ? 0 : static_cast<uint32_t>(entries_.size()));
  if (!same) {
    for (const auto& [_, entry] : entries_) {
      Encode(*entry->known, &out);
      for (const Ballot& ballot : {entry->promised, entry->accepted}) {
        out.U64(ballot.round);
        out.Bytes(ballot.node);
      }
      out.Bool(entry->value != nullptr);
      if (entry->value != nullptr) Encode(*entry->value, &out);
    }
  }
  return {Status::Ok(), false, out.Take()};
}

void ClusterCatalog::LearnAll(std::string_view records) const {
  Reader in(records);
  (void)in.Bool();
  (void)in.U64();
  const uint32_t n = in.U32();
  for (uint32_t i = 0; i < n && in.ok(); ++i) {
    auto record = DecodeRecord(&in);
    if (!record.ok()) return;
    for (int k = 0; k < 2; ++k) {
      (void)in.U64();
      (void)in.Bytes();
    }
    if (in.Bool() && !DecodeRecord(&in).ok()) return;
    if (record.value().seq > 0) (void)Learn(record.value());
  }
}

Status ClusterCatalog::Refresh() const {
  Writer payload;
  {
    std::lock_guard lock(mu_);
    if (!joined_) return Joining();
    payload.U64(RecordsDigestLocked());
  }
  payload.Bool(false);
  const size_t others = Quorum(node_ids_.size()) - 1;
  if (others == 0) return Status::Ok();
  std::vector<std::string> nodes;
  for (const auto& peer : peers_) nodes.push_back(peer->id());
  const auto joined = [](const Answer& answer) {
    return answer.reply.ok() && Reader(answer.reply.body).Bool();
  };
  const Judge judge = [&](const std::vector<Answer>& answers) {
    return static_cast<size_t>(
               std::count_if(answers.begin(), answers.end(), joined)) >= others;
  };
  const std::vector<Answer> answers =
      AskAll(kRecords, payload.Take(), nodes, nodes.size(), Deadline(), judge);
  if (!judge(answers)) {
    return Status::Unavailable("cannot reach a majority of the cluster");
  }
  for (const Answer& answer : answers) {
    if (joined(answer)) LearnAll(answer.reply.body);
  }
  return Status::Ok();
}

Status ClusterCatalog::Learn(const Record& record) const {
  const EntryPtr entry = GetEntry(record.name);
  {
    std::lock_guard lock(mu_);
    // The usual case, without waiting for the requests in progress.
    if (record.seq <= entry->known->seq) return Status::Ok();
  }
  const Gate::Closed closed(entry->gate);
  {
    std::lock_guard lock(mu_);
    const Record& known = *entry->known;
    if (record.seq <= known.seq) return Status::Ok();
    // tla/AsterCluster.tla: CompleteAt and Kept.
    const bool member = record.Has(self_);
    const Copy before = entry->copy;
    Copy copy;
    if (known.seq == 0 || known.incarnation != record.incarnation) {
      // One that was created before this node joined would have been learned
      // then. In a later one, nothing can be missing.
      copy.complete = member && joined_ && record.stage == 1;
      copy.wipe = true;
    } else if (record.stage == known.stage) {
      copy = before;
    } else if (record.stage == known.stage + 1) {
      // GivenUp: the move ended where it began.
      const bool moved = known.moving() && record.replicas != known.replicas;
      copy.complete = member && (moved ? before.ready : before.complete);
      copy.wipe = before.wipe;
    } else {
      // Out of the set for a while. What is here is safe elsewhere, and may
      // include rows whose deletion everybody has forgotten.
      copy.wipe = true;
    }
    copy.applied = false;
    if (record.LaterThan(known)) {
      entry->pulled.clear();
      entry->dirty.clear();
      entry->synced.clear();
    }
    entry->copy = copy;
    entry->known = std::make_shared<KnownRecord>(record);
  }
  const Status st = Apply(*entry);
  Wake();
  return st;
}

// Everything here can be repeated after a crash: `applied` is stored last.
Status ClusterCatalog::Apply(Entry& entry) const {
  if (auto st = Save(); !st.ok()) return st;
  RecordPtr record;
  Copy copy;
  {
    std::lock_guard lock(mu_);
    record = entry.known;
    copy = entry.copy;
  }
  const std::string& name = record->name;
  std::lock_guard one(apply_mu_);
  const bool wanted = record->Has(self_) && record->info.configured();
  bool exists = local_->GetCollection(name).has_value();
  if (exists && (!wanted || copy.wipe)) {
    if (auto st = local_->DropCollection(name); !st.ok()) return st;
    exists = false;
  }
  if (wanted) {
    CollectionInfo info = record->info;
    info.replication = {};
    if (!exists) {
      if (auto st = local_->CreateCollection(info); !st.ok()) return st;
    } else {
      CollectionChanges changes;
      changes.max_vectors = info.resource_limits.max_vectors;
      changes.memory_budget_bytes = info.resource_limits.memory_budget_bytes;
      changes.max_qps = info.resource_limits.max_qps;
      changes.storage_quota_bytes = info.resource_limits.storage_quota_bytes;
      changes.isolation = info.resource_limits.isolation;
#if ASTER_ENABLE_HNSW
      if (info.hnsw_ef_search_default > 0) {
        changes.hnsw_ef_search_default = info.hnsw_ef_search_default;
      }
#endif
      changes.ttl_seconds = info.ttl_seconds;
      if (info.ivf_probes > 0) changes.ivf_probes = info.ivf_probes;
      if (auto updated = local_->UpdateCollection(name, changes);
          !updated.ok()) {
        return updated.status();
      }
    }
  }
  {
    std::lock_guard lock(mu_);
    entry.copy.wipe = false;
    entry.copy.applied = true;
  }
  return Save();
}

// ---------------------------------------------------------------------------
// Agreement
// ---------------------------------------------------------------------------

// [name][round][node] -> [bool promised][promised round] and, if promised,
// [accepted round][accepted node][bool value][record]
Reply ClusterCatalog::Prepare(std::string_view payload) const {
  Reader in(payload);
  const std::string name = in.String();
  Ballot ballot;
  ballot.round = in.U64();
  ballot.node = in.String();
  if (!in.Done() || !Catalog::ValidateName(name).ok()) {
    return {Status::InvalidArgument("malformed request"), false, {}};
  }
  const EntryPtr entry = GetEntry(name);
  Writer out;
  {
    std::lock_guard lock(mu_);
    if (!joined_) return {Joining(), false, {}};
    if (ballot < entry->promised) {
      out.Bool(false);
      out.U64(entry->promised.round);
      return {Status::Ok(), false, out.Take()};
    }
    // On disk before the answer leaves, as all votes: a node that forgets a
    // promise in a crash could let two changes win.
    entry->promised = ballot;
    out.Bool(true);
    out.U64(ballot.round);
    out.U64(entry->accepted.round);
    out.Bytes(entry->accepted.node);
    out.Bool(entry->value != nullptr);
    if (entry->value != nullptr) Encode(*entry->value, &out);
  }
  if (auto st = Save(); !st.ok()) return {st, false, {}};
  return {Status::Ok(), false, out.Take()};
}

// [round][node][record] -> [bool accepted][promised round]
Reply ClusterCatalog::Accept(std::string_view payload) const {
  Reader in(payload);
  Ballot ballot;
  ballot.round = in.U64();
  ballot.node = in.String();
  auto record = DecodeRecord(&in);
  if (!record.ok() || !in.Done()) {
    return {Status::InvalidArgument("malformed request"), false, {}};
  }
  const EntryPtr entry = GetEntry(record.value().name);
  Writer out;
  {
    std::lock_guard lock(mu_);
    if (!joined_) return {Joining(), false, {}};
    if (ballot < entry->promised) {
      out.Bool(false);
      out.U64(entry->promised.round);
      return {Status::Ok(), false, out.Take()};
    }
    entry->promised = ballot;
    entry->accepted = ballot;
    entry->value = std::make_shared<KnownRecord>(std::move(record).value());
  }
  if (auto st = Save(); !st.ok()) return {st, false, {}};
  out.Bool(true);
  out.U64(ballot.round);
  return {Status::Ok(), false, out.Take()};
}

Result<RecordPtr> ClusterCatalog::Propose(const std::string& name,
                                          const Change& change) {
  {
    std::lock_guard lock(mu_);
    if (!joined_) return Joining();
  }
  const Clock::time_point deadline = Deadline();
  const Clock::time_point patience = Clock::now() + kPatience;
  const size_t majority = Quorum(node_ids_.size());
  const uint64_t id = RandomBits();
  const auto agreed = [](const Answer& answer) {
    return answer.reply.ok() && Reader(answer.reply.body).Bool();
  };
  const Judge judge = [&](const std::vector<Answer>& answers) {
    return static_cast<size_t>(std::count_if(answers.begin(), answers.end(),
                                             agreed)) >= majority;
  };
  Status why = Status::Unavailable("cannot reach a majority of the cluster");
  for (int attempt = 0; attempt == 0 || Clock::now() < deadline; ++attempt) {
    if (attempt > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(
          5 + RandomBits() % (20 * std::min(attempt, 10))));
    }
    const auto learn_round = [&](const std::vector<Answer>& answers) {
      for (const Answer& answer : answers) {
        if (!answer.reply.ok()) continue;
        Reader in(answer.reply.body);
        (void)in.Bool();
        const uint64_t round = in.U64();
        uint64_t seen = max_round_.load();
        while (seen < round && !max_round_.compare_exchange_weak(seen, round)) {
        }
      }
    };
    // Phase 1: a majority promises to ignore earlier rounds.
    const Ballot ballot{max_round_.fetch_add(1) + 1, self_};
    Writer prepare;
    prepare.Bytes(name);
    prepare.U64(ballot.round);
    prepare.Bytes(ballot.node);
    std::vector<Answer> answers = AskAll(kPrepare, prepare.Take(), node_ids_,
                                         node_ids_.size(), deadline, judge);
    learn_round(answers);
    if (!judge(answers)) {
      const auto answered =
          std::count_if(answers.begin(), answers.end(),
                        [](const Answer& answer) { return answer.reply.ok(); });
      // Others are ahead: worth another try. Too few are there: only for as
      // long as nodes that start together, or one that restarts, may take.
      if (Clock::now() >= patience &&
          static_cast<size_t>(answered) < majority) {
        break;
      }
      continue;
    }

    // The latest record that any of them has accepted may have won, so the
    // change has to start from it.
    Record current;
    current.name = name;
    current.info.name = name;
    Ballot latest;
    bool malformed = false;
    for (const Answer& answer : answers) {
      if (!agreed(answer)) continue;
      Reader in(answer.reply.body);
      (void)in.Bool();
      (void)in.U64();
      Ballot accepted;
      accepted.round = in.U64();
      accepted.node = in.String();
      if (!in.Bool()) continue;
      auto value = DecodeRecord(&in);
      if (!value.ok()) {
        malformed = true;
        continue;
      }
      if (current.seq == 0 || latest < accepted ||
          (latest == accepted && value.value().seq > current.seq)) {
        latest = accepted;
        current = std::move(value).value();
      }
    }
    if (malformed) return Status::Corruption("malformed collection record");

    // An earlier attempt of this very change may have come through.
    Record next = current;
    Status refused;
    if (current.change != id) {
      auto changed = change(current);
      if (changed.ok()) {
        next = std::move(changed).value();
        next.name = name;
        next.info.name = name;
        next.seq = current.seq + 1;
        next.change = id;
      } else {
        // The reason may be a record that no majority has accepted yet, so
        // make sure of it all the same.
        refused = changed.status();
        if (current.seq == 0) return refused;
      }
    }
    // Phase 2: a majority accepts the result, which makes it final.
    Writer accept;
    accept.U64(ballot.round);
    accept.Bytes(ballot.node);
    Encode(next, &accept);
    answers = AskAll(kAccept, accept.Take(), node_ids_, node_ids_.size(),
                     deadline, judge);
    learn_round(answers);
    if (!judge(answers)) {
      why = Status::Unavailable(
          "no majority of the cluster accepted the change; it may still take "
          "effect");
      continue;
    }

    // Phase 3: tell everybody. Once a majority knows, no quorum works with the
    // old record any more. Give the rest a moment, so that later requests find
    // it everywhere.
    std::vector<Answer> learned =
        AskAll(kLearn, Encoded(next), node_ids_, node_ids_.size(),
               std::min(deadline, Clock::now() + std::chrono::seconds(5)),
               [&](const std::vector<Answer>& got) {
                 return got.size() == node_ids_.size();
               });
    if (auto st = Learn(next); !st.ok()) return st;
    if (!refused.ok()) return refused;
    if (static_cast<size_t>(std::count_if(
            learned.begin(), learned.end(),
            [](const Answer& a) { return a.reply.ok(); })) < majority) {
      return Status::Unavailable("the change takes effect with a delay");
    }
    return Known(name);
  }
  return why;
}

// ---------------------------------------------------------------------------
// Changing collections
// ---------------------------------------------------------------------------

Result<std::vector<std::string>> ClusterCatalog::Place(
    const std::string& name, uint32_t factor,
    const std::vector<std::string>* keep) const {
  if (factor > node_ids_.size()) {
    return Status::InvalidArgument("replication_factor " +
                                   std::to_string(factor) +
                                   " needs as many nodes");
  }
  struct Candidate {
    bool kept, up;
    uint64_t weight;
    std::string node;
  };
  std::vector<Candidate> candidates;
  for (const std::string& node : node_ids_) {
    if (Contains(options_.leaving, node)) continue;
    const Peer* peer = FindPeer(node);
    const bool up = peer == nullptr || peer->up();
    candidates.push_back({keep != nullptr && Contains(*keep, node),
                          keep == nullptr || up, Hash64(name + "/" + node),
                          node});
  }
  // Rendezvous hashing: the same order on every node, and little changes when
  // one is added or removed.
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) {
              if (a.kept != b.kept) return a.kept;
              if (a.up != b.up) return a.up;
              return a.weight > b.weight;
            });
  std::vector<std::string> nodes;
  for (const Candidate& candidate : candidates) {
    if (nodes.size() < factor) nodes.push_back(candidate.node);
  }
  if (nodes.empty()) {
    return Status::InvalidArgument("all nodes are leaving the cluster");
  }
  // The order says nothing, so the same nodes make the same record.
  std::sort(nodes.begin(), nodes.end());
  return nodes;
}

Status ClusterCatalog::Rearrange(Record* record) const {
  if (!record->exists() || record->moving() || !record->info.configured()) {
    return Status::Ok();
  }
  const std::vector<std::string>& now = record->replicas;
  const uint32_t factor = std::min<uint32_t>(
      record->info.replication.factor, static_cast<uint32_t>(node_ids_.size()));
  auto nodes = Place(record->name, factor, nullptr);
  if (!nodes.ok()) return nodes.status();
  const bool all_up = std::all_of(nodes.value().begin(), nodes.value().end(),
                                  [&](const std::string& node) {
                                    const Peer* const peer = FindPeer(node);
                                    return peer == nullptr || peer->up();
                                  });
  if (!all_up) {
    // Where it belongs is not possible now. What it has will do if it is as
    // many as it should be, even if some of them are down: they may be back
    // soon.
    const bool fits =
        now.size() == nodes.value().size() &&
        std::all_of(now.begin(), now.end(), [&](const std::string& node) {
          return Contains(node_ids_, node) && !Contains(options_.leaving, node);
        });
    if (fits) return Status::Ok();
    nodes = Place(record->name, factor, &now);
    if (!nodes.ok()) return nodes.status();
  }
  if (nodes.value() == record->replicas) return Status::Ok();
  record->target = std::move(nodes).value();
  ++record->stage;
  return Status::Ok();
}

Status ClusterCatalog::CheckLevel(const CollectionInfo& info) const {
  if (info.columns.empty() && info.ttl_seconds == 0 &&
      info.virtual_nodes == 1) {
    return Status::Ok();
  }
  for (const auto& peer : peers_) {
    if (peer->up() && peer->level() < 1) {
      return Status::Unavailable(
          "columns, ttl and virtual nodes need Aster 1.9 on every node; node " +
          peer->id() + " has an older release");
    }
  }
  return Status::Ok();
}

Status ClusterCatalog::Create(const CollectionInfo& requested,
                              bool placeholder) {
  if (auto st = Catalog::ValidateName(requested.name); !st.ok()) return st;
  CollectionInfo info = requested;
  if (!placeholder) {
    if (auto st = Catalog::Check(&info); !st.ok()) return st;
    if (auto st = CheckLevel(info); !st.ok()) return st;
  }
  Replication& replication = info.replication;
  if (replication.factor == 0) {
    replication.factor = std::min<uint32_t>(
        options_.replication_factor, static_cast<uint32_t>(node_ids_.size()));
  }
  replication.write = replication.write.value_or(options_.write_consistency);
  replication.read = replication.read.value_or(options_.read_consistency);
  {
    // As their directories could be the same one on some nodes.
    std::lock_guard lock(mu_);
    for (const auto& [other, entry] : entries_) {
      if (entry->known->exists() && other != info.name &&
          EqualIgnoringCase(other, info.name)) {
        return Status::InvalidArgument(
            "a collection's name differs only in case: " + other);
      }
    }
  }
  // Keeps nothing, but prefers nodes that are up.
  const std::vector<std::string> none;
  const auto nodes = Place(info.name, replication.factor, &none);
  if (!nodes.ok()) return nodes.status();
  return [&] {
    const auto made =
        Propose(info.name, [&](const Record& current) -> Result<Record> {
          if (current.exists() && (placeholder || current.info.configured())) {
            return Status::InvalidArgument("collection already exists");
          }
          Record next;
          // Tells it apart from an earlier collection of the same name, whose
          // files are wiped (Learn).
          next.incarnation = current.incarnation + 1;
          next.stage = 1;
          next.info = info;
          next.replicas = nodes.value();
          return next;
        });
    return made.ok() ? Status::Ok() : made.status();
  }();
}

Status ClusterCatalog::CreateCollectionCreated(const std::string& name) {
  CollectionInfo info;
  info.name = name;
  return Create(info, /*placeholder=*/true);
}

Status ClusterCatalog::ConfigureCollection(const CollectionInfo& info) {
  const auto found = Lookup(info.name);
  if (!found.ok()) return found.status();
  return Create(info, /*placeholder=*/false);
}

Status ClusterCatalog::CreateCollection(const CollectionInfo& info) {
  return Create(info, /*placeholder=*/false);
}

Result<CollectionInfo> ClusterCatalog::UpdateCollection(
    const std::string& name, const CollectionChanges& changes) {
  if (changes.replication_factor.value_or(1) > node_ids_.size()) {
    return Status::InvalidArgument("replication_factor " +
                                   std::to_string(*changes.replication_factor) +
                                   " needs as many nodes");
  }
  if (changes.ttl_seconds.value_or(0) > kMaxTtlSeconds) {
    return Status::InvalidArgument("ttl_seconds too large");
  }
  if (auto found = Lookup(name); !found.ok()) return found.status();
  if (changes.ttl_seconds) {
    CollectionInfo info;
    info.ttl_seconds = *changes.ttl_seconds;
    if (auto st = CheckLevel(info); !st.ok()) return st;
  }
  const auto updated =
      Propose(name, [&](const Record& current) -> Result<Record> {
        if (!current.exists()) return Status::NotFound("collection not found");
        if (!current.info.configured()) {
          return Status::Unavailable("collection not configured");
        }
        Record next = current;
        changes.ApplyTo(&next.info);
        if (changes.replication_factor) {
          if (auto st = Rearrange(&next); !st.ok()) return st;
        }
        return next;
      });
  if (!updated.ok()) return updated.status();
  return updated.value()->Info();
}

Status ClusterCatalog::DropCollection(const std::string& name) {
  if (auto found = Lookup(name); !found.ok()) return found.status();
  const auto dropped =
      Propose(name, [&](const Record& current) -> Result<Record> {
        if (!current.exists()) return Status::NotFound("collection not found");
        Record next;
        next.incarnation = current.incarnation;
        next.stage = current.stage + 1;
        next.dropped = true;
        return next;
      });
  return dropped.ok() ? Status::Ok() : dropped.status();
}

std::vector<CollectionInfo> ClusterCatalog::ListCollections() const {
  (void)Refresh();  // without a majority: what this node knows
  std::vector<CollectionInfo> out;
  std::lock_guard lock(mu_);
  for (const auto& [_, entry] : entries_) {
    if (entry->known->exists()) out.push_back(entry->known->Info());
  }
  std::ranges::sort(out, {}, &CollectionInfo::name);
  return out;
}

Result<CollectionInfo> ClusterCatalog::Describe(const std::string& name) const {
  (void)Refresh();
  const auto record = Lookup(name);
  if (!record.ok()) return record.status();
  return record.value()->Info();
}

Result<std::shared_ptr<const CollectionShape>> ClusterCatalog::Shape(
    const std::string& collection) const {
  const auto record = Lookup(collection);
  if (!record.ok()) return record.status();
  if (record.value()->shape == nullptr) {
    return Status::Unavailable("collection not configured");
  }
  return record.value()->shape;
}

// ---------------------------------------------------------------------------
// The CLUSTER file, and joining
// ---------------------------------------------------------------------------

// The file: [kStateHeader][u64 hash of the rest][node id][joined][u32 n], then
// n x [record][complete][ready][wipe][applied][promised][accepted]
//     [bool value][record]
Status ClusterCatalog::Save() const {
  // Also while writing, so that an older state cannot replace a newer one.
  std::lock_guard save_lock(save_mu_);
  Writer out;
  {
    std::lock_guard lock(mu_);
    out.Bytes(self_);
    out.Bool(joined_);
    out.U32(static_cast<uint32_t>(entries_.size()));
    for (const auto& [name, entry] : entries_) {
      Encode(*entry->known, &out);
      out.Bool(entry->copy.complete);
      out.Bool(entry->copy.ready);
      out.Bool(entry->copy.wipe);
      out.Bool(entry->copy.applied);
      for (const Ballot& ballot : {entry->promised, entry->accepted}) {
        out.U64(ballot.round);
        out.Bytes(ballot.node);
      }
      out.Bool(entry->value != nullptr);
      if (entry->value != nullptr) Encode(*entry->value, &out);
    }
  }
  Writer sum;
  sum.U64(Hash64(out.str()));
  return WriteFileAtomic(state_path_,
                         std::string(kStateHeader) + sum.str() + out.str(),
                         /*sync=*/true);
}

Status ClusterCatalog::Load() {
  std::ifstream file(state_path_, std::ios::binary);
  const auto collections = local_->ListCollections();
  if (!file) {
    // The first start as a node of a cluster. Collections that a single server
    // made stay, with this node as their only replica for now.
    std::lock_guard lock(mu_);
    for (const CollectionInfo& info : collections) {
      if (!info.configured()) continue;
      Record first;
      first.name = info.name;
      first.seq = first.incarnation = first.stage = 1;
      first.change = RandomBits();
      first.info = info;
      first.info.replication = {
          std::min<uint32_t>(options_.replication_factor,
                             static_cast<uint32_t>(node_ids_.size())),
          options_.write_consistency, options_.read_consistency};
      first.replicas = {self_};
      const auto record = std::make_shared<KnownRecord>(std::move(first));
      auto entry = std::make_shared<Entry>();
      entry->known = record;
      entry->value = record;
      entry->copy = {.complete = true, .applied = true};
      entries_[info.name] = std::move(entry);
    }
    return Status::Ok();
  }
  std::stringstream buffer;
  buffer << file.rdbuf();
  const std::string text = buffer.str();
  const Status bad = Status::Corruption("damaged file " + state_path_);
  if (!text.starts_with(kStateHeader)) return bad;
  const std::string_view rest =
      std::string_view(text).substr(kStateHeader.size());
  if (rest.size() < 8 || Reader(rest).U64() != Hash64(rest.substr(8))) {
    return bad;
  }
  Reader in(rest.substr(8));
  const std::string node = in.String();
  if (node != self_) {
    return Status::InvalidArgument("this data directory belongs to node " +
                                   node + ", not " + self_);
  }
  std::lock_guard lock(mu_);
  joined_ = in.Bool();
  const uint32_t n = in.U32();
  for (uint32_t i = 0; i < n; ++i) {
    auto known = DecodeRecord(&in);
    if (!known.ok()) return bad;
    auto entry = std::make_shared<Entry>();
    entry->copy.complete = in.Bool();
    entry->copy.ready = in.Bool();
    entry->copy.wipe = in.Bool();
    entry->copy.applied = in.Bool();
    for (Ballot* ballot : {&entry->promised, &entry->accepted}) {
      ballot->round = in.U64();
      ballot->node = in.String();
      max_round_ = std::max(max_round_.load(), ballot->round);
    }
    if (in.Bool()) {
      auto value = DecodeRecord(&in);
      if (!value.ok()) return bad;
      entry->value = std::make_shared<KnownRecord>(std::move(value).value());
    }
    const Record& record = known.value();
    if (record.Has(self_) && record.info.configured() && entry->copy.applied &&
        !local_->GetCollection(record.name)) {
      // Somebody deleted the files.
      entry->copy = {};
    }
    entry->known = std::make_shared<KnownRecord>(record);
    entries_[record.name] = std::move(entry);
  }
  return in.Done() ? Status::Ok() : bad;
}

// Learns all records from enough other nodes. Until then this node neither
// votes nor answers for its copies, because its disk may have been lost, and
// with it promises that it made.
bool ClusterCatalog::TryJoin() {
  Writer payload;
  payload.U64(0);
  payload.Bool(true);
  std::vector<std::string> nodes;
  for (const auto& peer : peers_) nodes.push_back(peer->id());
  // A record that a majority accepted before this node lost its memory is known
  // to one of any `needed` others. If none of the cluster has begun yet, all
  // must be there, as each may bring collections of its own.
  const size_t needed = Quota(node_ids_.size());
  const auto enough = [&](const std::vector<Answer>& answers) {
    size_t ok = 0;
    size_t joined = 0;
    for (const Answer& answer : answers) {
      if (!answer.reply.ok()) continue;
      ++ok;
      if (Reader(answer.reply.body).Bool()) ++joined;
    }
    return ok == nodes.size() || joined >= needed;
  };
  const std::vector<Answer> answers =
      nodes.empty() ? std::vector<Answer>{}
                    : AskAll(kRecords, payload.Take(), nodes, nodes.size(),
                             Deadline(), enough);
  if (!enough(answers)) {
    std::lock_guard lock(mu_);
    join_error_ = "waiting for other nodes to join";
    return false;
  }
  for (const Answer& answer : answers) {
    if (!answer.reply.ok()) continue;
    Reader in(answer.reply.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n && in.ok(); ++i) {
      auto known = DecodeRecord(&in);
      if (!known.ok()) return false;
      Ballot promised, accepted;
      for (Ballot* ballot : {&promised, &accepted}) {
        ballot->round = in.U64();
        ballot->node = in.String();
      }
      RecordPtr value;
      if (in.Bool()) {
        auto decoded = DecodeRecord(&in);
        if (!decoded.ok()) return false;
        value = std::make_shared<KnownRecord>(std::move(decoded).value());
      }
      const EntryPtr entry = GetEntry(known.value().name);
      bool conflict = false;
      {
        std::lock_guard lock(mu_);
        // Takes over the highest promise and the latest accepted value.
        max_round_ = std::max(max_round_.load(), promised.round);
        entry->promised = std::max(entry->promised, promised);
        if (value != nullptr &&
            (entry->value == nullptr || entry->accepted < accepted ||
             (entry->accepted == accepted && entry->value->seq < value->seq))) {
          entry->accepted = accepted;
          entry->value = value;
        }
        const Record& mine = *entry->known;
        conflict = mine.exists() && known.value().exists() &&
                   mine.seq == known.value().seq &&
                   mine.change != known.value().change;
        if (conflict) {
          join_error_ = "collection " + mine.name + " is also on node " +
                        answer.node +
                        ", from before the cluster; one of the two must be "
                        "dropped first";
        }
      }
      if (conflict) return false;
      if (known.value().seq > 0 && !Learn(known.value()).ok()) return false;
    }
  }
  {
    std::lock_guard lock(mu_);
    joined_ = true;
    join_error_.clear();
  }
  if (Save().ok()) return true;
  std::lock_guard lock(mu_);
  joined_ = false;
  join_error_ = "cannot write " + state_path_;
  return false;
}

}  // namespace aster::cluster
