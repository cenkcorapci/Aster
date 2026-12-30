#include "aster/cluster/cluster_catalog.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "aster/server/http_api.h"
#include "aster/server/partitioned_store.h"
#include "gtest/gtest.h"

namespace aster::cluster {
namespace {

using std::chrono::milliseconds;

// Not from the range the system takes ports of outgoing connections from: one
// of those could be in use again when a node restarts.
uint16_t FreePort() {
  static uint32_t next = static_cast<uint32_t>(::getpid()) * 37 % 20000;
  for (int attempt = 0; attempt < 1000; ++attempt) {
    const auto port = static_cast<uint16_t>(10000 + next++ % 20000);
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

class ClusterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = std::filesystem::path(::testing::TempDir()) /
            (std::string("cluster_") +
             ::testing::UnitTest::GetInstance()->current_test_info()->name() +
             std::to_string(::getpid()));
    std::filesystem::remove_all(root_);
  }
  void TearDown() override {
    nodes_.clear();
    std::filesystem::remove_all(root_);
  }

  void Name(int n) {
    while (static_cast<int>(options_.nodes.size()) < n) {
      const std::string id = "n" + std::to_string(options_.nodes.size() + 1);
      options_.nodes.push_back({id, "127.0.0.1", FreePort()});
      nodes_.emplace_back();
    }
    options_.key = "secret";
    options_.request_timeout_ms = 5000;
    options_.introduction_ms = 2000;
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
    options.node_id = options_.nodes[static_cast<size_t>(i)].id;
    auto opened = ClusterCatalog::Open(options, Local(i));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    nodes_[static_cast<size_t>(i)] = std::move(opened).value();
  }
  void StopNode(int i) { nodes_[static_cast<size_t>(i)].reset(); }
  void StartAll(int n) {
    Name(n);
    for (int i = 0; i < n; ++i) StartNode(i);
    ASSERT_TRUE(AllReady());
  }
  static std::vector<NodeState> SeenBy(const ClusterCatalog& node) {
    return node.Cluster()->nodes;
  }
  // Every node that runs is ready and sees the others that run.
  bool AllReady() {
    const bool ready = Eventually([&] {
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
    });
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
  ClusterOptions options_;
  std::vector<std::unique_ptr<ClusterCatalog>> nodes_;
};

TEST(ClusterConfigTest, ParsesNodes) {
  const auto node = ParseNode("n1=db-1.example:7946");
  ASSERT_TRUE(node.ok());
  EXPECT_EQ(node.value().id, "n1");
  EXPECT_EQ(node.value().host, "db-1.example");
  EXPECT_EQ(node.value().port, 7946);
  EXPECT_EQ(ParseNode("n1=[::1]:7946").value().host, "::1");
  for (const char* bad : {"", "n1", "n1=host", "=host:1", "n1=:1", "n1=host:",
                          "n1=host:x", "n1=host:65536", "a/b=host:1"}) {
    EXPECT_FALSE(ParseNode(bad).ok()) << bad;
  }
}

TEST(ClusterConfigTest, RefusesOptionsThatCannotWork) {
  ClusterOptions good;
  good.node_id = "a";
  good.nodes = {{"a", "127.0.0.1", 1}, {"b", "127.0.0.1", 2}};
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
  EXPECT_TRUE(with([](auto& o) { o.node_id = "c"; }));
  EXPECT_TRUE(with([](auto& o) { o.nodes[1].id = "a"; }));
  EXPECT_TRUE(with([](auto& o) { o.nodes[1].port = 1; }));
  EXPECT_TRUE(with([](auto& o) { o.leaving = {"x"}; }));
  EXPECT_TRUE(with([](auto& o) { o.leaving = {"a", "b"}; }));
  EXPECT_TRUE(with([](auto& o) { o.replication_factor = 0; }));
  EXPECT_TRUE(with([](auto& o) { o.request_timeout_ms = 61'000; }));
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
  record.info.replication = {2, Consistency::kAll, Consistency::kOne};
  record.replicas = {"a", "b"};
  record.target = {"b", "c"};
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
  EXPECT_EQ(got.value().info.replication.write, Consistency::kAll);
  EXPECT_EQ(got.value().info.replication.read, Consistency::kOne);
  EXPECT_EQ(got.value().target, record.target);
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
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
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
  ASSERT_TRUE(AllReady());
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
  for (int i = 0; i < 3; ++i) StartNode(i);
  EXPECT_TRUE(Eventually([&] {
    for (const NodeState& state : SeenBy(At(0))) {
      if (state.self && state.error.find("from before") != std::string::npos) {
        return true;
      }
    }
    return false;
  }));
  EXPECT_FALSE(At(0).Ready());
  EXPECT_EQ(Get(0, "x").rfind("error", 0), 0u);
}

TEST_F(ClusterTest, DropsReachNodesThatWereDown) {
  StartAll(3);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c")).ok());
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

TEST_F(ClusterTest, LeavingNodesHandOverTheirCollections) {
  options_.replication_factor = 2;
  StartAll(4);
  for (int i = 0; i < 6; ++i) {
    CollectionInfo info = Plain("c" + std::to_string(i));
    ASSERT_TRUE(At(i % 4).CreateCollection(info).ok());
    Row row;
    row.id = "x";
    row.vector = {static_cast<float>(i), 0};
    row.timestamp = Now();
    ASSERT_TRUE(At(0).Write(info.name, {row}, {}).ok());
  }
  options_.leaving = {"n4"};
  for (int i = 0; i < 4; ++i) {
    StopNode(i);
    StartNode(i);
    ASSERT_TRUE(AllReady());
  }
  ASSERT_TRUE(Eventually([&] {
    for (const CollectionInfo& info : At(0).ListCollections()) {
      if (info.moving || Contains(info.replicas, "n4")) return false;
    }
    return At(3).local().ListCollections().empty();
  }));
  StopNode(3);
  options_.leaving.clear();
  options_.nodes.pop_back();
  nodes_.pop_back();
  for (int i = 0; i < 3; ++i) {
    StopNode(i);
    StartNode(i);
    ASSERT_TRUE(AllReady());
  }
  for (int i = 0; i < 6; ++i) {
    const auto row = At(i % 3).Read("c" + std::to_string(i), "x", {});
    ASSERT_TRUE(row.ok()) << row.status().message();
    EXPECT_EQ(row.value()->vector[0], static_cast<float>(i));
  }
}

TEST_F(ClusterTest, NodesCanBeAddedAndLostOnesTakenOff) {
  StartAll(3);
  for (int i = 0; i < 8; ++i) {
    const std::string name = "c" + std::to_string(i);
    ASSERT_TRUE(At(i % 3).CreateCollection(Plain(name, 3)).ok());
    Row row;
    row.id = "x";
    row.vector = {static_cast<float>(i), 0};
    row.timestamp = Now();
    ASSERT_TRUE(At(0).Write(name, {row}, {}).ok());
  }
  Name(4);
  for (int i = 0; i < 3; ++i) {
    StopNode(i);
    StartNode(i);
    ASSERT_TRUE(Eventually([&] { return At(i).Ready(); }));
  }
  StartNode(3);
  const auto settled = [&](int node) {
    size_t there = 0;
    for (const CollectionInfo& info : At(node).ListCollections()) {
      if (info.moving || info.replicas.size() != 3) return size_t{0};
      there += Contains(info.replicas, "n4") ? 1 : 0;
    }
    return there;
  };
  ASSERT_TRUE(Eventually([&] { return settled(0) > 0; }));

  // The first one is lost with its disk, and nobody could prepare for it.
  StopNode(0);
  options_.nodes.erase(options_.nodes.begin());
  nodes_.erase(nodes_.begin());
  std::filesystem::rename(root_ / "0", root_ / "lost");
  for (int i = 0; i < 3; ++i) {
    std::filesystem::rename(root_ / std::to_string(i + 1),
                            root_ / std::to_string(i));
  }
  // The directories have moved, so this is a restart of all.
  for (int i = 0; i < 3; ++i) StopNode(i);
  for (int i = 0; i < 3; ++i) StartNode(i);
  ASSERT_TRUE(AllReady());
  ASSERT_TRUE(Eventually([&] { return settled(0) == 8; }));
  for (int i = 0; i < 8; ++i) {
    for (int node = 0; node < 3; ++node) {
      const auto row =
          At(node).Read("c" + std::to_string(i), "x", Consistency::kAll);
      ASSERT_TRUE(row.ok()) << row.status().message();
      ASSERT_TRUE(row.value().has_value());
      EXPECT_EQ(row.value()->vector[0], static_cast<float>(i));
    }
  }
}

TEST_F(ClusterTest, AMoveToALostNodeIsGivenUp) {
  StartAll(4);
  ASSERT_TRUE(At(0).CreateCollection(Plain("c", 3)).ok());
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(Put(i % 4, std::to_string(i), static_cast<float>(i)).ok());
  }
  // The one that has no copy is to get one, but is gone for good.
  const auto replicas = At(0).Describe("c").value().replicas;
  int without = 0;
  while (Contains(replicas, "n" + std::to_string(without + 1))) ++without;
  StopNode(without);
  const int other = without == 0 ? 1 : 0;
  CollectionChanges changes;
  changes.replication_factor = 4;
  ASSERT_TRUE(At(other).UpdateCollection("c", changes).ok());
  ASSERT_TRUE(
      Eventually([&] { return At(other).Describe("c").value().moving; }));
  ASSERT_TRUE(Put(other, "5", 55).ok());
  ASSERT_TRUE(Delete(other, "6").ok());
  options_.nodes.erase(options_.nodes.begin() + without);
  std::vector<int> left;
  for (int i = 0; i < 4; ++i) {
    if (i != without) left.push_back(i);
  }
  for (const int i : left) StopNode(i);
  for (size_t i = 0; i < left.size(); ++i) {
    ClusterOptions options = options_;
    options.node_id = options_.nodes[i].id;
    auto opened = ClusterCatalog::Open(options, Local(left[i]));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    nodes_[static_cast<size_t>(left[i])] = std::move(opened).value();
  }
  ASSERT_TRUE(AllReady());
  ASSERT_TRUE(Eventually([&] {
    const auto info = At(other).Describe("c");
    return info.ok() && !info.value().moving &&
           info.value().replicas.size() == 3;
  }));
  for (const int i : left) {
    EXPECT_EQ(Get(i, "5"), "55");
    EXPECT_EQ(Get(i, "6"), "-");
    EXPECT_EQ(Get(i, "19"), "19");
  }
  ASSERT_TRUE(Put(other, "7", 77, Consistency::kAll).ok());
}

TEST_F(ClusterTest, ReadyOnlyOnceItHasMetAMajority) {
  StartAll(3);
  for (int i = 0; i < 3; ++i) StopNode(i);
  StartNode(0);
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));
  EXPECT_FALSE(At(0).Ready());  // alone, however long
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
  const NodeAddress& node = options_.nodes[0];
  const auto ask = [&](const std::string& id, const std::string& key) {
    Peer peer({"x", id, node.host, node.port, key});
    return peer
        .Call(1, {}, Clock::now() + std::chrono::seconds(2),
              /*even_if_down=*/true)
        .status.message();
  };
  EXPECT_EQ(ask("n1", "secret"), "");
  EXPECT_NE(ask("n1", "wrong").find("wrong API key"), std::string::npos);
  EXPECT_NE(ask("n1", "").find("wrong API key"), std::string::npos);
  EXPECT_NE(ask("n2", "secret").find("belongs to node n1"), std::string::npos);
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
  EXPECT_EQ(stores[3]->Statistics("c").value().vectors_estimate, 300u);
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
  // How a collection is replicated is decided once.
  EXPECT_EQ(
      call(1, "PATCH", "/v1/collections/c", R"({"read_consistency":"quorum"})")
          .status,
      400);
  EXPECT_NE(call(1, "POST", "/v1/collections/c/search", R"({"vector":[1,2]})")
                .body.find("\"id\":\"x\""),
            std::string::npos);
  const std::string cluster = call(1, "GET", "/v1/cluster").body;
  EXPECT_NE(cluster.find(R"("enabled":true,"node_id":"n2")"),
            std::string::npos);
  EXPECT_EQ(call(1, "DELETE", "/v1/collections/c/docs/x").status, 200);
  EXPECT_EQ(call(0, "GET", "/v1/collections/c/docs/x").status, 404);
}

}  // namespace
}  // namespace aster::cluster
