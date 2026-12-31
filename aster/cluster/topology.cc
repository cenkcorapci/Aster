// Who the nodes of the cluster are: gossip, joining, and the maintenance of
// the topology record. One thread gossips (GossipLoop); joining and
// maintenance run on the maintenance thread of repair.cc. The rules are in
// membership.h, the agreement on the record in schema.cc. Follows
// tla/AsterMembership.tla; docs/consistency.md, "Why the nodes of a cluster
// can change", explains it.

#include <algorithm>
#include <chrono>

#include "aster/cluster/cluster_catalog.h"
#include "aster/metrics/metrics.h"

namespace aster::cluster {
namespace {

// A gossip exchange that takes longer has failed.
constexpr auto kGossipTime = std::chrono::milliseconds(1500);

Reply Malformed() {
  return {Status::InvalidArgument("malformed request"), false, {}};
}

}  // namespace

std::string ClusterCatalog::AdmitGreeting(const Greeting& greeting,
                                          std::string* confirm) const {
  confirm->clear();
  const RecordPtr topology = Topology();
  // A node that is not a member yet, and a node that does not know the
  // cluster yet, may greet. The signature still has to match the key in the
  // greeting. That greeting does not store a member key, and the connection
  // ends once the id is a member and the stored key is another one.
  if (topology->seq == 0 || FindMember(*topology, greeting.from) == nullptr) {
    return {};
  }
  const std::string known = identity_->Known(greeting.from);
  // The stored key matches the signature already checked by the transport.
  // The nonce is single-use, so a replay of that greeting is refused.
  if (known == greeting.public_key) return {};
  // The key is new: the node lost its disk, or this one has not stored the
  // key yet. Confirm at the address that member bound, not at one gossip
  // heard. A caller that is not the member can gossip its own id.
  const std::string address = DialAddress(greeting.from);
  if (address.empty()) {
    return "node " + greeting.from + " did not confirm the greeting";
  }
  *confirm = address;
  return {};
}

void ClusterCatalog::RememberGreeting(const Greeting& greeting,
                                      bool confirmed) {
  // Only a current member's key is kept. A greeting before that would let a
  // caller plant a key and then speak as the member.
  const RecordPtr topology = Topology();
  if (FindMember(*topology, greeting.from) == nullptr) return;
  // The id may have become a member after a greeting that needed no
  // confirmation. A new key is kept only when that member confirmed it.
  if (identity_->Known(greeting.from) != greeting.public_key && !confirmed) {
    return;
  }
  const bool key_changed =
      identity_->RememberKey(greeting.from, greeting.public_key);
  bool address_changed = false;
  if (!greeting.address.empty() && ParseAddress(greeting.address).ok()) {
    const std::string before = BoundAddress(greeting.from);
    {
      std::lock_guard lock(bound_mu_);
      bound_addresses_[greeting.from] = greeting.address;
    }
    address_changed = before != greeting.address;
  }
  if (address_changed) {
    std::lock_guard lock(peers_mu_);
    const auto it = peers_.find(greeting.from);
    if (it != peers_.end() && it->second->address() != greeting.address) {
      auto found = it;
      RetirePeer(&found);
    }
  }
  if (key_changed || address_changed) (void)Save();
}

std::string ClusterCatalog::DialAddress(const std::string& id) const {
  if (id == self_) return options_.address;
  const std::string bound = BoundAddress(id);
  if (!bound.empty()) return bound;
  const RecordPtr topology = Topology();
  if (const Member* const member = FindMember(*topology, id);
      member != nullptr) {
    // A member is dialled at the address it joined with, or the one its last
    // accepted greeting named. Gossip is not that address.
    return ParseAddress(member->address).ok() ? member->address : std::string();
  }
  std::lock_guard lock(gossip_mu_);
  const auto& endpoints = gossiper_.endpoint_states();
  const auto it = endpoints.find(id);
  if (it == endpoints.end()) return {};
  return it->second.app.address;
}

void ClusterCatalog::BindMemberAddresses(const Record& topology) const {
  for (const Member& member : topology.topology) {
    if (member.id == self_ || !ParseAddress(member.address).ok()) continue;
    if (BoundAddress(member.id).empty()) {
      (void)BindAddress(member.id, member.address);
    }
  }
}

std::string ClusterCatalog::BoundAddress(const std::string& id) const {
  std::lock_guard lock(bound_mu_);
  const auto it = bound_addresses_.find(id);
  return it == bound_addresses_.end() ? std::string() : it->second;
}

bool ClusterCatalog::BindAddress(const std::string& id,
                                 const std::string& address) const {
  std::lock_guard lock(bound_mu_);
  std::string& stored = bound_addresses_[id];
  if (!stored.empty() && stored != address) return false;
  stored = address;
  return true;
}

bool ClusterCatalog::GreetingStillBound(const std::string& from,
                                        std::string_view public_key) const {
  const RecordPtr topology = Topology();
  if (topology->seq == 0 || FindMember(*topology, from) == nullptr) {
    return true;
  }
  return identity_->Known(from) == public_key;
}

void ClusterCatalog::ForgetDepartedMembers(const Record& before,
                                           const Record& after) const {
  std::vector<std::string> departed;
  for (const Member& member : before.topology) {
    if (FindMember(after, member.id) == nullptr) departed.push_back(member.id);
  }
  if (departed.empty()) return;
  {
    std::lock_guard lock(bound_mu_);
    for (const std::string& id : departed) bound_addresses_.erase(id);
  }
  for (const std::string& id : departed) identity_->ForgetKey(id);
  {
    std::lock_guard lock(admit_mu_);
    for (const std::string& id : departed) admissions_.erase(id);
    ++admit_generation_;
  }
  std::lock_guard lock(peers_mu_);
  for (const std::string& id : departed) {
    auto found = peers_.find(id);
    if (found != peers_.end()) RetirePeer(&found);
  }
}

void ClusterCatalog::ForgetAbsentMembers(const Record& topology) const {
  std::vector<std::string> absent;
  {
    std::lock_guard lock(bound_mu_);
    for (const auto& [id, _] : bound_addresses_) {
      if (FindMember(topology, id) == nullptr) absent.push_back(id);
    }
  }
  for (const std::string& id : identity_->KnownIds()) {
    if (FindMember(topology, id) == nullptr &&
        std::find(absent.begin(), absent.end(), id) == absent.end()) {
      absent.push_back(id);
    }
  }
  if (absent.empty()) return;
  {
    std::lock_guard lock(bound_mu_);
    for (const std::string& id : absent) bound_addresses_.erase(id);
  }
  for (const std::string& id : absent) identity_->ForgetKey(id);
}

void ClusterCatalog::ForgetHeardAddresses() const {
  std::vector<std::string> ids;
  {
    std::lock_guard lock(gossip_mu_);
    for (const auto& [id, state] : gossiper_.endpoint_states()) {
      if (id != self_) ids.push_back(id);
    }
    for (const std::string& id : ids) gossiper_.Remove(id);
  }
  std::lock_guard lock(peers_mu_);
  for (auto it = peers_.begin(); it != peers_.end();) RetirePeer(&it);
}

RecordPtr ClusterCatalog::Topology() const {
  std::lock_guard lock(mu_);
  return topology_->known;
}

// A node seen in gossip gets its peer here if the gossip round has not made it
// yet: a message can bring the address before the next round does.
std::shared_ptr<Peer> ClusterCatalog::FindPeer(const std::string& id) const {
  const std::string address = DialAddress(id);
  if (address.empty() || !ParseAddress(address).ok()) return nullptr;
  bool up = false;
  uint32_t level = 0;
  {
    std::lock_guard lock(gossip_mu_);
    const auto& endpoints = gossiper_.endpoint_states();
    const auto it = endpoints.find(id);
    if (it != endpoints.end()) {
      level = it->second.app.level;
      up = gossiper_.IsUp(id);
    }
  }
  const NodeAddress parsed = ParseAddress(address).value();
  std::lock_guard lock(peers_mu_);
  auto found = peers_.find(id);
  if (found != peers_.end() && found->second->address() != address) {
    RetirePeer(&found);
  }
  std::shared_ptr<Peer>& peer = peers_[id];
  if (peer == nullptr) {
    Peer::Options options;
    options.self = self_;
    options.id = id;
    options.host = parsed.host;
    options.port = parsed.port;
    options.key = options_.key;
    options.address = options_.address;
    options.identity = identity_.get();
    peer = std::make_shared<Peer>(std::move(options));
    peer->set_up(up);
    peer->set_level(level);
  }
  return peer;
}

std::vector<std::shared_ptr<Peer>> ClusterCatalog::Peers() const {
  std::lock_guard lock(peers_mu_);
  std::vector<std::shared_ptr<Peer>> out;
  out.reserve(peers_.size());
  for (const auto& [_, peer] : peers_) out.push_back(peer);
  return out;
}

bool ClusterCatalog::Up(const std::string& node) const {
  if (node == self_) return true;
  const auto peer = FindPeer(node);
  return peer != nullptr && peer->up();
}

std::optional<ClusterState> ClusterCatalog::Cluster() const {
  const bool ready = Ready();
  ClusterState state;
  state.node_id = self_;
  RecordPtr topology;
  NodeState self;
  bool joined;
  {
    std::lock_guard lock(mu_);
    topology = topology_->known;
    self.error = join_error_;
    joined = joined_;
  }
  self.id = self_;
  self.address = options_.address;
  self.self = self.up = true;
  self.ready = ready;
  state.epoch = topology->epoch();
  state.settled = topology->settled;
  self.datacenter = options_.datacenter;
  self.rack = options_.rack;
  self.state = "joining";
  std::lock_guard lock(gossip_mu_);
  const auto& endpoints = gossiper_.endpoint_states();
  for (const Member& member : topology->topology) {
    NodeState node;
    if (member.id == self_) {
      node = self;
    } else {
      node.id = member.id;
      const auto it = endpoints.find(member.id);
      const bool known = it != endpoints.end();
      node.up = gossiper_.IsUp(member.id);
      if (known) node.address = it->second.app.address;
      const bool joined = known && it->second.app.joined;
      node.ready = node.up && joined && it->second.app.ready;
      node.error = !known     ? "no contact yet"
                   : !node.up ? "does not answer"
                   : !joined  ? "joining the cluster"
                              : "";
    }
    node.datacenter = member.datacenter;
    node.rack = member.rack;
    node.state = member.state == MemberState::kLeaving ? "leaving" : "normal";
    node.voter = member.voter;
    state.nodes.push_back(std::move(node));
  }
  if (FindMember(*topology, self_) == nullptr) {
    if (joined) {
      self.state = "removed";
      self.error = "this node was removed from the cluster";
    }
    state.nodes.push_back(std::move(self));
  }
  return state;
}

Status ClusterCatalog::RemoveNode(const std::string& id, bool force) {
  const auto changed =
      Propose(kTopologyName, [&](const Record& current) -> Result<Record> {
        const Member* const member = FindMember(current, id);
        if (member == nullptr) return Status::NotFound("node not found");
        if (current.topology.size() == 1) {
          return Status::InvalidArgument("the last node cannot be removed");
        }
        Record next = current;
        if (force) {
          if (member->voter) {
            next = ApplyVoterStep(std::move(next), {.add = false, .node = id});
          }
          DropMember(&next, id);
          return next;
        }
        if (member->state == MemberState::kLeaving) return next;
        size_t remaining = 0;
        DatacenterCopies available;
        for (const Member& other : current.topology) {
          if (other.id == id || other.state != MemberState::kNormal) continue;
          ++remaining;
          ++available[other.datacenter];
        }
        if (remaining == 0) {
          return Status::InvalidArgument("one node must remain in the cluster");
        }
        {
          std::lock_guard lock(mu_);
          for (const auto& [name, entry] : entries_) {
            if (entry == topology_ || !entry->known->exists()) continue;
            const auto& replication = entry->known->info.replication;
            if (replication.factor > remaining) {
              return Status::InvalidArgument(
                  "too few nodes would remain for collection " + name);
            }
            for (const auto& [datacenter, copies] : replication.datacenters) {
              if (copies > available[datacenter]) {
                return Status::InvalidArgument(
                    "too few nodes would remain in data center " + datacenter +
                    " for collection " + name);
              }
            }
          }
        }
        Member leaving = *member;
        leaving.state = MemberState::kLeaving;
        PutMember(&next, std::move(leaving));
        return next;
      });
  return changed.ok() ? Status::Ok() : changed.status();
}

// ---------------------------------------------------------------------------
// Gossip
// ---------------------------------------------------------------------------

void ClusterCatalog::RetirePeer(
    std::map<std::string, std::shared_ptr<Peer>>::iterator* it) const {
  (*it)->second->set_up(false);
  retired_.push_back(std::move((*it)->second));
  *it = peers_.erase(*it);
}

void ClusterCatalog::GossipLoop() {
  while (!Stopping()) {
    GossipRound();
    std::unique_lock lock(wake_mu_);
    wake_.wait_for(lock, std::chrono::milliseconds(options_.gossip_interval_ms),
                   [&] { return Stopping(); });
  }
}

std::string ClusterCatalog::GossipState() const {
  GossipWire message;
  message.from = self_;
  {
    std::lock_guard lock(mu_);
    message.has_topology = topology_->known->seq != 0;
    message.digest = RecordsDigestLocked();
  }
  {
    std::lock_guard lock(gossip_mu_);
    message.states = gossiper_.endpoint_states();
  }
  if (!announce_.load()) message.states.erase(self_);
  Writer out;
  Encode(message, &out);
  return out.Take();
}

void ClusterCatalog::MergeGossip(const GossipWire& message,
                                 bool from_seed) const {
  const RecordPtr topology = Topology();
  // Whether the sender tells of itself, or only listens.
  const bool direct = message.states.count(message.from) > 0;
  // Up or down as the gossip says now, for the peers that are not told of it
  // until the next round.
  struct Heard {
    std::string id;
    bool up;
    uint32_t level;
  };
  std::vector<Heard> heard;
  {
    std::lock_guard lock(gossip_mu_);
    GossipMessage accepted;
    if (direct) accepted.from = message.from;
    const bool sender_member =
        message.from == self_ || FindMember(*topology, message.from) != nullptr;
    for (const auto& [id, state] : message.states) {
      // Only a member may speak of another node. A stranger with the key
      // must not rewrite an address or a heartbeat. Before the topology is
      // known nobody is a member yet; a seed that this node dialled may
      // still introduce the members it knows.
      if (id != message.from && !sender_member &&
          !(from_seed && topology->seq == 0)) {
        continue;
      }
      if (id == self_ && state.app.address != options_.address) {
        // Somebody else has this id, or had it. TryJoin decides.
        if (!twin_ || twin_->heartbeat != state.heartbeat) {
          twin_ = Twin{state.heartbeat, state.app.address, Clock::now()};
        }
      }
      // A node that is neither a member nor known is not taken from hearsay:
      // one that was removed would come back for ever.
      if (id == message.from || gossiper_.Has(id) ||
          FindMember(*topology, id) != nullptr) {
        accepted.states[id] = state;
      }
    }
    gossiper_.Ingest(accepted);
    for (const auto& [id, state] : accepted.states) {
      if (id != self_) {
        heard.push_back({id, gossiper_.IsUp(id), state.app.level});
      }
    }
  }
  for (const Heard& node : heard) {
    if (const auto peer = FindPeer(node.id)) {
      peer->set_up(node.up);
      peer->set_level(node.level);
    }
  }
  if (!direct) return;
  std::lock_guard lock(mu_);
  met_.insert(message.from);
}

Reply ClusterCatalog::Gossip(std::string_view payload,
                             const std::string& from) const {
  Reader in(payload);
  const auto message = DecodeGossip(&in);
  // The greeting names the sender. Gossip that claims another id would let a
  // node with the key take over somebody else's address.
  if (!message.ok() || from.empty() || message.value().from != from) {
    return Malformed();
  }
  MergeGossip(message.value());
  return {Status::Ok(), false, GossipState()};
}

bool ClusterCatalog::GossipAnswered(const Reply& reply, Peer* seed,
                                    const std::string& asked) const {
  if (!reply.ok()) return false;
  Reader in(reply.body);
  const auto decoded = DecodeGossip(&in);
  if (!decoded.ok()) return false;
  const GossipWire& message = decoded.value();
  if (message.from == self_) return false;
  // The answer comes from the node that was asked, or from whoever is at a
  // seed. It must not claim another id.
  if (!asked.empty() && message.from != asked) return false;
  // A seed is greeted without an id. Once this node knows the cluster, that
  // answer counts only as the member whose bound address is the seed. The
  // reply must not choose which member that is.
  if (seed != nullptr && Topology()->seq > 0) {
    std::string owner;
    const RecordPtr topology = Topology();
    for (const Member& member : topology->topology) {
      if (DialAddress(member.id) == seed->address()) {
        owner = member.id;
        break;
      }
    }
    if (owner.empty() || message.from != owner) return false;
  }
  if (message.has_topology) cluster_exists_.store(true);
  MergeGossip(message, /*from_seed=*/seed != nullptr);
  Writer payload;
  {
    std::lock_guard lock(mu_);
    const uint64_t mine = RecordsDigestLocked();
    if (!message.has_topology || message.digest == mine) {
      return !message.has_topology;
    }
    payload.U64(mine);
    payload.Bool(false);
  }
  // The other node knows different records. Some may be news here.
  const std::shared_ptr<Peer> peer = FindPeer(message.from);
  Peer* const from = seed != nullptr ? seed : peer.get();
  if (from == nullptr) return false;
  const Reply records =
      from->Call(kRecords, payload.str(), Deadline(), /*even_if_down=*/true);
  if (!records.ok()) return false;
  // Before the cluster is known, the node that was asked teaches the topology.
  // After that, one voter must not install a record the others did not report.
  if (Topology()->seq == 0) {
    LearnAll(records.body, message.from);
  } else {
    (void)RefreshFromVoters();
  }
  return false;
}

void ClusterCatalog::GossipRound() {
  const bool ready = Ready();
  ApplicationState app;
  app.address = options_.address;
  app.level = kLevel;
  app.ready = ready;
  app.datacenter = options_.datacenter;
  app.rack = options_.rack;
  RecordPtr topology;
  {
    std::lock_guard lock(mu_);
    topology = topology_->known;
    app.joined = joined_;
    app.digest = RecordsDigestLocked();
  }
  const bool member = FindMember(*topology, self_) != nullptr;

  // What the gossip says of the others now.
  struct Seen {
    std::string id, address;
    uint32_t level;
    bool up;
  };
  std::vector<Seen> seen;
  {
    std::lock_guard lock(gossip_mu_);
    gossiper_.SetFailureThreshold(DetectorFor(options_.gossip_interval_ms,
                                              options_.failure_timeout_ms,
                                              topology->topology.size())
                                      .threshold);
    gossiper_.SetLocal(app);
    gossiper_.Heartbeat();
    gossiper_.Tick();
    std::vector<std::string> gone;
    for (const auto& [id, state] : gossiper_.endpoint_states()) {
      if (id == self_) continue;
      const bool up = gossiper_.IsUp(id);
      // A node that is neither a member nor up is forgotten: it was removed,
      // or gave up joining. If it comes back, it says so itself.
      if (!up && topology->seq > 0 && FindMember(*topology, id) == nullptr) {
        gone.push_back(id);
      } else if (!state.app.address.empty()) {
        seen.push_back({id, state.app.address, state.app.level, up});
      }
    }
    for (const std::string& id : gone) gossiper_.Remove(id);
  }

  // Peers follow: one for every node with an address, at that address.
  std::vector<std::string> came_up, went_down, live, down;
  std::set<std::string> up_now;
  {
    std::map<std::string, std::string> addresses;
    for (const Seen& node : seen) {
      const std::string dial = DialAddress(node.id);
      // A member is not dialled at an address gossip named.
      if (dial.empty() && FindMember(*topology, node.id) != nullptr) continue;
      addresses[node.id] = dial.empty() ? node.address : dial;
    }
    std::lock_guard lock(peers_mu_);
    for (auto it = peers_.begin(); it != peers_.end();) {
      const auto now = addresses.find(it->first);
      if (now != addresses.end() && now->second == it->second->address()) {
        ++it;
        continue;
      }
      RetirePeer(&it);
    }
    for (const Seen& node : seen) {
      std::shared_ptr<Peer>& peer = peers_[node.id];
      if (peer == nullptr) {
        const std::string& dial = addresses[node.id];
        if (!ParseAddress(dial).ok()) continue;
        const NodeAddress address = ParseAddress(dial).value();
        Peer::Options options;
        options.self = self_;
        options.id = node.id;
        options.host = address.host;
        options.port = address.port;
        options.key = options_.key;
        options.address = options_.address;
        options.identity = identity_.get();
        peer = std::make_shared<Peer>(std::move(options));
      }
      peer->set_up(node.up);
      peer->set_level(node.level);
      if (node.up) up_now.insert(node.id);
      if (FindMember(*topology, node.id) != nullptr) {
        (node.up ? live : down).push_back(node.id);
      }
    }
  }
  // Nobody can get hold of a retired peer any more, so one that only this
  // list has is not in use. Learning the cluster can retire a peer too.
  {
    std::lock_guard lock(peers_mu_);
    std::erase_if(retired_, [](const std::shared_ptr<Peer>& peer) {
      return peer.use_count() == 1;
    });
  }
  for (const std::string& id : up_now) {
    if (was_up_.count(id) == 0) came_up.push_back(id);
  }
  for (const std::string& id : was_up_) {
    if (up_now.count(id) == 0) went_down.push_back(id);
  }
  was_up_ = std::move(up_now);
  if (!went_down.empty()) {
    // They miss writes from now on, whoever sends them.
    std::lock_guard lock(mu_);
    for (const auto& [_, entry] : entries_) {
      if (!entry->known->Has(self_)) continue;
      for (const std::string& id : went_down) {
        if (entry->known->Has(id)) entry->dirty.insert(id);
      }
    }
  }
  MetricsRegistry::Instance()
      .Gauge("cluster_nodes_up")
      .Set(static_cast<int64_t>(live.size()) + 1);
  if (!came_up.empty()) Wake();

  // Exchange state with some of them. The answers come on other threads, so
  // that a node that hangs does not hold up the heartbeat of this one.
  std::vector<std::string> seeds;
  for (const auto& peer : seed_peers_) seeds.push_back(peer->address());
  const bool all_seeds = !member || live.empty();
  const GossipTargets targets =
      ChooseGossipTargets(live, down, seeds, all_seeds, RandomBits);
  const auto payload = std::make_shared<const std::string>(GossipState());
  const Clock::time_point deadline = Clock::now() + kGossipTime;
  for (const std::string& id : targets.nodes) {
    if (const auto peer = FindPeer(id)) {
      peer->Send(
          kGossip, payload, deadline,
          [this, id](Reply reply) { GossipAnswered(reply, nullptr, id); },
          /*even_if_down=*/true);
    }
  }
  // An unanswered seed may belong to a cluster that already exists.
  const auto pending_clear =
      std::make_shared<std::atomic<size_t>>(targets.seeds.size());
  for (const std::string& address : targets.seeds) {
    const auto peer = std::find_if(
        seed_peers_.begin(), seed_peers_.end(),
        [&](const auto& seed) { return seed->address() == address; });
    (*peer)->Send(
        kGossip, payload, deadline,
        [this, seed = peer->get(), pending_clear, all_seeds](Reply reply) {
          const bool clear = GossipAnswered(reply, seed, {});
          if (all_seeds && clear && pending_clear->fetch_sub(1) == 1) {
            seeds_clear_.store(true);
            Wake();
          }
        },
        /*even_if_down=*/true);
  }
}

// ---------------------------------------------------------------------------
// Joining
// ---------------------------------------------------------------------------

bool ClusterCatalog::TryJoin() {
  const auto wait = [&](std::string why) {
    std::lock_guard lock(mu_);
    join_error_ = std::move(why);
    return false;
  };
  const RecordPtr topology = Topology();
  if (topology->seq == 0) {
    // No cluster known. Only the node that the others look for first begins
    // one, and only after every peer seed confirms it knows of none.
    if (!options_.seeds.empty() && options_.seeds[0] != options_.address) {
      return wait("waiting for a seed that knows the cluster");
    }
    if (cluster_exists_.load()) return wait("learning the cluster");
    if (!seed_peers_.empty() && !seeds_clear_.load()) {
      return wait("waiting for every seed before bootstrapping");
    }
    return Bootstrap();
  }
  if (FindMember(*topology, self_) == nullptr) {
    if (freshly_added_) return wait("this node was removed from the cluster");
    if (!local_->ListCollections().empty()) {
      return wait(
          "only the first node of a cluster may bring collections; start this "
          "one with an empty data directory");
    }
    announce_.store(true);
    if (!RefreshFromVoters().ok()) {
      return wait("waiting for a majority of the voters");
    }
    // A member proposes the addition. This node does not vote, so a node
    // that is not a member cannot move the topology ballot.
    asked_join_ = true;
    if (const Status asked = AskAdmit(); !asked.ok()) {
      return wait(asked.message());
    }
    if (!RefreshFromVoters().ok()) {
      return wait("waiting for a majority of the voters");
    }
    if (FindMember(*Topology(), self_) == nullptr) {
      return wait("waiting to join the cluster");
    }
  } else {
    const Member* member = FindMember(*topology, self_);
    if (member->datacenter != options_.datacenter) {
      return wait("this node belongs to data center " + member->datacenter);
    }
  }
  // The addition can land after the ask returns. This process asked to join,
  // so seeing the id now is that join, not a restart after a lost disk.
  // Ask again: the member answers from the address it bound, and another
  // process with the same id is refused.
  if (!freshly_added_ && asked_join_) {
    if (const Status asked = AskAdmit(); !asked.ok()) {
      return wait(asked.message());
    }
    freshly_added_ = true;
  }
  if (freshly_added_) {
    if (const Status refreshed = RefreshFromVoters(); !refreshed.ok()) {
      return wait(refreshed.message());
    }
    return FinishJoin(Topology());
  }

  // This id belongs to a member, but this process has not joined. It may
  // have lost its disk, or another process may still use the same id.
  // A topology that could not be saved is the reason this process is still
  // joining; waiting for an earlier process would hide that.
  if (const Status saved = Save(); !saved.ok()) return wait(saved.message());
  const Clock::time_point now = Clock::now();
  if (!listening_since_) listening_since_ = now;
  const auto timeout = std::chrono::milliseconds(options_.failure_timeout_ms);
  std::string duplicate;
  {
    std::lock_guard lock(gossip_mu_);
    if (twin_ && now < twin_->advanced + timeout) duplicate = twin_->address;
  }
  if (!duplicate.empty()) {
    return wait("a node with the id " + self_ + " runs at " + duplicate);
  }
  if (now < *listening_since_ + timeout) {
    return wait("making sure that no other node has the id " + self_);
  }
  // Old proposals may still hold a promise made by the previous process.
  if (now < started_ + std::chrono::milliseconds(options_.recovery_wait_ms)) {
    return wait("waiting for proposals from the previous process to expire");
  }
  announce_.store(true);
  const RecordPtr recovered = TakeOver();
  return recovered != nullptr && FinishJoin(recovered);
}

Status ClusterCatalog::AskAdmit() {
  Writer payload;
  payload.Bytes(options_.address);
  payload.Bytes(options_.datacenter);
  payload.Bytes(options_.rack);
  const std::string body = payload.Take();
  Status why = Status::Unavailable("cannot reach a member of the cluster");
  for (const std::string& voter : VotersOf(*Topology())) {
    if (voter == self_) continue;
    const auto peer = FindPeer(voter);
    if (peer == nullptr) continue;
    const Reply reply =
        peer->Call(kAdmit, body, Deadline(), /*even_if_down=*/true);
    if (reply.ok()) return Status::Ok();
    why = reply.status;
    if (why.message().find("runs at") != std::string::npos ||
        why.message().find("meanwhile") != std::string::npos) {
      return why;
    }
  }
  return why;
}

Reply ClusterCatalog::QueueJoin(std::string_view payload,
                                const std::string& from) const {
  Reader in(payload);
  Admission asked;
  asked.address = in.String();
  asked.datacenter = in.String();
  asked.rack = in.String();
  if (!in.Done() || from.empty() || !ParseAddress(asked.address).ok() ||
      !Catalog::ValidateName(asked.datacenter).ok() ||
      !Catalog::ValidateName(asked.rack).ok()) {
    return {Status::InvalidArgument("malformed request"), false, {}};
  }
  if (auto st = Usable(); !st.ok()) return {st, false, {}};
  if (FindMember(*Topology(), self_) == nullptr) {
    return {Status::Unavailable("node " + self_ +
                                " is not a member of the cluster"),
            false,
            {}};
  }
  if (FindMember(*Topology(), from) != nullptr) {
    const std::string known = DialAddress(from);
    if (!known.empty() && known != asked.address) {
      return {Status::Unavailable("a node with the id " + from + " runs at " +
                                  known),
              false,
              {}};
    }
    if (known.empty()) {
      return {Status::Unavailable("changed meanwhile"), false, {}};
    }
    return {Status::Ok(), false, {}};
  }
  // A join that is still waiting keeps the address it asked with. The
  // address is bound only when the node becomes a member, so a refused
  // join cannot hold the id.
  {
    std::lock_guard lock(admit_mu_);
    if (const auto pending = admissions_.find(from);
        pending != admissions_.end()) {
      if (pending->second.address != asked.address) {
        return {Status::Unavailable("a node with the id " + from + " runs at " +
                                    pending->second.address),
                false,
                {}};
      }
      return {Status::Ok(), false, {}};
    }
    if (admissions_.size() >= 64) {
      return {Status::Unavailable("too many nodes are joining"), false, {}};
    }
    admissions_[from] = std::move(asked);
  }
  Wake();
  return {Status::Ok(), false, {}};
}

bool ClusterCatalog::AdmitPending() {
  std::map<std::string, Admission> pending;
  uint64_t generation = 0;
  {
    std::lock_guard lock(admit_mu_);
    pending.swap(admissions_);
    generation = admit_generation_;
  }
  bool added = false;
  for (const auto& [id, asked] : pending) {
    if (Stopping()) break;
    {
      std::lock_guard lock(admit_mu_);
      // A removal after this batch was taken drops the joins queued before it.
      if (admit_generation_ != generation) break;
    }
    if (FindMember(*Topology(), id) != nullptr) continue;
    const auto proposed =
        Propose(kTopologyName, [&](const Record& current) -> Result<Record> {
          {
            std::lock_guard lock(admit_mu_);
            if (admit_generation_ != generation) {
              return Status::Unavailable("changed meanwhile");
            }
          }
          if (FindMember(current, id) != nullptr) {
            return Status::Unavailable("changed meanwhile");
          }
          Record next = current;
          PutMember(&next, {id, asked.datacenter, asked.rack,
                            MemberState::kNormal, false, asked.address});
          return next;
        });
    if (proposed.ok()) added = true;
  }
  return added;
}

bool ClusterCatalog::FinishJoin(const RecordPtr& topology) {
  const Status saved = Save(topology);
  std::lock_guard lock(mu_);
  if (!saved.ok()) {
    join_error_ = saved.message();
    return false;
  }
  if (topology_->known != topology || FindMember(*topology, self_) == nullptr) {
    join_error_ = "topology changed while joining";
    return false;
  }
  joined_ = true;
  join_error_.clear();
  return true;
}

bool ClusterCatalog::Bootstrap() {
  const auto collections = local_->ListCollections();
  RecordPtr topology;
  {
    std::lock_guard lock(mu_);
    if (topology_->known->seq > 0 || cluster_exists_.load()) return false;
    topology = std::make_shared<KnownRecord>(
        FirstTopology({self_, options_.datacenter, options_.rack,
                       MemberState::kNormal, true, options_.address},
                      RandomBits()));
    topology_->known = topology;
    topology_->value = topology;
    // Collections that a single server made stay, with this node as their only
    // replica for now.
    for (const CollectionInfo& info : collections) {
      if (!info.configured()) continue;
      Record first;
      first.name = info.name;
      first.seq = first.incarnation = first.stage = 1;
      first.change = RandomBits();
      first.info = info;
      first.info.replication = {options_.replication_factor,
                                options_.write_consistency,
                                options_.read_consistency};
      first.replicas = {self_};
      first.replica_datacenters.emplace(self_, options_.datacenter);
      const auto record = std::make_shared<KnownRecord>(std::move(first));
      EntryPtr& entry = entries_[info.name];
      if (entry == nullptr) entry = std::make_shared<Entry>();
      entry->known = record;
      entry->value = record;
      entry->copy = {.complete = true, .applied = true};
    }
  }
  freshly_added_ = true;
  ForgetHeardAddresses();
  BindMemberAddresses(*topology);
  if (!FinishJoin(topology)) return false;
  announce_.store(true);
  return true;
}

// A node that forgot its promises must recover from the latest voter sets.
RecordPtr ClusterCatalog::TakeOver() {
  // Needs mu_. An in-flight topology change might have won even when only
  // its acceptors have heard of it.
  const auto voter_sets = [&] {
    const Record& known = *topology_->known;
    std::set<std::vector<std::string>> sets{VotersOf(known)};
    if (!known.settled && !known.previous_voters.empty()) {
      sets.insert(known.previous_voters);
    }
    const RecordPtr& accepted = topology_->value;
    if (accepted != nullptr && accepted->seq > known.seq) {
      sets.insert(VotersOf(*accepted));
      if (!accepted->previous_voters.empty()) {
        sets.insert(accepted->previous_voters);
      }
    }
    return sets;
  };

  std::set<std::string> candidates;
  {
    std::lock_guard lock(mu_);
    for (const auto& voters : voter_sets()) {
      candidates.insert(voters.begin(), voters.end());
    }
  }
  candidates.erase(self_);
  const std::vector<std::string> nodes(candidates.begin(), candidates.end());
  Writer payload;
  payload.U64(0);
  payload.Bool(true);
  const auto answers = AskAll(kRecords, payload.Take(), nodes, nodes.size(),
                              Deadline(), [&](const std::vector<Answer>& got) {
                                return got.size() == nodes.size();
                              });
  struct Heard {
    Record known;
    Votes votes;
  };
  std::vector<std::pair<std::string, std::vector<Heard>>> heard;
  std::set<std::string> recovered;
  for (const Answer& answer : answers) {
    if (!answer.reply.ok() || !Reader(answer.reply.body).Bool()) continue;
    bool stored = true;
    std::vector<Heard> records;
    const bool valid =
        ForEachRecord(answer.reply.body, [&](Record known, Votes votes) {
          const EntryPtr entry = GetEntry(known.name);
          {
            std::lock_guard lock(mu_);
            if (votes.value != nullptr &&
                (entry->value == nullptr || entry->accepted < votes.accepted ||
                 (entry->accepted == votes.accepted &&
                  entry->value->seq < votes.value->seq))) {
              entry->accepted = votes.accepted;
              entry->value = votes.value;
            }
          }
          records.push_back({std::move(known), std::move(votes)});
        });
    if (valid && stored) {
      recovered.insert(answer.node);
      heard.push_back({answer.node, std::move(records)});
    }
  }
  // A record is recovered only when the voters agree on it. One answer must
  // not install a jump the others did not report.
  if (!LearnAgreed(answers)) {
    join_error_ = "waiting for the voters to recover and agree on the records";
    return nullptr;
  }
  {
    std::lock_guard lock(mu_);
    for (const auto& voters : voter_sets()) {
      const auto count = std::count_if(
          voters.begin(), voters.end(),
          [&](const std::string& id) { return recovered.contains(id); });
      if (static_cast<size_t>(count) < Quota(voters.size())) {
        join_error_ =
            "waiting for other voters to recover the records and promises";
        return nullptr;
      }
    }
  }
  // A voter that reports a promise far ahead of the others must not freeze
  // the node that is recovering its disk. A promise is kept only after
  // enough voters have answered, so one reply cannot raise it and then fail.
  std::map<std::string, std::vector<Ballot>> promises;
  for (const auto& [node, records] : heard) {
    (void)node;
    for (const Heard& record : records) {
      promises[record.known.name].push_back(record.votes.promised);
    }
  }
  for (const auto& [name, ballots] : promises) {
    std::vector<uint64_t> rounds;
    rounds.reserve(ballots.size());
    for (const Ballot& ballot : ballots) rounds.push_back(ballot.round);
    uint64_t seen = 0;
    {
      const EntryPtr entry = GetEntry(name);
      std::lock_guard lock(mu_);
      seen = entry->promised.round;
    }
    const uint64_t chosen = RecoveredPromise(rounds, seen);
    if (chosen == 0) continue;
    Ballot adopted;
    for (const Ballot& ballot : ballots) {
      if (ballot.round == chosen) adopted = std::max(adopted, ballot);
    }
    const EntryPtr entry = GetEntry(name);
    std::lock_guard lock(mu_);
    max_round_ = std::max(max_round_.load(), adopted.round);
    entry->promised = std::max(entry->promised, adopted);
  }
  return topology_->known;
}

// ---------------------------------------------------------------------------
// Maintenance of the topology
// ---------------------------------------------------------------------------

bool ClusterCatalog::MaintainTopology() {
  const RecordPtr topology = Topology();
  const Member* const self = FindMember(*topology, self_);
  if (self == nullptr) return false;
  const auto unchanged = [&](const Record& current) {
    return current.seq == topology->seq;
  };
  if (self->rack != options_.rack) {
    // It was moved, or its settings were corrected.
    return Propose(kTopologyName,
                   [&](const Record& current) -> Result<Record> {
                     const Member* const now = FindMember(current, self_);
                     if (now == nullptr) {
                       return Status::Unavailable("changed meanwhile");
                     }
                     Member moved = *now;
                     moved.rack = options_.rack;
                     Record next = current;
                     PutMember(&next, std::move(moved));
                     return next;
                   })
        .ok();
  }
  // The rest is for one node, by convention. If two think that it is them,
  // one of their changes wins.
  const IsUp up = [&](const std::string& node) { return Up(node); };
  if (LeaderOf(*topology, up) != self_) return false;
  if (!topology->settled) return Settle(topology).ok();
  // A new voter must be able to vote.
  const IsUp fit = [&](const std::string& node) {
    if (!Up(node)) return false;
    std::lock_guard lock(gossip_mu_);
    const auto& endpoints = gossiper_.endpoint_states();
    const auto it = endpoints.find(node);
    return it != endpoints.end() && it->second.app.joined;
  };
  const auto step = NextVoterStep(*topology, options_.voters, fit);
  if (!step) {
    for (const Member& member : topology->topology) {
      if (!member.voter && member.state == MemberState::kLeaving) {
        return Retire(topology, member.id);
      }
    }
    return false;
  }
  return Propose(kTopologyName,
                 [&](const Record& current) -> Result<Record> {
                   if (!unchanged(current)) {
                     return Status::Unavailable("changed meanwhile");
                   }
                   return ApplyVoterStep(current, *step);
                 })
      .ok();
}

std::set<std::string> ClusterCatalog::StoreTopologyOnVoters(
    const RecordPtr& topology, const std::vector<std::string>& voters) const {
  const auto stored = AskAll(kLearn, topology->wire, voters, voters.size(),
                             Deadline(), [&](const std::vector<Answer>& got) {
                               return got.size() == voters.size();
                             });
  std::set<std::string> nodes;
  for (const Answer& answer : stored) {
    if (answer.reply.ok()) nodes.insert(answer.node);
  }
  return nodes;
}

bool ClusterCatalog::Retire(const RecordPtr& topology, const std::string& id) {
  {
    std::lock_guard lock(mu_);
    for (const auto& [_, entry] : entries_) {
      if (entry->known->Has(id)) return false;
    }
  }

  // A majority must know the topology that excludes this node from new
  // placements. Check for records that an earlier majority accepted but has
  // not announced yet before dropping the node.
  const std::vector<std::string> voters = VotersOf(*topology);
  const auto all = [&](const std::vector<Answer>& got) {
    return got.size() == voters.size();
  };
  const auto stored = StoreTopologyOnVoters(topology, voters);
  if (stored.size() < Quorum(voters.size())) return false;
  Writer request;
  request.U64(0);
  request.Bool(true);
  const auto answers =
      AskAll(kRecords, request.Take(), voters, voters.size(), Deadline(), all);
  size_t confirmed = 0;
  bool drained = true;
  std::set<std::string> outstanding;
  for (const Answer& answer : answers) {
    if (!answer.reply.ok() || !Reader(answer.reply.body).Bool()) continue;
    bool same_topology = false;
    const bool valid =
        ForEachRecord(answer.reply.body, [&](Record known, Votes votes) {
          if (known.is_topology()) {
            same_topology = known.seq == topology->seq;
            return;
          }
          if (votes.value != nullptr && votes.value->seq > known.seq &&
              votes.value->Has(id)) {
            outstanding.insert(known.name);
          }
        });
    if (valid && same_topology && stored.contains(answer.node)) ++confirmed;
  }
  if (confirmed < Quorum(voters.size())) return false;
  if (!LearnAgreed(answers)) return false;
  for (const Answer& answer : answers) {
    if (!answer.reply.ok() || !Reader(answer.reply.body).Bool()) continue;
    (void)ForEachRecord(answer.reply.body, [&](Record known, Votes) {
      if (known.is_topology() || !known.Has(id)) return;
      const RecordPtr latest = Known(known.name);
      drained = latest != nullptr && !latest->Has(id) && drained;
    });
  }
  for (const std::string& name : outstanding) {
    if (Stopping()) return false;
    (void)Propose(name, [](const Record&) -> Result<Record> {
      return Status::Cancelled("confirmed");
    });
  }
  if (!drained || !outstanding.empty()) return false;

  return Propose(kTopologyName,
                 [&](const Record& current) -> Result<Record> {
                   if (current.seq != topology->seq) {
                     return Status::Unavailable(
                         "topology changed while removing node");
                   }
                   Record next = current;
                   DropMember(&next, id);
                   return next;
                 })
      .ok();
}

// R4. After the voters changed, a majority of the new ones may lack the latest
// value of a record: the new voter never voted on it. One round of agreement
// for every record, at this epoch, puts it there, and before that is done the
// voters do not change again. Can be repeated after a failure at any point.
Status ClusterCatalog::Settle(const RecordPtr& topology) {
  const std::vector<std::string> voters = VotersOf(*topology);
  const auto all = [&](const std::vector<Answer>& got) {
    return got.size() == voters.size();
  };
  // 1. The voters learn the epoch. From then on they refuse votes of earlier
  // ones (R3).
  const auto fenced = StoreTopologyOnVoters(topology, voters);
  if (fenced.size() < Quorum(voters.size())) {
    return Status::Unavailable("cannot reach a majority of the voters");
  }
  // 2. What a majority of them knows, after that. Every record that a majority
  // of the voters before accepted is among it, since the two majorities share
  // a node (R1). A voter that has not joined does not count: it may have lost
  // its disk (R5).
  Writer payload;
  payload.U64(0);
  payload.Bool(true);
  const std::vector<Answer> answers =
      AskAll(kRecords, payload.Take(), voters, voters.size(), Deadline(), all);
  std::set<std::string> names;
  size_t stored = 0;
  for (const Answer& answer : answers) {
    if (!fenced.contains(answer.node) || !answer.reply.ok() ||
        !Reader(answer.reply.body).Bool()) {
      continue;
    }
    std::vector<std::string> has;
    bool there = false;
    const bool ok = ForEachRecord(answer.reply.body, [&](Record known, Votes) {
      there =
          there || (known.is_topology() && known.epoch() == topology->epoch());
      has.push_back(std::move(known.name));
    });
    if (!ok || !there) continue;
    ++stored;
    names.insert(has.begin(), has.end());
  }
  if (stored < Quorum(voters.size())) {
    return Status::Unavailable("cannot reach a majority of the voters");
  }
  // 3. A round that changes nothing, for each. It fails with the reason given
  // here once a majority has accepted the latest value, or if none has any.
  for (const std::string& name : names) {
    if (Stopping()) return Status::Unavailable("shutting down");
    const auto confirmed = Propose(name, [](const Record&) -> Result<Record> {
      return Status::Cancelled("confirmed");
    });
    if (confirmed.status().code() != StatusCode::kCancelled) {
      return confirmed.status();
    }
  }
  // 4. Only now may the voters change again (R2).
  const auto settled =
      Propose(kTopologyName, [&](const Record& current) -> Result<Record> {
        if (current.epoch() != topology->epoch() || current.settled) {
          return Status::Unavailable("changed meanwhile");
        }
        Record next = current;
        next.settled = true;
        return next;
      });
  return settled.ok() ? Status::Ok() : settled.status();
}

}  // namespace aster::cluster
