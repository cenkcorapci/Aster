// Records of collections and the topology: what every node knows, and how a
// majority of the voters agrees on changes.
//
// A change is one round of CASPaxos, with the name of the record as the key: a
// majority of the voters promises to ignore earlier rounds and tells what it
// accepted last; the change is applied to the latest of that; a majority
// accepts the result. Nodes then learn it, from the proposer, from any request
// about the collection, or by comparing notes after gossip. Who the voters are
// is in the topology record, which changes in the same way; membership.h has
// the rules for that. See docs/consistency.md, "Why collections can move
// while in use" and "Why the nodes of a cluster can change".

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>

#include "aster/cluster/cluster_catalog.h"
#include "aster/core/hash.h"
#include "aster/storage/atomic_file.h"

namespace aster::cluster {
namespace {

constexpr std::string_view kStateHeader = "ASTER-CLUSTER-3\n";
// How long a change keeps trying while too few nodes answer.
constexpr auto kPatience = std::chrono::seconds(3);
bool RoundTooFar(uint64_t round, uint64_t promised, uint64_t seen) {
  return BallotRoundTooFar(round, std::max(promised, seen));
}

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

Status BadCollection() { return Status::InvalidArgument("malformed request"); }

bool SameVectors(const std::vector<VectorInfo>& before,
                 const std::vector<VectorInfo>& after) {
  if (before.size() != after.size()) return false;
  for (size_t i = 0; i < before.size(); ++i) {
    const VectorInfo& a = before[i];
    const VectorInfo& b = after[i];
    if (a.name != b.name || a.dimension != b.dimension ||
        a.metric != b.metric || a.encoding != b.encoding ||
        a.index != b.index || a.ivf_lists != b.ivf_lists) {
      return false;
    }
#if ASTER_ENABLE_HNSW
    if (a.hnsw_m != b.hnsw_m ||
        a.hnsw_ef_construction != b.hnsw_ef_construction) {
      return false;
    }
#endif
  }
  return true;
}

// Name, dimension and the schema stay as they were created. Limits, expiry,
// replication, search settings and the layout of the parts may change.
bool SameIdentity(const CollectionInfo& before, const CollectionInfo& after) {
  return before.name == after.name && before.dimension == after.dimension &&
         before.metric == after.metric && before.encoding == after.encoding &&
         before.index == after.index && before.ivf_lists == after.ivf_lists &&
         before.columns == after.columns &&
         before.storage_mode == after.storage_mode &&
#if ASTER_ENABLE_HNSW
         before.hnsw_m == after.hnsw_m &&
         before.hnsw_ef_construction == after.hnsw_ef_construction &&
#endif
         SameVectors(before.vectors, after.vectors);
}

bool SameInfo(const CollectionInfo& before, const CollectionInfo& after) {
  return SameIdentity(before, after) &&
         before.ttl_seconds == after.ttl_seconds &&
         before.virtual_nodes == after.virtual_nodes &&
         before.epoch == after.epoch && before.layout == after.layout &&
         before.next_nodes == after.next_nodes &&
         before.next_epoch == after.next_epoch &&
         before.resize_phase == after.resize_phase &&
         before.resource_limits.max_vectors ==
             after.resource_limits.max_vectors &&
         before.resource_limits.memory_budget_bytes ==
             after.resource_limits.memory_budget_bytes &&
         before.resource_limits.max_qps == after.resource_limits.max_qps &&
         before.resource_limits.storage_quota_bytes ==
             after.resource_limits.storage_quota_bytes &&
         before.resource_limits.isolation == after.resource_limits.isolation &&
#if ASTER_ENABLE_HNSW
         before.hnsw_ef_search_default == after.hnsw_ef_search_default &&
#endif
         before.ivf_probes == after.ivf_probes &&
         before.replication.factor == after.replication.factor &&
         before.replication.write == after.replication.write &&
         before.replication.read == after.replication.read &&
         before.replication.datacenters == after.replication.datacenters;
}

bool Placed(const Record& record) {
  // Members() returns a new vector. begin and end must come from the same one.
  const std::vector<std::string> members = record.Members();
  return record.replica_datacenters.size() == members.size() &&
         std::all_of(members.begin(), members.end(),
                     [&](const std::string& node) {
                       return record.replica_datacenters.count(node) > 0;
                     });
}

bool MutableInfo(const CollectionInfo& before, const CollectionInfo& after) {
  const auto phase = static_cast<uint8_t>(after.resize_phase);
  return SameIdentity(before, after) && after.layout >= before.layout &&
         after.virtual_nodes >= 1 && after.virtual_nodes <= 64 &&
         phase <= static_cast<uint8_t>(ResizePhase::kRetiring);
}

// One change of a collection: create it, configure a placeholder, drop it,
// change its settings, or begin or end a move of its copies.
Status CheckCollectionChange(const Record& current, const Record& next) {
  if (next.is_topology() || next.name != current.name ||
      next.seq != current.seq + 1 || !next.topology.empty()) {
    return BadCollection();
  }
  const bool fresh = current.seq == 0 || current.dropped ||
                     (current.exists() && !current.info.configured());
  if (fresh) {
    if (current.exists() && next.dropped &&
        next.incarnation == current.incarnation &&
        next.stage == current.stage + 1 && next.replicas.empty() &&
        next.target.empty() && next.replica_datacenters.empty()) {
      return Status::Ok();
    }
    // A part that was dropped stays dropped: the store never makes it again.
    if (current.seq != 0 && next.name.find('~') != std::string::npos) {
      return BadCollection();
    }
    const uint64_t incarnation = current.seq == 0 ? 1 : current.incarnation + 1;
    if (next.dropped || next.moving() || next.stage != 1 ||
        next.incarnation != incarnation || next.replicas.empty() ||
        !next.target.empty() || next.info.name != next.name || !Placed(next) ||
        (current.seq == 0 && next.seq != 1)) {
      return BadCollection();
    }
    return Status::Ok();
  }
  if (!current.exists() || next.incarnation != current.incarnation) {
    return BadCollection();
  }
  if (next.dropped) {
    if (next.stage != current.stage + 1 || !next.replicas.empty() ||
        !next.target.empty() || !next.replica_datacenters.empty()) {
      return BadCollection();
    }
    return Status::Ok();
  }
  if (current.moving()) {
    // Settings and the layout may change while the copies are moving. The
    // move itself ends in one step: the copies stay, or become the target.
    const bool ended = next.stage == current.stage + 1 && !next.moving() &&
                       (next.replicas == current.replicas ||
                        next.replicas == current.target) &&
                       Placed(next) && SameInfo(current.info, next.info);
    const bool updated =
        next.stage == current.stage && next.replicas == current.replicas &&
        next.target == current.target &&
        next.replica_datacenters == current.replica_datacenters &&
        MutableInfo(current.info, next.info);
    if (!ended && !updated) return BadCollection();
    return Status::Ok();
  }
  if (next.moving()) {
    if (next.stage != current.stage + 1 || next.replicas != current.replicas ||
        !Placed(next) || !MutableInfo(current.info, next.info)) {
      return BadCollection();
    }
    return Status::Ok();
  }
  if (next.stage != current.stage || next.replicas != current.replicas ||
      !next.target.empty() ||
      next.replica_datacenters != current.replica_datacenters ||
      !MutableInfo(current.info, next.info)) {
    return BadCollection();
  }
  return Status::Ok();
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

Status ClusterCatalog::Usable() const {
  std::lock_guard lock(mu_);
  if (!joined_) return Joining();
  if (FindMember(*topology_->known, self_) == nullptr) {
    return Status::Unavailable("this node was removed from the cluster");
  }
  return Status::Ok();
}

Result<RecordPtr> ClusterCatalog::Lookup(const std::string& name) const {
  if (auto st = Usable(); !st.ok()) return st;
  if (name == kTopologyName) return Status::NotFound("collection not found");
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

bool ClusterCatalog::ForEachRecord(
    std::string_view records,
    const std::function<void(Record known, Votes votes)>& each) {
  Reader in(records);
  (void)in.Bool();
  (void)in.U64();
  const uint32_t n = in.U32();
  for (uint32_t i = 0; i < n; ++i) {
    auto known = DecodeRecord(&in);
    if (!known.ok()) return false;
    Votes votes;
    for (Ballot* ballot : {&votes.promised, &votes.accepted}) {
      ballot->round = in.U64();
      ballot->node = in.String();
    }
    if (in.Bool()) {
      auto value = DecodeRecord(&in);
      if (!value.ok()) return false;
      votes.value = std::make_shared<KnownRecord>(std::move(value).value());
    }
    each(std::move(known).value(), std::move(votes));
  }
  return in.Done();
}

void ClusterCatalog::LearnAll(std::string_view records,
                              const std::string& from) const {
  // A node that is not a member and has not joined learns the topology only:
  // learning a collection would drop its own of the same name. TryJoin
  // refuses it if it has any.
  bool topology_only;
  {
    const RecordPtr topology = Topology();
    std::lock_guard lock(mu_);
    topology_only = !joined_ && FindMember(*topology, self_) == nullptr;
  }
  (void)ForEachRecord(records, [&](Record known, Votes) {
    if (known.seq == 0 || (topology_only && !known.is_topology())) return;
    // Once this node knows the cluster, records come from a voter. Anybody
    // with the key can answer, and a later seq would stick. A jump is how a
    // node that missed changes catches up, so the answer has to be one a
    // voter stored.
    const RecordPtr topology = Topology();
    if (topology->seq > 0) {
      const Member* const voter = FindMember(*topology, from);
      const bool previous =
          !topology->settled && Contains(topology->previous_voters, from);
      if ((voter == nullptr || !voter->voter) && !previous) return;
    }
    (void)Learn(known);
  });
}

Status ClusterCatalog::Refresh() const {
  if (auto st = Usable(); !st.ok()) return st;
  return RefreshFromVoters();
}

void ClusterCatalog::NeedRecords() const {
  records_due_.store(true);
  Wake();
}

Status ClusterCatalog::RefreshFromVoters() const {
  Writer payload;
  {
    std::lock_guard lock(mu_);
    payload.U64(RecordsDigestLocked());
  }
  payload.Bool(false);
  std::vector<std::string> nodes = VotersOf(*Topology());
  // This node counts if it is one of them.
  const size_t others =
      Quorum(nodes.size()) - (std::erase(nodes, self_) > 0 ? 1 : 0);
  if (others == 0) return Status::Ok();
  const auto joined = [](const Answer& answer) {
    return answer.reply.ok() && Reader(answer.reply.body).Bool();
  };
  uint64_t mine = 0;
  {
    std::lock_guard lock(mu_);
    mine = RecordsDigestLocked();
  }
  const Judge judge = [&](const std::vector<Answer>& answers) {
    const size_t heard = static_cast<size_t>(
        std::count_if(answers.begin(), answers.end(), joined));
    if (heard < others) return false;
    // The same digest means the voter has nothing newer to send.
    bool unchanged = true;
    for (const Answer& answer : answers) {
      if (!joined(answer)) continue;
      Reader in(answer.reply.body);
      (void)in.Bool();
      const uint64_t digest = in.U64();
      const uint32_t n = in.U32();
      if (digest != mine || n != 0) unchanged = false;
    }
    if (unchanged) return true;
    // A jump is learned only after the voters agree on that record. Agreement
    // on the topology alone is not enough: the first answers can disagree on a
    // collection, and returning then drops the voter that would complete it.
    if (heard == nodes.size()) return true;
    const RecordPtr topology = Topology();
    const size_t quorum = Quorum(VotersOf(*topology).size());
    std::map<std::string, std::map<std::string, size_t>> reports;
    const auto note = [&](const Record& record) {
      if (record.seq == 0) return;
      ++reports[record.name][Encoded(record)];
    };
    const Member* const self = FindMember(*topology, self_);
    if (self != nullptr && self->voter) {
      std::vector<RecordPtr> mine;
      {
        std::lock_guard lock(mu_);
        mine.reserve(entries_.size());
        for (const auto& [_, entry] : entries_) mine.push_back(entry->known);
      }
      for (const RecordPtr& known : mine) note(*known);
    }
    for (const Answer& answer : answers) {
      if (!joined(answer)) continue;
      (void)ForEachRecord(answer.reply.body,
                          [&](Record known, Votes) { note(known); });
    }
    if (reports.empty()) return false;
    for (const auto& [name, wires] : reports) {
      (void)name;
      bool agreed = false;
      for (const auto& [wire, count] : wires) {
        (void)wire;
        if (count >= quorum) agreed = true;
      }
      if (!agreed) return false;
    }
    return true;
  };
  const std::vector<Answer> answers =
      AskAll(kRecords, payload.Take(), nodes, nodes.size(), Deadline(), judge);
  if (!judge(answers)) {
    return Status::Unavailable("cannot reach a majority of the voters");
  }
  if (!LearnAgreed(answers)) {
    return Status::Unavailable("the voters do not agree on the topology");
  }
  return Status::Ok();
}

bool ClusterCatalog::LearnAgreed(const std::vector<Answer>& answers) const {
  const RecordPtr topology = Topology();
  // Before the cluster is known, the seed that was asked teaches the topology.
  if (topology->seq == 0) {
    for (const Answer& answer : answers) {
      if (answer.reply.ok() && Reader(answer.reply.body).Bool()) {
        LearnAll(answer.reply.body, answer.node);
      }
    }
    return Topology()->seq > 0;
  }
  const std::vector<std::string> voters = VotersOf(*topology);
  if (voters.empty()) return false;
  const size_t need = Quorum(voters.size());
  const auto eligible = [&](const std::string& id) {
    if (id == self_) {
      const Member* const self = FindMember(*topology, self_);
      return self != nullptr && self->voter;
    }
    const Member* const member = FindMember(*topology, id);
    if (member != nullptr && member->voter) return true;
    return !topology->settled && Contains(topology->previous_voters, id);
  };
  // name -> record bytes -> voters that reported those bytes
  std::map<std::string, std::map<std::string, std::set<std::string>>> heard;
  std::map<std::string, std::map<std::string, Record>> records;
  std::set<std::string> answered;
  bool saw_records = false;
  const auto note = [&](const std::string& from, const Record& known) {
    if (known.seq == 0) return;
    const std::string wire = Encoded(known);
    heard[known.name][wire].insert(from);
    records[known.name][wire] = known;
  };
  if (eligible(self_)) {
    answered.insert(self_);
    // known is replaced under mu_. Copy the records before encoding them.
    std::vector<RecordPtr> mine;
    {
      std::lock_guard lock(mu_);
      mine.reserve(entries_.size());
      for (const auto& [_, entry] : entries_) mine.push_back(entry->known);
    }
    for (const RecordPtr& known : mine) note(self_, *known);
  }
  for (const Answer& answer : answers) {
    if (!answer.reply.ok() || !Reader(answer.reply.body).Bool()) continue;
    if (!eligible(answer.node)) continue;
    answered.insert(answer.node);
    std::set<std::string> once;
    const bool valid =
        ForEachRecord(answer.reply.body, [&](Record known, Votes) {
          if (!once.insert(known.name).second) return;
          saw_records = true;
          note(answer.node, known);
        });
    if (!valid) answered.erase(answer.node);
  }
  bool others_answered = true;
  for (const std::string& voter : voters) {
    if (voter != self_ && !answered.contains(voter)) others_answered = false;
  }
  bool topology_agreed = false;
  for (const auto& [name, by_wire] : heard) {
    const Record* chosen = nullptr;
    size_t chosen_reports = 0;
    for (const auto& [wire, from] : by_wire) {
      const Record& record = records[name][wire];
      const bool quorum = from.size() >= need;
      // Every other voter answered and they reported the same record. A
      // two-voter cluster recovers from the one copy that remains.
      const size_t others_reported =
          from.size() - (from.contains(self_) ? 1 : 0);
      const size_t others_heard =
          answered.size() - (answered.contains(self_) ? 1 : 0);
      const bool only_copy = others_answered && others_heard > 0 &&
                             others_reported == others_heard &&
                             others_heard < need;
      if (!quorum && !only_copy) continue;
      if (chosen == nullptr || record.seq > chosen->seq ||
          (record.seq == chosen->seq && from.size() > chosen_reports)) {
        chosen = &record;
        chosen_reports = from.size();
      }
    }
    if (chosen == nullptr) continue;
    if (chosen->is_topology()) topology_agreed = true;
    (void)Learn(*chosen);
  }
  const RecordPtr known = Topology();
  // The voters answered with the digest this node already has, so there is
  // no newer record to agree on.
  return topology_agreed ||
         (!saw_records && known->seq > 0 && answered.size() >= need);
}

Status ClusterCatalog::AllowPushedLearn(const Record& record,
                                        const std::string& from) const {
  if (from.empty()) return Status::InvalidArgument("malformed request");
  const RecordPtr topology = Topology();
  const bool member = from == self_ || FindMember(*topology, from) != nullptr;
  if (!record.is_topology()) {
    // A node that is not in the cluster yet must not take collection records:
    // that would create them here, and joining would then refuse the node.
    if (!member || FindMember(*topology, self_) == nullptr) {
      return Status::Unavailable("node " + from +
                                 " is not a member of the cluster");
    }
    const RecordPtr known = Known(record.name);
    const uint64_t known_seq = known == nullptr ? 0 : known->seq;
    if (known_seq == 0) {
      Record none;
      none.name = record.name;
      none.info.name = record.name;
      if (auto st = CheckCollectionChange(none, record); !st.ok()) return st;
    } else if (record.seq > known_seq + 1) {
      return Status::InvalidArgument("malformed request");
    } else if (record.seq == known_seq + 1) {
      if (auto st = CheckCollectionChange(*known, record); !st.ok()) return st;
    } else {
      return Status::Ok();
    }
    // A pushed collection record is not a decision. A voter learns the next
    // one only after it has accepted that record. The others ask a voter.
    const Member* const self = FindMember(*topology, self_);
    if (self == nullptr || !self->voter) {
      return Status::Unavailable("node " + self_ +
                                 " asks a voter for the collection");
    }
    const EntryPtr entry = GetEntry(record.name);
    std::lock_guard lock(mu_);
    if (entry->value == nullptr || entry->value->seq != record.seq ||
        entry->value->wire != Encoded(record)) {
      return Status::InvalidArgument("malformed request");
    }
    return Status::Ok();
  }
  if (VotersOf(record).empty()) {
    return Status::InvalidArgument("malformed request");
  }
  // A node that does not know the cluster yet learns the topology by asking
  // a seed or a voter. A pushed record could plant a later seq that the
  // honest one would then lose to.
  if (topology->seq == 0) {
    return Status::Unavailable("node " + from +
                               " is not a member of the cluster");
  }
  if (!member) {
    return Status::Unavailable("node " + from +
                               " is not a member of the cluster");
  }
  if (record.seq > topology->seq + 1) {
    return Status::InvalidArgument("malformed request");
  }
  if (record.seq == topology->seq + 1) {
    if (auto st = CheckTopologyChange(*topology, record); !st.ok()) return st;
  }
  if (record.seq <= topology->seq) return Status::Ok();
  // A pushed topology is not a decision. A voter learns the next one only
  // after it has accepted that record. The others ask a voter.
  const Member* const self = FindMember(*topology, self_);
  if (self == nullptr || !self->voter) {
    return Status::Unavailable("node " + self_ +
                               " asks a voter for the topology");
  }
  std::lock_guard lock(mu_);
  if (topology_->value == nullptr || topology_->value->seq != record.seq ||
      topology_->value->wire != Encoded(record)) {
    return Status::InvalidArgument("malformed request");
  }
  return Status::Ok();
}

Status ClusterCatalog::Learn(const Record& record, bool sync_topology) const {
  const EntryPtr entry = GetEntry(record.name);
  bool topology_changed = false;
  bool learned_cluster = false;
  Record previous;
  {
    std::lock_guard lock(mu_);
    if (record.seq > entry->known->seq && record.is_topology()) {
      if (VotersOf(record).empty()) {
        return Status::InvalidArgument("topology: the last voter cannot go");
      }
      // A jump of more than one seq is how a node that missed changes catches
      // up. The next seq has to be a legal step.
      if (entry->known->seq > 0 && record.seq == entry->known->seq + 1) {
        if (auto st = CheckTopologyChange(*entry->known, record); !st.ok()) {
          return st;
        }
      }
      learned_cluster = entry->known->seq == 0;
      previous = *entry->known;
      // The topology has no files representing a collection.
      entry->known = std::make_shared<KnownRecord>(record);
      topology_changed = true;
    } else if (record.seq <= entry->known->seq &&
               !(record.is_topology() && sync_topology)) {
      return Status::Ok();
    }
  }
  if (record.is_topology()) {
    // Addresses heard while the cluster was unknown were not bound to a
    // member key. The seeds and the members say them again.
    if (learned_cluster) ForgetHeardAddresses();
    if (topology_changed) {
      ForgetDepartedMembers(previous, record);
      BindMemberAddresses(record);
    }
    const Status st = Save();
    if (topology_changed) Wake();
    return st;
  }
  const Gate::Closed closed(entry->gate);
  {
    std::lock_guard lock(mu_);
    const Record& known = *entry->known;
    if (record.seq <= known.seq) return Status::Ok();
    if ((known.seq == 0 && record.seq == 1) ||
        (known.seq > 0 && record.seq == known.seq + 1)) {
      if (auto st = CheckCollectionChange(known, record); !st.ok()) return st;
    }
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
      changes.virtual_nodes = info.virtual_nodes;
      changes.layout = info.layout;
      changes.epoch = info.epoch;
      changes.next_nodes = info.next_nodes;
      changes.next_epoch = info.next_epoch;
      changes.resize_phase = info.resize_phase;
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

std::optional<Reply> ClusterCatalog::RefuseVoteLocked(
    uint64_t epoch, uint64_t topology_seq) const {
  const KnownRecord& topology = *topology_->known;
  Vote vote = JudgeVote(topology, self_, epoch);
  if (topology.seq > topology_seq) vote = Vote::kAhead;
  if (topology.seq < topology_seq && vote != Vote::kAhead) vote = Vote::kBehind;
  if (vote == Vote::kGranted) return std::nullopt;
  // The proposer goes on with the later topology.
  if (vote == Vote::kAhead) return Reply{Status::Ok(), true, topology.wire};
  Writer out;
  out.Bool(false);
  out.U64(0);
  out.U8(static_cast<uint8_t>(vote));
  return Reply{Status::Ok(), false, out.Take()};
}

// [name][round][node][epoch of the proposer][topology seq]
// -> [bool promised][promised round] and, if promised,
//    [accepted round][accepted node][bool value][record]
// or, if this node may not vote in that epoch (R3), [false][0][u8 Vote], or
// its topology as a stale reply.
Status ClusterCatalog::AllowVote(const std::string&,
                                 const std::string& ballot_node,
                                 const std::string& from) const {
  if (from.empty() || ballot_node != from) {
    return Status::InvalidArgument("malformed request");
  }
  const RecordPtr topology = Topology();
  if (from != self_ && FindMember(*topology, from) == nullptr) {
    return Status::Unavailable("node " + from +
                               " is not a member of the cluster");
  }
  return Status::Ok();
}

Reply ClusterCatalog::Prepare(std::string_view payload,
                              const std::string& from) const {
  Reader in(payload);
  const std::string name = in.String();
  Ballot ballot;
  ballot.round = in.U64();
  ballot.node = in.String();
  const uint64_t epoch = in.U64();
  const uint64_t topology_seq = in.U64();
  if (!in.Done() ||
      (name != kTopologyName && !Catalog::ValidateName(name).ok())) {
    return {Status::InvalidArgument("malformed request"), false, {}};
  }
  if (auto st = AllowVote(name, ballot.node, from); !st.ok()) {
    return {st, false, {}};
  }
  const EntryPtr entry = GetEntry(name);
  Writer out;
  {
    std::lock_guard lock(mu_);
    if (!joined_) return {Joining(), false, {}};
    if (auto refused = RefuseVoteLocked(epoch, topology_seq)) return *refused;
    // A member can propose, and a round far ahead of the one already seen
    // would let that member freeze every later ballot.
    if (RoundTooFar(ballot.round, entry->promised.round, max_round_.load())) {
      return {Status::Unavailable("ballot round is too far ahead"), false, {}};
    }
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

// [round][node][epoch of the proposer][topology seq][record]
// -> [bool accepted][promised round], or a refusal as for Prepare
Reply ClusterCatalog::Accept(std::string_view payload,
                             const std::string& from) const {
  Reader in(payload);
  Ballot ballot;
  ballot.round = in.U64();
  ballot.node = in.String();
  const uint64_t epoch = in.U64();
  const uint64_t topology_seq = in.U64();
  auto record = DecodeRecord(&in);
  if (!record.ok() || !in.Done()) {
    return {Status::InvalidArgument("malformed request"), false, {}};
  }
  if (auto st = AllowVote(record.value().name, ballot.node, from); !st.ok()) {
    return {st, false, {}};
  }
  const EntryPtr entry = GetEntry(record.value().name);
  Writer out;
  {
    std::lock_guard lock(mu_);
    if (!joined_) return {Joining(), false, {}};
    if (auto refused = RefuseVoteLocked(epoch, topology_seq)) return *refused;
    if (RoundTooFar(ballot.round, entry->promised.round, max_round_.load())) {
      return {Status::Unavailable("ballot round is too far ahead"), false, {}};
    }
    if (record.value().is_topology()) {
      const Record& known = *topology_->known;
      const Record& next = record.value();
      // The accepted value can be newer than what this node has learned.
      // Taking the older learned record again would move the choice back.
      if (entry->value != nullptr && next.seq < entry->value->seq) {
        return {Status::InvalidArgument("malformed request"), false, {}};
      }
      const bool same =
          next.seq == known.seq && next.topology == known.topology &&
          next.previous_voters == known.previous_voters &&
          next.settled == known.settled && next.stage == known.stage;
      const bool step = known.seq > 0 && next.seq == known.seq + 1 &&
                        CheckTopologyChange(known, next).ok();
      if (VotersOf(next).empty() || (!same && !step)) {
        return {Status::InvalidArgument("malformed request"), false, {}};
      }
    } else {
      // The accepted value can be newer than what this node has learned.
      // A later ballot may repeat that value, or take the next legal change
      // of it. Anything else would let a member plant a record that no
      // honest change would make.
      const Record& next = record.value();
      const Record& known = *entry->known;
      const Record& base =
          entry->value != nullptr && entry->value->seq > known.seq
              ? static_cast<const Record&>(*entry->value)
              : known;
      if (next.seq < base.seq || next.seq > base.seq + 1) {
        return {Status::InvalidArgument("malformed request"), false, {}};
      }
      if (next.seq == base.seq) {
        if (base.seq == 0 || Encoded(next) != Encoded(base)) {
          return {Status::InvalidArgument("malformed request"), false, {}};
        }
      } else if (auto st = CheckCollectionChange(base, next); !st.ok()) {
        return {st, false, {}};
      }
    }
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
  if (auto st = Usable(); !st.ok()) return st;
  const Clock::time_point deadline = Deadline();
  const Clock::time_point patience = Clock::now() + kPatience;
  const uint64_t id = RandomBits();
  const auto agreed = [](const Answer& answer) {
    return answer.reply.ok() && Reader(answer.reply.body).Bool();
  };
  Status why = Status::Unavailable("cannot reach a majority of the voters");
  for (int attempt = 0; attempt == 0 || Clock::now() < deadline; ++attempt) {
    if (attempt > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(
          5 + RandomBits() % (20 * std::min(attempt, 10))));
    }
    // The voters of the topology that this node knows decide. If one of them
    // knows a later topology, this round fails and the next one uses that.
    const RecordPtr topology = Topology();
    const std::vector<std::string> voters = VotersOf(*topology);
    const size_t majority = Quorum(voters.size());
    const Judge judge = [&](const std::vector<Answer>& answers) {
      return static_cast<size_t>(std::count_if(answers.begin(), answers.end(),
                                               agreed)) >= majority;
    };
    // Takes note of rounds and topologies that the voters know, and tells the
    // topology to those that are behind (R3).
    const auto take_note = [&](const std::vector<Answer>& answers) {
      std::vector<std::string> behind;
      for (const Answer& answer : answers) {
        if (!answer.reply.ok()) continue;
        Reader in(answer.reply.body);
        const bool yes = in.Bool();
        const uint64_t round = in.U64();
        uint64_t seen = max_round_.load();
        // A voter that answers may be ahead. A round far ahead of the one
        // already seen would let that voter freeze later ballots.
        if (!BallotReplyAdoptable(round, seen)) continue;
        while (seen < round && !max_round_.compare_exchange_weak(seen, round)) {
        }
        if (!yes && in.More() &&
            in.U8() == static_cast<uint8_t>(Vote::kBehind)) {
          behind.push_back(answer.node);
        }
      }
      (void)LearnFrom(answers);
      if (behind.empty()) return;
      (void)AskAll(kLearn, topology->wire, behind, behind.size(),
                   std::min(deadline, Clock::now() + kPatience),
                   [&](const std::vector<Answer>& got) {
                     return got.size() == behind.size();
                   });
    };
    // Phase 1: a majority promises to ignore earlier rounds.
    if (max_round_.load() >= std::numeric_limits<uint64_t>::max() - 1) {
      return Status::Unavailable("ballot rounds exhausted");
    }
    const Ballot ballot{max_round_.fetch_add(1) + 1, self_};
    Writer prepare;
    prepare.Bytes(name);
    prepare.U64(ballot.round);
    prepare.Bytes(ballot.node);
    prepare.U64(topology->epoch());
    prepare.U64(topology->seq);
    std::vector<Answer> answers = AskAll(kPrepare, prepare.Take(), voters,
                                         voters.size(), deadline, judge);
    take_note(answers);
    if (!judge(answers)) {
      const auto answered = std::count_if(
          answers.begin(), answers.end(),
          [](const Answer& answer) { return answer.reply.status.ok(); });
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
      // R1 and R2 hold for every change of the topology, whoever makes it.
      if (changed.ok() && current.is_topology()) {
        if (auto st = CheckTopologyChange(current, changed.value()); !st.ok()) {
          changed = st;
        }
      }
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
    accept.U64(topology->epoch());
    accept.U64(topology->seq);
    Encode(next, &accept);
    answers =
        AskAll(kAccept, accept.Take(), voters, voters.size(), deadline, judge);
    take_note(answers);
    if (!judge(answers)) {
      why = Status::Unavailable(
          "no majority of the voters accepted the change; it may still take "
          "effect");
      continue;
    }

    // Send the decision to all known members. Wait for a majority of voters
    // and enough data replicas to overlap any quorum using the old placement.
    // Other members learn asynchronously, or refresh from the voters on demand.
    const Need fence(current.exists() ? current : next,
                     Consistency::kEachQuorum);
    const Judge learned_enough = [&](const std::vector<Answer>& got) {
      size_t voters_learned = 0;
      std::vector<std::string> learners;
      for (const Answer& answer : got) {
        if (!answer.reply.ok()) continue;
        voters_learned += Contains(voters, answer.node);
        learners.push_back(answer.node);
      }
      return voters_learned >= majority &&
             (next.is_topology() ||
              fence.Intersects(learners, /*include_target=*/true));
    };
    std::vector<std::string> nodes = MemberIds(*topology);
    for (const Member& member : next.topology) {
      if (!Contains(nodes, member.id)) nodes.push_back(member.id);
    }
    // Voters learn the push once they have accepted it. The others learn it
    // from a voter, so the push is repeated until the replicas have it.
    const Clock::time_point learn_until =
        std::min(deadline, Clock::now() + std::chrono::seconds(5));
    std::vector<Answer> learned;
    for (;;) {
      learned = AskAll(kLearn, Encoded(next), nodes, nodes.size(), learn_until,
                       learned_enough);
      if (next.is_topology() || learned_enough(learned) ||
          Clock::now() >= learn_until) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (auto st = Learn(next); !st.ok()) return st;
    if (!refused.ok()) {
      // The voters change only after the previous change is settled. That
      // wait ends by itself, so the same change is tried again.
      if (refused.code() == StatusCode::kUnavailable &&
          refused.message() == kSettlingVoters && Clock::now() < deadline) {
        why = refused;
        continue;
      }
      return refused;
    }
    if (!next.is_topology() && !learned_enough(learned)) {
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
    const Record& topology, const std::string& name, uint32_t factor,
    const std::vector<std::string>* keep,
    const DatacenterCopies& requested) const {
  std::vector<PlaceNode> nodes;
  for (const Member& member : topology.topology) {
    if (member.state == MemberState::kLeaving) continue;
    nodes.push_back({member.id, member.datacenter, member.rack, Up(member.id)});
  }
  return PlaceCopies(name, factor, nodes, keep, requested);
}

uint32_t ClusterCatalog::Places() const {
  const RecordPtr topology = Topology();
  return static_cast<uint32_t>(
      std::count_if(topology->topology.begin(), topology->topology.end(),
                    [](const Member& member) {
                      return member.state != MemberState::kLeaving;
                    }));
}

Status ClusterCatalog::Rearrange(Record* record) const {
  if (!record->exists() || record->moving() || !record->info.configured()) {
    return Status::Ok();
  }
  const std::vector<std::string>& now = record->replicas;
  // As many as it should have, or as there are places for now.
  const uint32_t factor =
      std::min<uint32_t>(record->info.replication.factor, Places());
  const auto& datacenters = record->info.replication.datacenters;
  const RecordPtr topology = Topology();
  auto nodes = Place(*topology, record->name, factor, nullptr, datacenters);
  if (!nodes.ok()) return nodes.status();
  const bool all_up =
      std::all_of(nodes.value().begin(), nodes.value().end(),
                  [&](const std::string& node) { return Up(node); });
  if (!all_up) {
    // Where it belongs is not possible now. What it has will do if it is as
    // many as it should be, even if some of them are down: they may be back
    // soon.
    const bool fits =
        now.size() == nodes.value().size() &&
        std::all_of(now.begin(), now.end(), [&](const std::string& node) {
          const Member* const member = FindMember(*topology, node);
          return member != nullptr && member->state != MemberState::kLeaving;
        });
    if (fits && datacenters.empty()) return Status::Ok();
    nodes = Place(*topology, record->name, factor, &now, datacenters);
    if (!nodes.ok()) return nodes.status();
  }
  if (nodes.value() == record->replicas) return Status::Ok();
  record->target = std::move(nodes).value();
  for (const std::string& node : record->target) {
    record->replica_datacenters.try_emplace(
        node, FindMember(*topology, node)->datacenter);
  }
  ++record->stage;
  return Status::Ok();
}

Status ClusterCatalog::CheckLevel(const CollectionInfo& info) const {
  if (info.columns.empty() && info.ttl_seconds == 0 &&
      info.virtual_nodes == 1) {
    return Status::Ok();
  }
  const RecordPtr topology = Topology();
  for (const auto& peer : Peers()) {
    // A node that is not a member can gossip, and must not hold up a setting.
    if (peer->up() && peer->level() < 1 &&
        FindMember(*topology, peer->id()) != nullptr) {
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
  // A collection that does not say has as many copies as there are nodes for
  // now, and more when more nodes join.
  const bool default_factor = replication.factor == 0;
  if (default_factor) replication.factor = options_.replication_factor;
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
  return [&] {
    const auto made =
        Propose(info.name, [&](const Record& current) -> Result<Record> {
          // A stale coordinator must never recreate an internal part that
          // was already dropped.
          if ((info.name.find('~') != std::string::npos && current.seq != 0) ||
              (current.exists() &&
               (placeholder || current.info.configured()))) {
            return Status::InvalidArgument("collection already exists");
          }
          const uint32_t copies = default_factor
                                      ? std::min(replication.factor, Places())
                                      : replication.factor;
          // Keeps nothing, but prefers nodes that are up.
          const std::vector<std::string> none;
          const RecordPtr topology = Topology();
          const auto nodes = Place(*topology, info.name, copies, &none,
                                   replication.datacenters);
          if (!nodes.ok()) return nodes.status();
          Record next;
          // Tells it apart from an earlier collection of the same name, whose
          // files are wiped (Learn).
          next.incarnation = current.incarnation + 1;
          next.stage = 1;
          next.info = info;
          next.replicas = nodes.value();
          for (const std::string& node : next.replicas) {
            next.replica_datacenters.emplace(
                node, FindMember(*topology, node)->datacenter);
          }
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
  if (changes.replication_factor.value_or(1) > Places()) {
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
        if (changes.expected_layout &&
            current.info.layout != *changes.expected_layout) {
          return Status::Aborted("the parts of the collection changed");
        }
        Record next = current;
        changes.ApplyTo(&next.info);
        if (changes.replication_factor || changes.datacenters) {
          if (auto st = Catalog::CheckReplication(&next.info.replication);
              !st.ok()) {
            return st;
          }
          if (changes.datacenters &&
              !next.info.replication.datacenters.empty()) {
            const auto admitted =
                Place(*Topology(), name, next.info.replication.factor, nullptr,
                      next.info.replication.datacenters);
            if (!admitted.ok()) return admitted.status();
          }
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
    const KnownRecord& record = *entry->known;
    if (record.exists() && !record.is_topology()) out.push_back(record.Info());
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
//     [bool value][record], then the public keys of members, then the
// addresses those members bound. The topology is one of the records.
Status ClusterCatalog::Save(const RecordPtr& joining_topology) const {
  // Also while writing, so that an older state cannot replace a newer one.
  std::lock_guard save_lock(save_mu_);
  Writer out;
  {
    std::lock_guard lock(mu_);
    if (joining_topology != nullptr && joining_topology != topology_->known) {
      return Status::Unavailable("topology changed while joining");
    }
    out.Bytes(self_);
    out.Bool(joined_ || joining_topology != nullptr);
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
  identity_->WriteKeys(&out);
  {
    std::lock_guard lock(bound_mu_);
    out.U32(static_cast<uint32_t>(bound_addresses_.size()));
    for (const auto& [id, address] : bound_addresses_) {
      out.Bytes(id);
      out.Bytes(address);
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
  // None: the first start as a node of a cluster. TryJoin finds one, or
  // begins one with the collections that are here.
  if (!file) return Status::Ok();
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
  Record loaded_topology;
  {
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
      if (record.Has(self_) && record.info.configured() &&
          entry->copy.applied && !local_->GetCollection(record.name)) {
        // Somebody deleted the files.
        entry->copy = {};
      }
      entry->known = std::make_shared<KnownRecord>(record);
      entries_[record.name] = std::move(entry);
    }
    if (const auto it = entries_.find(kTopologyName); it != entries_.end()) {
      loaded_topology = *it->second->known;
    }
  }
  if (!identity_->ReadKeys(&in)) return bad;
  std::map<std::string, std::string> bound;
  if (!in.Done()) {
    const uint32_t addresses = in.Count(4);
    for (uint32_t i = 0; i < addresses; ++i) {
      std::string id = in.String();
      std::string address = in.String();
      if (!in.ok() || !Catalog::ValidateName(id).ok() ||
          !ParseAddress(address).ok()) {
        return bad;
      }
      bound[std::move(id)] = std::move(address);
    }
  }
  if (!in.Done()) return bad;
  {
    std::lock_guard bound_lock(bound_mu_);
    bound_addresses_ = std::move(bound);
  }
  if (loaded_topology.seq > 0) {
    ForgetAbsentMembers(loaded_topology);
    BindMemberAddresses(loaded_topology);
  }
  return Status::Ok();
}

}  // namespace aster::cluster
