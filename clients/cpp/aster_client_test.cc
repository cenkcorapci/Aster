#include "aster/client/aster_client.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "aster/cluster/cluster_catalog.h"
#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/http_server.h"
#include "aster/server/partitioned_store.h"

namespace aster::client {
namespace {

// An HTTP server in this process, on an ephemeral port.
class ClientTest : public ::testing::Test {
 protected:
  void SetUp() override {
    Catalog::Options options;
    options.data_dir = ::testing::TempDir() + "/aster_cpp_client";
    options.wal_sync = SyncPolicy::kNever;
    auto opened = Catalog::Open(options);
    ASSERT_TRUE(opened.ok());
    catalog_ = std::move(opened.value());
    Start();
  }
  void TearDown() override { Stop(); }

  void Start() {
    HttpServer::Options options;
    options.port = port_;
    server_ = std::make_unique<HttpServer>(options,
                                           ApiHandler(catalog_.get(), "key"));
    ASSERT_TRUE(server_->Listen().ok());
    port_ = server_->port();
    thread_ = std::thread([this] { server_->Serve(); });
  }
  void Stop() {
    if (!thread_.joinable()) return;
    server_->Stop();
    thread_.join();
    server_.reset();
  }

  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<HttpServer> server_;
  std::thread thread_;
  uint16_t port_ = 0;
};

TEST_F(ClientTest, RoundTrip) {
  Client client({.port = port_, .api_key = "key"});
  client.Health();
  Collection col = client.CreateCollection("cpp-client", 2, "l2");
  col.Upsert({.id = "a b",
              .vector = {1, 0.1f},
              .tags = {"x"},
              .timestamp = 9,
              .metadata = "say \"hi\"\n"});
  const std::vector<Document> batch = {{.id = "b", .vector = {0, 1}},
                                       {.id = "c", .vector = {5, 5}}};
  col.UpsertBatch(batch);

  const auto doc = col.Get("a b");
  ASSERT_TRUE(doc);
  EXPECT_EQ(doc->id, "a b");
  EXPECT_EQ(doc->vector, (std::vector<float>{1, 0.1f}));
  EXPECT_EQ(doc->tags, std::vector<std::string>{"x"});
  EXPECT_EQ(doc->timestamp, 9);
  EXPECT_EQ(doc->metadata, "say \"hi\"\n");

  const std::vector<float> query = {0, 0.9f};
  const auto hits = col.Search(query, {.top_k = 2});
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "b");
  EXPECT_NEAR(hits[0].score, -0.01, 1e-4);
  const auto tagged = col.Search(query, {.tags = {"x"}});
  ASSERT_EQ(tagged.size(), 1u);
  EXPECT_EQ(tagged[0].id, "a b");

  col.Flush();
  col.Delete("b");
  EXPECT_FALSE(col.Get("b"));
  col.Drop();
}

TEST_F(ClientTest, MetricsAndFailover) {
  Client client({.port = port_, .api_key = "key", .timeout_ms = 1000});
  EXPECT_NE(client.Metrics().find("aster_build_info"), std::string::npos);

  const std::string live = "http://127.0.0.1:" + std::to_string(port_);
  Client failed = Client::Builder()
                      .Urls({"http://127.0.0.1:1", live})
                      .ApiKey("key")
                      .TimeoutMs(1000)
                      .Build();
  failed.Health();

  // An HTTP error stays with the first address.
  Client open = Client::Builder()
                    .Urls({live, "http://127.0.0.1:1"})
                    .TimeoutMs(1000)
                    .Build();
  try {
    open.CreateCollection("cpp-no-key", 1);
    FAIL();
  } catch (const Error& e) {
    EXPECT_EQ(e.status(), 401);
  }
}

TEST_F(ClientTest, ReportsErrorsAndReconnects) {
  Client client({.port = port_, .api_key = "key"});
  try {
    client.OpenCollection("missing").Flush();
    FAIL();
  } catch (const Error& e) {
    EXPECT_EQ(e.status(), 404);
    EXPECT_STREQ(e.what(), "collection not found");
  }
  try {
    Client({.port = port_, .api_key = "wrong"}).CreateCollection("x", 2);
    FAIL();
  } catch (const Error& e) {
    EXPECT_EQ(e.status(), 401);
  }
  // A restarted server costs a reconnect, not an error.
  Stop();
  Start();
  client.Health();
  Stop();
  EXPECT_THROW(client.Health(), Error);
}

TEST_F(ClientTest, BuildersAndFutures) {
  const Client client =
      Client::Builder()
          .Url("http://localhost:" + std::to_string(port_) + "/")
          .ApiKey("key")
          .TimeoutMs(5000)
          .Build();
  const Collection col = client.NewCollection("cpp-builders")
                             .Dimension(2)
                             .Metric("l2")
                             .CreateAsync()
                             .get();
  std::vector<Document> docs;
  for (int i = 0; i < 40; ++i) {
    docs.push_back(Document::Builder("d" + std::to_string(i))
                       .Vector({static_cast<float>(i), 0})
                       .Tag(i % 2 == 0 ? "even" : "odd")
                       .Tag("all")
                       .Metadata("\xF0\x9F\x98\x80 \"\\\t")
                       .Build());
  }
  col.UpsertBatchAsync(docs).get();
  EXPECT_EQ(col.GetAsync("d3").get()->metadata, docs[3].metadata);

  std::vector<std::future<std::vector<Hit>>> found;
  for (const Document& d : docs)
    found.push_back(col.Query(d.vector).TopK(1).RunAsync());
  for (size_t i = 0; i < docs.size(); ++i)
    EXPECT_EQ(found[i].get().at(0).id, docs[i].id);

  const auto odd = col.Query({0, 0})
                       .Tag("all")
                       .Tag("odd")
                       .FastTags()
                       .TopK(2)
                       .EfSearch(64)
                       .Run();
  ASSERT_EQ(odd.size(), 2u);
  EXPECT_EQ(odd[0].id, "d1");
  EXPECT_EQ(odd[1].id, "d3");

  // The newest write wins.
  col.UpsertAsync(Document::Builder("d1").Vector({9, 9}).Timestamp(5).Build())
      .get();
  EXPECT_EQ(col.Get("d1")->vector, (std::vector<float>{1, 0}));
  for (const std::string id : {"pct%25", "\xC3\xBCn", "a+b", "x?y#z"}) {
    col.Upsert({.id = id, .vector = {1, 1}});
    EXPECT_EQ(col.Get(id)->id, id);
  }
  col.DeleteAsync("d1").get();
  EXPECT_FALSE(col.Get("d1"));

  // A batch is written as a whole or not at all.
  const std::vector<Document> bad = {{.id = "ok", .vector = {1, 0}},
                                     {.id = "bad", .vector = {1}}};
  EXPECT_THROW(col.UpsertBatch(bad), Error);
  EXPECT_FALSE(col.Get("ok"));
  EXPECT_THROW(col.Query({NAN, 0}).RunAsync().get(), Error);
  col.Drop();
}

TEST_F(ClientTest, ConfigurationAndManagement) {
  const Client client({.port = port_, .api_key = "key"});
  const Collection col = client.NewCollection("cpp-managed")
                             .Dimension(2)
                             .Metric("l2")
                             .HnswM(8)
                             .HnswEfConstruction(50)
                             .MaxVectors(5)
                             .MaxVectors(1)
                             .Create();
  CollectionInfo expected{.name = "cpp-managed",
                          .dimension = 2,
                          .metric = "l2",
                          .hnsw_m = 8,
                          .hnsw_ef_construction = 50,
                          .hnsw_ef_search = 64,
                          .max_vectors = 1};
  EXPECT_EQ(col.Info(), expected);
  const auto all = client.ListCollections();
  EXPECT_NE(std::find(all.begin(), all.end(), expected), all.end());

  col.Upsert({.id = "a", .vector = {1, 0}});
  try {
    col.Upsert({.id = "b", .vector = {0, 1}});
    ADD_FAILURE();
  } catch (const Error& e) {
    EXPECT_EQ(e.status(), 429);
  }
  expected.max_vectors = 0;
  expected.max_qps = 1000;
  expected.memory_budget_bytes = 100'000'000;
  expected.storage_quota_bytes = 1'000'000;
  expected.hnsw_ef_search = 100;
  EXPECT_EQ(col.Configure()
                .MaxVectors(0)
                .MaxQps(1000)
                .MemoryBudgetBytes(100'000'000)
                .StorageQuotaBytes(1'000'000)
                .HnswEfSearch(100)
                .Apply(),
            expected);
  EXPECT_EQ(col.InfoAsync().get(), expected);
  col.Upsert({.id = "b", .vector = {0, 1}});
  EXPECT_THROW(col.Configure().ApplyAsync().get(), Error);

  EXPECT_GE(client.FlushAll(), 1);
  EXPECT_EQ(col.Stats().buffered_documents, 0);
  col.Delete("a");
  col.Flush();
  col.CompactAsync().get();
  const CollectionStats stats = col.StatsAsync().get();
  EXPECT_EQ(stats.vectors, 1);
  EXPECT_EQ(stats.segments, 1);
  EXPECT_FALSE(stats.merge_pending);
  const ServerUsage usage = client.Usage();
  EXPECT_GE(usage.collections, 1);
  EXPECT_GE(usage.upserts, 2);
  col.DropAsync().get();
  EXPECT_THROW(col.Info(), Error);
}

std::vector<std::string> Ids(const Query& query) {
  std::vector<std::string> ids;
  for (const auto& [id, score] : query.Run()) ids.push_back(id);
  return ids;
}

TEST_F(ClientTest, NamedVectors) {
  using Strings = std::vector<std::string>;
  const Client client({.port = port_, .api_key = "key"});
  const Collection col =
      client.NewCollection("cpp-named")
          .Vector("title",
                  {.dimension = 2, .hnsw_m = 8, .hnsw_ef_construction = 50})
          .Vector("image", {.dimension = 3,
                            .metric = "l2",
                            .index = "ivf",
                            .encoding = "int8",
                            .ivf_lists = 2})
          .HnswEfSearch(90)
          .Create();
  CollectionInfo expected{
      .name = "cpp-named", .dimension = 5, .index = "", .encoding = ""};
  expected.vectors["title"] = {.dimension = 2,
                               .metric = "cosine",
                               .index = "hnsw",
                               .encoding = "float32",
                               .hnsw_m = 8,
                               .hnsw_ef_construction = 50,
                               .hnsw_ef_search = 90};
  expected.vectors["image"] = {.dimension = 3,
                               .metric = "l2",
                               .index = "ivf",
                               .encoding = "int8",
                               .ivf_lists = 2};
  EXPECT_EQ(col.Info(), expected);
  EXPECT_EQ(client.ListCollections(), std::vector<CollectionInfo>{expected});
  expected.vectors["image"].ivf_probes = 5;
  EXPECT_EQ(col.Configure().IvfProbes(5).Apply(), expected);

  const std::vector<Document> batch = {
      Document::Builder("both")
          .Vector("title", {1, 0.2f})
          .Vector("image", {1, 0, 0.2f})
          .Tag("x")
          .Build(),
      {.id = "title", .vectors = {{"title", {1, 0}}}},
      {.id = "image", .vectors = {{"image", {1, 0, 0}}}}};
  col.UpsertBatch(batch);
  col.Upsert({.id = "far",
              .tags = {"x"},
              .vectors = {{"title", {-1, 0}}, {"image", {-1, 0, 0}}}});
  const auto stored = col.Get("title");
  ASSERT_TRUE(stored);
  EXPECT_EQ(stored->vectors, batch[1].vectors);
  EXPECT_TRUE(stored->vector.empty());

  const Query title = col.Query("title", {1, 0});
  const Query near = Query(title).Vector("image", {1, 0, 0});
  const Query weighted = Query(near).Weight("image", 3).Fusion("score");
  for (const bool flushed : {false, true}) {
    if (flushed) col.Flush();
    EXPECT_EQ(Ids(title), (Strings{"title", "both", "far"}));
    EXPECT_EQ(Ids(Query(title).MinScore(0.9)), (Strings{"title", "both"}));
    const auto hits = near.RunAsync().get();
    ASSERT_EQ(hits.size(), 4u);
    EXPECT_EQ(hits[0].id, "both");
    EXPECT_EQ(hits[0].scores.size(), 2u);
    EXPECT_NEAR(hits[0].scores.at("image"), -0.04, 0.01);
    for (const Hit& hit : hits) {
      if (hit.id != "title") continue;
      EXPECT_EQ(hit.scores, (std::map<std::string, double>{{"title", 1}}));
    }
    EXPECT_EQ(Ids(weighted), (Strings{"both", "image", "far", "title"}));
    EXPECT_EQ(Ids(Query(weighted).Offset(1).TopK(1)), Strings{"image"});
    EXPECT_EQ(Ids(col.Like("both").Field("image").Probes(9)),
              (Strings{"image", "far"}));
    EXPECT_EQ(Ids(col.Like("both").Tag("x")), Strings{"far"});
  }
  const auto status = [](const auto& call) {
    try {
      call();
    } catch (const Error& e) {
      return e.status();
    }
    return 200;
  };
  EXPECT_EQ(status([&] { col.Like("nobody").Run(); }), 404);
  EXPECT_EQ(status([&] { col.Query({1, 0}).Run(); }), 400);
  // Mixing one vector and named ones is an error, not a guess.
  EXPECT_EQ(status([&] { col.Query({1, 0}).Vector("title", {1, 0}).Run(); }),
            400);
  const Document mixed{
      .id = "m", .vector = {1}, .vectors = {{"title", {1, 0}}}};
  EXPECT_EQ(status([&] { col.Upsert(mixed); }), 400);
  const auto metric =
      client.NewCollection("m").Metric("l2").Vector("a", {.dimension = 2});
  EXPECT_EQ(status([&] { metric.Create(); }), 400);
  EXPECT_EQ(status([&] { Query(title).MinScore(NAN).Run(); }), 0);
  col.Drop();
}

TEST_F(ClientTest, Columns) {
  using Strings = std::vector<std::string>;
  using std::chrono::seconds;
  const Client client({.port = port_, .api_key = "key"});
  const ColumnSettings title{.type = "string",
                             .search = true,
                             .tokenizer = "word",
                             .stemmer = "english",
                             .stopwords = {"_english_"},
                             .lowercase = true,
                             .fold_accents = true,
                             .turkish = false,
                             .min_length = 1,
                             .max_length = 40,
                             .k1 = 1.5,
                             .b = 0.5};
  const Collection col = client.NewCollection("cpp-columns")
                             .Dimension(2)
                             .Metric("l2")
                             .Column("title", title)
                             .Column("price", "float")
                             .Column("stock", "int")
                             .Column("debt", "bignumber")
                             .Column("brand", "string")
                             .Column("extra", "json")
                             .Column("terms", "sparse")
                             .Ttl(seconds(3600))
                             .Create();
  const CollectionInfo info = col.Info();
  EXPECT_EQ(info.columns.at("title"), title);
  EXPECT_EQ(info.columns.at("price"), ColumnSettings{.type = "float"});
  EXPECT_EQ(info.ttl_seconds, 3600);
  EXPECT_EQ(info.virtual_nodes, 1u);

  Document a =
      Document::Builder("a")
          .Vector({1, 0})
          .Column("title", "The \"desk\" lamps \xC3\xBC")
          .Column("price", 9.1)
          .Column("stock", 9007199254740993)
          .Column("debt", "0.10")
          .Column("brand", "acme")
          .Column("extra", RawJson{R"({"k":[1,null,"\"",1e2,true],"o":{}})"})
          .Column("terms",
                  SparseVector{{7, 1.5f}, {3, 0.5f}, {4294967295u, 1.0f}})
          .Build();
  col.Upsert(a);
  const std::vector<Document> batch = {
      {.id = "b",
       .vector = {2, 0},
       .columns = {{"title", "Lamp"}, {"price", 20}, {"brand", "acme"}},
       .ttl = seconds(0)},
      {.id = "c",
       .vector = {3, 0},
       .columns = {{"title", "chair"}, {"price", 15.0}, {"brand", "other"}}},
      {.id = "d",
       .vector = {4, 0},
       .columns = {{"terms", SparseVector{{3, 2.0f}}}}}};
  col.UpsertBatch(batch);
  const Document got = *col.Get("a");
  a.columns["debt"] = "0.1";
  EXPECT_EQ(got.columns, a.columns);
  EXPECT_EQ(got.expires_at / 1'000'000 - got.timestamp / 1'000'000, 3600);
  EXPECT_EQ(col.Get("b")->expires_at, 0);
  EXPECT_EQ(col.Get("b")->columns.at("price").Float(), 20);

  const Query near = col.Query({1, 0});
  EXPECT_EQ(Ids(col.Match("title", "the lamp")).size(), 2u);
  EXPECT_EQ(Ids(col.Match("title", "desk lamp", {.all = true})), Strings{"a"});
  EXPECT_EQ(Ids(col.Match("terms", SparseVector{{3, 1.0f}})),
            (Strings{"d", "a"}));
  const auto both =
      Query(near).Match("title", "chair", {.weight = 3}).Weight(0.5).Run();
  EXPECT_EQ(both.at(0).id, "c");
  EXPECT_EQ(both[0].scores.size(), 2u);
  const auto where = [&](const Condition& condition) {
    return Ids(Query(near).Where(condition));
  };
  const Column price("price"), brand("brand");
  EXPECT_EQ(where(price < 16), (Strings{"a", "c"}));
  EXPECT_EQ(where(price > 9.1 && price <= 20 && brand == "acme"), Strings{"b"});
  EXPECT_EQ(where(brand == "other" || brand == nullptr), (Strings{"c", "d"}));
  EXPECT_EQ(where((brand == "other" || brand == "acme") && price >= 15),
            (Strings{"b", "c"}));
  EXPECT_EQ(where(brand != nullptr && brand.NotIn({"other"})),
            (Strings{"a", "b"}));
  EXPECT_EQ(where(brand.In({"other", "x"})), Strings{"c"});
  EXPECT_EQ(where(Column("title").StartsWith("La") ||
                  Column("title").Contains("\"desk")),
            (Strings{"a", "b"}));
  EXPECT_EQ(where(Column("stock") == 9007199254740993), Strings{"a"});
  EXPECT_EQ(where(Column("stock") == 9007199254740992), Strings{});
  EXPECT_THROW(price < 1 && price < 2, Error);
  EXPECT_EQ(Ids(Query(near).SortBy({"-price"})), (Strings{"b", "c", "a", "d"}));
  EXPECT_EQ(Ids(Query(near).SortBy({"-price"}).Candidates(2)),
            (Strings{"b", "a"}));

  const auto groups = Query(near)
                          .GroupBy("brand", 2)
                          .Aggregate("n", "count")
                          .Aggregate("cheapest", "min", "price")
                          .Select({"price"})
                          .RunGroupsAsync()
                          .get();
  ASSERT_EQ(groups.size(), 3u);
  EXPECT_EQ(groups[0].value, "acme");
  ASSERT_EQ(groups[0].hits.size(), 2u);
  EXPECT_EQ(groups[0].hits[1].id, "b");
  EXPECT_EQ(groups[0].hits[0].columns, (Values{{"price", 9.1}}));
  EXPECT_EQ(groups[0].count, 2);
  EXPECT_EQ(groups[0].aggregates, (Values{{"n", 2}, {"cheapest", 9.1}}));
  EXPECT_TRUE(groups[2].value.IsNull());
  EXPECT_TRUE(near.RunGroups().empty());

  EXPECT_EQ(col.Configure().Ttl(seconds(0)).Apply().ttl_seconds, 0);
  col.Upsert({.id = "e", .vector = {9, 9}, .ttl = seconds(1)});
  EXPECT_TRUE(col.Get("e"));
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  EXPECT_FALSE(col.Get("e"));
  col.Drop();

  const Collection texts = client.NewCollection("cpp-texts")
                               .Column("body", {.type = "text", .search = true})
                               .Create();
  texts.Upsert({.id = "1", .columns = {{"body", "hello world"}}});
  EXPECT_EQ(Ids(texts.Match("body", "WORLD")), Strings{"1"});
  EXPECT_EQ(texts.Info().dimension, 0u);
  EXPECT_TRUE(texts.Get("1")->vector.empty());
  texts.Drop();
}

TEST_F(ClientTest, Queries) {
  const Client client = Client::Builder()
                            .Url("http://127.0.0.1:" + std::to_string(port_))
                            .ApiKey("key")
                            .Name("cpp tests")
                            .Build();
  const Collection col = client.NewCollection("cpp-queries")
                             .Column("t", {.type = "text", .search = true})
                             .Create();
  std::vector<Document> docs(5000);
  for (size_t i = 0; i < docs.size(); ++i) {
    docs[i].id = std::to_string(i);
    docs[i].columns["t"] = "one two three";
  }
  col.UpsertBatch(docs);
  EXPECT_TRUE(client.Queries("nobody").empty());
  EXPECT_THROW(client.StopQuery("nothing"), Error);
  std::atomic<int> stopped{0};
  std::atomic<bool> done{false};
  std::thread searching([&] {
    while (!done) {
      try {
        col.Match("t", "one two").TopK(1000).Run();
      } catch (const Error& e) {
        EXPECT_EQ(e.status(), 499);
        ++stopped;
      }
    }
  });
  bool seen = false;
  for (int i = 0; i < 20000 && !(seen && stopped > 0); ++i) {
    for (const RunningQuery& query : client.Queries()) {
      seen = true;
      EXPECT_EQ(query.client, "cpp tests");
      EXPECT_EQ(query.collection, "cpp-queries");
    }
    client.StopQueries("cpp tests");
  }
  done = true;
  searching.join();
  EXPECT_TRUE(seen);
  EXPECT_GT(stopped, 0);
  col.Drop();
}

TEST_F(ClientTest, MetricsIndexesAndEncodings) {
  const Client client({.port = port_, .api_key = "key"});
  const struct {
    std::string metric, index, encoding;
    double best;
  } kinds[] = {{"cosine", "hnsw", "float32", 1}, {"l2", "hnsw", "binary", 0},
               {"l1", "ivf", "float16", 0},      {"l2", "flat", "int10", 0},
               {"dot", "flat", "int8", 5},       {"hamming", "hnsw", "", 0},
               {"jaccard", "flat", "", 1}};
  for (const auto& [metric, index, encoding, best] : kinds) {
    SCOPED_TRACE(metric);
    CollectionBuilder builder =
        client.NewCollection("cpp-" + metric + encoding).Dimension(4);
    builder.Metric(metric).Index(index);
    const bool bits = encoding.empty();
    if (!bits) builder.Encoding(encoding);
    if (index == "ivf") builder.IvfLists(2).IvfProbes(1);
    const Collection col = builder.Create();
    std::vector<float> a = {1, 2, 0, 0}, b = {-1, 2, 0, 0};
    if (bits) a = {1, 1, 0, 0}, b = {1, 1, 1, 0};
    col.Upsert({.id = "a", .vector = a});
    col.Upsert({.id = "b", .vector = b});
    col.Flush();

    const CollectionInfo info = col.Info();
    EXPECT_EQ(info.metric, metric);
    EXPECT_EQ(info.index, index);
    EXPECT_EQ(info.encoding, bits ? "bits" : encoding);
    EXPECT_EQ(info.ivf_lists, index == "ivf" ? 2u : 0u);
    EXPECT_EQ(info.ivf_probes, index == "ivf" ? 1u : 0u);
    EXPECT_TRUE(info.vectors.empty());

    const auto hits = col.Search(a, {.probes = 2});
    ASSERT_FALSE(hits.empty());
    EXPECT_EQ(hits[0].id, "a");
    EXPECT_TRUE(hits[0].scores.empty());
    // One bit per value is too coarse to check the score.
    if (encoding != "binary") EXPECT_NEAR(hits[0].score, best, 0.1);
    EXPECT_EQ(Ids(col.Like("a")), std::vector<std::string>{"b"});
    EXPECT_EQ(Ids(col.Query(a).Offset(1)), std::vector<std::string>{"b"});
    col.Drop();
  }
}

TEST(CollectionInfoTest, ReadsWhatOtherServersReport) {
  const auto read = [](const char* text) {
    return detail::ReadInfo(*detail::JsonParser::Parse(text));
  };
  const CollectionInfo old =
      read(R"({"name":"a","dimension":2,"metric":"l2"})");
  EXPECT_EQ(old, (CollectionInfo{.name = "a", .dimension = 2, .metric = "l2"}));
  EXPECT_EQ(old.index, "hnsw");
  const CollectionInfo odd = read(
      R"({"name":"b","index":"new","vectors":{"t":{},"u":{"metric":"x"}}})");
  EXPECT_EQ(odd.index, "new");
  EXPECT_EQ(odd.encoding, "");
  EXPECT_EQ(odd.vectors.at("u").metric, "x");
  EXPECT_EQ(odd.vectors.at("t"), VectorSettings{});
}

// A cluster of one node answers like a larger one.
TEST(ClusterTest, SetsReplicationAndConsistency) {
  const std::string dir = ::testing::TempDir() + "/aster_cpp_client_cluster";
  std::filesystem::remove_all(dir);
  Catalog::Options local;
  local.data_dir = dir;
  cluster::ClusterOptions options;
  options.node_id = "n1";
  options.host = "127.0.0.1";
  options.address = "127.0.0.1:" + std::to_string(20000 + ::getpid() % 10000);
  options.datacenter = "west";
  options.rack = "rack1";
  options.gossip_interval_ms = 25;
  options.key = "key";
  auto node = cluster::ClusterCatalog::Open(options, local);
  ASSERT_TRUE(node.ok()) << node.status().message();
  PartitionedStore parts(std::move(node).value());
  HttpServer server({.port = 0}, ApiHandler(&parts, "key"));
  ASSERT_TRUE(server.Listen().ok());
  std::thread serving([&] { server.Serve(); });
  {
    ClientOptions to{.port = server.port(), .api_key = "key"};
    const Client client(to);
    for (int i = 0; i < 500 && !client.Cluster().nodes.at(0).ready; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const ClusterState state = client.Cluster();
    EXPECT_TRUE(state.enabled && state.nodes.at(0).ready && state.nodes[0].up);
    EXPECT_EQ(state.node_id, "n1");
    EXPECT_EQ(state.nodes.at(0).datacenter, "west");
    EXPECT_EQ(state.nodes.at(0).rack, "rack1");
    EXPECT_TRUE(state.nodes.at(0).voter);
    EXPECT_THROW(client.RemoveNode("missing"), Error);
    const Collection col = client.NewCollection("c")
                               .Dimension(2)
                               .Datacenters({{"west", 1}})
                               .WriteConsistency("each_quorum")
                               .ReadConsistency("local_quorum")
                               .VirtualNodes(1)
                               .Create();
    CollectionInfo info = col.Info();
    EXPECT_EQ(info.replication_factor, 1u);
    EXPECT_EQ(info.write_consistency, "each_quorum");
    EXPECT_EQ(info.read_consistency, "local_quorum");
    EXPECT_EQ(info.replicas, std::vector<std::string>{"n1"});
    EXPECT_EQ(info.datacenters.at("west"), 1u);
    const Collection careful = col.WithConsistency("local_one");
    careful.Upsert({.id = "a", .vector = {1, 0}});
    EXPECT_EQ(careful.Get("a")->id, "a");
    EXPECT_EQ(careful.Query({1, 0}).Run().at(0).id, "a");
    careful.Delete("a");
    EXPECT_FALSE(careful.Get("a"));
    EXPECT_THROW(col.WithConsistency("most").Get("a"), Error);
    info = col.Configure().VirtualNodes(2).ReadConsistency("local_one").Apply();
    EXPECT_EQ(info.resizing_to.value_or(info.virtual_nodes), 2u);
    EXPECT_EQ(info.read_consistency, "local_one");
  }
  server.Stop();
  serving.join();
}

TEST(HitTest, UnpacksIntoIdAndScore) {
  Hit hit{"a", 0.5, {{"title", 1}}};
  auto& [id, score] = hit;
  id = "b";
  EXPECT_EQ(hit.id, "b");
  const auto [moved, same] = std::move(hit);
  EXPECT_EQ(moved, "b");
  EXPECT_EQ(same, 0.5);
}

TEST(ClientBuilderTest, ChecksTheUrl) {
  for (const char* url :
       {"localhost:8080", "ftp://x", "http://", "http://x:y", "http://x:99999",
        "http://a@b", "http://a b", "http://a\r\nb"}) {
    EXPECT_THROW(Client::Builder().Url(url).Build(), Error) << url;
  }
  EXPECT_NO_THROW(Client::Builder().Url("http://[::1]:80/base/").Build());
  EXPECT_THROW(Client::Builder().ApiKey("a\r\nb").Build(), Error);
  EXPECT_THROW(Client::Builder().Url("https://x").Build(),
               Error);  // built without TLS
}

TEST(JsonTest, ReadsWhatAProxyMaySend) {
  using detail::JsonParser;
  const auto json = JsonParser::Parse(
      " { \"a\" : [ 1.5e1 , {\"b\":null}, true ], "
      "\"s\":\"\\ud83d\\ude00\\u00fc\\/\" } ");
  ASSERT_TRUE(json);
  EXPECT_EQ(json->Find("a")->items[0].Number(), 15);
  EXPECT_EQ(json->String("s"), "\xF0\x9F\x98\x80\xC3\xBC/");
  for (const char* bad : {"", "{", "[1 2]", "[1,", "{\"a\"}", "tru", "\"\\u12",
                          "1 2", "\"\\ud83d\\u0041\""}) {
    EXPECT_FALSE(JsonParser::Parse(bad)) << bad;
  }
  EXPECT_FALSE(JsonParser::Parse(std::string(100'000, '[')));
}

}  // namespace
}  // namespace aster::client
