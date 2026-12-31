#pragma once

// The rules of cluster membership, without network, locks or clocks: who
// votes, how the set of voters may change (R1 to R5 of
// tla/AsterMembership.tla), who leads maintenance, whom to gossip with and
// where copies go. ClusterCatalog (topology.cc, schema.cc) applies them; this
// is the one place to change a rule. See docs/consistency.md, "Why the nodes
// of a cluster can change".

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "aster/cluster/record.h"
#include "aster/core/status.h"
#include "aster/distributed/gossip.h"

namespace aster::cluster {

struct NodeAddress {
  std::string host;
  uint16_t port = 0;
  std::string ToString() const {
    const std::string shown =
        host.find(':') == std::string::npos ? host : "[" + host + "]";
    return shown + ":" + std::to_string(port);
  }
};

// Parses "host:port". An IPv6 address must be in brackets.
Result<NodeAddress> ParseAddress(const std::string& text);

// Whether a node is up, as the node that asks sees it.
using IsUp = std::function<bool(const std::string& node)>;

// --- The topology record ---

// Null if the node is not a member.
const Member* FindMember(const Record& topology, const std::string& id);
std::vector<std::string> MemberIds(const Record& topology);
std::vector<std::string> VotersOf(const Record& topology);
// The topology of a new cluster: `self` alone, as a voter. Epoch 1, settled.
Record FirstTopology(Member self, uint64_t change);
// Adds the member, or replaces the one with its id.
void PutMember(Record* topology, Member member);
void DropMember(Record* topology, const std::string& id);

// --- Voters ---

// R3: what a voter does with a Prepare or Accept of a proposer at `epoch`.
// The numbers are part of the protocol.
enum class Vote : uint8_t {
  kGranted = 0,   // as far as the topology goes; the ballot decides
  kBehind = 1,    // the proposer knows a later topology: learn it first
  kNotVoter = 2,  // not for this node to decide
  kAhead = 3,     // the proposer must learn the topology of this node
};
Vote JudgeVote(const Record& topology, const std::string& self, uint64_t epoch);

// Returned while the previous change of the voters is not settled yet. That
// wait ends by itself, so the same change may be tried again.
inline constexpr std::string_view kSettlingVoters =
    "the cluster is settling a change of its voters";

// R1 and R2: whether `next` may follow `current` as the topology. The voters
// change by one node at most, only when the topology is settled, and exactly
// then the epoch goes up by one and the topology is not settled.
Status CheckTopologyChange(const Record& current, const Record& next);

// One change of the voters.
struct VoterStep {
  bool add = false;  // or remove
  std::string node;
  bool operator==(const VoterStep&) const = default;
};
// The next step towards the voters that the cluster should have: `target` of
// them, or as many as there are normal members; none that is leaving. New ones
// are up, and from the data center and rack with the fewest voters. nullopt if
// there is nothing to do.
std::optional<VoterStep> NextVoterStep(const Record& topology, uint32_t target,
                                       const IsUp& up);
// The topology after the step: the next epoch, not settled.
Record ApplyVoterStep(Record topology, const VoterStep& step);

// The node that does the maintenance of the topology: the lowest id among the
// voters that are up. Empty if none is. Only a convention; two nodes that
// both think they lead do no harm.
std::string LeaderOf(const Record& topology, const IsUp& up);

// --- Gossip ---

// Detector settings with which a node that sends a heartbeat every
// `interval_ms` counts as down after about `timeout_ms` of silence. In a large
// cluster heartbeats arrive by way of others, less evenly, and the time grows
// with their mean distance.
PhiAccrualConfig DetectorFor(uint64_t interval_ms, uint64_t timeout_ms,
                             size_t members = 1);

// Whom to exchange state with in one round.
struct GossipTargets {
  std::vector<std::string> nodes;  // ids
  std::vector<std::string> seeds;  // addresses
};
// `live` and `down`: the other members. All of them if they are three or
// fewer; else one that is up and sometimes one that is down, so that it is
// found again. Seeds: all with `all_seeds`, else one of them now and then.
GossipTargets ChooseGossipTargets(const std::vector<std::string>& live,
                                  const std::vector<std::string>& down,
                                  const std::vector<std::string>& seeds,
                                  bool all_seeds,
                                  const std::function<uint64_t()>& random);

// A gossip message, request and answer alike:
// [from][bool has topology][u64 digest of the sender's records][u32 n], then n
// x [id][u64 generation][u32 version][address][u32 level][joined][ready] [u64
// digest][datacenter][rack]. A node that only listens leaves out its own state.
struct GossipWire {
  std::string from;
  bool has_topology = false;
  uint64_t digest = 0;
  std::map<std::string, EndpointState> states;
};
void Encode(const GossipWire& message, Writer* out);
Result<GossipWire> DecodeGossip(Reader* in);

// --- Placement ---

// A member that may get copies.
struct PlaceNode {
  std::string id;
  std::string datacenter;
  std::string rack;
  bool up = true;
};
// The `factor` nodes for the copies of a collection, sorted: by rendezvous
// hashing of the name with the ids, so that every node finds the same ones and
// little changes when a node comes or goes. With `keep`, those come first and
// then nodes that are up; without, `up` does not count.
Result<std::vector<std::string>> PlaceCopies(
    const std::string& name, uint32_t factor,
    const std::vector<PlaceNode>& nodes, const std::vector<std::string>* keep,
    const DatacenterCopies& requested = {});

}  // namespace aster::cluster
