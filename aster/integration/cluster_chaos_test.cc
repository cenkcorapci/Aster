#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "aster/cluster/cluster_catalog.h"
#include "aster/server/partitioned_store.h"
#include "gtest/gtest.h"

namespace aster::cluster {
namespace {

using namespace std::chrono_literals;

constexpr size_t kNodes = 4;
constexpr size_t kRows = 24;
constexpr uint32_t kTopK = 5;

std::string LoopbackAddress(size_t slot) {
  // Avoid the outgoing ephemeral range so the same node can restart.
  // Shards of this test, and the cluster unit test, share the loopback
  // interface. Keep each chaos shard in its own slice, above the unit test
  // and below the C++ client tests that listen from port 20000.
  unsigned shard = 0;
  if (const char* text = std::getenv("TEST_SHARD_INDEX")) {
    shard = static_cast<unsigned>(std::strtoul(text, nullptr, 10));
  }
  constexpr unsigned kShards = 2;
  constexpr unsigned kSpan = 400;
  constexpr unsigned kBase = 18000;
  if (shard >= kShards) return {};
  const unsigned offset = static_cast<unsigned>(::getpid()) * 37 +
                          static_cast<unsigned>(slot) * 101;
  for (unsigned attempt = 0; attempt < kSpan; ++attempt) {
    const auto port = static_cast<uint16_t>(kBase + shard * kSpan +
                                            (offset + attempt) % kSpan);
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) break;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    const bool bound =
        ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    if (bound) return "127.0.0.1:" + std::to_string(port);
  }
  return {};
}

template <typename Check>
bool Eventually(Check check, std::chrono::seconds timeout = 30s) {
  const auto until = std::chrono::steady_clock::now() + timeout;
  do {
    if (check()) return true;
    std::this_thread::sleep_for(20ms);
  } while (std::chrono::steady_clock::now() < until);
  return false;
}

struct Oracle {
  std::string name;
  bool approximate;
  std::map<RowId, Row> rows;
};

class ClusterChaos : public testing::TestWithParam<unsigned> {
 protected:
  void SetUp() override {
    root_ = std::filesystem::path(testing::TempDir()) /
            ("aster_cluster_chaos_" + std::to_string(::getpid()) + "_" +
             std::to_string(GetParam()));
    rng_.seed(GetParam());
    for (size_t i = 0; i < kNodes; ++i) {
      addresses_[i] = LoopbackAddress(i);
      ASSERT_FALSE(addresses_[i].empty());
    }
  }

  void TearDown() override {
    for (auto& store : stores_) store.reset();
    std::filesystem::remove_all(root_);
  }

  Status Start(size_t slot) {
    std::filesystem::create_directories(NodeDir(slot));
    Catalog::Options local;
    local.data_dir = NodeDir(slot).string();
    local.memtable_flush_bytes = 64 << 10;
    local.idle_compaction_ms = 250;

    ClusterOptions options;
    options.node_id = NodeId(slot);
    options.address = addresses_[slot];
    options.host = "127.0.0.1";
    options.seeds = {addresses_[0], addresses_[1], addresses_[2]};
    options.key = "local-test-cluster";
    // The disk wipe targets slot 3. Its data center retains another replica
    // of any three-copy collection that placed a copy on slot 3.
    options.datacenter = slot == 1 ? "east" : "west";
    options.rack = "rack" + std::to_string(slot);
    options.voters = 3;
    options.gossip_interval_ms = 100;
    options.failure_timeout_ms = 3000;
    options.introduction_ms = 2000;
    options.request_timeout_ms = 3000;
    options.recovery_wait_ms = 3000;

    auto cluster = ClusterCatalog::Open(options, local);
    if (!cluster.ok()) return cluster.status();
    PartitionedStore::Options partitioned;
    partitioned.poll_ms = 25;
    stores_[slot] = std::make_unique<PartitionedStore>(
        std::move(cluster).value(), partitioned);
    return Status::Ok();
  }

  static std::string NodeId(size_t slot) {
    return "chaos" + std::to_string(slot);
  }

  std::filesystem::path NodeDir(size_t slot) const {
    return root_ / std::to_string(slot);
  }

  bool Ready(size_t count, std::chrono::seconds timeout = 30s) {
    if (Eventually(
            [&] {
              for (const auto& store : stores_) {
                if (store == nullptr) continue;
                const auto state = store->Cluster();
                if (!state || !state->settled) return false;
                const size_t ready = std::ranges::count_if(
                    state->nodes, [](const NodeState& node) {
                      return node.up && node.ready;
                    });
                if (ready != count) return false;
              }
              return true;
            },
            timeout)) {
      return true;
    }
    for (const auto& store : stores_) {
      if (store == nullptr) continue;
      const auto state = store->Cluster();
      if (!state) continue;
      for (const NodeState& peer : state->nodes) {
        ADD_FAILURE() << state->node_id << " sees " << peer.id
                      << ", up=" << peer.up << ", ready=" << peer.ready
                      << ", state=" << peer.state << ": " << peer.error;
      }
    }
    return false;
  }

  PartitionedStore& Coordinator() {
    std::vector<PartitionedStore*> live;
    for (auto& store : stores_) {
      if (store != nullptr) live.push_back(store.get());
    }
    return *live[rng_() % live.size()];
  }

  void Mutate(Oracle& oracle, size_t id, bool remove) {
    auto& store = Coordinator();
    const RowId key = "r" + std::to_string(id);
    const Timestamp time = ++time_;
    WriteOptions options;
    options.consistency = Consistency::kQuorum;
    Row row;
    row.id = key;
    row.timestamp = time;
    row.vector = {static_cast<float>(id) + static_cast<float>(time % 16) / 32,
                  1.0f};
    Status status;
    ASSERT_TRUE(Eventually([&] {
      status = remove ? store.Remove(oracle.name, key, time, options)
                      : store.Write(oracle.name, {row}, options);
      return status.code() != StatusCode::kUnavailable;
    })) << status.message();
    ASSERT_TRUE(status.ok()) << status.message();
    if (remove) {
      oracle.rows.erase(key);
    } else {
      oracle.rows.insert_or_assign(key, std::move(row));
    }
  }

  void Check(const Oracle& oracle) {
    auto& store = Coordinator();
    const RowId key = "r" + std::to_string(rng_() % kRows);
    const auto wanted = oracle.rows.find(key);
    const auto got = store.Read(oracle.name, key, Consistency::kQuorum);
    ASSERT_TRUE(got.ok()) << got.status().message();
    ASSERT_EQ(got.value().has_value(), wanted != oracle.rows.end()) << key;
    if (wanted != oracle.rows.end()) {
      EXPECT_EQ(got.value()->timestamp, wanted->second.timestamp);
      EXPECT_EQ(got.value()->vector, wanted->second.vector);
    }

    SearchRequest request;
    request.vector = {0.0f, 0.0f};
    request.top_k = kTopK;
    request.ef_search = 64;
    std::vector<std::pair<float, std::string>> exact;
    for (const auto& [id, row] : oracle.rows) {
      const auto& vector = row.vector;
      exact.push_back({vector[0] * vector[0] + vector[1] * vector[1], id});
    }
    std::ranges::sort(exact);
    exact.resize(std::min<size_t>(exact.size(), kTopK));

    const auto hits = store.Find(oracle.name, request, Consistency::kQuorum);
    ASSERT_TRUE(hits.ok()) << hits.status().message();
    ASSERT_EQ(hits.value().size(), exact.size());
    if (!oracle.approximate) {
      for (size_t i = 0; i < exact.size(); ++i) {
        EXPECT_EQ(hits.value()[i].id, exact[i].second);
        EXPECT_FLOAT_EQ(hits.value()[i].score, -exact[i].first);
      }
    } else {
      const auto correct = std::ranges::count_if(exact, [&](const auto& item) {
        return std::ranges::any_of(hits.value(), [&](const SearchHit& hit) {
          return hit.id == item.second;
        });
      });
      // With this small graph and ef_search above its size, recall stays 1.
      EXPECT_EQ(static_cast<size_t>(correct), exact.size());
    }
  }

  bool WaitForLayout(const Oracle& oracle, uint32_t nodes) {
    return Eventually([&] {
      for (const auto& store : stores_) {
        if (store == nullptr) continue;
        const auto head = store->Describe(oracle.name);
        if (!head.ok() || head.value().resize_phase != ResizePhase::kStable ||
            head.value().virtual_nodes != nodes || head.value().moving) {
          return false;
        }
      }
      return true;
    });
  }

  Timestamp time_ = 1000;
  std::mt19937 rng_;
  std::filesystem::path root_;
  std::array<std::string, kNodes> addresses_;
  std::array<std::unique_ptr<PartitionedStore>, kNodes> stores_;
};

TEST_P(ClusterChaos, PreservesTheRowAndSearchOracle) {
  for (size_t slot = 0; slot < 3; ++slot) {
    const auto status = Start(slot);
    ASSERT_TRUE(status.ok()) << status.message();
  }
  ASSERT_TRUE(Ready(3));

  std::array<Oracle, 2> oracles = {{{"exact", false, {}}, {"graph", true, {}}}};
  std::array<uint32_t, 2> layouts = {1, 2};
  for (size_t i = 0; i < oracles.size(); ++i) {
    Oracle& oracle = oracles[i];
    CollectionInfo info;
    info.name = oracle.name;
    info.dimension = 2;
    info.metric = Metric::kL2;
    info.index = oracle.approximate ? IndexKind::kHnsw : IndexKind::kFlat;
    info.virtual_nodes = layouts[i];
    info.replication.factor = 3;
    const auto status = Coordinator().CreateCollection(info);
    ASSERT_TRUE(status.ok()) << status.message();
    for (size_t row = 0; row < kRows; ++row) {
      ASSERT_NO_FATAL_FAILURE(Mutate(oracle, row, false));
    }
    ASSERT_TRUE(Coordinator().Flush(oracle.name).ok());
    ASSERT_NO_FATAL_FAILURE(Check(oracle));
  }

  ASSERT_TRUE(Start(3).ok());
  ASSERT_TRUE(Ready(4));
  for (const Oracle& oracle : oracles) ASSERT_NO_FATAL_FAILURE(Check(oracle));

  enum Fault {
    kRestart,
    kWipe,
    kResizeDown,
    kResizeUp,
    kMoveCopies,
    kDatacenters
  };
  std::array<Fault, 6> order = {kRestart,  kWipe,       kResizeDown,
                                kResizeUp, kMoveCopies, kDatacenters};
  std::ranges::shuffle(order, rng_);
  for (Fault fault : order) {
    SCOPED_TRACE(static_cast<int>(fault));
    const size_t index = fault == kResizeDown ? 1 : rng_() % oracles.size();
    Oracle& oracle = oracles[index];
    switch (fault) {
      case kRestart:
      case kWipe: {
        const size_t slot = fault == kWipe ? 3 : rng_() % kNodes;
        stores_[slot].reset();
        if (fault == kWipe) std::filesystem::remove_all(NodeDir(slot));
        ASSERT_NO_FATAL_FAILURE(Mutate(oracle, rng_() % kRows, false));
        for (const Oracle& current : oracles) {
          ASSERT_NO_FATAL_FAILURE(Check(current));
        }
        const auto status = Start(slot);
        ASSERT_TRUE(status.ok()) << status.message();
        // An erased member waits out proposals from its previous process
        // before it can recover the voter records.
        ASSERT_TRUE(Ready(4, fault == kWipe ? 85s : 30s));
        break;
      }
      case kResizeDown:
      case kResizeUp: {
        auto& store = Coordinator();
        // Keep the worker's old and new layouts busy with disjoint row writes.
        layouts[index] =
            fault == kResizeDown && layouts[index] > 1 ? 1 : layouts[index] + 1;
        CollectionChanges changes;
        changes.virtual_nodes = layouts[index];
        const auto status = store.UpdateCollection(oracle.name, changes);
        ASSERT_TRUE(status.ok()) << status.status().message();
        for (size_t i = 0; i < 5; ++i) {
          ASSERT_NO_FATAL_FAILURE(Mutate(oracle, rng_() % kRows, i % 2 == 0));
          ASSERT_NO_FATAL_FAILURE(Check(oracle));
        }
        ASSERT_TRUE(WaitForLayout(oracle, layouts[index]));
        break;
      }
      case kMoveCopies: {
        CollectionChanges changes;
        for (uint32_t replicas : {4u, 3u}) {
          changes.replication_factor = replicas;
          const auto status =
              Coordinator().UpdateCollection(oracle.name, changes);
          ASSERT_TRUE(status.ok()) << status.status().message();
          ASSERT_TRUE(WaitForLayout(oracle, layouts[index]));
          ASSERT_NO_FATAL_FAILURE(Check(oracle));
        }
        break;
      }
      case kDatacenters: {
        CollectionChanges changes;
        // west has chaos0, chaos2 and chaos3; east has chaos1.
        changes.datacenters = DatacenterCopies{{"west", 2}, {"east", 1}};
        auto status = Coordinator().UpdateCollection(oracle.name, changes);
        ASSERT_TRUE(status.ok()) << status.status().message();
        ASSERT_TRUE(WaitForLayout(oracle, layouts[index]));
        ASSERT_NO_FATAL_FAILURE(Check(oracle));
        changes.datacenters = DatacenterCopies{};
        status = Coordinator().UpdateCollection(oracle.name, changes);
        ASSERT_TRUE(status.ok()) << status.status().message();
        ASSERT_TRUE(WaitForLayout(oracle, layouts[index]));
        break;
      }
    }
    for (Oracle& current : oracles) {
      const size_t row = rng_() % kRows;
      const bool remove = rng_() % 3 == 0;
      ASSERT_NO_FATAL_FAILURE(Mutate(current, row, remove));
      ASSERT_NO_FATAL_FAILURE(Check(current));
    }
  }

  // The added member can leave while still running. All three original nodes
  // must learn the removal and still agree with the oracle after it drains.
  const std::string removed = NodeId(3);
  const auto leaving = stores_[0]->RemoveNode(removed, /*force=*/false);
  ASSERT_TRUE(leaving.ok()) << leaving.message();
  ASSERT_TRUE(Eventually([&] {
    for (size_t slot = 0; slot < 3; ++slot) {
      const auto state = stores_[slot]->Cluster();
      if (!state ||
          std::ranges::any_of(state->nodes, [&](const NodeState& node) {
            return node.id == removed;
          })) {
        return false;
      }
    }
    return true;
  }));
  stores_[3].reset();
  ASSERT_TRUE(Ready(3));
  for (const Oracle& oracle : oracles) ASSERT_NO_FATAL_FAILURE(Check(oracle));
}

INSTANTIATE_TEST_SUITE_P(Seeds, ClusterChaos, testing::Values(153u, 681u));

}  // namespace
}  // namespace aster::cluster
