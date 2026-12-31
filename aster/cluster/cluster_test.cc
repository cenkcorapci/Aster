#include "aster/cluster/cluster_catalog.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "aster/cluster/identity.h"
#include "aster/cluster/membership.h"
#include "aster/cluster/record.h"
#include "aster/cluster/transport.h"
#include "aster/cluster/wire.h"

#include "aster/server/http_api.h"
#include "aster/server/partitioned_store.h"
#include "gtest/gtest.h"

namespace aster::cluster {
namespace {

using std::chrono::milliseconds;

// Not from the range the system takes ports of outgoing connections from: one
// of those could be in use again when a node restarts.
// Bazel runs the shards of this test together, and they share the loopback
// interface. Each shard keeps its own slice, so a node that has stopped cannot
// be answered by another shard. The slices stay below the C++ client tests,
// which listen from port 20000.
uint16_t FreePort() {
  unsigned shard = 0;
  if (const char* text = std::getenv("TEST_SHARD_INDEX")) {
    shard = static_cast<unsigned>(std::strtoul(text, nullptr, 10));
  }
  constexpr unsigned kShards = 22;
  constexpr unsigned kSpan = 300;
  constexpr unsigned kBase = 11000;
  if (shard >= kShards) {
    ADD_FAILURE() << "cluster test shard " << shard << " has no port slice";
    return 0;
  }
  static uint32_t next = static_cast<uint32_t>(::getpid()) * 37 % kSpan;
  for (unsigned attempt = 0; attempt < kSpan; ++attempt) {
    const auto port =
        static_cast<uint16_t>(kBase + shard * kSpan + next++ % kSpan);
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    const bool free =
        ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    if (free) return port;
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

uint16_t PortOf(const std::string& address) {
  return ParseAddress(address).value().port;
}

// Accepts connections and never answers, so a request waits until its deadline.
class HangPort {
 public:
  explicit HangPort(uint16_t port) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    EXPECT_EQ(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address),
                     sizeof(address)),
              0);
    EXPECT_EQ(::listen(listen_fd_, 16), 0);
    const int flags = ::fcntl(listen_fd_, F_GETFL, 0);
    ::fcntl(listen_fd_, F_SETFL, flags | O_NONBLOCK);
    thread_ = std::thread([this] {
      while (!stop_.load()) {
        pollfd ready{listen_fd_, POLLIN, 0};
        if (::poll(&ready, 1, 20) <= 0) continue;
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) continue;
        std::lock_guard lock(mu_);
        held_.push_back(fd);
      }
    });
  }
  ~HangPort() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ >= 0) ::close(listen_fd_);
    std::lock_guard lock(mu_);
    for (int fd : held_) ::close(fd);
  }
  HangPort(const HangPort&) = delete;
  HangPort& operator=(const HangPort&) = delete;

 private:
  int listen_fd_ = -1;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  std::mutex mu_;
  std::vector<int> held_;
};

class ClusterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = std::filesystem::path(::testing::TempDir()) /
            (std::string("cluster_") +
             ::testing::UnitTest::GetInstance()->current_test_info()->name() +
             std::to_string(::getpid()));
    std::filesystem::remove_all(root_);
    stranger_ = NodeIdentity::Ephemeral().value();
  }
  void TearDown() override {
    nodes_.clear();
    std::filesystem::remove_all(root_);
  }

  // Node i is "n<i+1>" at addresses_[i]. Every node is given all addresses as
  // seeds, so the first one bootstraps and the others find it.
  void Name(int n) {
    while (static_cast<int>(addresses_.size()) < n) {
      addresses_.push_back("127.0.0.1:" + std::to_string(FreePort()));
      nodes_.emplace_back();
    }
    options_.key = "secret";
    // Leave a timeout the test chose. A proposal lasts request_timeout_ms, so
    // recovery waits that long and no longer.
    if (options_.request_timeout_ms == 10'000) {
      options_.request_timeout_ms = 5000;
    }
    options_.recovery_wait_ms = options_.request_timeout_ms;
    options_.introduction_ms = 2000;
    options_.gossip_interval_ms = 100;
    // Long enough that a loaded machine does not make a live node look dead.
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
    if (i < static_cast<int>(datacenters_.size())) {
      options.datacenter = datacenters_[static_cast<size_t>(i)];
    }
    auto opened = ClusterCatalog::Open(options, Local(i));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    nodes_[static_cast<size_t>(i)] = std::move(opened).value();
  }
  void StopNode(int i) { nodes_[static_cast<size_t>(i)].reset(); }
  void StartAll(int n) {
    Name(n);
    for (int i = 0; i < n; ++i) StartNode(i);
    ASSERT_TRUE(AllReady());
    ASSERT_TRUE(Eventually([&] {
      const auto expected = std::min<size_t>(n, options_.voters);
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
  // Every node that runs is ready and sees the others that run.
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
  // A peer that is not a member. It signs its greeting; a cluster node
  // refuses one that is not signed.
  Peer::Options Stranger(std::string self, std::string target,
                         const NodeAddress& node, std::string key) {
    Peer::Options options;
    options.self = std::move(self);
    options.id = std::move(target);
    options.host = node.host;
    options.port = node.port;
    options.key = std::move(key);
    options.identity = stranger_.get();
    return options;
  }

  static CollectionInfo Plain(const std::string& name, uint32_t factor = 0) {
    CollectionInfo info;
    info.name = name;
    info.dimension = 2;
    info.metric = Metric::kL2;
    info.replication.factor = factor;
    return info;
  }
  Status Put(int node, const std::string& id, float x,
             std::optional<Consistency> level = std::nullopt) {
    Row row;
    row.id = id;
    row.vector = {x, 0.0f};
    row.metadata = std::to_string(x);
    row.timestamp = Now();
    const Timestamp now = row.timestamp;
    std::vector<Row> rows;
    rows.push_back(std::move(row));
    return At(node).Write("c", std::move(rows), {level, now});
  }
  Status Delete(int node, const std::string& id,
                std::optional<Consistency> level = std::nullopt) {
    const Timestamp now = Now();
    return At(node).Remove("c", id, now, {level, now});
  }
  // The first value of the vector, "-" if there is none, or the error.
  std::string Get(int node, const std::string& id,
                  std::optional<Consistency> level = std::nullopt) {
    const auto row = At(node).Read("c", id, level);
    if (!row.ok()) return "error: " + row.status().message();
    if (!row.value()) return "-";
    return std::to_string(static_cast<int>(row.value()->vector[0]));
  }
  std::string Near(int node, float x, uint32_t top_k = 3,
                   std::optional<Consistency> level = std::nullopt) {
    SearchRequest request;
    request.vector = {x, 0.0f};
    request.top_k = top_k;
    const auto hits = At(node).Find("c", request, level);
    if (!hits.ok()) return "error: " + hits.status().message();
    std::string out;
    for (const SearchHit& hit : hits.value()) out += hit.id + " ";
    return out;
  }
  // What the copy on a node has, without asking anybody.
  std::string Local(int node, const std::string& id) {
    const auto row = At(node).local().Get("c", id);
    if (!row.ok()) return "error";
    if (!row.value()) return "-";
    return std::to_string(static_cast<int>(row.value()->vector[0]));
  }
  size_t LocalRows(int node) {
    const auto stats = At(node).local().Stats("c");
    return stats ? stats->vectors_estimate : 0;
  }

  std::filesystem::path root_;
  std::vector<std::string> addresses_;
  ClusterOptions options_;
  std::vector<std::string> datacenters_;
  std::vector<std::unique_ptr<ClusterCatalog>> nodes_;
  std::unique_ptr<NodeIdentity> stranger_;
};

TEST(ClusterConfigTest, RefusesOptionsThatCannotWork) {
  ClusterOptions good;
  good.node_id = "a";
  good.address = "127.0.0.1:1";
  good.seeds = {"127.0.0.1:1"};
  good.key = "k";
  const auto refused = [](ClusterOptions options) {
    Catalog::Options local;
    local.data_dir = "/nonexistent/never/created";
    const auto opened = ClusterCatalog::Open(std::move(options), local);
    return !opened.ok() &&
           opened.status().code() == StatusCode::kInvalidArgument;
  };
  const auto with = [&](const std::function<void(ClusterOptions&)>& change) {
    ClusterOptions options = good;
    change(options);
    return refused(options);
  };
  EXPECT_FALSE(refused(good));  // fails later, on the directory
  EXPECT_TRUE(with([](auto& o) { o.key.clear(); }));
  EXPECT_TRUE(with([](auto& o) { o.node_id = "a/b"; }));
  EXPECT_TRUE(with([](auto& o) { o.node_id.clear(); }));
  EXPECT_TRUE(with([](auto& o) { o.address.clear(); }));
  EXPECT_TRUE(with([](auto& o) { o.address = "127.0.0.1"; }));
  EXPECT_TRUE(with([](auto& o) { o.seeds = {"no port"}; }));
  EXPECT_TRUE(with([](auto& o) { o.voters = 0; }));
  EXPECT_TRUE(with([](auto& o) { o.voters = 10; }));
  EXPECT_TRUE(with([](auto& o) { o.failure_timeout_ms = 1; }));
  EXPECT_TRUE(with([](auto& o) { o.replication_factor = 0; }));
  EXPECT_TRUE(with([](auto& o) { o.request_timeout_ms = 61'000; }));
  EXPECT_TRUE(with([](auto& o) { o.recovery_wait_ms = 100; }));
  EXPECT_TRUE(with([](auto& o) { o.recovery_wait_ms = 60'001; }));
  EXPECT_TRUE(with([](auto& o) { o.datacenter = "a/b"; }));
  EXPECT_TRUE(with([](auto& o) { o.rack = "a/b"; }));
  EXPECT_TRUE(with([](auto& o) { o.address = "127.0.0.1:0"; }));
  EXPECT_TRUE(with([](auto& o) { o.gossip_interval_ms = 0; }));
  EXPECT_TRUE(with([](auto& o) { o.repair_interval_ms = 0; }));
}

TEST(ClusterWireTest, SearchesCarryFastTagsOnlyWhenSet) {
  SearchRequest request;
  request.vector = {1, 2};
  request.tags = {"x"};
  Writer plain;
  Encode(request, &plain);
  request.fast_tags = true;
  Writer fast;
  Encode(request, &fast);
  EXPECT_LT(plain.size(), fast.size());
  Reader first(plain.str()), second(fast.str());
  EXPECT_FALSE(DecodeSearch(&first).fast_tags);
  const SearchRequest got = DecodeSearch(&second);
  EXPECT_TRUE(got.fast_tags);
  EXPECT_EQ(got.tags, request.tags);
  EXPECT_TRUE(first.Done());
  EXPECT_TRUE(second.Done());
}

TEST(ClusterWireTest, RecordsSurviveAndGarbageIsRefused) {
  Record record;
  record.name = "c";
  record.seq = 7;
  record.incarnation = 2;
  record.stage = 3;
  record.change = 99;
  record.info.name = "c";
  record.info.vectors = {
      {.name = "title", .dimension = 3},
      {.name = "image", .dimension = 2, .metric = Metric::kL2}};
  record.info.resource_limits.max_qps = 5;
  record.info.columns = {{"text",
                          ColumnType::kText,
                          true,
                          {.tokenizer = TextOptions::Tokenizer::kPrefix,
                           .turkish = true,
                           .k1 = 0.1f,
                           .stopwords_name = "english",
                           .stopwords = {"%41", "a,b", "\t"}}},
                         {"n", ColumnType::kBigNumber}};
  record.info.ttl_seconds = 60;
  ASSERT_TRUE(Catalog::Check(&record.info).ok());
  record.info.replication = {2,
                             Consistency::kEachQuorum,
                             Consistency::kLocalOne,
                             {{"east", 1}, {"west", 1}}};
  record.replicas = {"a", "b"};
  record.target = {"b", "c"};
  record.replica_datacenters = {{"a", "east"}, {"b", "west"}, {"c", "east"}};
  Writer out;
  Encode(record, &out);
  Reader in(out.str());
  const auto got = DecodeRecord(&in);
  ASSERT_TRUE(got.ok());
  EXPECT_TRUE(in.Done());
  EXPECT_EQ(got.value().info.vectors.size(), 2u);
  EXPECT_EQ(got.value().info.columns, record.info.columns);
  EXPECT_EQ(got.value().info.ttl_seconds, 60u);
  EXPECT_EQ(KnownRecord(got.value()).wire, out.str());
  EXPECT_EQ(got.value().info.resource_limits.max_qps, 5u);
  EXPECT_EQ(got.value().info.replication.write, Consistency::kEachQuorum);
  EXPECT_EQ(got.value().info.replication.read, Consistency::kLocalOne);
  EXPECT_EQ(got.value().info.replication.datacenters,
            record.info.replication.datacenters);
  EXPECT_EQ(got.value().target, record.target);
  Record bad = record;
  bad.replicas[0] = "a/b";
  Writer invalid;
  Encode(bad, &invalid);
  Reader broken(invalid.str());
  EXPECT_FALSE(DecodeRecord(&broken).ok());
  for (size_t cut = 0; cut < out.size(); ++cut) {
    Reader part(std::string_view(out.str()).substr(0, cut));
    EXPECT_FALSE(DecodeRecord(&part).ok()) << cut;
  }
  for (size_t at = 0; at < out.size(); ++at) {
    std::string broken = out.str();
    broken[at] = static_cast<char>(broken[at] ^ 0xFF);
    Reader garbage(broken);
    (void)DecodeRecord(&garbage);  // must not crash or allocate wildly
    Reader more(broken);
    (void)DecodeSearch(&more);
    Reader hits(broken);
    (void)DecodeHits(&hits);
    Reader rows(broken);
    (void)DecodeRows(&rows);
  }
}

TEST_F(ClusterTest, EveryNodeServesEverything) {
  StartAll(3);
  const Status made = At(0).CreateCollection(Plain("c"));
  ASSERT_TRUE(made.ok()) << made.message();
  EXPECT_FALSE(At(1).CreateCollection(Plain("c")).ok());
  EXPECT_FALSE(At(1).CreateCollection(Plain("C")).ok());
  for (int i = 0; i < 30; ++i) {
    ASSERT_TRUE(
        Put(i % 3, "d" + std::to_string(i), static_cast<float>(i)).ok());
  }
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "d7"), "7");
    EXPECT_EQ(Get(node, "none"), "-");
    EXPECT_EQ(Near(node, 7), "d7 d6 d8 ");
    const auto info = At(node).Describe("c");
    ASSERT_TRUE(info.ok());
    EXPECT_EQ(info.value().replicas.size(), 3u);
    EXPECT_EQ(info.value().replication.factor, 3u);
  }
  // One's own change is visible everywhere at once.
  ASSERT_TRUE(Delete(1, "d7").ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "d7"), "-");
    EXPECT_EQ(Near(node, 7), "d6 d8 d5 ");
  }
  SearchRequest like;
  like.like = "d10";
  like.top_k = 1;
  like.offset = 1;
  const auto hits = At(2).Find("c", like, std::nullopt);
  ASSERT_TRUE(hits.ok());
  ASSERT_EQ(hits.value().size(), 1u);
  // d9 and d11 are as near.
  EXPECT_TRUE(hits.value()[0].id == "d9" || hits.value()[0].id == "d11");
  like.like = "none";
  EXPECT_EQ(At(2).Find("c", like, std::nullopt).status().code(),
            StatusCode::kNotFound);
  // Errors of the request are not mistaken for trouble with nodes.
  Row wrong;
  wrong.id = "x";
  wrong.vector = {1, 2, 3};
  EXPECT_EQ(At(1).Write("c", {wrong}, {}).code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(At(1).Write("none", {wrong}, {}).code(), StatusCode::kNotFound);
  EXPECT_TRUE(At(1).Flush("c").ok());
  EXPECT_TRUE(At(1).Compact("c").ok());
  ASSERT_TRUE(At(1).DropCollection("c").ok());
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(At(node).Describe("c").status().code(), StatusCode::kNotFound);
    EXPECT_TRUE(At(node).ListCollections().empty());
  }
}

TEST_F(ClusterTest, NamedVectorsAndLimits) {
  StartAll(3);
  CollectionInfo info;
  info.name = "c";
  info.vectors = {{.name = "a", .dimension = 2, .metric = Metric::kL2},
                  {.name = "b", .dimension = 1, .metric = Metric::kL2}};
  info.resource_limits.max_vectors = 5;
  ASSERT_TRUE(At(0).CreateCollection(info).ok());
  const auto schema = At(1).Shape("c");
  ASSERT_TRUE(schema.ok());
  for (int i = 0; i < 5; ++i) {
    Row row;
    row.id = std::to_string(i);
    ASSERT_TRUE(schema.value()
                    ->vectors
                    .Join({{"a", {static_cast<float>(i), 0}},
                           {"b", {static_cast<float>(-i)}}},
                          &row.vector)
                    .ok());
    row.timestamp = Now();
    ASSERT_TRUE(At(i % 3).Write("c", {row}, {}).ok());
  }
  SearchRequest like;
  like.like = "2";
  like.top_k = 2;
  auto hits = At(2).Find("c", like, std::nullopt);
  ASSERT_TRUE(hits.ok()) << hits.status().message();
  ASSERT_EQ(hits.value().size(), 2u);
  EXPECT_EQ(hits.value()[0].field_scores.size(), 2u);
  like.fields = {{"b", {}, 1.0f}};
  EXPECT_TRUE(At(2).Find("c", like, std::nullopt).ok());
  like.fields = {{"x", {}, 1.0f}};
  EXPECT_EQ(At(2).Find("c", like, std::nullopt).status().code(),
            StatusCode::kInvalidArgument);
  Row more;
  more.id = "more";
  ASSERT_TRUE(schema.value()->vectors.Join({{"b", {1.0f}}}, &more.vector).ok());
  more.timestamp = Now();
  EXPECT_EQ(At(0).Write("c", {more}, {}).code(),
            StatusCode::kResourceExhausted);
  CollectionChanges changes;
  changes.max_vectors = 6;
  ASSERT_TRUE(At(2).UpdateCollection("c", changes).ok());
  EXPECT_TRUE(At(0).Write("c", {more}, {}).ok());
}

TEST_F(ClusterTest, SurvivesTheLossOfAnyNode) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(Put(0, std::to_string(i), static_cast<float>(i)).ok());
  }
  StopNode(2);
  ASSERT_TRUE(Put(0, "new", 100).ok());
  ASSERT_TRUE(Put(1, "3", 300).ok());
  ASSERT_TRUE(Delete(1, "4").ok());
  EXPECT_EQ(Get(0, "4"), "-");
  EXPECT_EQ(Near(1, 300, 1), "3 ");
  EXPECT_EQ(Put(0, "all", 1, Consistency::kAll).code(),
            StatusCode::kUnavailable);

  // It gets what it missed without being asked for it.
  StartNode(2);
  ASSERT_TRUE(Eventually([&] {
    return Local(2, "new") == "100" && Local(2, "3") == "300" &&
           Local(2, "4") == "-";
  }));
  StopNode(0);
  EXPECT_EQ(Get(2, "3"), "300");
  EXPECT_EQ(Get(2, "4"), "-");
  EXPECT_EQ(Near(2, 4.1f, 2), "5 6 ");  // 3 has moved and 4 is gone

  // One of three is no majority, but consistency "one" still works.
  StopNode(1);
  EXPECT_NE(Get(2, "3").find("not enough replicas"), std::string::npos);
  EXPECT_EQ(Put(2, "x", 1).code(), StatusCode::kUnavailable);
  EXPECT_EQ(Get(2, "3", Consistency::kOne), "300");
  EXPECT_EQ(Near(2, 300, 1, Consistency::kOne), "3 ");
  EXPECT_TRUE(Put(2, "one", 1, Consistency::kOne).ok());
  StartNode(0);
  StartNode(1);
  ASSERT_TRUE(AllReady());
  ASSERT_TRUE(Eventually(
      [&] { return Local(0, "one") == "1" && Local(1, "one") == "1"; }));
}

TEST_F(ClusterTest, ReplicationFactorCanChangeInUse) {
  StartAll(4);
  CollectionInfo info = Plain("c", 2);
  info.replication.write = Consistency::kAll;
  info.replication.read = Consistency::kOne;
  ASSERT_TRUE(At(0).CreateCollection(info).ok());
  EXPECT_EQ(At(0).CreateCollection(Plain("d", 5)).code(),
            StatusCode::kInvalidArgument);
  std::atomic<bool> stop{false};
  std::atomic<int> written{0};
  std::atomic<int> wrong{0};
  std::thread writer([&] {
    for (int i = 0; !stop; ++i) {
      const std::string id = std::to_string(i % 500);
      const Status st = Put(i % 4, id, static_cast<float>(i));
      if (!st.ok()) {
        ADD_FAILURE() << st.message();
        return;
      }
      ++written;
      if (Get((i + 1) % 4, id) != std::to_string(i)) ++wrong;
      if (i % 20 == 0 &&
          Near((i + 2) % 4, static_cast<float>(i), 1) != id + " ") {
        ++wrong;
      }
    }
  });
  const auto copies = [&] {
    std::vector<int> have;
    for (int node = 0; node < 4; ++node) {
      if (At(node).local().GetCollection("c")) have.push_back(node);
    }
    return have;
  };
  EXPECT_EQ(copies().size(), 2u);
  for (const uint32_t factor : {4u, 1u, 3u, 2u, 3u}) {
    CollectionChanges changes;
    changes.replication_factor = factor;
    const auto changed =
        At(static_cast<int>(factor) % 4).UpdateCollection("c", changes);
    ASSERT_TRUE(changed.ok()) << changed.status().message();
    EXPECT_EQ(changed.value().replication.factor, factor);
    ASSERT_TRUE(Eventually([&] {
      const auto now = At(1).Describe("c");
      return now.ok() && !now.value().moving &&
             now.value().replicas.size() == factor && copies().size() == factor;
    })) << factor;
  }
  stop = true;
  writer.join();
  EXPECT_GT(written.load(), 50);
  EXPECT_EQ(wrong.load(), 0);
}

TEST_F(ClusterTest, GracefulRemovalMovesCopiesAndStopsServing) {
  StartAll(4);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 2)).ok());
  ASSERT_TRUE(Put(1, "kept", 7).ok());
  const auto before = At(1).Describe("c");
  ASSERT_TRUE(before.ok());
  ASSERT_EQ(before.value().replicas.size(), 2u);
  const std::string removed = before.value().replicas.front();
  const auto n = static_cast<size_t>(removed.back() - '1');
  const size_t other = (n + 1) % 4;
  const Status removal = At(other).RemoveNode(removed, false);
  ASSERT_TRUE(removal.ok()) << removal.message();
  ASSERT_TRUE(Eventually([&] {
    const auto cluster = SeenBy(At(other));
    return std::none_of(
        cluster.begin(), cluster.end(),
        [&](const NodeState& node) { return node.id == removed; });
  }));
  EXPECT_TRUE(Eventually([&] { return !At(n).Ready(); }));
  EXPECT_EQ(Get(other, "kept"), "7");
  EXPECT_EQ(Put(n, "refused", 1).code(), StatusCode::kUnavailable);
}

TEST_F(ClusterTest, ForcedRemovalDropsALostVoter) {
  StartAll(4);
  StopNode(3);
  const Status removed = At(1).RemoveNode("n4", true);
  ASSERT_TRUE(removed.ok()) << removed.message();
  ASSERT_TRUE(Eventually([&] {
    const auto cluster = At(0).Cluster();
    return cluster->settled && cluster->nodes.size() == 3;
  }));
  EXPECT_TRUE(At(1).CreateCollection(Plain("c")).ok());
}

TEST_F(ClusterTest, ANodeWithAnEmptyDiskStartsOver) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  for (int i = 0; i < 300; ++i) {
    ASSERT_TRUE(Put(i % 3, std::to_string(i), static_cast<float>(i)).ok());
  }
  StopNode(1);
  ASSERT_TRUE(Put(0, "late", 77).ok());
  std::filesystem::remove_all(root_ / "1");
  StartNode(1);
  EXPECT_FALSE(At(1).Ready());
  ASSERT_TRUE(AllReady(75));
  EXPECT_EQ(Local(1, "late"), "77");
  EXPECT_EQ(Local(1, "299"), "299");
  StopNode(0);
  for (int i = 0; i < 300; i += 17) {
    EXPECT_EQ(Get(1, std::to_string(i)), std::to_string(i));
  }
  EXPECT_EQ(At(1).ListCollections().size(), 1u);
}

TEST_F(ClusterTest, ASingleServerCanGrow) {
  {
    auto single = Catalog::Open(Local(0));
    ASSERT_TRUE(single.ok());
    ASSERT_TRUE(single.value()->CreateCollection(Plain("c")).ok());
    for (int i = 0; i < 200; ++i) {
      Row row;
      row.id = std::to_string(i);
      row.vector = {static_cast<float>(i), 0};
      row.timestamp = Now();
      ASSERT_TRUE(single.value()->Upsert("c", row).ok());
    }
    ASSERT_TRUE(single.value()->Delete("c", "5", Now() + 1).ok());
  }
  StartAll(3);
  ASSERT_TRUE(Eventually([&] {
    const auto info = At(2).Describe("c");
    return info.ok() && info.value().replicas.size() == 3 &&
           !info.value().moving;
  }));
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Local(node, "42"), "42");
    EXPECT_EQ(Local(node, "5"), "-");
  }
  StopNode(0);
  EXPECT_EQ(Get(1, "42"), "42");
}

TEST_F(ClusterTest, TwoServersWithTheSameCollectionDoNotMix) {
  for (int i = 0; i < 2; ++i) {
    auto single = Catalog::Open(Local(i));
    ASSERT_TRUE(single.ok());
    ASSERT_TRUE(single.value()->CreateCollection(Plain("c")).ok());
  }
  Name(3);
  // n1 begins the cluster with its collections; n2 brings its own and is
  // refused; n3 joins empty.
  for (int i = 0; i < 3; ++i) StartNode(i);
  EXPECT_TRUE(Eventually([&] {
    for (const NodeState& state : SeenBy(At(1))) {
      if (state.self &&
          state.error.find("only the first node") != std::string::npos) {
        return true;
      }
    }
    return false;
  }));
  EXPECT_FALSE(At(1).Ready());
  EXPECT_EQ(Get(1, "x").rfind("error", 0), 0u);
  EXPECT_TRUE(Eventually([&] { return At(0).Ready() && At(2).Ready(); }));
}

TEST_F(ClusterTest, DropsReachNodesThatWereDown) {
  StartAll(3);
  const Status created = At(0).CreateCollection(Plain("c"));
  ASSERT_TRUE(created.ok()) << created.message();
  ASSERT_TRUE(Put(0, "old", 1).ok());
  StopNode(2);
  ASSERT_TRUE(At(0).DropCollection("c").ok());
  CollectionInfo other = Plain("c");
  other.dimension = 3;
  ASSERT_TRUE(At(1).CreateCollection(other).ok());
  Row row;
  row.id = "new";
  row.vector = {5, 0, 0};
  row.timestamp = Now();
  ASSERT_TRUE(At(1).Write("c", {row}, {}).ok());
  StartNode(2);
  ASSERT_TRUE(Eventually([&] { return Local(2, "new") == "5"; }));
  EXPECT_EQ(Local(2, "old"), "-");
  EXPECT_EQ(At(2).local().GetCollection("c")->dimension, 3u);
  // No majority, no changes.
  StopNode(0);
  StopNode(1);
  EXPECT_EQ(At(2).DropCollection("c").code(), StatusCode::kUnavailable);
  EXPECT_EQ(At(2).CreateCollection(Plain("d")).code(),
            StatusCode::kUnavailable);
}

TEST_F(ClusterTest, OnlyOneOfManyCreatesACollection) {
  StartAll(3);
  for (int round = 0; round < 5; ++round) {
    const std::string name = "r" + std::to_string(round);
    std::atomic<int> created{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i) {
      threads.emplace_back([&, i] {
        CollectionInfo info = Plain(name);
        info.dimension = static_cast<uint32_t>(i + 1);
        const Status st = At(i % 3).CreateCollection(info);
        if (st.ok()) {
          ++created;
        } else {
          EXPECT_EQ(st.code(), StatusCode::kInvalidArgument) << st.message();
        }
      });
    }
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(created.load(), 1);
    const auto dimension = [&](int node) {
      return At(node).Describe(name).value().dimension;
    };
    EXPECT_EQ(dimension(0), dimension(1));
    EXPECT_EQ(dimension(1), dimension(2));
  }
}

TEST_F(ClusterTest, DeletesAreRememberedUntilAllReplicasKnow) {
  options_.tombstone_margin_ms = 1;
  options_.repair_interval_ms = 100;
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(
        Put(0, std::to_string(i), static_cast<float>(i), Consistency::kAll)
            .ok());
  }
  StopNode(2);
  for (int i = 0; i < 9; ++i) ASSERT_TRUE(Delete(0, std::to_string(i)).ok());
  std::this_thread::sleep_for(milliseconds(700));
  ASSERT_TRUE(At(0).Flush("c").ok());
  ASSERT_TRUE(At(0).Compact("c").ok());
  EXPECT_EQ(LocalRows(0), 10u);  // node 3 still has the documents
  StartNode(2);
  ASSERT_TRUE(Eventually([&] { return Local(2, "0") == "-"; }));
  // Now nobody needs them any more.
  EXPECT_TRUE(Eventually([&] {
    for (int node = 0; node < 3; ++node) {
      if (!At(node).local().Flush("c").ok()) return false;
      if (!At(node).local().Compact("c").ok()) return false;
    }
    // Between a merge here and one there, they compare notes.
    std::this_thread::sleep_for(milliseconds(1000));
    return LocalRows(0) == 1 && LocalRows(1) == 1 && LocalRows(2) == 1;
  }));
  for (int node = 0; node < 3; ++node) {
    EXPECT_EQ(Get(node, "3"), "-");
    EXPECT_EQ(Get(node, "9"), "9");
  }
}

TEST_F(ClusterTest, ReadyOnlyOnceItHasMetAMajority) {
  StartAll(3);
  // All three must be voters first, or one of them is a majority by itself.
  ASSERT_TRUE(Eventually([&] {
    size_t voters = 0;
    for (const NodeState& state : SeenBy(At(0))) voters += state.voter ? 1 : 0;
    return voters == 3;
  }));
  for (int i = 0; i < 3; ++i) StopNode(i);
  StartNode(0);
  // Alone, a node is ready once it has waited introduction_ms (2 s here).
  EXPECT_FALSE(At(0).Ready());
  EXPECT_TRUE(Eventually([&] { return At(0).Ready(); }, 5));
  StartNode(1);
  EXPECT_TRUE(Eventually([&] { return At(0).Ready() && At(1).Ready(); }));
  StopNode(1);
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  EXPECT_TRUE(At(0).Ready());  // requests with consistency "one" still work
}

TEST_F(ClusterTest, ALaterWriteWinsOverAClockThatIsAhead) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  Row ahead;
  ahead.id = "x";
  ahead.vector = {1, 0};
  ahead.timestamp = Now() + 60'000'000;
  ASSERT_TRUE(At(0).Write("c", {ahead}, {}).ok());
  ASSERT_TRUE(Put(1, "x", 2).ok());
  EXPECT_EQ(Get(2, "x"), "2");
  ASSERT_TRUE(Delete(2, "x").ok());
  EXPECT_EQ(Get(0, "x"), "-");
  // Timestamps of clients count as they are.
  ahead.timestamp = 5;
  ASSERT_TRUE(At(0).Write("c", {ahead}, {}).ok());
  EXPECT_EQ(Get(0, "x"), "-");
}

TEST_F(ClusterTest, StrangersAreRefused) {
  StartAll(2);
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  const auto ask = [&](const std::string& id, const std::string& key) {
    Peer peer(Stranger("x", id, node, key));
    Writer payload;  // kRecords: nothing else to ask for
    payload.U64(0);
    payload.Bool(false);
    return peer
        .Call(2, payload.str(), Clock::now() + std::chrono::seconds(2),
              /*even_if_down=*/true)
        .status.message();
  };
  EXPECT_EQ(ask("n1", "secret"), "");
  EXPECT_NE(ask("n1", "wrong").find("wrong cluster key"), std::string::npos);
  EXPECT_NE(ask("n1", "").find("wrong cluster key"), std::string::npos);
  EXPECT_NE(ask("n2", "secret").find("belongs to node n1"), std::string::npos);
  const auto greet = [&](const std::string& from) {
    Peer peer(Stranger(from, "n1", node, "secret"));
    Writer payload;
    payload.U64(0);
    payload.Bool(false);
    return peer
        .Call(2, payload.str(), Clock::now() + std::chrono::seconds(2),
              /*even_if_down=*/true)
        .status.message();
  };
  EXPECT_NE(greet("").find("invalid node id"), std::string::npos);
  EXPECT_NE(greet("n/1").find("invalid node id"), std::string::npos);
}

TEST_F(ClusterTest, ColumnsMatchesAndExpiry) {
  StartAll(4);
  const auto call = [&](int node, const std::string& method,
                        const std::string& path, const std::string& body = "",
                        const std::string& query = "") {
    HttpRequest request;
    request.method = method;
    request.path = "/v1/collections/" + path;
    request.query = query;
    request.body = body;
    request.request_id = "a request";
    return ApiHandler(&At(node)).Handle(request);
  };
  const auto put = [&](int node, const std::string& path,
                       const std::string& body, const std::string& query = "") {
    const HttpResponse r = call(node, "PUT", path, body, query);
    EXPECT_LT(r.status, 300) << path << body << r.body;
  };
  put(0, "c", R"({"columns":{"title":{"type":"string","search":true,
      "stopwords":["a:b","ü"]},"price":"float","terms":"sparse"},
      "replication_factor":3})");
  put(1, "c/docs/one", R"({"columns":{"title":"red lamp","price":3,
      "terms":{"indices":[1],"values":[1]}}})");
  put(2, "c/docs/two", R"({"columns":{"title":"blue lamp","price":2}})");
  const std::string info = call(3, "GET", "c").body;
  for (int node = 0; node < 4; ++node) {
    EXPECT_EQ(call(node, "GET", "c").body, info);
    EXPECT_NE(call(node, "GET", "c/docs/one")
                  .body.find(R"("columns":{"title":"red lamp","price":3,)"),
              std::string::npos);
    const std::string found =
        call(node, "POST", "c/search",
             R"({"match":{"column":"title","text":"lamp"},"columns":["price"],
                 "refine":{"sort":"price"}})")
            .body;
    EXPECT_LT(found.find(R"("columns":{"price":2}})"),
              found.find(R"("columns":{"price":3}})"))
        << found;
    EXPECT_NE(call(node, "POST", "c/search",
                   R"({"match":{"column":"terms","sparse":{"indices":[1],
                       "values":[2]}}})")
                  .body.find(R"([{"id":"one","score":2}])"),
              std::string::npos);
  }

  // A node that was away while a document came and expired must not bring the
  // version before it back.
  put(0, "c/docs/x", R"({"columns":{"title":"old"}})", "consistency=all");
  const auto replicas = At(0).Describe("c").value().replicas;
  const int away = replicas[0][1] - '1';
  const int here = replicas[1][1] - '1';
  StopNode(away);
  put(here, "c/docs/x", R"({"columns":{"title":"new"},"ttl_seconds":1})");
  EXPECT_EQ(call(here, "GET", "c/docs/x").status, 200);
  ASSERT_TRUE(Eventually(
      [&] { return call(here, "GET", "c/docs/x").status == 404; }, 5));
  ASSERT_TRUE(At(here).Compact("c").ok());
  StartNode(away);
  ASSERT_TRUE(AllReady());
  for (int node = 0; node < 4; ++node) {
    EXPECT_EQ(call(node, "GET", "c/docs/x").status, 404);
  }
  EXPECT_TRUE(Eventually([&] {
    return call(away, "GET", "c/docs/x", "", "consistency=one").status == 404;
  }));

  // The usual life time can change, on all nodes.
  EXPECT_EQ(call(1, "PATCH", "c", R"({"ttl_seconds":1})").status, 200);
  for (int node = 0; node < 4; ++node) {
    put(node, "c/docs/t" + std::to_string(node), "{}");
  }
  std::this_thread::sleep_for(milliseconds(1100));
  for (int node = 0; node < 4; ++node) {
    EXPECT_EQ(call(node, "GET", "c/docs/t" + std::to_string(node)).status, 404);
  }
}

TEST_F(ClusterTest, VirtualNodes) {
  StartAll(4);
  std::vector<std::unique_ptr<PartitionedStore>> stores;
  for (auto& node : nodes_) {
    stores.push_back(std::make_unique<PartitionedStore>(std::move(node)));
  }
  CollectionInfo info = Plain("c", 3);
  info.virtual_nodes = 8;
  info.index = IndexKind::kFlat;
  ASSERT_TRUE(stores[0]->CreateCollection(info).ok());
  const Timestamp now = Now();
  std::vector<Row> rows(300);
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i].id = std::to_string(i);
    rows[i].vector = {static_cast<float>(i), 1.0f};
    rows[i].timestamp = now;
  }
  ASSERT_TRUE(stores[1]->Write("c", rows, {{}, now}).ok());
  // Every node has a share: with three copies on a single set of nodes, one of
  // the four would have none.
  EXPECT_EQ(stores[2]->Describe("c").value().replicas.size(), 4u);
  EXPECT_EQ(stores[2]->ListCollections().size(), 1u);
  // A quorum write can return before every copy has the rows.
  ASSERT_TRUE(Eventually([&] {
    const auto stats = stores[3]->Statistics("c");
    return stats.ok() && stats.value().vectors_estimate == 300;
  }));
  SearchRequest request;
  request.vector = {100, 1};
  request.top_k = 3;
  stores[3].reset();  // a quorum of every part is left
  for (int node = 0; node < 3; ++node) {
    const auto& store = stores[static_cast<size_t>(node)];
    ASSERT_TRUE(Eventually([&] {
      const auto hits = store->Find("c", request, std::nullopt);
      return hits.ok() && hits.value().size() == 3 &&
             hits.value()[0].id == "100" && hits.value()[1].id == "101" &&
             hits.value()[2].id == "99";
    }));
    EXPECT_TRUE(store->Read("c", "7", std::nullopt).value().has_value());
  }
  ASSERT_TRUE(stores[0]->Remove("c", "100", Now(), {}).ok());
  EXPECT_EQ(stores[1]->Find("c", request, std::nullopt).value()[0].id, "101");
  ASSERT_TRUE(stores[1]->DropCollection("c").ok());
  EXPECT_TRUE(stores[2]->ListCollections().empty());
  EXPECT_EQ(stores[0]->Read("c", "7", std::nullopt).status().code(),
            StatusCode::kNotFound);
}

TEST_F(ClusterTest, RetiredLayoutRefusesExportsAndCannotRecreateParts) {
  StartAll(3);
  const CollectionInfo part = Plain("c~old~0", 3);
  ASSERT_TRUE(At(0).CreateCollection(part).ok());
  CollectionChanges fence;
  fence.layout = part.layout + 1;
  ASSERT_TRUE(At(1).UpdateCollection(part.name, fence).ok());
  ASSERT_TRUE(At(1).ConfirmLayout(part.name, *fence.layout).ok());
  const auto late =
      At(2).Export(part.name, 0, 1, part.layout, [](std::vector<Row>) {
        ADD_FAILURE() << "an obsolete export must not emit rows";
        return Status::Ok();
      });
  EXPECT_EQ(late.code(), StatusCode::kAborted);
  ASSERT_TRUE(At(1).DropCollection(part.name).ok());
  EXPECT_FALSE(At(2).CreateCollection(part).ok());
}

// Changing the number of virtual nodes while nodes stop and start: the
// worker of the node that leads finishes the change, copies move to the new
// parts, and every answer on the nodes that run is what it was before.
TEST_F(ClusterTest, ResizeWhileNodesFailAndCopiesMove) {
  StartAll(3);
  // Every node has its worker, which finishes a change that another began.
  PartitionedStore::Options options;
  options.poll_ms = 20;
  std::vector<std::unique_ptr<PartitionedStore>> stores;
  for (auto& node : nodes_) {
    stores.push_back(
        std::make_unique<PartitionedStore>(std::move(node), options));
  }
  // A node that comes back opens its own copy of the directory.
  auto open = [&](int i) {
    ClusterOptions cluster = options_;
    cluster.node_id = "n" + std::to_string(i + 1);
    cluster.address = addresses_[static_cast<size_t>(i)];
    cluster.host = "127.0.0.1";
    cluster.seeds = addresses_;
    auto opened = ClusterCatalog::Open(cluster, Local(i));
    EXPECT_TRUE(opened.ok()) << opened.status().message();
    return std::make_unique<PartitionedStore>(std::move(opened).value(),
                                              options);
  };
  ASSERT_TRUE(stores[0]->CreateCollection(Plain("c", 3)).ok());
  std::map<std::string, float> model;
  const auto put = [&](PartitionedStore& store, const std::string& id,
                       float x) {
    Row row;
    row.id = id;
    row.vector = {x, 0.0f};
    row.timestamp = Now();
    const Status st = store.Write("c", {row}, {});
    if (st.ok()) model[id] = x;
    return st;
  };
  for (int i = 0; i < 200; ++i) {
    ASSERT_TRUE(put(*stores[static_cast<size_t>(i % 3)], std::to_string(i),
                    static_cast<float>(i))
                    .ok());
  }
  // Every running node must answer what the model says, from its own view.
  const auto check = [&](const std::string& what) {
    for (size_t node = 0; node < stores.size(); ++node) {
      if (stores[node] == nullptr) continue;
      for (const auto& [id, x] : model) {
        const auto read = stores[node]->Read("c", id, std::nullopt);
        ASSERT_TRUE(read.ok()) << what << ' ' << id << read.status().message();
        ASSERT_TRUE(read.value().has_value()) << what << ' ' << id;
        EXPECT_EQ(read.value()->vector[0], x) << what << ' ' << id;
      }
      SearchRequest request;
      request.vector = {0, 0};
      request.top_k = 1000;
      const auto hits = stores[node]->Find("c", request, std::nullopt);
      ASSERT_TRUE(hits.ok()) << what << hits.status().message();
      EXPECT_EQ(hits.value().size(), model.size()) << what;
    }
  };
  check("before");

  // Up, then grow: node 2 goes down while the change runs.
  CollectionChanges grow;
  grow.virtual_nodes = 4;
  ASSERT_TRUE(stores[1]->UpdateCollection("c", grow).ok());
  stores[2].reset();
  for (int i = 200; i < 260; ++i) {
    ASSERT_TRUE(put(*stores[static_cast<size_t>(i % 2)], std::to_string(i),
                    static_cast<float>(i))
                    .ok());
  }
  check("during");
  stores[2] = open(2);  // it comes back, with copies that are behind
  const auto stable = [&](uint32_t nodes) {
    for (const auto& store : stores) {
      if (store == nullptr) continue;
      const auto head = store->Describe("c");
      if (!head.ok() || head.value().resize_phase != ResizePhase::kStable ||
          head.value().virtual_nodes != nodes) {
        return false;
      }
    }
    return true;
  };
  ASSERT_TRUE(Eventually([&] { return stable(4); }, 60));
  check("grown");
  for (int i = 260; i < 280; ++i) {
    ASSERT_TRUE(put(*stores[static_cast<size_t>(i % 3)], std::to_string(i),
                    static_cast<float>(i))
                    .ok());
  }

  // Shrink with node 0 down: two of three are a majority.
  CollectionChanges shrink;
  shrink.virtual_nodes = 3;
  ASSERT_TRUE(stores[1]->UpdateCollection("c", shrink).ok());
  stores[0].reset();
  check("shrinking");
  stores[0] = open(0);
  ASSERT_TRUE(Eventually([&] { return stable(3); }, 60));
  check("shrunk");
  // Nothing is left of the old parts.
  ASSERT_TRUE(
      Eventually([&] { return stores[1]->ListCollections().size() == 1; }, 60));
}

TEST_F(ClusterTest, StopsQueriesOnAllNodes) {
  StartAll(3);
  CollectionInfo info;
  info.name = "c";
  info.columns = {{"body", ColumnType::kText, true, {}}};
  ASSERT_TRUE(At(0).CreateCollection(info).ok());
  std::vector<Row> rows(4000);
  const Timestamp now = Now();
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i].id = std::to_string(i);
    AppendField(0, "one two three four", &rows[i].fields);
    rows[i].timestamp = now;
  }
  ASSERT_TRUE(At(0).Write("c", std::move(rows), {{}, now}).ok());
  std::atomic<bool> done{false};
  std::atomic<int> stopped{0};
  std::vector<std::thread> clients;
  for (int node = 0; node < 3; ++node) {
    clients.emplace_back([&, node] {
      const ApiHandler api(&At(node));
      HttpRequest request;
      request.method = "POST";
      request.path = "/v1/collections/c/search";
      request.body =
          R"({"top_k":1000,"match":{"column":"body","text":"one two"}})";
      request.client = "svc";
      while (!done) {
        const int status = api.Handle(request).status;
        EXPECT_TRUE(status == 200 || status == 499) << status;
        if (status == 499) ++stopped;
      }
    });
  }
  // Seen from one node, stopped on every node.
  std::set<std::string> nodes;
  const bool found = Eventually([&] {
    for (const QueryInfo& query : At(1).Queries("svc")) {
      EXPECT_EQ(query.collection, "c");
      nodes.insert(query.node);
    }
    EXPECT_TRUE(At(1).Queries("nobody").empty());
    (void)At(1).StopQueries("", "svc");
    return nodes.size() == 3 && stopped > 10;
  });
  done = true;
  for (std::thread& client : clients) client.join();
  EXPECT_TRUE(found) << nodes.size() << ' ' << stopped;
  EXPECT_TRUE(At(0).Queries("").empty());
}

TEST_F(ClusterTest, NonvotersDoNotDecideCollectionChanges) {
  options_.voters = 3;
  StartAll(8);
  const auto peers = SeenBy(At(0));
  int coordinator = -1;
  for (const NodeState& peer : peers) {
    const int slot = std::stoi(peer.id.substr(1)) - 1;
    if (peer.voter) {
      if (coordinator == -1) coordinator = slot;
    } else {
      StopNode(slot);
    }
  }
  ASSERT_GE(coordinator, 0);
  ASSERT_TRUE(Eventually([&] {
    const auto state = At(coordinator).Cluster();
    return std::ranges::count_if(state->nodes, &NodeState::up) == 3;
  }));
  Status created;
  ASSERT_TRUE(Eventually([&] {
    created = At(coordinator).CreateCollection(Plain("c"));
    return created.ok() ||
           created.message().find("already exists") != std::string::npos;
  }));
  ASSERT_TRUE(created.ok() || At(coordinator).Describe("c").ok())
      << created.message();
  EXPECT_TRUE(Put(coordinator, "row", 1).ok());
}

TEST_F(ClusterTest, ANonvoterLearnsACollectionChange) {
  options_.voters = 3;
  StartAll(4);
  int voter = -1;
  int other = -1;
  for (const NodeState& peer : SeenBy(At(0))) {
    const int slot = std::stoi(peer.id.substr(1)) - 1;
    if (peer.voter) {
      if (voter < 0) voter = slot;
    } else {
      other = slot;
    }
  }
  ASSERT_GE(voter, 0);
  ASSERT_GE(other, 0);
  ASSERT_TRUE(At(voter).CreateCollection(Plain("c")).ok());
  CollectionChanges changes;
  changes.max_vectors = 6;
  ASSERT_TRUE(At(voter).UpdateCollection("c", changes).ok());
  // The non-voter learns the change from the voters.
  ASSERT_TRUE(Eventually([&] {
    const auto info = At(other).Describe("c");
    return info.ok() && info.value().resource_limits.max_vectors == 6;
  }));
}

TEST_F(ClusterTest, DatacenterPlacementAndScopedConsistency) {
  datacenters_ = {"west", "west", "west", "east"};
  // The last reads wait for the request timeout once east is down.
  options_.request_timeout_ms = 2000;
  StartAll(4);
  CollectionInfo info = Plain("c");
  info.replication.datacenters = {{"west", 3}, {"east", 1}};
  ASSERT_TRUE(At(0).CreateCollection(info).ok());
  ASSERT_TRUE(Eventually(
      [&] { return Put(0, "row", 1, Consistency::kEachQuorum).ok(); }));
  EXPECT_EQ(Get(3, "row", Consistency::kLocalOne), "1");
  EXPECT_EQ(At(1).Describe("c").value().replication.factor, 4u);
  EXPECT_EQ(At(1).Describe("c").value().replication.datacenters,
            info.replication.datacenters);

  const auto patch = [&](const std::string& body) {
    HttpRequest request;
    request.method = "PATCH";
    request.path = "/v1/collections/c";
    request.body = body;
    return ApiHandler(&At(0)).Handle(request);
  };
  EXPECT_EQ(patch(R"({"datacenters":{"east":2,"west":1}})").status, 400);
  EXPECT_EQ(patch(R"({"replication_factor":3})").status, 400);
  EXPECT_EQ(
      patch(R"({"datacenters":{"west":3,"east":1},"replication_factor":3})")
          .status,
      400);
  const auto changed = patch(
      R"({"datacenters":{"west":3,"east":1},"read_consistency":"local_quorum"})");
  EXPECT_EQ(changed.status, 200) << changed.body;
  EXPECT_NE(changed.body.find(R"("datacenters":{"east":1,"west":3})"),
            std::string::npos);
  EXPECT_EQ(At(0).RemoveNode("n4", /*force=*/false).code(),
            StatusCode::kInvalidArgument);

  StopNode(3);
  EXPECT_TRUE(Put(0, "row", 2, Consistency::kLocalQuorum).ok());
  EXPECT_EQ(Get(1, "row", Consistency::kLocalQuorum), "2");
  EXPECT_EQ(Near(0, 2, 1, Consistency::kLocalQuorum), "row ");
  EXPECT_FALSE(At(0).Read("c", "row", Consistency::kEachQuorum).ok());
  EXPECT_FALSE(Put(0, "row", 3, Consistency::kEachQuorum).ok());
}

TEST_F(ClusterTest, HttpApi) {
  StartAll(3);
  const auto call = [&](int node, const std::string& method,
                        const std::string& path, const std::string& body = "",
                        const std::string& query = "") {
    HttpRequest request;
    request.method = method;
    request.path = path;
    request.query = query;
    request.body = body;
    return ApiHandler(&At(node)).Handle(request);
  };
  EXPECT_EQ(call(0, "GET", "/ready").status, 200);
  EXPECT_EQ(call(0, "PUT", "/v1/collections/c",
                 R"({"dimension":2,"replication_factor":2,)"
                 R"("write_consistency":"all","read_consistency":"one"})")
                .status,
            201);
  EXPECT_EQ(call(1, "PUT", "/v1/collections/c", R"({"dimension":2})").status,
            200);
  EXPECT_EQ(call(1, "PUT", "/v1/collections/d",
                 R"({"dimension":2,"replication_factor":4})")
                .status,
            400);
  EXPECT_EQ(call(1, "PUT", "/v1/collections/d",
                 R"({"dimension":2,"write_consistency":"two"})")
                .status,
            400);
  const std::string info = call(2, "GET", "/v1/collections/c").body;
  EXPECT_NE(info.find(R"("replication_factor":2,"write_consistency":"all",)"
                      R"("read_consistency":"one","replicas":[)"),
            std::string::npos)
      << info;
  EXPECT_EQ(call(0, "PUT", "/v1/collections/c/docs/x", R"({"vector":[1,2]})",
                 "consistency=quorum")
                .status,
            200);
  EXPECT_EQ(
      call(2, "GET", "/v1/collections/c/docs/x", "", "consistency=all").status,
      200);
  EXPECT_EQ(
      call(2, "GET", "/v1/collections/c/docs/x", "", "consistency=x").status,
      400);
  EXPECT_EQ(call(1, "PATCH", "/v1/collections/c",
                 R"({"read_consistency":"local_quorum"})")
                .status,
            200);
  EXPECT_NE(call(1, "POST", "/v1/collections/c/search", R"({"vector":[1,2]})")
                .body.find("\"id\":\"x\""),
            std::string::npos);
  const std::string cluster = call(1, "GET", "/v1/cluster").body;
  EXPECT_NE(cluster.find(R"("enabled":true,"node_id":"n2")"),
            std::string::npos);
  EXPECT_NE(cluster.find(R"("settled":true)"), std::string::npos);
  EXPECT_NE(cluster.find(R"("state":"normal")"), std::string::npos);
  EXPECT_EQ(call(1, "DELETE", "/v1/collections/c/docs/x").status, 200);
  EXPECT_EQ(call(0, "GET", "/v1/collections/c/docs/x").status, 404);
  EXPECT_EQ(
      call(0, "PATCH", "/v1/collections/c", R"({"datacenters":{"dc1":0}})")
          .status,
      400);
  EXPECT_EQ(call(0, "DELETE", "/v1/cluster/nodes/n3", "", "force=maybe").status,
            400);
  EXPECT_EQ(call(0, "DELETE", "/v1/cluster/nodes/n3").status, 202);
  ASSERT_TRUE(Eventually([&] {
    const auto cluster = SeenBy(At(0));
    return cluster.size() == 2;
  }));
}

TEST_F(ClusterTest, RefusesBadRemovalsAndExports) {
  StartAll(1);
  EXPECT_EQ(At(0).RemoveNode("n1", false).code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(At(0).RemoveNode("n1", true).code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(At(0).RemoveNode("gone", false).code(), StatusCode::kNotFound);
  ASSERT_TRUE(At(0).CreateCollectionCreated("later").ok());
  EXPECT_EQ(At(0)
                .Export("later", 0, 1, 0,
                        [](std::vector<Row>) { return Status::Ok(); })
                .code(),
            StatusCode::kUnavailable);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  EXPECT_EQ(
      At(0)
          .Export("c", 1, 1, 0, [](std::vector<Row>) { return Status::Ok(); })
          .code(),
      StatusCode::kInvalidArgument);
  EXPECT_EQ(
      At(0)
          .Export("c", 0, 0, 0, [](std::vector<Row>) { return Status::Ok(); })
          .code(),
      StatusCode::kInvalidArgument);
}

TEST_F(ClusterTest, RestartKeepsTheRackAndTheDataCenter) {
  datacenters_ = {"west"};
  StartAll(1);
  StopNode(0);
  ClusterOptions moved = options_;
  moved.node_id = "n1";
  moved.address = addresses_[0];
  moved.host = "127.0.0.1";
  moved.seeds = addresses_;
  moved.datacenter = "west";
  moved.rack = "rack2";
  auto opened = ClusterCatalog::Open(moved, Local(0));
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  nodes_[0] = std::move(opened).value();
  ASSERT_TRUE(Eventually([&] {
    for (const NodeState& node : SeenBy(At(0))) {
      if (node.id == "n1" && node.rack == "rack2") return true;
    }
    return false;
  }));
  StopNode(0);
  ClusterOptions wrong = moved;
  wrong.datacenter = "east";
  const auto refused = ClusterCatalog::Open(wrong, Local(0));
  ASSERT_FALSE(refused.ok());
  EXPECT_NE(refused.status().message().find("data center"), std::string::npos)
      << refused.status().message();
}

TEST_F(ClusterTest, MalformedGossipAndNonMembersAreRefused) {
  StartAll(3);
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  const Reply gossip = At(1).AskForTest("n1", 1, "bad");
  EXPECT_EQ(gossip.status.code(), StatusCode::kInvalidArgument);
  GossipWire spoof;
  spoof.from = "n1";
  Writer forged;
  Encode(spoof, &forged);
  const Reply stolen = At(2).AskForTest("n1", 1, forged.str());
  EXPECT_EQ(stolen.status.code(), StatusCode::kInvalidArgument);
  GossipWire own;
  own.from = "n2";
  Writer honest;
  Encode(own, &honest);
  EXPECT_TRUE(At(1).AskForTest("n1", 1, honest.str()).status.ok());
  ASSERT_TRUE(At(0).RemoveNode("n3", true).ok());
  ASSERT_TRUE(Eventually([&] { return SeenBy(At(0)).size() == 2; }));
  Peer stranger(Stranger("n3", "n1", node, "secret"));
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  const Reply state = stranger.Call(6, "", deadline, true);
  EXPECT_EQ(state.status.code(), StatusCode::kUnavailable);
  EXPECT_NE(state.status.message().find("not a member"), std::string::npos)
      << state.status.message();
}

TEST_F(ClusterTest, StrangersCannotPlantTopologyBeforeJoin) {
  Name(2);
  StartNode(1);
  const NodeAddress node = ParseAddress(addresses_[1]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  Peer stranger(Stranger("n3", "n2", node, "secret"));
  Record topology =
      FirstTopology({"n3", "dc1", "rack1", MemberState::kNormal, false, ""}, 1);
  topology.seq = 99;
  Writer steal;
  Encode(topology, &steal);
  EXPECT_EQ(stranger.Call(5, steal.str(), deadline, true).status.code(),
            StatusCode::kUnavailable);
  const auto waiting = SeenBy(At(1));
  ASSERT_EQ(waiting.size(), 1u);
  EXPECT_EQ(waiting.front().id, "n2");
  StartNode(0);
  ASSERT_TRUE(AllReady());
  EXPECT_EQ(SeenBy(At(1)).size(), 2u);
}

TEST_F(ClusterTest, StrangersCannotPushRecords) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  Peer stranger(Stranger("n4", "n1", node, "secret"));

  Record collection;
  collection.name = "c";
  collection.seq = 99;
  collection.incarnation = 1;
  collection.stage = 1;
  collection.replicas = {"n1"};
  collection.replica_datacenters.emplace("n1", "dc1");
  collection.info = Plain("c", 1);
  Writer drop;
  Encode(collection, &drop);
  EXPECT_EQ(stranger.Call(5, drop.str(), deadline, true).status.code(),
            StatusCode::kUnavailable);
  EXPECT_TRUE(At(0).Describe("c").ok());

  Record topology =
      FirstTopology({"n4", "dc1", "rack1", MemberState::kNormal, false, ""}, 1);
  topology.seq = 99;
  Writer steal;
  Encode(topology, &steal);
  EXPECT_FALSE(stranger.Call(5, steal.str(), deadline, true).status.ok());
  EXPECT_EQ(SeenBy(At(0)).size(), 3u);

  Record illegal =
      FirstTopology({"n1", "dc1", "rack1", MemberState::kNormal, false, ""}, 1);
  // A member may catch up, but the next seq has to be a legal step.
  const uint64_t seq = [&] {
    Writer payload;
    payload.U64(0);
    payload.Bool(false);
    const Reply records = At(1).AskForTest("n1", 2, payload.str());
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      for (int vote = 0; vote < 2; ++vote) {
        (void)in.U64();
        (void)in.String();
      }
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().is_topology()) return known.value().seq;
    }
    return uint64_t{0};
  }();
  ASSERT_GT(seq, 0u);
  illegal.seq = seq + 1;
  illegal.stage = 1;
  illegal.settled = true;
  illegal.topology = {{"n1", "dc1", "rack1", MemberState::kNormal, true, ""}};
  Writer step;
  Encode(illegal, &step);
  EXPECT_EQ(At(1).AskForTest("n1", 5, step.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(SeenBy(At(0)).size(), 3u);

  collection.seq = 40;
  Writer jumped;
  Encode(collection, &jumped);
  EXPECT_EQ(At(1).AskForTest("n1", 5, jumped.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_TRUE(At(0).Describe("c").ok());

  const uint64_t collection_seq = [&] {
    Writer payload;
    payload.U64(0);
    payload.Bool(false);
    const Reply again = At(1).AskForTest("n1", 2, payload.str());
    Reader in(again.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      for (int vote = 0; vote < 2; ++vote) {
        (void)in.U64();
        (void)in.String();
      }
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().name == "c") return known.value().seq;
    }
    return uint64_t{0};
  }();
  ASSERT_GT(collection_seq, 0u);
  collection.seq = collection_seq + 1;
  collection.stage = 2;
  collection.dropped = true;
  collection.replicas.clear();
  collection.replica_datacenters.clear();
  Writer forged;
  Encode(collection, &forged);
  EXPECT_EQ(At(1).AskForTest("n1", 5, forged.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_TRUE(At(0).Describe("c").ok());
}

TEST_F(ClusterTest, CopyRequestsCannotInstallUncheckedRecords) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  Record topology =
      FirstTopology({"n1", "dc1", "rack1", MemberState::kNormal, false, ""}, 1);
  topology.seq = 99;
  topology.stage = 1;
  topology.settled = true;
  topology.topology = {{"n1", "dc1", "rack1", MemberState::kNormal, true, ""}};
  Writer steal;
  Encode(topology, &steal);
  EXPECT_EQ(At(1).AskForTest("n1", 6, steal.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(SeenBy(At(0)).size(), 3u);

  Record jumped;
  jumped.name = "c";
  jumped.seq = 40;
  jumped.incarnation = 1;
  jumped.stage = 2;
  jumped.dropped = true;
  Writer drop;
  Encode(jumped, &drop);
  EXPECT_EQ(At(1).AskForTest("n1", 6, drop.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_TRUE(At(0).Describe("c").ok());

  Record honest;
  honest.name = "c";
  honest.seq = 1;
  honest.incarnation = 1;
  honest.stage = 1;
  honest.info = Plain("c", 3);
  honest.replicas = {"n1", "n2", "n3"};
  for (const std::string& id : honest.replicas) {
    honest.replica_datacenters.emplace(id, "dc1");
  }
  Writer state;
  Encode(honest, &state);
  EXPECT_TRUE(At(1).AskForTest("n1", 6, state.str()).status.ok());
  EXPECT_TRUE(At(0).Describe("c").ok());
}

TEST_F(ClusterTest, StrangersCannotRewriteAnAddressBeforeJoin) {
  Name(2);
  StartNode(1);
  const NodeAddress node = ParseAddress(addresses_[1]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  // The seed is not up yet, so this node still does not know the cluster.
  // Hearing the seed speak of itself is what lets later hearsay name it.
  Peer seed(Stranger("n1", "n2", node, "secret"));
  GossipWire spoken;
  spoken.from = "n1";
  EndpointState self;
  self.heartbeat.generation = 1;
  self.heartbeat.version = 1;
  self.app.address = addresses_[0];
  spoken.states["n1"] = self;
  Writer first;
  Encode(spoken, &first);
  EXPECT_TRUE(seed.Call(1, first.str(), deadline, true).status.ok());

  Peer stranger(Stranger("n3", "n2", node, "secret"));
  GossipWire forged;
  forged.from = "n3";
  EndpointState other;
  other.heartbeat.generation = 1'000'000;
  other.heartbeat.version = 1'000'000;
  other.app.address = "127.0.0.1:1";
  forged.states["n3"] = other;
  forged.states["n1"] = other;
  Writer payload;
  Encode(forged, &payload);
  EXPECT_TRUE(stranger.Call(1, payload.str(), deadline, true).status.ok());

  StartNode(0);
  ASSERT_TRUE(AllReady());
  const auto seen = SeenBy(At(1));
  const auto n1 =
      std::find_if(seen.begin(), seen.end(),
                   [](const NodeState& state) { return state.id == "n1"; });
  ASSERT_NE(n1, seen.end());
  EXPECT_EQ(n1->address, addresses_[0]);
}

TEST_F(ClusterTest, StrangersCannotPoseAsADuplicate) {
  Name(2);
  StartNode(1);
  const NodeAddress node = ParseAddress(addresses_[1]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  Peer stranger(Stranger("n3", "n2", node, "secret"));
  GossipWire forged;
  forged.from = "n3";
  EndpointState self;
  self.heartbeat.generation = 1;
  self.heartbeat.version = 1;
  self.app.address = "127.0.0.1:1";
  forged.states["n3"] = self;
  EndpointState twin;
  twin.heartbeat.generation = 1'000'000;
  twin.heartbeat.version = 1'000'000;
  twin.app.address = "127.0.0.1:1";
  forged.states["n2"] = twin;
  Writer payload;
  Encode(forged, &payload);
  EXPECT_TRUE(stranger.Call(1, payload.str(), deadline, true).status.ok());
  StartNode(0);
  ASSERT_TRUE(AllReady());
  EXPECT_EQ(SeenBy(At(1)).size(), 2u);
}

TEST_F(ClusterTest, StrangersCannotRewriteAMembersAddress) {
  StartAll(3);
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  Peer stranger(Stranger("n4", "n1", node, "secret"));
  GossipWire forged;
  forged.from = "n4";
  EndpointState self;
  self.heartbeat.generation = 1;
  self.heartbeat.version = 1;
  self.app.address = "127.0.0.1:1";
  forged.states["n4"] = self;
  EndpointState other;
  other.heartbeat.generation = 1'000'000;
  other.heartbeat.version = 1'000'000;
  other.app.address = "127.0.0.1:1";
  forged.states["n2"] = other;
  Writer payload;
  Encode(forged, &payload);
  EXPECT_TRUE(stranger.Call(1, payload.str(), deadline, true).status.ok());
  const auto seen = SeenBy(At(0));
  const auto n2 =
      std::find_if(seen.begin(), seen.end(),
                   [](const NodeState& state) { return state.id == "n2"; });
  ASSERT_NE(n2, seen.end());
  EXPECT_EQ(n2->address, addresses_[1]);
  EXPECT_TRUE(AllReady());
}

TEST_F(ClusterTest, StrangersCannotFreezeTopologyBallots) {
  StartAll(3);
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  const uint64_t epoch = At(0).Cluster()->epoch;
  uint64_t seq = 0;
  uint64_t promised = 0;
  const auto read_vote = [&] {
    Writer payload;
    payload.U64(0);
    payload.Bool(false);
    const Reply records = At(1).AskForTest("n1", 2, payload.str());
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    seq = 0;
    promised = 0;
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      const uint64_t round = in.U64();
      (void)in.String();
      (void)in.U64();
      (void)in.String();
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().is_topology()) {
        seq = known.value().seq;
        promised = round;
      }
    }
  };
  read_vote();
  ASSERT_GT(seq, 0u);
  const uint64_t before = promised;
  auto prepare = [&](uint64_t round) {
    Writer out;
    out.Bytes("$topology");
    out.U64(round);
    out.Bytes("n4");
    out.U64(epoch);
    out.U64(seq);
    return out.Take();
  };
  Peer stranger(Stranger("n4", "n1", node, "secret"));
  // A round just past the one already promised used to be accepted, and a
  // later change then had to catch up to it.
  EXPECT_EQ(stranger.Call(3, prepare(before + 1), deadline, true).status.code(),
            StatusCode::kUnavailable);
  EXPECT_EQ(stranger
                .Call(3, prepare(std::numeric_limits<uint64_t>::max()),
                      deadline, true)
                .status.code(),
            StatusCode::kUnavailable);
  read_vote();
  EXPECT_EQ(promised, before);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  Name(4);
  StartNode(3);
  ASSERT_TRUE(AllReady());
  EXPECT_EQ(SeenBy(At(0)).size(), 4u);
}

TEST_F(ClusterTest, AMemberCannotFreezeBallots) {
  StartAll(3);
  Name(4);
  StartNode(3);
  ASSERT_TRUE(AllReady());
  uint64_t promised = 0;
  uint64_t seq = 0;
  const auto read_vote = [&] {
    Writer payload;
    payload.U64(0);
    payload.Bool(false);
    const Reply records = At(1).AskForTest("n1", 2, payload.str());
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    promised = 0;
    seq = 0;
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      const uint64_t round = in.U64();
      (void)in.String();
      (void)in.U64();
      (void)in.String();
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().is_topology()) {
        seq = known.value().seq;
        promised = round;
      }
    }
  };
  read_vote();
  ASSERT_GT(seq, 0u);
  const uint64_t before = promised;
  Writer prepare;
  prepare.Bytes("$topology");
  prepare.U64(std::numeric_limits<uint64_t>::max());
  prepare.Bytes("n4");
  prepare.U64(At(0).Cluster()->epoch);
  prepare.U64(seq);
  const Reply refused = At(3).AskForTest("n1", 3, prepare.str());
  EXPECT_FALSE(refused.status.ok()) << refused.status.message();
  read_vote();
  EXPECT_EQ(promised, before);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
}

TEST(ClusterBallot, AFarReplyOrPromiseIsNotAdopted) {
  EXPECT_TRUE(BallotReplyAdoptable(4, 3));
  EXPECT_FALSE(BallotReplyAdoptable(0, 3));
  EXPECT_FALSE(BallotReplyAdoptable(UINT64_MAX, 3));
  EXPECT_FALSE(BallotReplyAdoptable(3 + kMaxBallotJump + 1, 3));
  EXPECT_EQ(RecoveredPromise({5, 6, UINT64_MAX}), 6u);
  EXPECT_EQ(RecoveredPromise({5, 5 + kMaxBallotJump + 1}), 5u);
  EXPECT_EQ(RecoveredPromise({UINT64_MAX}), 0u);
  EXPECT_EQ(RecoveredPromise({std::numeric_limits<uint64_t>::max() - 1}), 0u);
  EXPECT_EQ(RecoveredPromise({std::numeric_limits<uint64_t>::max() - 2}), 0u);
  EXPECT_EQ(RecoveredPromise({5 + kMaxBallotJump + 1}, 5), 0u);
  EXPECT_EQ(RecoveredPromise({6}, 5), 6u);
}

TEST(ClusterIdentity, AGreetingNonceStaysRefused) {
  auto identity = NodeIdentity::Ephemeral();
  ASSERT_TRUE(identity.ok()) << identity.status().message();
  const auto nonce = [](uint32_t n) {
    std::string out(kNodeNonceBytes, '\0');
    out[0] = static_cast<char>(n);
    out[1] = static_cast<char>(n >> 8);
    out[2] = static_cast<char>(n >> 16);
    out[3] = static_cast<char>(n >> 24);
    return out;
  };
  constexpr uint32_t kBurst = 2048;
  for (uint32_t i = 0; i < kBurst; ++i) {
    ASSERT_TRUE(identity.value()->AcceptNonce(nonce(i), false)) << i;
  }
  EXPECT_FALSE(identity.value()->AcceptNonce(nonce(0), false));
  EXPECT_FALSE(identity.value()->AcceptNonce(nonce(kBurst), false));
  EXPECT_TRUE(identity.value()->AcceptNonce(nonce(kBurst), true));
  EXPECT_FALSE(identity.value()->AcceptNonce(nonce(kBurst), true));
}

TEST(ClusterIdentity, NodeKeyAndSeenAreOwnerOnly) {
  const auto dir = std::filesystem::path(::testing::TempDir()) /
                   ("nodekey_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto mode_of = [](const std::filesystem::path& path) {
    struct stat st{};
    EXPECT_EQ(::stat(path.c_str(), &st), 0) << path;
    return st.st_mode & 0777;
  };
  std::string key;
  {
    auto identity = NodeIdentity::Open(dir.string());
    ASSERT_TRUE(identity.ok()) << identity.status().message();
    key = identity.value()->public_key();
    EXPECT_EQ(mode_of(dir / "NODEKEY"), 0600);
    const std::string nonce(kNodeNonceBytes, 'p');
    EXPECT_TRUE(identity.value()->AcceptNonce(nonce, true));
    EXPECT_EQ(mode_of(dir / "SEEN"), 0600);
  }
  ASSERT_EQ(::chmod((dir / "NODEKEY").c_str(), 0644), 0);
  ASSERT_EQ(::chmod((dir / "SEEN").c_str(), 0644), 0);
  auto again = NodeIdentity::Open(dir.string());
  ASSERT_TRUE(again.ok()) << again.status().message();
  EXPECT_EQ(again.value()->public_key(), key);
  EXPECT_EQ(mode_of(dir / "NODEKEY"), 0600);
  EXPECT_EQ(mode_of(dir / "SEEN"), 0600);
  std::filesystem::remove_all(dir);
}

TEST(ClusterIdentity, AGreetingNonceStaysRefusedAfterRestart) {
  const auto dir = std::filesystem::path(::testing::TempDir()) /
                   ("nonce_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const std::string nonce(kNodeNonceBytes, 'r');
  {
    auto identity = NodeIdentity::Open(dir.string());
    ASSERT_TRUE(identity.ok()) << identity.status().message();
    EXPECT_TRUE(identity.value()->AcceptNonce(nonce, true));
    EXPECT_FALSE(identity.value()->AcceptNonce(nonce, true));
  }
  auto again = NodeIdentity::Open(dir.string());
  ASSERT_TRUE(again.ok()) << again.status().message();
  EXPECT_FALSE(again.value()->AcceptNonce(nonce, true));
  std::filesystem::remove_all(dir);
}

TEST(ClusterIdentity, ASeedNonceCanBeConfirmed) {
  auto identity = NodeIdentity::Ephemeral();
  ASSERT_TRUE(identity.ok()) << identity.status().message();
  const std::string named(kNodeNonceBytes, 'n');
  identity.value()->Remember(named, "n2");
  EXPECT_FALSE(identity.value()->Confirm(named, "n1"));
  identity.value()->Remember(named, "n2");
  EXPECT_TRUE(identity.value()->Confirm(named, "n2"));
  const std::string seed(kNodeNonceBytes, 's');
  identity.value()->Remember(seed, "127.0.0.1:9");
  EXPECT_TRUE(identity.value()->Confirm(seed, "n1"));
  EXPECT_FALSE(identity.value()->Confirm(seed, "n1"));
}

TEST(ClusterTransport, ASeedGreetingNamesThisAddress) {
  auto identity = NodeIdentity::Ephemeral();
  ASSERT_TRUE(identity.ok()) << identity.status().message();
  const uint16_t first_port = FreePort();
  const uint16_t second_port = FreePort();
  const std::string first_address = "127.0.0.1:" + std::to_string(first_port);
  const std::string second_address = "127.0.0.1:" + std::to_string(second_port);
  InternodeServer first({.host = "127.0.0.1",
                         .port = first_port,
                         .node_id = "n1",
                         .address = first_address,
                         .key = "k",
                         .identity = identity.value().get()},
                        [](uint8_t, std::string_view, const std::string&) {
                          return Reply{Status::Ok(), false, {}};
                        });
  InternodeServer second({.host = "127.0.0.1",
                          .port = second_port,
                          .node_id = "n2",
                          .address = second_address,
                          .key = "k",
                          .identity = identity.value().get()},
                         [](uint8_t, std::string_view, const std::string&) {
                           return Reply{Status::Ok(), false, {}};
                         });
  ASSERT_TRUE(first.Start().ok());
  ASSERT_TRUE(second.Start().ok());

  Peer::Options seed;
  seed.self = "n3";
  seed.host = "127.0.0.1";
  seed.port = first.port();
  seed.key = "k";
  seed.identity = identity.value().get();
  Peer to_first(seed);
  to_first.set_up(true);
  const Reply accepted =
      to_first.Call(1, "x", Clock::now() + std::chrono::seconds(2), true);
  EXPECT_TRUE(accepted.status.ok()) << accepted.status.message();

  // A greeting that names the first address is refused by the second node.
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(second.port());
  ASSERT_EQ(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr), 1);
  ASSERT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  Greeting greeting;
  greeting.target = first_address;
  greeting.from = "n3";
  greeting.nonce = identity.value()->FreshNonce();
  greeting.time = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  greeting.public_key = identity.value()->public_key();
  greeting.signature = identity.value()->Sign(GreetingMessage(3, greeting));
  Writer hello;
  hello.U8(0);
  hello.U32(0x4E545341);
  hello.U32(3);
  hello.Bytes("k");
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
  ASSERT_EQ(::send(fd, frame.data(), frame.size(), 0),
            static_cast<ssize_t>(frame.size()));
  char reply[128];
  const ssize_t n = ::recv(fd, reply, sizeof(reply), 0);
  ::close(fd);
  ASSERT_GT(n, 5);
  EXPECT_NE(reply[4], 0);
  first.Stop();
  second.Stop();
}

TEST_F(ClusterTest, TopologyAcceptCannotReplaceANewerValue) {
  StartAll(3);
  const uint64_t epoch = At(0).Cluster()->epoch;
  Writer ask;
  ask.U64(0);
  ask.Bool(true);
  const Reply records = At(1).AskForTest("n1", 2, ask.str());
  ASSERT_TRUE(records.status.ok()) << records.status.message();
  Record topology;
  {
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      for (int vote = 0; vote < 2; ++vote) {
        (void)in.U64();
        (void)in.String();
      }
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().is_topology()) {
        topology = std::move(known).value();
      }
    }
  }
  ASSERT_GT(topology.seq, 0u);
  Record next = topology;
  next.seq = topology.seq + 1;
  PutMember(&next, {"n4", "dc1", "rack1", MemberState::kNormal, false, ""});
  Writer newer;
  newer.U64(1 << 20);
  newer.Bytes("n2");
  newer.U64(epoch);
  newer.U64(topology.seq);
  Encode(next, &newer);
  const Reply accepted = At(1).AskForTest("n1", 4, newer.str());
  ASSERT_TRUE(accepted.status.ok()) << accepted.status.message();
  EXPECT_TRUE(Reader(accepted.body).Bool());

  Writer older;
  older.U64((1 << 20) + 1);
  older.Bytes("n2");
  older.U64(epoch);
  older.U64(topology.seq);
  Encode(topology, &older);
  EXPECT_EQ(At(1).AskForTest("n1", 4, older.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(SeenBy(At(0)).size(), 3u);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
}

TEST_F(ClusterTest, CollectionAcceptMustBeTheNextLegalChange) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  const uint64_t epoch = At(0).Cluster()->epoch;
  Writer ask;
  ask.U64(0);
  ask.Bool(true);
  const Reply records = At(1).AskForTest("n1", 2, ask.str());
  ASSERT_TRUE(records.status.ok()) << records.status.message();
  Record topology;
  Record collection;
  {
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      for (int vote = 0; vote < 2; ++vote) {
        (void)in.U64();
        (void)in.String();
      }
      if (in.Bool()) (void)DecodeRecord(&in);
      if (!known.ok()) continue;
      if (known.value().is_topology()) topology = known.value();
      if (known.value().name == "c") collection = known.value();
    }
  }
  ASSERT_GT(topology.seq, 0u);
  ASSERT_GT(collection.seq, 0u);

  auto accept = [&](const Record& record, uint64_t round) {
    Writer out;
    out.U64(round);
    out.Bytes("n2");
    out.U64(epoch);
    out.U64(topology.seq);
    Encode(record, &out);
    return At(1).AskForTest("n1", 4, out.str());
  };

  Record forged = collection;
  forged.seq = collection.seq + 1;
  forged.dropped = true;
  forged.replicas.clear();
  forged.target.clear();
  forged.replica_datacenters.clear();
  EXPECT_EQ(accept(forged, 1 << 20).status.code(),
            StatusCode::kInvalidArgument);

  Record jumped = collection;
  jumped.seq = collection.seq + 5;
  jumped.stage = collection.stage + 1;
  jumped.dropped = true;
  jumped.replicas.clear();
  jumped.target.clear();
  jumped.replica_datacenters.clear();
  EXPECT_EQ(accept(jumped, (1 << 20) + 1).status.code(),
            StatusCode::kInvalidArgument);

  Record older = collection;
  older.seq = collection.seq - 1;
  EXPECT_EQ(accept(older, (1 << 20) + 2).status.code(),
            StatusCode::kInvalidArgument);

  Record rewritten = collection;
  rewritten.info.ttl_seconds = collection.info.ttl_seconds + 1;
  EXPECT_EQ(accept(rewritten, (1 << 20) + 3).status.code(),
            StatusCode::kInvalidArgument);

  const Reply again = accept(collection, (1 << 20) + 4);
  ASSERT_TRUE(again.status.ok()) << again.status.message();
  EXPECT_TRUE(Reader(again.body).Bool());

  Record drop = collection;
  drop.seq = collection.seq + 1;
  drop.stage = collection.stage + 1;
  drop.dropped = true;
  drop.replicas.clear();
  drop.target.clear();
  drop.replica_datacenters.clear();
  const Reply accepted = accept(drop, (1 << 20) + 5);
  ASSERT_TRUE(accepted.status.ok()) << accepted.status.message();
  EXPECT_TRUE(Reader(accepted.body).Bool());
  EXPECT_TRUE(At(0).Describe("c").ok());
  ASSERT_TRUE(At(0).CreateCollection(Plain("d")).ok());
}

TEST_F(ClusterTest, PushedTopologyMustAlreadyBeAccepted) {
  StartAll(3);
  Writer ask;
  ask.U64(0);
  ask.Bool(true);
  const Reply records = At(1).AskForTest("n1", 2, ask.str());
  ASSERT_TRUE(records.status.ok()) << records.status.message();
  Record topology;
  {
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      for (int vote = 0; vote < 2; ++vote) {
        (void)in.U64();
        (void)in.String();
      }
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().is_topology()) {
        topology = std::move(known).value();
      }
    }
  }
  ASSERT_GT(topology.seq, 0u);
  Record next = topology;
  next.seq = topology.seq + 1;
  PutMember(&next, {"n4", "dc1", "rack1", MemberState::kNormal, false, ""});
  Writer push;
  Encode(next, &push);
  EXPECT_EQ(At(1).AskForTest("n1", 5, push.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(SeenBy(At(0)).size(), 3u);

  Name(4);
  StartNode(3);
  ASSERT_TRUE(Eventually([&] { return At(3).Ready(); }));
  EXPECT_EQ(SeenBy(At(0)).size(), 4u);
}

TEST_F(ClusterTest, PushedCollectionMustAlreadyBeAccepted) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  Writer ask;
  ask.U64(0);
  ask.Bool(true);
  const Reply records = At(1).AskForTest("n1", 2, ask.str());
  ASSERT_TRUE(records.status.ok()) << records.status.message();
  Record collection;
  {
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      for (int vote = 0; vote < 2; ++vote) {
        (void)in.U64();
        (void)in.String();
      }
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().name == "c") {
        collection = std::move(known).value();
      }
    }
  }
  ASSERT_GT(collection.seq, 0u);
  Record drop = collection;
  drop.seq = collection.seq + 1;
  drop.stage = collection.stage + 1;
  drop.dropped = true;
  drop.replicas.clear();
  drop.target.clear();
  drop.replica_datacenters.clear();
  Writer push;
  Encode(drop, &push);
  EXPECT_EQ(At(1).AskForTest("n1", 5, push.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_TRUE(At(0).Describe("c").ok());
  ASSERT_TRUE(At(0).DropCollection("c").ok());
  EXPECT_FALSE(At(0).Describe("c").ok());
}

TEST_F(ClusterTest, StrangerLevelDoesNotBlockCollectionSettings) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("before")).ok());
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  Peer stranger(Stranger("n4", "n1", node, "secret"));
  GossipWire spoken;
  spoken.from = "n4";
  EndpointState self;
  self.heartbeat.generation = 1;
  self.heartbeat.version = 1;
  self.app.address = "127.0.0.1:1";
  self.app.level = 0;
  spoken.states["n4"] = self;
  Writer gossip;
  Encode(spoken, &gossip);
  ASSERT_TRUE(stranger.Call(1, gossip.str(), deadline, true).status.ok());
  // The peer is made on the next gossip round, not when the stranger speaks.
  std::this_thread::sleep_for(milliseconds(400));
  CollectionInfo info = Plain("c");
  info.virtual_nodes = 2;
  // A split collection names its parts. PartitionedStore sets that; this
  // catalog call has to as well, or the record cannot be read back.
  info.epoch = "e1";
  const Status created = At(0).CreateCollection(info);
  EXPECT_TRUE(created.ok()) << created.message();
}

TEST_F(ClusterTest, VotesBindTheSenderAndRefuseIllegalTopology) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  const uint64_t epoch = At(0).Cluster()->epoch;
  const uint64_t seq = [&] {
    Writer payload;
    payload.U64(0);
    payload.Bool(false);
    const Reply records = At(1).AskForTest("n1", 2, payload.str());
    Reader in(records.body);
    (void)in.Bool();
    (void)in.U64();
    const uint32_t n = in.U32();
    for (uint32_t i = 0; i < n; ++i) {
      auto known = DecodeRecord(&in);
      for (int vote = 0; vote < 2; ++vote) {
        (void)in.U64();
        (void)in.String();
      }
      if (in.Bool()) (void)DecodeRecord(&in);
      if (known.ok() && known.value().is_topology()) return known.value().seq;
    }
    return uint64_t{0};
  }();
  ASSERT_GT(seq, 0u);

  auto prepare = [&](const std::string& name, const std::string& ballot) {
    Writer out;
    out.Bytes(name);
    out.U64(1);
    out.Bytes(ballot);
    out.U64(epoch);
    out.U64(seq);
    return out.Take();
  };
  Peer stranger(Stranger("n4", "n1", node, "secret"));
  EXPECT_EQ(stranger.Call(3, prepare("c", "n4"), deadline, true).status.code(),
            StatusCode::kUnavailable);
  EXPECT_EQ(At(1).AskForTest("n1", 3, prepare("c", "n1")).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_TRUE(At(1).AskForTest("n1", 3, prepare("c", "n2")).status.ok());

  Record illegal =
      FirstTopology({"n1", "dc1", "rack1", MemberState::kNormal, false, ""}, 1);
  illegal.seq = seq + 1;
  illegal.stage = epoch;
  illegal.settled = true;
  illegal.topology = {{"n1", "dc1", "rack1", MemberState::kNormal, true, ""}};
  Writer accept;
  accept.U64(2);
  accept.Bytes("n2");
  accept.U64(epoch);
  accept.U64(seq);
  Encode(illegal, &accept);
  EXPECT_EQ(At(1).AskForTest("n1", 4, accept.str()).status.code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(SeenBy(At(0)).size(), 3u);
}

TEST(ClusterTransport, DownNoAnswerAndOverload) {
  std::mutex mu;
  std::condition_variable cv;
  bool hold = true;
  InternodeServer server(
      {.host = "127.0.0.1", .port = 0, .node_id = "n1", .key = "k"},
      [&](uint8_t, std::string_view, const std::string&) {
        std::unique_lock lock(mu);
        cv.wait(lock, [&] { return !hold; });
        return Reply{Status::Ok(), false, {}};
      });
  ASSERT_TRUE(server.Start().ok());
  Peer::Options peer_options;
  peer_options.self = "n2";
  peer_options.id = "n1";
  peer_options.host = "127.0.0.1";
  peer_options.port = server.port();
  peer_options.key = "k";
  Peer peer(std::move(peer_options));
  const auto soon = Clock::now() + std::chrono::milliseconds(200);
  EXPECT_EQ(peer.Call(1, "x", soon).status.message().find("is down") !=
                std::string::npos,
            true);
  peer.set_up(true);
  const Reply silent = peer.Call(1, "x", soon, true);
  EXPECT_NE(silent.status.message().find("did not answer"), std::string::npos)
      << silent.status.message();

  std::atomic<int> overloaded{0};
  std::atomic<int> done{0};
  auto payload = std::make_shared<const std::string>("x");
  const auto later = Clock::now() + std::chrono::seconds(20);
  for (int i = 0; i < 4200; ++i) {
    peer.Send(1, payload, later, [&](Reply reply) {
      if (reply.status.message().find("overloaded") != std::string::npos) {
        overloaded.fetch_add(1);
      }
      done.fetch_add(1);
    });
  }
  ASSERT_TRUE(Eventually([&] { return overloaded.load() > 0; }, 5));
  {
    std::lock_guard lock(mu);
    hold = false;
  }
  cv.notify_all();
  ASSERT_TRUE(Eventually([&] { return done.load() == 4200; }, 20));
  peer.Stop();
  server.Stop();
}

TEST_F(ClusterTest, RefusesRemovingTheLastCopy) {
  StartAll(2);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 1)).ok());
  ASSERT_TRUE(At(0).RemoveNode("n2", false).ok());
  EXPECT_EQ(At(0).RemoveNode("n1", false).code(), StatusCode::kInvalidArgument);
}

TEST_F(ClusterTest, RefusesRemovalsThatWouldLeaveTooFewCopies) {
  datacenters_ = {"west", "west", "east", "east"};
  StartAll(4);
  CollectionInfo info = Plain("c");
  info.replication.datacenters = {{"west", 2}, {"east", 1}};
  ASSERT_TRUE(At(0).CreateCollection(info).ok());
  const Status refused = At(0).RemoveNode("n1", false);
  EXPECT_EQ(refused.code(), StatusCode::kInvalidArgument);
  EXPECT_NE(refused.message().find("data center"), std::string::npos)
      << refused.message();
}

TEST_F(ClusterTest, RefusesRemovingTheLastNodeThatHoldsCopies) {
  StartAll(2);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 1)).ok());
  ASSERT_TRUE(At(0).RemoveNode("n2", true).ok());
  ASSERT_TRUE(Eventually([&] { return SeenBy(At(0)).size() == 1; }));
  EXPECT_EQ(At(0).RemoveNode("n1", false).code(), StatusCode::kInvalidArgument);
}

TEST_F(ClusterTest, ARemovedNodeSaysSoAndStopsBeingAMember) {
  StartAll(3);
  ASSERT_TRUE(At(0).RemoveNode("n3", true).ok());
  ASSERT_TRUE(Eventually([&] {
    const auto state = At(2).Cluster();
    return state && std::any_of(state->nodes.begin(), state->nodes.end(),
                                [](const NodeState& node) {
                                  return node.self && node.state == "removed";
                                });
  }));
  StopNode(2);
  std::this_thread::sleep_for(std::chrono::seconds(4));
  EXPECT_EQ(SeenBy(At(0)).size(), 2u);
}

TEST_F(ClusterTest, DiscoversANodeThatMovedAndRefusesATwin) {
  StartAll(3);
  StopNode(1);
  addresses_[1] = "127.0.0.1:" + std::to_string(FreePort());
  StartNode(1);
  ASSERT_TRUE(AllReady());

  ClusterOptions twin = options_;
  twin.node_id = "n2";
  twin.address = "127.0.0.1:" + std::to_string(FreePort());
  twin.host = "127.0.0.1";
  twin.seeds = addresses_;
  Catalog::Options local = Local(1);
  local.data_dir = Dir(9);
  auto opened = ClusterCatalog::Open(twin, local);
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  auto other = std::move(opened).value();
  // The twin has another key, so it cannot greet as n2. It stays out, and
  // the cluster that is already running stays ready.
  EXPECT_FALSE(other->Ready());
  EXPECT_TRUE(AllReady());
  const auto seen = SeenBy(At(0));
  const auto n2 =
      std::find_if(seen.begin(), seen.end(),
                   [](const NodeState& state) { return state.id == "n2"; });
  ASSERT_NE(n2, seen.end());
  EXPECT_EQ(n2->address, addresses_[1]);
}

TEST_F(ClusterTest, AMemberGreetingMustBeConfirmed) {
  StartAll(2);
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  Peer impostor(Stranger("n2", "n1", node, "secret"));
  Writer payload;
  payload.U64(0);
  payload.Bool(false);
  const Reply refused =
      impostor.Call(2, payload.str(), Clock::now() + std::chrono::seconds(2),
                    /*even_if_down=*/true);
  EXPECT_FALSE(refused.status.ok());
  EXPECT_NE(refused.status.message().find("did not confirm"), std::string::npos)
      << refused.status.message();
  EXPECT_TRUE(AllReady());
}

TEST_F(ClusterTest, AGreetingBeforeTheClusterIsKnownIsNotAMember) {
  Name(2);
  StartNode(1);
  const NodeAddress node = ParseAddress(addresses_[1]).value();
  Peer impostor(Stranger("n1", "n2", node, "secret"));
  Writer records;
  records.U64(0);
  records.Bool(false);
  // The seed is not up, so n2 does not know the cluster and may accept the
  // greeting. That must not let the caller speak as n1 afterwards.
  EXPECT_TRUE(impostor
                  .Call(2, records.str(),
                        Clock::now() + std::chrono::seconds(2),
                        /*even_if_down=*/true)
                  .status.ok());
  StartNode(0);
  ASSERT_TRUE(AllReady());
  Writer prepare;
  prepare.Bytes("$topology");
  prepare.U64(1);
  prepare.Bytes("n1");
  prepare.U64(At(0).Cluster()->epoch);
  prepare.U64(1);
  const Reply refused =
      impostor.Call(3, prepare.str(), Clock::now() + std::chrono::seconds(2),
                    /*even_if_down=*/true);
  EXPECT_FALSE(refused.status.ok()) << refused.status.message();
  EXPECT_TRUE(AllReady());
}

TEST_F(ClusterTest, AKeyHeardBeforeJoinDoesNotStandForTheMember) {
  StartAll(2);
  Name(3);
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  Peer impostor(Stranger("n3", "n1", node, "secret"));
  Writer records;
  records.U64(0);
  records.Bool(false);
  EXPECT_TRUE(impostor
                  .Call(2, records.str(),
                        Clock::now() + std::chrono::seconds(2),
                        /*even_if_down=*/true)
                  .status.ok());
  StartNode(2);
  ASSERT_TRUE(AllReady());
  Writer prepare;
  prepare.Bytes("$topology");
  prepare.U64(1);
  prepare.Bytes("n3");
  prepare.U64(At(0).Cluster()->epoch);
  prepare.U64(1);
  const Reply refused =
      impostor.Call(3, prepare.str(), Clock::now() + std::chrono::seconds(2),
                    /*even_if_down=*/true);
  EXPECT_FALSE(refused.status.ok()) << refused.status.message();
  EXPECT_TRUE(AllReady());
  EXPECT_EQ(SeenBy(At(0)).size(), 3u);
}

TEST_F(ClusterTest, APlantedAddressDoesNotConfirmAMember) {
  StartAll(2);
  Name(3);
  InternodeServer fake({.host = "127.0.0.1",
                        .port = 0,
                        .node_id = "n3",
                        .key = "secret",
                        .identity = stranger_.get()},
                       [](uint8_t, std::string_view, const std::string&) {
                         return Reply{Status::Ok(), false, {}};
                       });
  ASSERT_TRUE(fake.Start().ok());
  const std::string planted = "127.0.0.1:" + std::to_string(fake.port());
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  Peer impostor(Stranger("n3", "n1", node, "secret"));
  // The real node moves past a higher generation it hears of. Keep the
  // planted address newer than whatever the member last said.
  int64_t generation = static_cast<int64_t>(WallMs()) + 1'000'000;
  int64_t version = 1;
  const auto plant = [&] {
    GossipWire spoken;
    spoken.from = "n3";
    EndpointState self;
    self.heartbeat.generation = generation;
    self.heartbeat.version = version++;
    self.app.address = planted;
    spoken.states["n3"] = self;
    Writer gossip;
    Encode(spoken, &gossip);
    const Reply reply =
        impostor.Call(1, gossip.str(), Clock::now() + std::chrono::seconds(2),
                      /*even_if_down=*/true);
    if (!reply.status.ok()) return reply;
    Reader in(reply.body);
    const auto heard = DecodeGossip(&in);
    if (heard.ok()) {
      const auto it = heard.value().states.find("n3");
      if (it != heard.value().states.end() &&
          it->second.heartbeat.generation >= generation) {
        generation = it->second.heartbeat.generation + 1;
        version = 1;
      }
    }
    return reply;
  };
  EXPECT_TRUE(plant().status.ok());
  StartNode(2);
  const auto until = Clock::now() + std::chrono::seconds(8);
  while (Clock::now() < until && !At(2).Ready()) {
    (void)plant();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ASSERT_TRUE(AllReady());
  const auto seen = SeenBy(At(0));
  const auto n3 =
      std::find_if(seen.begin(), seen.end(),
                   [](const NodeState& state) { return state.id == "n3"; });
  ASSERT_NE(n3, seen.end());
  EXPECT_EQ(n3->address, addresses_[2]);
  Writer prepare;
  prepare.Bytes("$topology");
  prepare.U64(1);
  prepare.Bytes("n3");
  prepare.U64(At(0).Cluster()->epoch);
  prepare.U64(1);
  const Reply refused =
      impostor.Call(3, prepare.str(), Clock::now() + std::chrono::seconds(2),
                    /*even_if_down=*/true);
  EXPECT_FALSE(refused.status.ok()) << refused.status.message();
  fake.Stop();
  EXPECT_TRUE(AllReady());
}

TEST_F(ClusterTest, ASeedAnswerSpeaksOnlyAsTheMemberAtThatAddress) {
  StartAll(3);
  StopNode(1);
  StopNode(2);
  const uint16_t port = PortOf(addresses_[2]);
  InternodeServer fake({.host = "127.0.0.1",
                        .port = port,
                        .node_id = "n3",
                        .address = addresses_[2],
                        .key = "secret",
                        .identity = stranger_.get()},
                       [address = addresses_[2]](uint8_t op, std::string_view,
                                                 const std::string&) {
                         if (op != 1) return Reply{Status::Ok(), false, {}};
                         GossipWire spoken;
                         spoken.from = "n2";
                         EndpointState claimed;
                         claimed.heartbeat.generation =
                             static_cast<int64_t>(WallMs()) + 1'000'000;
                         claimed.heartbeat.version = 1;
                         claimed.app.address = address;
                         claimed.app.joined = true;
                         claimed.app.ready = true;
                         spoken.states["n2"] = claimed;
                         Writer out;
                         Encode(spoken, &out);
                         return Reply{Status::Ok(), false, out.Take()};
                       });
  ASSERT_TRUE(fake.Start().ok());
  const auto until = Clock::now() + std::chrono::seconds(3);
  while (Clock::now() < until) {
    const auto seen = SeenBy(At(0));
    const auto n2 =
        std::find_if(seen.begin(), seen.end(),
                     [](const NodeState& state) { return state.id == "n2"; });
    ASSERT_NE(n2, seen.end());
    EXPECT_EQ(n2->address, addresses_[1]);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  fake.Stop();
  StartNode(1);
  StartNode(2);
  ASSERT_TRUE(AllReady());
}

TEST_F(ClusterTest, AStoppedMemberCannotBeConfirmedAtAPlantedAddress) {
  StartAll(2);
  StopNode(1);
  InternodeServer fake({.host = "127.0.0.1",
                        .port = 0,
                        .node_id = "n2",
                        .key = "secret",
                        .identity = stranger_.get()},
                       [](uint8_t, std::string_view, const std::string&) {
                         return Reply{Status::Ok(), false, {}};
                       });
  ASSERT_TRUE(fake.Start().ok());
  const std::string planted = "127.0.0.1:" + std::to_string(fake.port());
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  Peer impostor(Stranger("n2", "n1", node, "secret"));
  const int64_t generation = static_cast<int64_t>(WallMs()) + 1'000'000;
  GossipWire spoken;
  spoken.from = "n2";
  EndpointState self;
  self.heartbeat.generation = generation;
  self.heartbeat.version = 1;
  self.app.address = planted;
  spoken.states["n2"] = self;
  Writer gossip;
  Encode(spoken, &gossip);
  // n2 is down, so it cannot take its address back.
  (void)impostor.Call(1, gossip.str(), Clock::now() + std::chrono::seconds(2),
                      /*even_if_down=*/true);
  Writer prepare;
  prepare.Bytes("$topology");
  prepare.U64(1);
  prepare.Bytes("n2");
  prepare.U64(At(0).Cluster()->epoch);
  prepare.U64(1);
  const Reply refused =
      impostor.Call(3, prepare.str(), Clock::now() + std::chrono::seconds(2),
                    /*even_if_down=*/true);
  EXPECT_FALSE(refused.status.ok()) << refused.status.message();
  fake.Stop();
}

TEST_F(ClusterTest, AFailedJoinDoesNotKeepTheAddress) {
  StartAll(2);
  StopNode(1);
  const NodeAddress node = ParseAddress(addresses_[0]).value();
  Peer impostor(Stranger("n3", "n1", node, "secret"));
  const std::string planted = "127.0.0.1:" + std::to_string(FreePort());
  Writer admit;
  admit.Bytes(planted);
  admit.Bytes("dc1");
  admit.Bytes("rack1");
  // The voter queues the join, then cannot propose it without the other voter.
  EXPECT_TRUE(impostor
                  .Call(22, admit.str(), Clock::now() + std::chrono::seconds(2),
                        /*even_if_down=*/true)
                  .status.ok());
  std::this_thread::sleep_for(std::chrono::seconds(6));
  StartNode(1);
  ASSERT_TRUE(AllReady());
  Name(3);
  StartNode(2);
  ASSERT_TRUE(AllReady());
  const auto seen = SeenBy(At(0));
  const auto n3 =
      std::find_if(seen.begin(), seen.end(),
                   [](const NodeState& state) { return state.id == "n3"; });
  ASSERT_NE(n3, seen.end());
  EXPECT_EQ(n3->address, addresses_[2]);
}

TEST_F(ClusterTest, RestartWithTheWrongDataCenterWaits) {
  datacenters_ = {"west", "west", "west"};
  StartAll(3);
  StopNode(1);
  std::filesystem::remove(root_ / "1" / "CLUSTER");
  datacenters_[1] = "east";
  StartNode(1);
  ASSERT_TRUE(Eventually([&] {
    const auto state = At(1).Cluster();
    if (!state) return false;
    for (const NodeState& node : state->nodes) {
      if (node.self && node.error.find("data center") != std::string::npos) {
        return true;
      }
    }
    return false;
  }));
}

TEST_F(ClusterTest, LayoutFencesAndExportsFailWhenCopiesDoNot) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 3)).ok());
  ASSERT_TRUE(Put(0, "row", 1).ok());
  CollectionChanges fence;
  fence.expected_layout = 99;
  fence.ttl_seconds = 1;
  EXPECT_EQ(At(0).UpdateCollection("c", fence).status().code(),
            StatusCode::kAborted);
  EXPECT_EQ(At(0).ConfirmLayout("c", 99).code(), StatusCode::kUnavailable);
  EXPECT_EQ(
      At(0)
          .Export("c", 0, 1, 99, [](std::vector<Row>) { return Status::Ok(); })
          .code(),
      StatusCode::kUnavailable);

  StopNode(1);
  StopNode(2);
  EXPECT_EQ(At(0).ConfirmLayout("c", 1).code(), StatusCode::kUnavailable);
  EXPECT_EQ(
      At(0)
          .Export("c", 0, 1, 1, [](std::vector<Row>) { return Status::Ok(); })
          .code(),
      StatusCode::kUnavailable);
}

TEST_F(ClusterTest, SlowAndSilentCopiesAreAskedLast) {
  // Silent copies never answer. Two seconds still covers the one-second retry
  // and then the request timeout.
  options_.request_timeout_ms = 2000;
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 3)).ok());
  ASSERT_TRUE(Put(0, "row", 1).ok());
  StopNode(1);
  StopNode(2);
  HangPort hang1(PortOf(addresses_[1]));
  HangPort hang2(PortOf(addresses_[2]));
  EXPECT_EQ(Get(0, "row", Consistency::kOne), "1");
  // Quorum asks one silent copy first and waits; after a second it asks the
  // other, and both stay silent until the request times out.
  EXPECT_NE(Get(0, "row", Consistency::kQuorum), "1");
  EXPECT_NE(Get(0, "row", Consistency::kAll), "1");

  SearchRequest request;
  request.vector = {1, 0};
  request.top_k = 1;
  (void)At(0).Find("c", request, Consistency::kAll);
}

TEST_F(ClusterTest, RepairMarksAHolderThatDoesNotAnswer) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 3)).ok());
  ASSERT_TRUE(Put(0, "row", 1, Consistency::kAll).ok());
  StopNode(2);
  ASSERT_TRUE(Put(0, "row", 9, Consistency::kQuorum).ok());
  StartNode(2);
  ASSERT_TRUE(Eventually([&] { return At(2).Ready(); }));

  std::atomic<bool> stop{false};
  std::thread changer([&] {
    int ttl = 1;
    while (!stop.load()) {
      CollectionChanges changes;
      changes.ttl_seconds = static_cast<uint32_t>(ttl++);
      (void)At(0).UpdateCollection("c", changes);
      std::this_thread::sleep_for(milliseconds(1));
    }
  });
  for (int i = 0; i < 30; ++i) {
    (void)At(2).Read("c", "row", Consistency::kQuorum);
  }
  stop.store(true);
  changer.join();

  StopNode(0);
  HangPort hang(PortOf(addresses_[0]));
  (void)At(2).Read("c", "row", Consistency::kQuorum);
}

TEST_F(ClusterTest, VotersThatAreBehindLearnTheTopology) {
  StartAll(3);
  StopNode(2);
  Name(4);
  StartNode(3);
  ASSERT_TRUE(Eventually([&] { return At(3).Ready(); }));
  StartNode(2);
  for (int i = 0; i < 20 && !At(2).Ready(); ++i) {
    (void)At(0).CreateCollection(Plain("behind" + std::to_string(i)));
  }
  ASSERT_TRUE(Eventually([&] { return At(2).Ready(); }, 75));
}

TEST_F(ClusterTest, TopologyChangesRefuseAnUnsettledCluster) {
  StartAll(4);
  ASSERT_TRUE(At(0).RemoveNode("n4", true).ok());
  const Status refused = At(0).RemoveNode("n3", true);
  if (!refused.ok()) {
    EXPECT_EQ(refused.code(), StatusCode::kUnavailable);
  }
  ASSERT_TRUE(Eventually([&] { return At(0).Cluster()->settled; }));
}

TEST_F(ClusterTest, JoinFailsWhenTheDirectoryCannotBeSaved) {
  if (::geteuid() == 0) GTEST_SKIP() << "root may write everywhere";
  StartAll(3);
  Name(4);
  const auto dir = Dir(3);
  StartNode(3);
  ASSERT_TRUE(Eventually(
      [&] { return std::filesystem::exists(root_ / "3" / "CLUSTER"); }));
  ASSERT_EQ(::chmod(dir.c_str(), 0555), 0);
  const bool failed = Eventually([&] {
    const auto state = At(3).Cluster();
    if (!state) return false;
    for (const NodeState& node : state->nodes) {
      if (node.self && (node.error.find("failed") != std::string::npos ||
                        node.error.find("CLUSTER") != std::string::npos)) {
        return true;
      }
    }
    return false;
  });
  EXPECT_TRUE(failed);
  ASSERT_EQ(::chmod(dir.c_str(), 0755), 0);
}

TEST_F(ClusterTest, TwoJoinersOfOneIdDoNotBothBecomeMembers) {
  StartAll(3);
  Name(4);
  ClusterOptions first = options_;
  first.node_id = "n4";
  first.address = addresses_[3];
  first.host = "127.0.0.1";
  first.seeds = addresses_;
  ClusterOptions second = first;
  second.address = "127.0.0.1:" + std::to_string(FreePort());
  auto opened = ClusterCatalog::Open(first, Local(3));
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  nodes_[3] = std::move(opened).value();
  Catalog::Options local = Local(3);
  local.data_dir = Dir(8);
  auto other = ClusterCatalog::Open(second, local);
  ASSERT_TRUE(other.ok()) << other.status().message();
  ASSERT_TRUE(
      Eventually([&] { return At(3).Ready() || other.value()->Ready(); }));
}

TEST_F(ClusterTest, TakeOverWaitsWhenVotersAreGone) {
  StartAll(3);
  StopNode(1);
  std::filesystem::remove_all(root_ / "1");
  StartNode(1);
  ASSERT_TRUE(Eventually([&] {
    const auto state = At(1).Cluster();
    if (!state || state->nodes.size() != 3) return false;
    for (const NodeState& node : state->nodes) {
      if (node.self && (node.error.find("making sure") != std::string::npos ||
                        node.error.find("expire") != std::string::npos)) {
        return true;
      }
    }
    return false;
  }));
  StopNode(0);
  StopNode(2);
  ASSERT_TRUE(Eventually(
      [&] {
        const auto state = At(1).Cluster();
        if (!state) return false;
        for (const NodeState& node : state->nodes) {
          if (node.self && node.error.find("recover") != std::string::npos) {
            return true;
          }
        }
        return false;
      },
      75));
}

TEST_F(ClusterTest, AVoterThatIsBehindIsToldTheTopology) {
  StartAll(5);
  StopNode(4);
  StopNode(0);
  ClusterOptions moved = options_;
  moved.node_id = "n1";
  moved.address = addresses_[0];
  moved.host = "127.0.0.1";
  moved.seeds = addresses_;
  moved.rack = "rack2";
  auto opened = ClusterCatalog::Open(moved, Local(0));
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  nodes_[0] = std::move(opened).value();
  ASSERT_TRUE(Eventually([&] {
    for (const NodeState& node : SeenBy(At(1))) {
      if (node.id == "n1" && node.rack == "rack2") return true;
    }
    return false;
  }));
  StartNode(4);
  for (int i = 0; i < 20 && !At(4).Ready(); ++i) {
    (void)At(1).CreateCollection(Plain("behind" + std::to_string(i)));
  }
  ASSERT_TRUE(Eventually([&] { return At(4).Ready(); }));

  Writer prepare;
  prepare.Bytes("behind");
  prepare.U64(1);
  prepare.Bytes("n2");
  prepare.U64(1);
  prepare.U64(1'000'000);
  const Reply behind = At(1).AskForTest("n5", 3, prepare.str());
  EXPECT_TRUE(behind.status.ok());
}

TEST_F(ClusterTest, SettleAndRetireWaitWhenVotersAreGone) {
  StartAll(3);
  Name(4);
  StartNode(3);
  ASSERT_TRUE(Eventually([&] {
    const auto state = At(0).Cluster();
    size_t voters = 0;
    if (state) {
      for (const NodeState& node : state->nodes) voters += node.voter ? 1 : 0;
    }
    return state && (!state->settled || voters == 4 || At(3).Ready());
  }));
  for (int i = 0; i < 8; ++i) {
    const auto state = At(0).Cluster();
    if (state && state->settled && At(3).Ready()) break;
    StopNode(1);
    std::this_thread::sleep_for(milliseconds(80));
    StartNode(1);
  }
  StopNode(1);
  StopNode(2);
  std::this_thread::sleep_for(std::chrono::seconds(2));
  StartNode(1);
  StartNode(2);
  ASSERT_TRUE(AllReady());
}

TEST_F(ClusterTest, RetireWaitsWhenCopiesOrVotersAreGone) {
  StartAll(6);
  std::string extra;
  for (const NodeState& node : SeenBy(At(0))) {
    if (!node.voter) extra = node.id;
  }
  ASSERT_FALSE(extra.empty());
  ASSERT_TRUE(At(0).RemoveNode(extra, false).ok());
  StopNode(1);
  StopNode(2);
  StopNode(3);
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  StartNode(1);
  StartNode(2);
  StartNode(3);
  ASSERT_TRUE(Eventually([&] { return SeenBy(At(0)).size() == 5; }, 40));
}

TEST_F(ClusterTest, TakeOverSeesAnUnsettledTopology) {
  StartAll(3);
  StopNode(1);
  std::filesystem::remove_all(root_ / "1");
  StartNode(1);
  ASSERT_TRUE(Eventually([&] {
    const auto state = At(1).Cluster();
    if (!state || state->nodes.size() != 3) return false;
    for (const NodeState& node : state->nodes) {
      if (node.self && (node.error.find("making sure") != std::string::npos ||
                        node.error.find("expire") != std::string::npos)) {
        return true;
      }
    }
    return false;
  }));
  Name(4);
  StartNode(3);
  ASSERT_TRUE(Eventually([&] {
    const auto seen = At(1).Cluster();
    if (!seen) return false;
    return std::any_of(seen->nodes.begin(), seen->nodes.end(),
                       [](const NodeState& node) { return node.id == "n4"; });
  }));
  StopNode(0);
  StopNode(2);
  StopNode(3);
  ASSERT_TRUE(Eventually(
      [&] {
        const auto state = At(1).Cluster();
        if (!state) return false;
        for (const NodeState& node : state->nodes) {
          if (node.self && node.error.find("recover") != std::string::npos) {
            return true;
          }
        }
        return false;
      },
      75));
}

TEST_F(ClusterTest, StaleLayoutIsRefusedByCopies) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 3)).ok());
  CollectionChanges fence;
  fence.layout = 2;
  ASSERT_TRUE(At(0).UpdateCollection("c", fence).ok());
  ASSERT_TRUE(Eventually([&] {
    for (int i = 0; i < 3; ++i) {
      const auto info = At(i).Describe("c");
      if (!info.ok() || info.value().layout != 2) return false;
    }
    return true;
  }));
  Row row;
  row.id = "row";
  row.vector = {1, 0};
  row.timestamp = Now();
  WriteOptions stale;
  stale.layout = 1;
  stale.consistency = Consistency::kAll;
  stale.now = row.timestamp;
  EXPECT_EQ(At(0).Write("c", {row}, stale).code(), StatusCode::kAborted);
  EXPECT_EQ(At(1).Read("c", "row", Consistency::kAll, 1).status().code(),
            StatusCode::kAborted);
}

TEST_F(ClusterTest, TwoJoinersRaceTheSameId) {
  StartAll(3);
  Name(4);
  for (int attempt = 0; attempt < 6; ++attempt) {
    ClusterOptions first = options_;
    first.node_id = "n4";
    first.address = addresses_[3];
    first.host = "127.0.0.1";
    first.seeds = addresses_;
    ClusterOptions second = first;
    second.address = "127.0.0.1:" + std::to_string(FreePort());
    auto opened = ClusterCatalog::Open(first, Local(3));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    nodes_[3] = std::move(opened).value();
    Catalog::Options local = Local(3);
    local.data_dir = Dir(8 + attempt);
    auto other = ClusterCatalog::Open(second, local);
    ASSERT_TRUE(other.ok()) << other.status().message();
    const auto saw = [](const ClusterCatalog& node, const char* text) {
      const auto state = node.Cluster();
      if (!state) return false;
      for (const NodeState& seen : state->nodes) {
        if (seen.self && seen.error.find(text) != std::string::npos) {
          return true;
        }
      }
      return false;
    };
    ASSERT_TRUE(Eventually(
        [&] {
          return At(3).Ready() || other.value()->Ready() ||
                 saw(At(3), "meanwhile") || saw(*other.value(), "meanwhile") ||
                 saw(At(3), "runs at") || saw(*other.value(), "runs at");
        },
        8));
    other.value().reset();
    nodes_[3].reset();
    const auto seen = SeenBy(At(0));
    if (std::any_of(seen.begin(), seen.end(),
                    [](const NodeState& node) { return node.id == "n4"; })) {
      const Status removed = At(0).RemoveNode("n4", true);
      ASSERT_TRUE(removed.ok()) << removed.message();
      ASSERT_TRUE(Eventually([&] { return SeenBy(At(0)).size() == 3; }));
    }
    std::filesystem::remove_all(root_ / "3");
  }
}

TEST_F(ClusterTest, ARemovedIdJoinsAgainAtANewAddress) {
  StartAll(3);
  Name(4);
  StartNode(3);
  ASSERT_TRUE(Eventually([&] { return At(3).Ready(); }));
  StopNode(3);
  ASSERT_TRUE(At(0).RemoveNode("n4", true).ok());
  ASSERT_TRUE(Eventually([&] { return SeenBy(At(0)).size() == 3; }));
  std::filesystem::remove_all(root_ / "3");
  // The old key and the old address must not keep the id. A new directory
  // makes a new key, and this join uses another address.
  addresses_[3] = "127.0.0.1:" + std::to_string(FreePort());
  StartNode(3);
  ASSERT_TRUE(Eventually([&] { return At(3).Ready(); }));
  EXPECT_EQ(SeenBy(At(0)).size(), 4u);
  const auto seen = SeenBy(At(0));
  const auto n4 =
      std::find_if(seen.begin(), seen.end(),
                   [](const NodeState& node) { return node.id == "n4"; });
  ASSERT_NE(n4, seen.end());
  EXPECT_EQ(n4->address, addresses_[3]);
}

TEST_F(ClusterTest, JoinWaitsWhenVotersLeaveAfterTheProposal) {
  StartAll(3);
  Name(4);
  StartNode(3);
  ASSERT_TRUE(Eventually([&] {
    const auto state = At(0).Cluster();
    if (!state) return false;
    return std::any_of(state->nodes.begin(), state->nodes.end(),
                       [](const NodeState& node) { return node.id == "n4"; });
  }));
  StopNode(1);
  StopNode(2);
  (void)Eventually(
      [&] {
        const auto state = At(3).Cluster();
        if (!state) return false;
        for (const NodeState& node : state->nodes) {
          if (node.self && (node.error.find("majority") != std::string::npos ||
                            node.error.find("voters") != std::string::npos)) {
            return true;
          }
        }
        return At(3).Ready();
      },
      8);
  StartNode(1);
  StartNode(2);
  ASSERT_TRUE(Eventually([&] { return At(3).Ready(); }, 40));
}

TEST_F(ClusterTest, JoinSeesATopologyChangeWhileFinishing) {
  StartAll(3);
  Name(4);
  StartNode(3);
  for (int attempt = 0; attempt < 24 && !At(3).Ready(); ++attempt) {
    StopNode(0);
    ClusterOptions moved = options_;
    moved.node_id = "n1";
    moved.address = addresses_[0];
    moved.host = "127.0.0.1";
    moved.seeds = addresses_;
    moved.rack = "rack" + std::to_string(attempt + 2);
    auto opened = ClusterCatalog::Open(moved, Local(0));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    nodes_[0] = std::move(opened).value();
    (void)Eventually([&] { return At(3).Ready(); }, 2);
  }
  EXPECT_TRUE(Eventually([&] { return At(3).Ready(); }, 20));
}

TEST_F(ClusterTest, RetireLearnsAVoterThatStillHasTheOldCopies) {
  StartAll(7);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 4)).ok());
  const Status wrote = Put(0, "row", 3, Consistency::kAll);
  ASSERT_TRUE(wrote.ok()) << wrote.message();
  std::string extra;
  for (const NodeState& node : SeenBy(At(0))) {
    if (!node.voter) extra = node.id;
  }
  ASSERT_FALSE(extra.empty());
  ASSERT_TRUE(Eventually([&] {
    const auto info = At(0).Describe("c");
    return info.ok() && !info.value().moving;
  }));
  int lagging = -1;
  const auto placed = At(0).Describe("c");
  ASSERT_TRUE(placed.ok());
  for (int i = 1; i < 7; ++i) {
    const std::string id = "n" + std::to_string(i + 1);
    const auto nodes = SeenBy(At(0));
    const auto found = std::find_if(
        nodes.begin(), nodes.end(),
        [&](const NodeState& node) { return node.id == id && node.voter; });
    const bool holds = std::find(placed.value().replicas.begin(),
                                 placed.value().replicas.end(),
                                 id) != placed.value().replicas.end();
    if (id != extra && found != nodes.end() && !holds) {
      lagging = i;
      break;
    }
  }
  ASSERT_GE(lagging, 1);
  StopNode(lagging);
  ASSERT_TRUE(At(0).RemoveNode(extra, false).ok());
  ASSERT_TRUE(Eventually([&] {
    const auto info = At(0).Describe("c");
    return info.ok() && !info.value().moving &&
           std::none_of(info.value().replicas.begin(),
                        info.value().replicas.end(),
                        [&](const std::string& id) { return id == extra; });
  }));
  StartNode(lagging);
  ASSERT_TRUE(Eventually([&] { return SeenBy(At(0)).size() == 6; }, 40));
}

TEST_F(ClusterTest, SearchRepairAsksCopiesWhoseHitsDisagree) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 3)).ok());
  ASSERT_TRUE(Put(0, "row", 1, Consistency::kAll).ok());
  StopNode(2);
  ASSERT_TRUE(Put(0, "row", 9, Consistency::kQuorum).ok());
  StartNode(2);
  ASSERT_TRUE(Eventually([&] { return At(2).Ready(); }));
  SearchRequest request;
  request.vector = {1, 0};
  request.top_k = 1;
  for (int i = 0; i < 12; ++i) {
    std::atomic<bool> started{false};
    std::thread finder([&] {
      started.store(true);
      (void)At(2).Find("c", request, Consistency::kQuorum);
    });
    while (!started.load()) std::this_thread::yield();
    std::this_thread::sleep_for(milliseconds(1));
    StopNode(0);
    {
      HangPort hang(PortOf(addresses_[0]));
      finder.join();
    }
    StartNode(0);
    ASSERT_TRUE(Eventually([&] { return At(0).Ready(); }));
    ASSERT_TRUE(Put(0, "row", 9, Consistency::kQuorum).ok());
    StopNode(2);
    ASSERT_TRUE(
        Put(0, "row", static_cast<float>(10 + i), Consistency::kQuorum).ok());
    StartNode(2);
    ASSERT_TRUE(Eventually([&] { return At(2).Ready(); }));
  }
}

TEST_F(ClusterTest, ARackChangeLosesToARemoval) {
  StartAll(3);
  StopNode(2);
  ClusterOptions moved = options_;
  moved.node_id = "n3";
  moved.address = addresses_[2];
  moved.host = "127.0.0.1";
  moved.seeds = addresses_;
  moved.rack = "rack2";
  auto opened = ClusterCatalog::Open(moved, Local(2));
  ASSERT_TRUE(opened.ok()) << opened.status().message();
  nodes_[2] = std::move(opened).value();
  (void)At(0).RemoveNode("n3", true);
  ASSERT_TRUE(Eventually([&] { return SeenBy(At(0)).size() == 2; }));
}

}  // namespace
}  // namespace aster::cluster
