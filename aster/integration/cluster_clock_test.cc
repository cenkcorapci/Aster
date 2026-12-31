// Distributed checks of the clock assumptions in docs/cluster.md and
// docs/consistency.md. After a write is acknowledged, a later quorum read must
// see it. A later write wins over a timestamp that is ahead by less than an
// hour. A greeting more than an hour off is refused. Document expiry uses the
// same wall clock on every node.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "aster/cluster/cluster_catalog.h"
#include "aster/cluster/identity.h"
#include "aster/cluster/membership.h"
#include "aster/cluster/transport.h"
#include "aster/cluster/wire.h"
#include "gtest/gtest.h"

namespace aster::cluster {
namespace {

using std::chrono::milliseconds;

constexpr Timestamp kMinute = 60'000'000;
constexpr Timestamp kHour = 60 * kMinute;

// Bazel runs the shards together on one loopback interface. Each shard keeps
// its own slice, above the chaos test and below the C++ client tests that
// listen from port 20000. A port chosen for this process stays reserved:
// nodes start only after every address is named, and a stopped node leaves
// the port in TIME_WAIT.
uint16_t FreePort() {
  unsigned shard = 0;
  if (const char* text = std::getenv("TEST_SHARD_INDEX")) {
    shard = static_cast<unsigned>(std::strtoul(text, nullptr, 10));
  }
  constexpr unsigned kShards = 4;
  constexpr unsigned kSpan = 200;
  constexpr unsigned kBase = 18800;
  if (shard >= kShards) {
    ADD_FAILURE() << "clock test shard " << shard << " has no port slice";
    return 0;
  }
  static uint32_t next = static_cast<uint32_t>(::getpid()) * 37 % kSpan;
  static std::vector<uint16_t> taken;
  for (unsigned attempt = 0; attempt < kSpan; ++attempt) {
    const auto port =
        static_cast<uint16_t>(kBase + shard * kSpan + next++ % kSpan);
    if (std::find(taken.begin(), taken.end(), port) != taken.end()) continue;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    const bool free =
        ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    if (free) {
      taken.push_back(port);
      return port;
    }
  }
  ADD_FAILURE() << "no free port";
  return 0;
}

bool Eventually(const std::function<bool()>& check, int seconds = 20) {
  const auto end = Clock::now() + std::chrono::seconds(seconds);
  while (Clock::now() < end) {
    if (check()) return true;
    std::this_thread::sleep_for(milliseconds(20));
  }
  return check();
}

Timestamp Now() { return WallMs() * 1000; }

uint64_t UnixSeconds() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

class ClusterClockTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = std::filesystem::path(::testing::TempDir()) /
            (std::string("clock_") +
             ::testing::UnitTest::GetInstance()->current_test_info()->name() +
             std::to_string(::getpid()));
    std::filesystem::remove_all(root_);
    stranger_ = NodeIdentity::Ephemeral().value();
  }
  void TearDown() override {
    nodes_.clear();
    std::filesystem::remove_all(root_);
  }

  void Name(int n) {
    while (static_cast<int>(addresses_.size()) < n) {
      addresses_.push_back("127.0.0.1:" + std::to_string(FreePort()));
      nodes_.emplace_back();
    }
    options_.key = "secret";
    if (options_.request_timeout_ms == 10'000) {
      options_.request_timeout_ms = 5000;
    }
    options_.recovery_wait_ms = options_.request_timeout_ms;
    options_.introduction_ms = 2000;
    options_.gossip_interval_ms = 100;
    options_.failure_timeout_ms = 3000;
  }
  std::string Dir(int i) const {
    const auto dir = root_ / std::to_string(i);
    std::filesystem::create_directories(dir);
    return dir.string();
  }
  Catalog::Options Local(int i) const {
    Catalog::Options local;
    local.data_dir = Dir(i);
    local.memtable_flush_bytes = 64 << 10;
    local.idle_compaction_ms = 200;
    return local;
  }
  void StartNode(int i) {
    ClusterOptions options = options_;
    options.node_id = "n" + std::to_string(i + 1);
    options.address = addresses_[static_cast<size_t>(i)];
    options.host = "127.0.0.1";
    options.seeds = addresses_;
    auto opened = ClusterCatalog::Open(options, Local(i));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    nodes_[static_cast<size_t>(i)] = std::move(opened).value();
  }
  void StopNode(int i) { nodes_[static_cast<size_t>(i)].reset(); }
  void StartAll(int n) {
    Name(n);
    for (int i = 0; i < n; ++i) {
      StartNode(i);
      ASSERT_NE(nodes_[static_cast<size_t>(i)], nullptr);
    }
    ASSERT_TRUE(AllReady());
    ASSERT_TRUE(Eventually([&] {
      const auto expected = std::min<size_t>(nodes_.size(), options_.voters);
      for (const auto& node : nodes_) {
        const auto state = node->Cluster();
        if (!state->settled || static_cast<size_t>(std::count_if(
                                   state->nodes.begin(), state->nodes.end(),
                                   [](const NodeState& peer) {
                                     return peer.voter;
                                   })) != expected) {
          return false;
        }
      }
      return true;
    }));
  }
  static std::vector<NodeState> SeenBy(const ClusterCatalog& node) {
    return node.Cluster()->nodes;
  }
  bool AllReady(int seconds = 20) {
    const bool ready = Eventually(
        [&] {
          size_t running = 0;
          for (const auto& node : nodes_) running += node != nullptr ? 1 : 0;
          for (const auto& node : nodes_) {
            if (node == nullptr) continue;
            size_t ready = 0;
            for (const NodeState& state : SeenBy(*node)) {
              ready += state.up && state.ready ? 1 : 0;
            }
            if (ready != running) return false;
          }
          return true;
        },
        seconds);
    for (const auto& node : nodes_) {
      if (ready || node == nullptr) continue;
      for (const NodeState& state : SeenBy(*node)) {
        std::cerr << node->Cluster()->node_id << " sees " << state.id
                  << (state.up ? " up" : " down")
                  << (state.ready ? " ready " : " not ready ") << state.error
                  << "\n";
      }
    }
    return ready;
  }
  ClusterCatalog& At(int i) { return *nodes_[static_cast<size_t>(i)]; }

  static CollectionInfo Plain(const std::string& name, uint32_t factor = 3) {
    CollectionInfo info;
    info.name = name;
    info.dimension = 2;
    info.metric = Metric::kL2;
    info.replication.factor = factor;
    return info;
  }

  Status Put(int node, const std::string& id, float x,
             std::optional<Consistency> level = Consistency::kQuorum) {
    Row row;
    row.id = id;
    row.vector = {x, 0.0f};
    row.metadata = std::to_string(static_cast<int>(x));
    row.timestamp = Now();
    const Timestamp now = row.timestamp;
    return At(node).Write("c", {row}, {level, now});
  }
  Status PutAt(int node, const std::string& id, float x, Timestamp timestamp) {
    Row row;
    row.id = id;
    row.vector = {x, 0.0f};
    row.metadata = std::to_string(static_cast<int>(x));
    row.timestamp = timestamp;
    return At(node).Write("c", {row}, {Consistency::kQuorum, 0});
  }
  Status Delete(int node, const std::string& id) {
    const Timestamp now = Now();
    return At(node).Remove("c", id, now, {Consistency::kQuorum, now});
  }
  std::string Get(int node, const std::string& id,
                  std::optional<Consistency> level = Consistency::kQuorum) {
    const auto row = At(node).Read("c", id, level);
    if (!row.ok()) return "error: " + row.status().message();
    if (!row.value()) return "-";
    return std::to_string(static_cast<int>(row.value()->vector[0]));
  }
  Timestamp Stamp(int node, const std::string& id) {
    const auto row = At(node).Read("c", id, Consistency::kQuorum);
    if (!row.ok() || !row.value()) return 0;
    return row.value()->timestamp;
  }
  bool SearchHas(int node, const std::string& id, float x) {
    SearchRequest request;
    request.vector = {x, 0.0f};
    request.top_k = 3;
    const auto hits = At(node).Find("c", request, Consistency::kQuorum);
    if (!hits.ok()) return false;
    for (const SearchHit& hit : hits.value()) {
      if (hit.id == id) return true;
    }
    return false;
  }

  // Sends one greeting to a running node and returns the refusal, or empty.
  std::string Greet(int node, uint64_t time) {
    const NodeAddress address = ParseAddress(addresses_[node]).value();
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_GE(fd, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(address.port);
    EXPECT_EQ(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr), 1);
    EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
              0);
    Greeting greeting;
    greeting.target = "n" + std::to_string(node + 1);
    greeting.from = "clock";
    greeting.nonce = stranger_->FreshNonce();
    greeting.time = time;
    greeting.public_key = stranger_->public_key();
    greeting.signature = stranger_->Sign(GreetingMessage(3, greeting));
    Writer hello;
    hello.U8(0);
    hello.U32(0x4E545341);
    hello.U32(3);
    hello.Bytes("secret");
    hello.Bytes(greeting.target);
    hello.Bytes(greeting.from);
    hello.Bytes(greeting.nonce);
    hello.U64(greeting.time);
    hello.Bytes(greeting.address);
    hello.Bytes(greeting.public_key);
    hello.Bytes(greeting.signature);
    const std::string payload = hello.str();
    std::string frame(4 + 1 + payload.size(), '\0');
    const uint32_t size = static_cast<uint32_t>(1 + payload.size());
    frame[0] = static_cast<char>(size);
    frame[1] = static_cast<char>(size >> 8);
    frame[2] = static_cast<char>(size >> 16);
    frame[3] = static_cast<char>(size >> 24);
    frame[4] = 0;
    std::memcpy(frame.data() + 5, payload.data(), payload.size());
    EXPECT_EQ(::send(fd, frame.data(), frame.size(), 0),
              static_cast<ssize_t>(frame.size()));
    char reply[256];
    const ssize_t n = ::recv(fd, reply, sizeof(reply), 0);
    ::close(fd);
    if (n < 5) return "no greeting answer";
    if (reply[4] == 0) return {};
    return std::string(reply + 5, static_cast<size_t>(n - 5));
  }

  std::filesystem::path root_;
  std::vector<std::string> addresses_;
  ClusterOptions options_;
  std::vector<std::unique_ptr<ClusterCatalog>> nodes_;
  std::unique_ptr<NodeIdentity> stranger_;
};

TEST_F(ClusterClockTest, AReadAfterAnAcknowledgedWriteSeesIt) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  // The order from the clock post: the write is done, then the read starts.
  ASSERT_TRUE(Put(0, "741", 1).ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "741"), "1") << "node " << node;
    EXPECT_TRUE(SearchHas(node, "741", 1)) << "node " << node;
  }
  ASSERT_TRUE(Put(1, "741", 2).ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "741"), "2") << "node " << node;
  }
  ASSERT_TRUE(Delete(2, "741").ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "741"), "-") << "node " << node;
    EXPECT_FALSE(SearchHas(node, "741", 2)) << "node " << node;
  }
}

TEST_F(ClusterClockTest, SequentialWritesStayVisibleFromEveryNode) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  Timestamp previous = 0;
  // Writes from different coordinators can share a millisecond. Equal stamps
  // are settled by content; a later write that loses that comparison is
  // retried with a higher stamp. After the acknowledgement the new value
  // must be the one every quorum read sees, and the stamp must not go back.
  for (int i = 1; i <= 40; ++i) {
    ASSERT_TRUE(Put(i % 3, "row", static_cast<float>(i)).ok()) << i;
    const Timestamp stamp = Stamp((i + 1) % 3, "row");
    EXPECT_GE(stamp, previous) << i;
    previous = stamp;
    for (int node = 0; node < 3; ++node) {
      EXPECT_EQ(Get(node, "row"), std::to_string(i)) << i << " node " << node;
    }
  }
}

TEST_F(ClusterClockTest, AWriteAfterADeleteBringsTheRowBack) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  // A delete wins over a write of the same timestamp. A write that begins
  // after the delete was acknowledged must still become the visible row.
  for (int i = 1; i <= 20; ++i) {
    ASSERT_TRUE(Put(i % 3, "row", static_cast<float>(i)).ok()) << i;
    ASSERT_TRUE(Delete((i + 1) % 3, "row").ok()) << i;
    for (int node = 0; node < 3; ++node) {
      EXPECT_EQ(Get(node, "row"), "-") << i << " deleted node " << node;
    }
    ASSERT_TRUE(Put((i + 2) % 3, "row", static_cast<float>(i + 100)).ok()) << i;
    for (int node = 0; node < 3; ++node) {
      EXPECT_EQ(Get(node, "row"), std::to_string(i + 100))
          << i << " rewritten node " << node;
    }
  }
}

TEST_F(ClusterClockTest, ALaterWriteWinsWhenAClockIsAheadWithinTheHour) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  ASSERT_TRUE(PutAt(0, "x", 1, Now() + 20 * kMinute).ok());
  EXPECT_EQ(Get(2, "x"), "1");
  ASSERT_TRUE(Put(1, "x", 2).ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "x"), "2") << "node " << node;
  }
  ASSERT_TRUE(Delete(0, "x").ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "x"), "-") << "node " << node;
  }
}

TEST_F(ClusterClockTest, ATimestampMoreThanAnHourAheadIsLeftAlone) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  // docs/consistency.md: a stored timestamp more than an hour ahead is taken
  // as sent by a client, and a later write does not move past it.
  const Timestamp ahead = Now() + kHour + 2 * kMinute;
  ASSERT_TRUE(PutAt(0, "x", 1, ahead).ok());
  ASSERT_TRUE(Put(1, "x", 2).ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "x"), "1") << "node " << node;
    EXPECT_EQ(Stamp(node, "x"), ahead);
  }
}

TEST_F(ClusterClockTest, AGreetingMoreThanAnHourOffIsRefused) {
  StartAll(3);
  const uint64_t now = UnixSeconds();
  const std::string zero = Greet(0, 0);
  EXPECT_NE(zero.find("greeting time"), std::string::npos) << zero;
  const std::string ahead = Greet(1, now + 2 * 3600);
  EXPECT_NE(ahead.find("greeting time"), std::string::npos) << ahead;
  const std::string behind = Greet(2, now > 2 * 3600 ? now - 2 * 3600 : 1);
  EXPECT_NE(behind.find("greeting time"), std::string::npos) << behind;
  // Half an hour is inside the bound. Admission may still refuse a stranger,
  // but not because of the time.
  EXPECT_EQ(Greet(0, now + 1800).find("greeting time"), std::string::npos);
  EXPECT_EQ(Greet(1, now > 1800 ? now - 1800 : now).find("greeting time"),
            std::string::npos);
  EXPECT_TRUE(AllReady());
}

TEST_F(ClusterClockTest, ExpiryIsTheSameOnEveryNode) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  Row live;
  live.id = "live";
  live.vector = {1, 0};
  live.timestamp = Now();
  live.expires_at = live.timestamp + 2'000'000;
  const Timestamp live_now = live.timestamp;
  ASSERT_TRUE(At(0).Write("c", {live}, {Consistency::kQuorum, live_now}).ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "live"), "1") << "node " << node;
  }

  Row gone;
  gone.id = "gone";
  gone.vector = {2, 0};
  gone.timestamp = Now();
  gone.expires_at = 1;
  ASSERT_TRUE(At(1).Write("c", {gone}, {Consistency::kQuorum, 0}).ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "gone"), "-") << "node " << node;
  }

  ASSERT_TRUE(Eventually(
      [&] {
        for (int node = 0; node < 3; ++node) {
          if (Get(node, "live") != "-") return false;
        }
        return true;
      },
      5));

  // A write that begins after the expiry is acknowledged must be visible.
  ASSERT_TRUE(Put(2, "live", 3).ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "live"), "3") << "node " << node;
  }
}

TEST_F(ClusterClockTest, AWriteWhileAReplicaIsDownStaysVisible) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  ASSERT_TRUE(Put(0, "x", 1).ok());
  StopNode(2);
  ASSERT_TRUE(Put(1, "x", 2).ok());
  EXPECT_EQ(Get(0, "x"), "2");
  EXPECT_EQ(Get(1, "x"), "2");
  StartNode(2);
  ASSERT_TRUE(AllReady());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "x"), "2") << "node " << node;
  }
}

TEST_F(ClusterClockTest, QuorumReadsDoNotGoBackAfterSeeingAWrite) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  ASSERT_TRUE(Put(0, "x", 1).ok());
  ASSERT_TRUE(Put(1, "x", 2).ok());
  for (int i = 0; i < 9; ++i) {
    EXPECT_EQ(Get(i % 3, "x"), "2");
  }
}

}  // namespace
}  // namespace aster::cluster
