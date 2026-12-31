// Pure functions; see membership.h. Nothing here keeps state.

#include "aster/cluster/membership.h"

#include <algorithm>
#include <set>
#include <tuple>
#include <utility>

#include "aster/core/hash.h"
#include "aster/server/catalog.h"

namespace aster::cluster {

Result<NodeAddress> ParseAddress(const std::string& text) {
  const auto bad = [&](const char* why) {
    return Status::InvalidArgument("cluster address \"" + text + "\": " + why);
  };
  const size_t colon = text.rfind(':');
  if (colon == std::string::npos) return bad("expected host:port");
  NodeAddress address;
  address.host = text.substr(0, colon);
  if (address.host.size() >= 2 && address.host.front() == '[' &&
      address.host.back() == ']') {  // IPv6
    address.host = address.host.substr(1, address.host.size() - 2);
  }
  if (address.host.empty()) return bad("host missing");
  if (address.host.size() > 253) return bad("host too long");
  for (unsigned char c : address.host) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                    c == '_' || c == ':' || c == '%';
    if (!ok) return bad("invalid host");
  }
  const std::string port = text.substr(colon + 1);
  uint32_t number = 0;
  for (char c : port) {
    if (c < '0' || c > '9' || number > 65535) return bad("invalid port");
    number = number * 10 + static_cast<uint32_t>(c - '0');
  }
  if (port.empty() || number > 65535) return bad("invalid port");
  address.port = static_cast<uint16_t>(number);
  return address;
}

// ---------------------------------------------------------------------------
// The topology record
// ---------------------------------------------------------------------------

const Member* FindMember(const Record& topology, const std::string& id) {
  // They are sorted by id; DecodeRecord checks that.
  const auto at = std::lower_bound(
      topology.topology.begin(), topology.topology.end(), id,
      [](const Member& member, const std::string& x) { return member.id < x; });
  return at != topology.topology.end() && at->id == id ? &*at : nullptr;
}

std::vector<std::string> MemberIds(const Record& topology) {
  std::vector<std::string> ids;
  for (const Member& member : topology.topology) ids.push_back(member.id);
  return ids;
}

std::vector<std::string> VotersOf(const Record& topology) {
  std::vector<std::string> ids;
  for (const Member& member : topology.topology) {
    if (member.voter) ids.push_back(member.id);
  }
  return ids;
}

Record FirstTopology(Member self, uint64_t change) {
  Record first;
  first.name = kTopologyName;
  first.info.name = kTopologyName;
  first.seq = first.incarnation = first.stage = 1;
  first.change = change;
  first.settled = true;
  self.state = MemberState::kNormal;
  self.voter = true;
  first.topology.push_back(std::move(self));
  return first;
}

void PutMember(Record* topology, Member member) {
  DropMember(topology, member.id);
  const auto at = std::lower_bound(
      topology->topology.begin(), topology->topology.end(), member,
      [](const Member& a, const Member& b) { return a.id < b.id; });
  topology->topology.insert(at, std::move(member));
}

void DropMember(Record* topology, const std::string& id) {
  std::erase_if(topology->topology,
                [&](const Member& member) { return member.id == id; });
}

// ---------------------------------------------------------------------------
// Voters
// ---------------------------------------------------------------------------

Vote JudgeVote(const Record& topology, const std::string& self,
               uint64_t epoch) {
  if (topology.epoch() > epoch) return Vote::kAhead;
  // Never a vote in an epoch that this node does not know: it could not tell
  // whether it is a voter there.
  if (topology.epoch() < epoch) return Vote::kBehind;
  const Member* const member = FindMember(topology, self);
  return member != nullptr && member->voter ? Vote::kGranted : Vote::kNotVoter;
}

Status CheckTopologyChange(const Record& current, const Record& next) {
  const auto refuse = [](const char* why) {
    return Status::InvalidArgument(std::string("topology: ") + why);
  };
  if (current.seq == 0) return refuse("there is none yet");
  const std::vector<std::string> before = VotersOf(current);
  const std::vector<std::string> after = VotersOf(next);
  if (after.empty()) return refuse("the last voter cannot go");
  std::vector<std::string> changed;
  std::set_symmetric_difference(before.begin(), before.end(), after.begin(),
                                after.end(), std::back_inserter(changed));
  // R1: majorities of the old and the new voters share a node.
  if (changed.size() > 1) return refuse("more than one voter would change");
  if (changed.size() == 1) {
    // R2: the latest values of all records are with a majority of the voters
    // of this epoch only after the settle pass.
    if (!current.settled) {
      return Status::Unavailable(
          "the cluster is settling a change of its voters");
    }
    if (next.epoch() != current.epoch() + 1 || next.settled ||
        next.previous_voters != before) {
      return refuse("a change of the voters begins an epoch");
    }
    const std::string& who = changed.front();
    const Member* const was = FindMember(current, who);
    const Member* const now = FindMember(next, who);
    const bool added = Contains(after, who);
    if (was == nullptr || was->voter == added) {
      return refuse("a change of the voters names a member");
    }
    if (added) {
      if (now == nullptr || now->voter != true ||
          now->datacenter != was->datacenter || now->rack != was->rack ||
          now->state != was->state || now->address != was->address) {
        return refuse("a new voter keeps its place");
      }
    } else if (now != nullptr &&
               (now->voter || now->datacenter != was->datacenter ||
                now->rack != was->rack || now->state != was->state ||
                now->address != was->address)) {
      return refuse("a former voter keeps its place");
    }
    for (const Member& old : current.topology) {
      if (old.id == who) continue;
      const Member* const kept = FindMember(next, old.id);
      if (kept == nullptr || *kept != old) {
        return refuse("a change of the voters leaves the others as they are");
      }
    }
    for (const Member& member : next.topology) {
      if (FindMember(current, member.id) == nullptr) {
        return refuse("a change of the voters leaves the others as they are");
      }
    }
    return Status::Ok();
  }
  if (next.epoch() != current.epoch() || (current.settled && !next.settled) ||
      next.previous_voters != current.previous_voters) {
    return refuse("the epoch changes only with the voters");
  }
  const auto same_except = [&](const Member& member, const Member& other) {
    return member.id == other.id && member.datacenter == other.datacenter &&
           member.voter == other.voter && member.address == other.address;
  };
  if (next.topology == current.topology) {
    if (next.settled == current.settled) {
      return refuse("nothing would change");
    }
    if (current.settled || !next.settled) {
      return refuse("the settle pass only marks the topology settled");
    }
    return Status::Ok();
  }
  if (next.settled != current.settled) {
    return refuse("the settle pass changes nobody");
  }
  if (next.topology.size() == current.topology.size() + 1) {
    const Member* added = nullptr;
    for (const Member& member : next.topology) {
      if (FindMember(current, member.id) == nullptr) added = &member;
    }
    if (added == nullptr || added->voter ||
        added->state != MemberState::kNormal) {
      return refuse("a new node joins as a normal node that does not vote");
    }
    for (const Member& old : current.topology) {
      const Member* const kept = FindMember(next, old.id);
      if (kept == nullptr || *kept != old) {
        return refuse("joining leaves the others as they are");
      }
    }
    return Status::Ok();
  }
  if (next.topology.size() + 1 == current.topology.size()) {
    const Member* gone = nullptr;
    for (const Member& old : current.topology) {
      if (FindMember(next, old.id) == nullptr) gone = &old;
    }
    if (gone == nullptr || gone->voter) {
      return refuse("only a node that does not vote can leave the topology");
    }
    for (const Member& kept : next.topology) {
      const Member* const old = FindMember(current, kept.id);
      if (old == nullptr || *old != kept) {
        return refuse("removing a node leaves the others as they are");
      }
    }
    return Status::Ok();
  }
  if (next.topology.size() != current.topology.size()) {
    return refuse("one node joins or leaves at a time");
  }
  const Member* changed_member = nullptr;
  for (const Member& old : current.topology) {
    const Member* const now = FindMember(next, old.id);
    if (now == nullptr) return refuse("one node joins or leaves at a time");
    if (*now == old) continue;
    if (changed_member != nullptr) {
      return refuse("one node changes at a time");
    }
    changed_member = now;
    const bool leaving = old.state == MemberState::kNormal &&
                         now->state == MemberState::kLeaving &&
                         now->rack == old.rack;
    const bool moved = now->state == old.state && now->rack != old.rack;
    if (!same_except(old, *now) || (!leaving && !moved)) {
      return refuse("a node may start to leave, or change its rack");
    }
  }
  if (changed_member == nullptr) return refuse("nothing would change");
  return Status::Ok();
}

std::optional<VoterStep> NextVoterStep(const Record& topology, uint32_t target,
                                       const IsUp& up) {
  // Voters that stay, per data center and rack.
  std::map<std::string, size_t> in_datacenter;
  std::map<std::pair<std::string, std::string>, size_t> in_rack;
  size_t voters = 0, staying = 0, normal = 0;
  for (const Member& member : topology.topology) {
    const bool leaving = member.state == MemberState::kLeaving;
    normal += leaving ? 0 : 1;
    if (!member.voter) continue;
    ++voters;
    if (leaving) continue;
    ++staying;
    ++in_datacenter[member.datacenter];
    ++in_rack[{member.datacenter, member.rack}];
  }
  const auto crowding = [&](const Member& member) {
    return std::tuple(in_datacenter[member.datacenter],
                      in_rack[{member.datacenter, member.rack}]);
  };
  const size_t wanted = std::min<size_t>(target, normal);
  if (staying < wanted) {
    const Member* best = nullptr;
    for (const Member& member : topology.topology) {
      if (member.voter || member.state != MemberState::kNormal ||
          !up(member.id)) {
        continue;
      }
      // Members are sorted, so the lowest id wins a tie.
      if (best == nullptr || crowding(member) < crowding(*best)) best = &member;
    }
    if (best != nullptr) return VoterStep{true, best->id};
  }
  if (voters < 2) return std::nullopt;
  // A voter that leaves goes once its replacement is there, if there is one.
  for (const Member& member : topology.topology) {
    if (member.voter && member.state == MemberState::kLeaving) {
      return VoterStep{false, member.id};
    }
  }
  if (staying <= wanted) return std::nullopt;
  // Too many: one from where most are, the highest id.
  const Member* worst = nullptr;
  for (const Member& member : topology.topology) {
    if (!member.voter) continue;
    if (worst == nullptr || crowding(member) >= crowding(*worst)) {
      worst = &member;
    }
  }
  return VoterStep{false, worst->id};
}

Record ApplyVoterStep(Record topology, const VoterStep& step) {
  topology.previous_voters = VotersOf(topology);
  for (Member& member : topology.topology) {
    if (member.id == step.node) member.voter = step.add;
  }
  ++topology.stage;
  topology.settled = false;
  return topology;
}

std::string LeaderOf(const Record& topology, const IsUp& up) {
  for (const Member& member : topology.topology) {
    if (member.voter && up(member.id)) return member.id;
  }
  return {};
}

// ---------------------------------------------------------------------------
// Gossip
// ---------------------------------------------------------------------------

PhiAccrualConfig DetectorFor(uint64_t interval_ms, uint64_t timeout_ms,
                             size_t members) {
  PhiAccrualConfig config;
  // phi = silence / mean * log10(e), see PhiAccrualFailureDetector.
  config.threshold = static_cast<double>(timeout_ms) /
                     static_cast<double>(interval_ms) * 0.4342944819032518;
  // Small clusters contact every peer each round. In larger clusters,
  // heartbeats often arrive indirectly, so allow longer gaps.
  if (members > 4) config.threshold *= 2;
  config.window_size = 100;
  // News of a node may come twice in a round; that makes it no quicker.
  config.min_std_deviation_ms = static_cast<int64_t>(interval_ms);
  config.first_heartbeat_estimate_ms = static_cast<int64_t>(interval_ms);
  return config;
}

GossipTargets ChooseGossipTargets(const std::vector<std::string>& live,
                                  const std::vector<std::string>& down,
                                  const std::vector<std::string>& seeds,
                                  bool all_seeds,
                                  const std::function<uint64_t()>& random) {
  GossipTargets targets;
  if (live.size() + down.size() <= 3) {
    targets.nodes = live;
    targets.nodes.insert(targets.nodes.end(), down.begin(), down.end());
  } else {
    if (!live.empty()) targets.nodes.push_back(live[random() % live.size()]);
    // The more are down, the more often one of them is tried.
    if (random() % (live.size() + 1) < down.size()) {
      targets.nodes.push_back(down[random() % down.size()]);
    }
  }
  if (all_seeds) {
    targets.seeds = seeds;
  } else if (!seeds.empty() && random() % 10 == 0) {
    // Finds the cluster again from a node that knows only others that are gone.
    targets.seeds.push_back(seeds[random() % seeds.size()]);
  }
  return targets;
}

void Encode(const GossipWire& message, Writer* out) {
  out->Bytes(message.from);
  out->Bool(message.has_topology);
  out->U64(message.digest);
  out->U32(static_cast<uint32_t>(message.states.size()));
  for (const auto& [id, state] : message.states) {
    out->Bytes(id);
    out->U64(static_cast<uint64_t>(state.heartbeat.generation));
    out->U32(static_cast<uint32_t>(state.heartbeat.version));
    out->Bytes(state.app.address);
    out->U32(state.app.level);
    out->Bool(state.app.joined);
    out->Bool(state.app.ready);
    out->U64(state.app.digest);
    out->Bytes(state.app.datacenter);
    out->Bytes(state.app.rack);
  }
}

Result<GossipWire> DecodeGossip(Reader* in) {
  GossipWire message;
  message.from = in->String();
  message.has_topology = in->Bool();
  message.digest = in->U64();
  // Four lengths, three numbers of 8 bytes, two of 4 and two flags.
  for (uint32_t n = in->Count(50); n > 0 && in->ok(); --n) {
    const std::string id = in->String();
    EndpointState state;
    state.heartbeat.generation = static_cast<int64_t>(in->U64());
    state.heartbeat.version = static_cast<int32_t>(in->U32());
    state.app.address = in->String();
    state.app.level = in->U32();
    state.app.joined = in->Bool();
    state.app.ready = in->Bool();
    state.app.digest = in->U64();
    state.app.datacenter = in->String();
    state.app.rack = in->String();
    if (!Catalog::ValidateName(id).ok() ||
        (!state.app.address.empty() && !ParseAddress(state.app.address).ok())) {
      return Status::Corruption("malformed gossip");
    }
    message.states[id] = std::move(state);
  }
  if (!in->Done() ||
      (!message.from.empty() && !Catalog::ValidateName(message.from).ok())) {
    return Status::Corruption("malformed gossip");
  }
  return message;
}

// ---------------------------------------------------------------------------
// Placement
// ---------------------------------------------------------------------------

Result<std::vector<std::string>> PlaceCopies(
    const std::string& name, uint32_t factor,
    const std::vector<PlaceNode>& nodes, const std::vector<std::string>* keep,
    const DatacenterCopies& requested) {
  if (nodes.empty()) {
    return Status::InvalidArgument("all nodes are leaving the cluster");
  }
  if (factor > nodes.size()) {
    return Status::InvalidArgument("replication_factor " +
                                   std::to_string(factor) +
                                   " needs as many nodes");
  }
  struct Candidate {
    const PlaceNode* node;
    bool kept, up;
    uint64_t weight;
  };
  using Racks = std::map<std::string, std::vector<Candidate>>;
  std::map<std::string, Racks> datacenters;
  for (const PlaceNode& node : nodes) {
    datacenters[node.datacenter][node.rack].push_back(
        {&node, keep != nullptr && Contains(*keep, node.id),
         keep == nullptr || node.up, Hash64(name + "/" + node.id)});
  }
  const auto preferred = [](const Candidate& a, const Candidate& b) {
    return std::tie(a.kept, a.up, a.weight, a.node->id) >
           std::tie(b.kept, b.up, b.weight, b.node->id);
  };
  struct Datacenter {
    std::vector<Candidate> ranked;
    uint64_t weight;
    std::string name;
  };
  std::vector<Datacenter> ranked;
  for (auto& [dc, racks] : datacenters) {
    size_t rounds = 0;
    for (auto& [_, candidates] : racks) {
      std::sort(candidates.begin(), candidates.end(), preferred);
      rounds = std::max(rounds, candidates.size());
    }
    Datacenter order{{}, Hash64(name + "/" + dc), dc};
    for (size_t round = 0; round < rounds; ++round) {
      const size_t start = order.ranked.size();
      for (const auto& [_, candidates] : racks) {
        if (round < candidates.size())
          order.ranked.push_back(candidates[round]);
      }
      std::sort(order.ranked.begin() + start, order.ranked.end(), preferred);
    }
    ranked.push_back(std::move(order));
  }
  std::sort(ranked.begin(), ranked.end(),
            [](const Datacenter& a, const Datacenter& b) {
              return std::tie(a.weight, a.name) > std::tie(b.weight, b.name);
            });
  std::vector<std::string> chosen;
  for (const auto& [name, copies] : requested) {
    const auto dc = std::ranges::find(ranked, name, &Datacenter::name);
    if (dc == ranked.end() || copies > dc->ranked.size()) {
      return Status::InvalidArgument("data center " + name +
                                     " needs at least " +
                                     std::to_string(copies) + " nodes");
    }
    for (size_t i = 0; i < copies; ++i)
      chosen.push_back(dc->ranked[i].node->id);
  }
  for (size_t round = 0; requested.empty() && chosen.size() < factor; ++round) {
    for (const auto& dc : ranked) {
      if (round >= dc.ranked.size()) continue;
      chosen.push_back(dc.ranked[round].node->id);
      if (chosen.size() == factor) break;
    }
  }
  // The order says nothing, so the same nodes make the same record.
  std::sort(chosen.begin(), chosen.end());
  return chosen;
}

}  // namespace aster::cluster
