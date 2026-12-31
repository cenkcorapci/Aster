#include "aster/cluster/membership.h"

#include <algorithm>
#include <memory>
#include <random>
#include <set>

#include "gtest/gtest.h"

namespace aster::cluster {
namespace {

// A cluster of gossipers in one thread, with the targets and the detector that
// the servers use. Every node gossips once per interval, at its own moment.
struct Simulation {
  Simulation(int n, uint64_t interval_ms, uint64_t timeout_ms)
      : interval(static_cast<int64_t>(interval_ms)), rng(7) {
    for (int i = 0; i < n; ++i) {
      ids.push_back("n" + std::to_string(100 + i));
      nodes.push_back(std::make_unique<Gossiper>(
          ids.back(), &clock, DetectorFor(interval_ms, timeout_ms, n)));
      nodes.back()->Start(1);
      alive.push_back(true);
    }
    // Everybody knows of everybody, as members of the topology do.
    for (auto& node : nodes) {
      for (auto& other : nodes) node->GossipWith(*other);
    }
  }
  // One interval. Returns how often a node that runs counted as down for
  // another one.
  int Round() {
    int wrong = 0;
    const int n = static_cast<int>(nodes.size());
    for (int i = 0; i < n; ++i) {
      clock.Advance(interval / n);
      if (!alive[i]) continue;
      Gossiper& node = *nodes[i];
      node.Heartbeat();
      std::vector<std::string> live, down;
      for (int j = 0; j < n; ++j) {
        if (j == i) continue;
        const bool up = node.IsUp(ids[j]);
        (up ? live : down).push_back(ids[j]);
        wrong += alive[j] && !up ? 1 : 0;
      }
      const GossipTargets targets =
          ChooseGossipTargets(live, down, {}, false, [&] { return rng(); });
      for (const std::string& id : targets.nodes) {
        const auto at = std::find(ids.begin(), ids.end(), id) - ids.begin();
        if (alive[at]) node.GossipWith(*nodes[at]);
      }
    }
    return wrong;
  }
  // Rounds until every node that runs counts `node` as down.
  int RoundsUntilDown(int node) {
    for (int round = 1; round < 1000; ++round) {
      (void)Round();
      bool all = true;
      for (size_t i = 0; i < nodes.size(); ++i) {
        all = all && (!alive[i] || !nodes[i]->IsUp(ids[node]));
      }
      if (all) return round;
    }
    return 1000;
  }

  const int64_t interval;
  ManualGossipClock clock;
  std::mt19937_64 rng;
  std::vector<std::string> ids;
  std::vector<std::unique_ptr<Gossiper>> nodes;
  std::vector<bool> alive;
};

TEST(GossipSimulation, DetectsFailureInASmallCluster) {
  Simulation sim(3, 1000, 5000);
  for (int round = 0; round < 30; ++round) ASSERT_EQ(sim.Round(), 0);
  sim.alive[1] = false;
  const int rounds = sim.RoundsUntilDown(1);
  EXPECT_GE(rounds, 4);
  EXPECT_LE(rounds, 7);
}

TEST(GossipSimulation, HasNoFalseFailuresWithFiftyNodes) {
  Simulation sim(50, 1000, 5000);
  for (int round = 0; round < 300; ++round) ASSERT_EQ(sim.Round(), 0);
  sim.alive[1] = false;
  EXPECT_LE(sim.RoundsUntilDown(1), 30);
}

TEST(Membership, VoterChangesKeepThePreviousVoters) {
  const Record first =
      FirstTopology({.id = "a", .datacenter = "dc1", .rack = "rack1"}, 1);
  Record topology = first;
  PutMember(&topology, {.id = "b",
                        .datacenter = "dc1",
                        .rack = "rack2",
                        .state = MemberState::kNormal,
                        .voter = false});
  Record next = ApplyVoterStep(topology, {.add = true, .node = "b"});
  EXPECT_EQ(next.previous_voters, std::vector<std::string>{"a"});
  EXPECT_TRUE(CheckTopologyChange(topology, next).ok());
  Writer wire;
  Encode(next, &wire);
  Reader reader(wire.str());
  const auto decoded = DecodeRecord(&reader);
  ASSERT_TRUE(decoded.ok());
  EXPECT_TRUE(reader.Done());
  EXPECT_EQ(decoded.value().previous_voters, next.previous_voters);

  next.previous_voters.clear();
  EXPECT_FALSE(CheckTopologyChange(topology, next).ok());
}

TEST(Membership, PlacesCopiesAcrossDatacentersAndRacks) {
  std::vector<PlaceNode> nodes{{"a", "dc1", "r1"},
                               {"b", "dc1", "r1"},
                               {"c", "dc1", "r2"},
                               {"d", "dc2", "r1"}};
  const auto placed = PlaceCopies("products", 3, nodes, nullptr);
  ASSERT_TRUE(placed.ok());
  EXPECT_TRUE(Contains(placed.value(), "c"));
  EXPECT_TRUE(Contains(placed.value(), "d"));

  std::reverse(nodes.begin(), nodes.end());
  EXPECT_EQ(PlaceCopies("products", 3, nodes, nullptr).value(), placed.value());
  const auto pinned = PlaceCopies("products", 2, nodes, nullptr, {{"dc1", 2}});
  ASSERT_TRUE(pinned.ok());
  EXPECT_TRUE(Contains(pinned.value(), "c"));
  EXPECT_FALSE(Contains(pinned.value(), "d"));
  EXPECT_FALSE(PlaceCopies("products", 2, nodes, nullptr, {{"dc2", 2}}).ok());
  EXPECT_FALSE(
      PlaceCopies("products", 1, nodes, nullptr, {{"unknown", 1}}).ok());
  const std::vector<std::string> keep{"b"};
  EXPECT_EQ(PlaceCopies("products", 3, nodes, &keep).value(),
            (std::vector<std::string>{"b", "c", "d"}));
}

TEST(Membership, PlacesCopiesInMoreThanSixtyFourNodes) {
  std::vector<PlaceNode> nodes;
  for (int i = 0; i < 80; ++i) {
    nodes.push_back({"node" + std::to_string(i), "zone" + std::to_string(i % 4),
                     "rack" + std::to_string(i % 3)});
  }
  const auto placed = PlaceCopies("products", 64, nodes, nullptr);
  ASSERT_TRUE(placed.ok()) << placed.status().message();
  EXPECT_EQ(placed.value().size(), 64u);
  const DatacenterCopies pinned{{"zone0", 17}, {"zone3", 19}};
  const auto explicit_placement =
      PlaceCopies("products", 36, nodes, nullptr, pinned);
  ASSERT_TRUE(explicit_placement.ok()) << explicit_placement.status().message();
  EXPECT_EQ(explicit_placement.value().size(), 36u);
}

TEST(Membership, ParsesAddressesAndRefusesBadOnes) {
  const auto ipv4 = ParseAddress("127.0.0.1:7946");
  ASSERT_TRUE(ipv4.ok()) << ipv4.status().message();
  EXPECT_EQ(ipv4.value().host, "127.0.0.1");
  EXPECT_EQ(ipv4.value().port, 7946);
  EXPECT_EQ(ipv4.value().ToString(), "127.0.0.1:7946");

  const auto ipv6 = ParseAddress("[::1]:7946");
  ASSERT_TRUE(ipv6.ok()) << ipv6.status().message();
  EXPECT_EQ(ipv6.value().host, "::1");
  EXPECT_EQ(ipv6.value().port, 7946);
  EXPECT_EQ(ipv6.value().ToString(), "[::1]:7946");
  EXPECT_TRUE(ParseAddress("aster-0.cluster.local:7946").ok());

  EXPECT_FALSE(ParseAddress("127.0.0.1").ok());
  EXPECT_FALSE(ParseAddress("bad host:7946").ok());
  EXPECT_FALSE(ParseAddress("foo/bar:7946").ok());
  EXPECT_FALSE(ParseAddress("foo@bar:7946").ok());
  EXPECT_FALSE(ParseAddress(":7946").ok());
  EXPECT_FALSE(ParseAddress("[]:7946").ok());
  EXPECT_FALSE(ParseAddress("127.0.0.1:").ok());
  EXPECT_FALSE(ParseAddress("127.0.0.1:abc").ok());
  EXPECT_FALSE(ParseAddress("127.0.0.1:65536").ok());
  EXPECT_FALSE(ParseAddress("127.0.0.1:999999").ok());
}

TEST(Membership, JudgesVotesByEpochAndVoter) {
  Record topology =
      FirstTopology({.id = "a", .datacenter = "dc1", .rack = "rack1"}, 1);
  PutMember(&topology, {.id = "b",
                        .datacenter = "dc1",
                        .rack = "rack2",
                        .state = MemberState::kNormal,
                        .voter = false});
  EXPECT_EQ(JudgeVote(topology, "a", topology.epoch()), Vote::kGranted);
  EXPECT_EQ(JudgeVote(topology, "b", topology.epoch()), Vote::kNotVoter);
  EXPECT_EQ(JudgeVote(topology, "gone", topology.epoch()), Vote::kNotVoter);
  EXPECT_EQ(JudgeVote(topology, "a", topology.epoch() + 1), Vote::kBehind);
  EXPECT_EQ(JudgeVote(topology, "a", topology.epoch() - 1), Vote::kAhead);
  EXPECT_EQ(FindMember(topology, "missing"), nullptr);
  EXPECT_EQ(MemberIds(topology), (std::vector<std::string>{"a", "b"}));
  DropMember(&topology, "b");
  EXPECT_EQ(VotersOf(topology), (std::vector<std::string>{"a"}));
}

TEST(Membership, RefusesTopologyChangesThatBreakTheRules) {
  Record none;
  Record first =
      FirstTopology({.id = "a", .datacenter = "dc1", .rack = "rack1"}, 1);
  EXPECT_FALSE(CheckTopologyChange(none, first).ok());

  Record last = first;
  last.topology.front().voter = false;
  EXPECT_FALSE(CheckTopologyChange(first, last).ok());

  Record two = first;
  PutMember(&two, {.id = "b",
                   .datacenter = "dc1",
                   .rack = "rack2",
                   .state = MemberState::kNormal,
                   .voter = true});
  PutMember(&two, {.id = "c",
                   .datacenter = "dc2",
                   .rack = "rack1",
                   .state = MemberState::kNormal,
                   .voter = true});
  Record swapped = two;
  swapped.topology[0].voter = false;
  swapped.topology[1].voter = false;
  EXPECT_FALSE(CheckTopologyChange(two, swapped).ok());

  Record two_members = first;
  PutMember(&two_members, {.id = "b",
                           .datacenter = "dc1",
                           .rack = "rack2",
                           .state = MemberState::kNormal,
                           .voter = false});
  PutMember(&two_members, {.id = "c",
                           .datacenter = "dc2",
                           .rack = "rack1",
                           .state = MemberState::kNormal,
                           .voter = false});
  Record unsettled = ApplyVoterStep(two_members, {.add = true, .node = "b"});
  Record again = ApplyVoterStep(unsettled, {.add = true, .node = "c"});
  const Status settling = CheckTopologyChange(unsettled, again);
  EXPECT_EQ(settling.code(), StatusCode::kUnavailable);
  EXPECT_EQ(settling.message(), kSettlingVoters);

  Record bumped = first;
  bumped.stage += 1;
  EXPECT_FALSE(CheckTopologyChange(first, bumped).ok());

  Record unsettled_same = first;
  unsettled_same.settled = false;
  EXPECT_FALSE(CheckTopologyChange(first, unsettled_same).ok());

  Record other_previous = first;
  other_previous.previous_voters = {"z"};
  EXPECT_FALSE(CheckTopologyChange(first, other_previous).ok());

  Record next = ApplyVoterStep(first, {.add = true, .node = "b"});
  next.settled = true;
  EXPECT_FALSE(CheckTopologyChange(first, next).ok());
}

TEST(Membership, AllowsOneLegalTopologyStepAtATime) {
  Record topology =
      FirstTopology({.id = "a", .datacenter = "dc1", .rack = "rack1"}, 1);
  Record joined = topology;
  PutMember(&joined, {.id = "b",
                      .datacenter = "dc1",
                      .rack = "rack2",
                      .state = MemberState::kNormal,
                      .voter = false});
  EXPECT_TRUE(CheckTopologyChange(topology, joined).ok());

  Record leaving = joined;
  leaving.topology[1].state = MemberState::kLeaving;
  EXPECT_TRUE(CheckTopologyChange(joined, leaving).ok());

  Record moved = joined;
  moved.topology[1].rack = "rack3";
  EXPECT_TRUE(CheckTopologyChange(joined, moved).ok());

  Record dropped = joined;
  DropMember(&dropped, "b");
  EXPECT_TRUE(CheckTopologyChange(joined, dropped).ok());

  Record voter = ApplyVoterStep(joined, {.add = true, .node = "b"});
  EXPECT_TRUE(CheckTopologyChange(joined, voter).ok());
  Record settled = voter;
  settled.settled = true;
  EXPECT_TRUE(CheckTopologyChange(voter, settled).ok());

  Record demoted = ApplyVoterStep(settled, {.add = false, .node = "b"});
  EXPECT_TRUE(CheckTopologyChange(settled, demoted).ok());
  Record forced = ApplyVoterStep(settled, {.add = false, .node = "b"});
  DropMember(&forced, "b");
  EXPECT_TRUE(CheckTopologyChange(settled, forced).ok());

  Record as_voter = joined;
  as_voter.topology[1].voter = true;
  EXPECT_FALSE(CheckTopologyChange(topology, as_voter).ok());

  Record other_dc = joined;
  other_dc.topology[1].datacenter = "dc2";
  EXPECT_FALSE(CheckTopologyChange(joined, other_dc).ok());

  Record gone_voter = settled;
  DropMember(&gone_voter, "b");
  EXPECT_FALSE(CheckTopologyChange(settled, gone_voter).ok());

  Record two = joined;
  PutMember(&two, {.id = "c",
                   .datacenter = "dc1",
                   .rack = "rack1",
                   .state = MemberState::kNormal,
                   .voter = false});
  two.topology[1].rack = "rack9";
  EXPECT_FALSE(CheckTopologyChange(joined, two).ok());
}

TEST(Membership, ChoosesTheNextVoterAndTheLeader) {
  Record topology =
      FirstTopology({.id = "a", .datacenter = "dc1", .rack = "rack1"}, 1);
  PutMember(&topology, {.id = "b",
                        .datacenter = "dc1",
                        .rack = "rack1",
                        .state = MemberState::kNormal,
                        .voter = false});
  PutMember(&topology, {.id = "c",
                        .datacenter = "dc2",
                        .rack = "rack1",
                        .state = MemberState::kNormal,
                        .voter = false});
  PutMember(&topology, {.id = "d",
                        .datacenter = "dc2",
                        .rack = "rack2",
                        .state = MemberState::kNormal,
                        .voter = false});
  const IsUp all = [](const std::string&) { return true; };
  const auto added = NextVoterStep(topology, 3, all);
  ASSERT_TRUE(added.has_value());
  EXPECT_TRUE(added->add);
  EXPECT_EQ(added->node, "c");

  Record crowded = topology;
  for (Member& member : crowded.topology) member.voter = member.id != "d";
  const auto extra = NextVoterStep(crowded, 2, all);
  ASSERT_TRUE(extra.has_value());
  EXPECT_FALSE(extra->add);
  EXPECT_EQ(extra->node, "b");

  Record leaving = crowded;
  leaving.topology[1].state = MemberState::kLeaving;
  const auto replace = NextVoterStep(leaving, 3, all);
  ASSERT_TRUE(replace.has_value());
  EXPECT_TRUE(replace->add);
  EXPECT_EQ(replace->node, "d");
  leaving.topology[3].voter = true;
  const auto drop = NextVoterStep(leaving, 3, all);
  ASSERT_TRUE(drop.has_value());
  EXPECT_FALSE(drop->add);
  EXPECT_EQ(drop->node, "b");

  EXPECT_EQ(LeaderOf(topology, all), "a");
  EXPECT_TRUE(
      LeaderOf(topology, [](const std::string&) { return false; }).empty());
  EXPECT_FALSE(NextVoterStep(FirstTopology({.id = "solo"}, 1), 1, all));
}

TEST(Membership, ChoosesGossipTargetsForSmallAndLargeSets) {
  uint64_t seq = 0;
  const auto random = [&] { return seq++; };
  const GossipTargets small =
      ChooseGossipTargets({"a"}, {"b"}, {"127.0.0.1:1"}, false, random);
  EXPECT_EQ(small.nodes, (std::vector<std::string>{"a", "b"}));

  seq = 0;
  const GossipTargets large =
      ChooseGossipTargets({"a", "b", "c"}, {"d", "e"},
                          {"127.0.0.1:1", "127.0.0.1:2"}, true, random);
  EXPECT_FALSE(large.nodes.empty());
  EXPECT_EQ(large.seeds.size(), 2u);

  bool saw_seed = false;
  for (uint64_t i = 0; i < 40; ++i) {
    seq = i;
    const GossipTargets maybe =
        ChooseGossipTargets({"a", "b", "c", "d"}, {}, {"127.0.0.1:9"}, false,
                            [&] { return seq++; });
    saw_seed = saw_seed || !maybe.seeds.empty();
  }
  EXPECT_TRUE(saw_seed);

  const PhiAccrualConfig few = DetectorFor(1000, 5000, 3);
  const PhiAccrualConfig many = DetectorFor(1000, 5000, 8);
  EXPECT_GT(many.threshold, few.threshold);
}

TEST(Membership, GossipRoundTripAndMalformedMessages) {
  GossipWire message;
  message.from = "n1";
  message.has_topology = true;
  message.digest = 9;
  EndpointState state;
  state.heartbeat.generation = 2;
  state.heartbeat.version = 3;
  state.app.address = "127.0.0.1:7946";
  state.app.level = 1;
  state.app.joined = true;
  state.app.ready = true;
  state.app.digest = 4;
  state.app.datacenter = "dc1";
  state.app.rack = "rack1";
  message.states["n1"] = state;
  Writer wire;
  Encode(message, &wire);
  Reader reader(wire.str());
  const auto decoded = DecodeGossip(&reader);
  ASSERT_TRUE(decoded.ok()) << decoded.status().message();
  EXPECT_TRUE(reader.Done());
  EXPECT_EQ(decoded.value().from, "n1");
  EXPECT_EQ(decoded.value().states.at("n1").app.address, "127.0.0.1:7946");

  GossipWire bad_id = message;
  bad_id.states.clear();
  bad_id.states["n/1"] = state;
  Writer bad_id_wire;
  Encode(bad_id, &bad_id_wire);
  Reader bad_id_reader(bad_id_wire.str());
  EXPECT_FALSE(DecodeGossip(&bad_id_reader).ok());

  GossipWire bad_address = message;
  bad_address.states["n1"].app.address = "no-port";
  Writer bad_address_wire;
  Encode(bad_address, &bad_address_wire);
  Reader bad_address_reader(bad_address_wire.str());
  EXPECT_FALSE(DecodeGossip(&bad_address_reader).ok());

  Writer leftover;
  Encode(message, &leftover);
  leftover.U8(1);
  Reader leftover_reader(leftover.str());
  EXPECT_FALSE(DecodeGossip(&leftover_reader).ok());

  GossipWire bad_from = message;
  bad_from.from = "n/1";
  Writer bad_from_wire;
  Encode(bad_from, &bad_from_wire);
  Reader bad_from_reader(bad_from_wire.str());
  EXPECT_FALSE(DecodeGossip(&bad_from_reader).ok());

  Reader truncated("");
  EXPECT_FALSE(DecodeGossip(&truncated).ok());
}

TEST(Membership, RefusesPlacementWithoutNodes) {
  EXPECT_FALSE(PlaceCopies("c", 1, {}, nullptr).ok());
  const std::vector<PlaceNode> nodes{{"a", "dc1", "r1", true},
                                     {"b", "dc1", "r2", false}};
  EXPECT_FALSE(PlaceCopies("c", 3, nodes, nullptr).ok());
  const std::vector<std::string> keep{"a"};
  const auto kept = PlaceCopies("c", 2, nodes, &keep);
  ASSERT_TRUE(kept.ok()) << kept.status().message();
  EXPECT_EQ(kept.value().size(), 2u);
}

}  // namespace
}  // namespace aster::cluster
