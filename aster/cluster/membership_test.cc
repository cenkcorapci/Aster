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
  const std::vector<std::string> keep{"b"};
  EXPECT_EQ(PlaceCopies("products", 3, nodes, &keep).value(),
            (std::vector<std::string>{"b", "c", "d"}));
}

}  // namespace
}  // namespace aster::cluster
