#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/http_server.h"
#include "aster/server/json.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/vector_index.h"
#endif

namespace aster {
namespace {

std::string TempDir(const char* name) {
  std::string path = std::string(::testing::TempDir()) + "/" + name;
  std::filesystem::remove_all(path);
  return path;
}

std::vector<float> MakeUnitVector(uint32_t dim, uint32_t seed) {
  std::vector<float> v(dim);
  double norm2 = 0.0;
  for (uint32_t i = 0; i < dim; ++i) {
    // Deterministic pseudo-random in [-1, 1].
    const uint32_t x = (seed * 1664525u + i * 1013904223u);
    v[i] = static_cast<float>((x % 2001) / 1000.0 - 1.0);
    norm2 += static_cast<double>(v[i]) * v[i];
  }
  const float inv =
      norm2 > 0.0 ? static_cast<float>(1.0 / std::sqrt(norm2)) : 1.0f;
  for (float& x : v) x *= inv;
  return v;
}

std::string VectorJson(const std::vector<float>& v) {
  std::ostringstream os;
  os << '[';
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) os << ',';
    os << v[i];
  }
  os << ']';
  return os.str();
}

TEST(Json, RoundTripBasics) {
  const std::string body =
      R"({"dimension":3,"metric":"cosine","vector":[1.0, 2.5, -3],"tags":["a","b"]})";
  EXPECT_EQ(json::GetInt(body, "dimension").value_or(0), 3);
  EXPECT_EQ(json::GetString(body, "metric").value_or(""), "cosine");
  auto v = json::GetFloatArray(body, "vector");
  ASSERT_TRUE(v);
  ASSERT_EQ(v->size(), 3u);
  EXPECT_FLOAT_EQ((*v)[1], 2.5f);
  auto tags = json::GetStringArray(body, "tags");
  ASSERT_TRUE(tags);
  ASSERT_EQ(tags->size(), 2u);
  EXPECT_EQ((*tags)[0], "a");
}

TEST(Catalog, CreateUpsertSearchPersist) {
  const std::string dir = TempDir("aster_catalog");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok()) << cat.status().message();

  CollectionInfo info;
  info.name = "products";
  info.dimension = 2;
  info.metric = Metric::kL2;
  ASSERT_TRUE(cat.value()->CreateCollection(info).ok());

  Row row;
  row.id = "a";
  row.vector = {1.0f, 0.0f};
  row.timestamp = 1;
  row.tags = {"hot"};
  ASSERT_TRUE(cat.value()->Upsert("products", row).ok());

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 5;
  auto hits = cat.value()->Search("products", req);
  ASSERT_TRUE(hits.ok());
  ASSERT_FALSE(hits.value().empty());
  EXPECT_EQ(hits.value()[0].id, "a");

  ASSERT_TRUE(cat.value()->Flush("products").ok());
  cat.value().reset();

  auto reopened = Catalog::Open(opt);
  ASSERT_TRUE(reopened.ok());
  ASSERT_TRUE(reopened.value()->GetCollection("products").has_value());
  auto got = reopened.value()->Get("products", "a");
  ASSERT_TRUE(got.ok());
  ASSERT_TRUE(got.value().has_value());
  EXPECT_EQ(got.value()->id, "a");
}

#if ASTER_ENABLE_HNSW
TEST(Catalog, FlushBuildsHnswSynchronously) {
  const std::string dir = TempDir("aster_catalog_hnsw_flush");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());

  CollectionInfo info;
  info.name = "bench";
  info.dimension = 4;
  info.metric = Metric::kCosine;
  ASSERT_TRUE(cat.value()->CreateCollection(info).ok());

  for (int i = 0; i < 16; ++i) {
    Row row;
    row.id = "d" + std::to_string(i);
    row.vector = MakeUnitVector(4, static_cast<uint32_t>(i));
    row.timestamp = static_cast<Timestamp>(i + 1);
    ASSERT_TRUE(cat.value()->Upsert("bench", row).ok());
  }
  ASSERT_TRUE(cat.value()->Flush("bench").ok());

  const std::string hnsw_path = dir + "/bench/index/seg_000001.hnsw";
  EXPECT_EQ(access(hnsw_path.c_str(), F_OK), 0);

  SearchRequest req;
  req.vector = MakeUnitVector(4, 99);
  req.top_k = 3;
  req.ef_search = 64;
  auto hits = cat.value()->Search("bench", req);
  ASSERT_TRUE(hits.ok());
  ASSERT_FALSE(hits.value().empty());
}

TEST(Catalog, HnswParamsPersistAndApply) {
  const std::string dir = TempDir("aster_catalog_hnsw_params");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());

  CollectionInfo info;
  info.name = "bench";
  info.dimension = 4;
  info.metric = Metric::kCosine;
  info.hnsw_m = 16;
  info.hnsw_ef_construction = 200;
  info.hnsw_ef_search_default = 128;
  ASSERT_TRUE(cat.value()->CreateCollection(info).ok());

  auto got = cat.value()->GetCollection("bench");
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(got->hnsw_m, 16u);
  EXPECT_EQ(got->hnsw_ef_construction, 200u);
  EXPECT_EQ(got->hnsw_ef_search_default, 128u);

  cat.value().reset();
  auto reopened = Catalog::Open(opt);
  ASSERT_TRUE(reopened.ok());
  got = reopened.value()->GetCollection("bench");
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(got->hnsw_m, 16u);
  EXPECT_EQ(got->hnsw_ef_construction, 200u);
  EXPECT_EQ(got->hnsw_ef_search_default, 128u);
}

TEST(Catalog, RecallGateThroughDbPath) {
  const std::string dir = TempDir("aster_catalog_recall_gate");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  opt.memtable_flush_bytes = 1 << 20;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());

  constexpr uint32_t kDim = 32;
  constexpr uint32_t kBase = 512;
  constexpr uint32_t kQuery = 32;
  constexpr uint32_t kTopK = 10;
  constexpr uint32_t kEfSearch = 128;
  constexpr float kRecallFloor = 0.95f;

  CollectionInfo info;
  info.name = "recall";
  info.dimension = kDim;
  info.metric = Metric::kCosine;
  info.hnsw_m = 16;
  info.hnsw_ef_construction = 128;
  info.hnsw_ef_search_default = kEfSearch;
  ASSERT_TRUE(cat.value()->CreateCollection(info).ok());

  std::vector<std::vector<float>> corpus;
  corpus.reserve(kBase);
  std::vector<IndexEntry> exact_entries;
  exact_entries.reserve(kBase);
  for (uint32_t i = 0; i < kBase; ++i) {
    corpus.push_back(MakeUnitVector(kDim, i));
    Row row;
    row.id = "b" + std::to_string(i);
    row.vector = corpus.back();
    row.timestamp = static_cast<Timestamp>(i + 1);
    exact_entries.push_back({row.id, corpus.back()});
    ASSERT_TRUE(cat.value()->Upsert("recall", row).ok());
  }
  ASSERT_TRUE(cat.value()->Flush("recall").ok());

  auto exact = BuildExactIndex(Metric::kCosine, std::move(exact_entries));

  float sum_recall = 0.0f;
  for (uint32_t q = 0; q < kQuery; ++q) {
    const auto query = MakeUnitVector(kDim, 1000u + q);
    SearchRequest req;
    req.vector = query;
    req.top_k = kTopK;
    req.ef_search = kEfSearch;
    auto approx = cat.value()->Search("recall", req);
    ASSERT_TRUE(approx.ok());
    auto truth = exact->Search(query, kTopK, /*ef_search=*/0);

    std::unordered_set<std::string> truth_ids;
    for (const auto& h : truth) truth_ids.insert(h.id);
    size_t hits = 0;
    for (const auto& h : approx.value()) {
      if (truth_ids.count(h.id) != 0) ++hits;
    }
    sum_recall +=
        static_cast<float>(hits) / static_cast<float>(truth_ids.size());
  }
  const float mean_recall = sum_recall / static_cast<float>(kQuery);
  EXPECT_GE(mean_recall, kRecallFloor) << "mean recall@10=" << mean_recall;
}
#endif

TEST(Catalog, DropCollectionDeletesDataDirectory) {
  const std::string dir = TempDir("aster_catalog_drop");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());

  CollectionInfo info;
  info.name = "ephemeral";
  info.dimension = 2;
  info.metric = Metric::kL2;
  ASSERT_TRUE(cat.value()->CreateCollection(info).ok());

  Row row;
  row.id = "a";
  row.vector = {1.0f, 0.0f};
  row.timestamp = 1;
  ASSERT_TRUE(cat.value()->Upsert("ephemeral", row).ok());
  ASSERT_TRUE(cat.value()->Flush("ephemeral").ok());

  const std::string col_dir = dir + "/ephemeral";
  EXPECT_EQ(access(col_dir.c_str(), F_OK), 0);
  EXPECT_EQ(access((col_dir + "/seg_000001.ast").c_str(), F_OK), 0);

  ASSERT_TRUE(cat.value()->DropCollection("ephemeral").ok());
  EXPECT_NE(access(col_dir.c_str(), F_OK), 0);
  EXPECT_FALSE(cat.value()->GetCollection("ephemeral").has_value());
}

TEST(Catalog, DropThatACrashInterruptedStaysDone) {
  const std::string dir = TempDir("aster_catalog_drop_crash");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  CollectionInfo info;
  info.dimension = 2;
  {
    auto cat = Catalog::Open(opt);
    ASSERT_TRUE(cat.ok());
    for (const char* name : {"gone", "kept"}) {
      info.name = name;
      ASSERT_TRUE(cat.value()->CreateCollection(info).ok());
    }
  }
  // The crash came after the marker and before the catalog was written.
  std::ofstream(dir + "/gone/DROPPED").close();
  for (int start = 0; start < 3; ++start) {
    auto cat = Catalog::Open(opt);
    ASSERT_TRUE(cat.ok());
    EXPECT_FALSE(cat.value()->GetCollection("gone").has_value()) << start;
    EXPECT_TRUE(cat.value()->GetCollection("kept").has_value());
    EXPECT_NE(access((dir + "/gone").c_str(), F_OK), 0);
  }
  // Without any catalog, the marked directory still goes: a new collection of
  // that name must not inherit the marker.
  ASSERT_EQ(::mkdir((dir + "/gone").c_str(), 0755), 0);
  std::ofstream(dir + "/gone/DROPPED").close();
  ASSERT_EQ(::remove((dir + "/CATALOG").c_str()), 0);
  ASSERT_TRUE(Catalog::Open(opt).ok());
  EXPECT_NE(access((dir + "/gone").c_str(), F_OK), 0);
}

TEST(HttpApi, EndToEndLocalhost) {
  const std::string dir = TempDir("aster_http");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());

  ApiHandler handler(cat.value().get(), "test-key");
  HttpServer::Options hop;
  hop.host = "127.0.0.1";
  hop.port = 0;  // ephemeral — bind 0 then getsockname
  // Our Listen uses options_.port; port 0 is fine for bind.
  HttpServer server(hop, handler);
  ASSERT_TRUE(server.Listen().ok());
  const uint16_t port = server.port();
  ASSERT_GT(port, 0);

  std::thread th([&] { server.Serve(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  auto http = [&](const std::string& method, const std::string& path,
                  const std::string& body) {
    // Use ApiHandler directly for deterministic unit coverage of routes;
    // socket path exercised via Listen success + one raw connect below.
    HttpRequest req;
    req.method = method;
    req.path = path;
    req.body = body;
    req.api_key = "test-key";
    return handler.Handle(req);
  };

  auto created = http("PUT", "/v1/collections/demo",
                      R"({"dimension":2,"metric":"cosine"})");
  EXPECT_EQ(created.status, 201);

  auto upserted = http("PUT", "/v1/collections/demo/docs/d1",
                       R"({"vector":[1.0,0.0],"tags":["x"],"timestamp":1})");
  EXPECT_EQ(upserted.status, 200);

  auto searched = http("POST", "/v1/collections/demo/search",
                       R"({"vector":[1.0,0.0],"top_k":3})");
  EXPECT_EQ(searched.status, 200);
  EXPECT_NE(searched.body.find("d1"), std::string::npos);

  auto usage = http("GET", "/v1/usage", "");
  EXPECT_EQ(usage.status, 200);
  EXPECT_NE(usage.body.find("upserts"), std::string::npos);

  auto denied = handler.Handle(HttpRequest{"GET", "/v1/usage", "", "", "bad"});
  EXPECT_EQ(denied.status, 401);

  auto health = handler.Handle(HttpRequest{"GET", "/health", "", "", ""});
  EXPECT_EQ(health.status, 200);

  auto drained = http("POST", "/v1/admin/drain", "");
  EXPECT_EQ(drained.status, 200);
  EXPECT_NE(drained.body.find("drained"), std::string::npos);

  server.Stop();
  th.join();
}

class HighDimTest : public ::testing::TestWithParam<uint32_t> {};

TEST_P(HighDimTest, CatalogUpsertSearchFlushReopen) {
  const uint32_t dim = GetParam();
  const std::string dir = TempDir(("aster_dim_" + std::to_string(dim)).c_str());
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok()) << cat.status().message();

  CollectionInfo info;
  info.name = "d" + std::to_string(dim);
  info.dimension = dim;
  info.metric = Metric::kCosine;
  ASSERT_TRUE(cat.value()->CreateCollection(info).ok());

  const auto target = MakeUnitVector(dim, /*seed=*/7);
  auto decoy = MakeUnitVector(dim, /*seed=*/99);
  // Guarantee decoy is not identical/near-identical to the query (dim=1
  // cosine).
  if (dim == 1) {
    decoy[0] = -target[0];
  } else {
    decoy[0] = -decoy[0];
  }
  {
    Row row;
    row.id = "target";
    row.vector = target;
    row.timestamp = 1;
    ASSERT_TRUE(cat.value()->Upsert(info.name, std::move(row)).ok());
  }
  {
    Row row;
    row.id = "decoy";
    row.vector = decoy;
    row.timestamp = 2;
    ASSERT_TRUE(cat.value()->Upsert(info.name, std::move(row)).ok());
  }

  SearchRequest req;
  req.vector = target;
  req.top_k = 2;
  auto hits = cat.value()->Search(info.name, req);
  ASSERT_TRUE(hits.ok()) << hits.status().message();
  ASSERT_GE(hits.value().size(), 1u);
  EXPECT_EQ(hits.value()[0].id, "target");

  ASSERT_TRUE(cat.value()->Flush(info.name).ok());
  cat.value().reset();

  auto reopened = Catalog::Open(opt);
  ASSERT_TRUE(reopened.ok()) << reopened.status().message();
  auto got = reopened.value()->Get(info.name, "target");
  ASSERT_TRUE(got.ok());
  ASSERT_TRUE(got.value().has_value());
  ASSERT_EQ(got.value()->vector.size(), dim);
  EXPECT_FLOAT_EQ(got.value()->vector[0], target[0]);
  EXPECT_FLOAT_EQ(got.value()->vector[dim - 1], target[dim - 1]);

  hits = reopened.value()->Search(info.name, req);
  ASSERT_TRUE(hits.ok());
  ASSERT_GE(hits.value().size(), 1u);
  EXPECT_EQ(hits.value()[0].id, "target");
}

TEST_P(HighDimTest, HttpApiUpsertSearch) {
  const uint32_t dim = GetParam();
  const std::string dir =
      TempDir(("aster_http_dim_" + std::to_string(dim)).c_str());
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());

  const std::string coll = "c" + std::to_string(dim);
  auto created = handler.Handle(HttpRequest{
      "PUT", "/v1/collections/" + coll, "",
      "{\"dimension\":" + std::to_string(dim) + ",\"metric\":\"cosine\"}", ""});
  ASSERT_EQ(created.status, 201) << created.body;

  const auto vec = MakeUnitVector(dim, /*seed=*/3);
  const std::string body =
      std::string("{\"vector\":") + VectorJson(vec) + ",\"timestamp\":1}";
  auto upserted = handler.Handle(HttpRequest{
      "PUT", "/v1/collections/" + coll + "/docs/doc1", "", body, ""});
  ASSERT_EQ(upserted.status, 200) << upserted.body;

  const std::string search_body =
      std::string("{\"vector\":") + VectorJson(vec) + ",\"top_k\":5}";
  auto searched = handler.Handle(HttpRequest{
      "POST", "/v1/collections/" + coll + "/search", "", search_body, ""});
  ASSERT_EQ(searched.status, 200) << searched.body;
  EXPECT_NE(searched.body.find("doc1"), std::string::npos);
}

INSTANTIATE_TEST_SUITE_P(DimensionsUpTo4096, HighDimTest,
                         ::testing::Values(1u, 128u, 384u, 768u, 1536u, 3072u,
                                           4096u));

TEST(HttpApi, RejectsOversizedDimensionAndBadDocId) {
  const std::string dir = TempDir("aster_http_sec");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());

  auto huge = handler.Handle(
      HttpRequest{"PUT", "/v1/collections/big", "",
                  R"({"dimension":99999,"metric":"cosine"})", ""});
  EXPECT_EQ(huge.status, 400);

  auto created = handler.Handle(HttpRequest{
      "PUT", "/v1/collections/ok", "", R"({"dimension":2,"metric":"l2"})", ""});
  ASSERT_EQ(created.status, 201);

  auto bad_id =
      handler.Handle(HttpRequest{"PUT", "/v1/collections/ok/docs/..", "",
                                 R"({"vector":[1,0],"timestamp":1})", ""});
  EXPECT_EQ(bad_id.status, 400);

  auto bad_topk =
      handler.Handle(HttpRequest{"POST", "/v1/collections/ok/search", "",
                                 R"({"vector":[1,0],"top_k":100000})", ""});
  EXPECT_EQ(bad_topk.status, 400);
}

TEST(Json, UnescapesStringsAndRoundTripsControlChars) {
  const std::string body =
      R"({"s":"line1\nline2\t\"q\" \u00e9 \ud83d\ude00","a":["x\ny","z"]})";
  auto s = json::GetString(body, "s");
  ASSERT_TRUE(s.has_value());
  EXPECT_EQ(*s, "line1\nline2\t\"q\" \xC3\xA9 \xF0\x9F\x98\x80");
  auto a = json::GetStringArray(body, "a");
  ASSERT_TRUE(a.has_value());
  ASSERT_EQ(a->size(), 2u);
  EXPECT_EQ((*a)[0], "x\ny");
  EXPECT_EQ(json::Escape(std::string("a\x01"
                                     "b")),
            "a\\u0001b");
}

TEST(Json, GetNumberAndMissingKeys) {
  EXPECT_FALSE(json::GetString("{}", "missing").has_value());
  EXPECT_FALSE(json::GetInt("{}", "n").has_value());
  auto num = json::GetNumber(R"({"x":2.5})", "x");
  ASSERT_TRUE(num.has_value());
  EXPECT_DOUBLE_EQ(*num, 2.5);
}

TEST(Json, EscapeAndStringArray) {
  EXPECT_EQ(json::Escape("\t"), "\\t");
  auto arr = json::GetStringArray(R"({"tags":["a","b\\c"]})", "tags");
  ASSERT_TRUE(arr.has_value());
  ASSERT_EQ(arr->size(), 2u);
  EXPECT_EQ(arr->at(1), "b\\c");
  EXPECT_FALSE(json::GetFloatArray(R"({"v":not_a_number})", "v").has_value());
  auto empty = json::GetFloatArray(R"({"v":[]})", "v");
  ASSERT_TRUE(empty.has_value());
  EXPECT_TRUE(empty->empty());
}

TEST(Catalog, TwoPhaseCreateConfigureLifecycle) {
  const std::string dir = TempDir("aster_catalog_2phase");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());

  ASSERT_TRUE(cat.value()->CreateCollectionCreated("pending").ok());
  Row row;
  row.id = "a";
  row.vector = {1.0f, 0.0f};
  row.timestamp = 1;
  EXPECT_FALSE(cat.value()->Upsert("pending", row).ok());

  CollectionInfo info;
  info.name = "pending";
  info.dimension = 2;
  info.metric = Metric::kL2;
  ASSERT_TRUE(cat.value()->ConfigureCollection(info).ok());
  ASSERT_TRUE(cat.value()->Upsert("pending", std::move(row)).ok());

  auto got = cat.value()->Get("pending", "a");
  ASSERT_TRUE(got.ok());
  ASSERT_TRUE(got.value().has_value());
}

TEST(HttpApi, FullRouteCoverage) {
  const std::string dir = TempDir("aster_http_full");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());

  auto http = [&](const std::string& method, const std::string& path,
                  const std::string& body = "", const std::string& query = "") {
    HttpRequest req;
    req.method = method;
    req.path = path;
    req.query = query;
    req.body = body;
    return handler.Handle(req);
  };

  auto created =
      http("PUT", "/v1/collections/full", R"({"dimension":2,"metric":"l2"})");
  EXPECT_EQ(created.status, 201);

  auto exists =
      http("PUT", "/v1/collections/full", R"({"dimension":2,"metric":"l2"})");
  EXPECT_EQ(exists.status, 200);
  EXPECT_NE(exists.body.find("exists"), std::string::npos);

  auto listed = http("GET", "/v1/collections");
  EXPECT_EQ(listed.status, 200);
  EXPECT_NE(listed.body.find("full"), std::string::npos);

  auto got_col = http("GET", "/v1/collections/full");
  EXPECT_EQ(got_col.status, 200);
  EXPECT_NE(got_col.body.find("\"dimension\":2"), std::string::npos);

  auto bad_metric = http("PUT", "/v1/collections/bad",
                         R"({"dimension":2,"metric":"invalid"})");
  EXPECT_EQ(bad_metric.status, 400);

  auto upserted = http(
      "PUT", "/v1/collections/full/docs/d1",
      R"({"vector":[1.0,0.0],"tags":["t"],"metadata":"cb","timestamp":1})");
  EXPECT_EQ(upserted.status, 200);

  auto got_doc = http("GET", "/v1/collections/full/docs/d1");
  EXPECT_EQ(got_doc.status, 200);
  EXPECT_NE(got_doc.body.find("\"d1\""), std::string::npos);
  EXPECT_NE(got_doc.body.find("\"t\""), std::string::npos);

  // Percent-encoded document ids are decoded before routing.
  auto enc_put =
      http("PUT", "/v1/collections/full/docs/a%20b%25c",
           R"({"vector":[0.0,1.0],"metadata":"m\n2","timestamp":2})");
  EXPECT_EQ(enc_put.status, 200);
  auto enc_get = http("GET", "/v1/collections/full/docs/a%20b%25c");
  EXPECT_EQ(enc_get.status, 200);
  EXPECT_NE(enc_get.body.find("\"id\":\"a b%c\""), std::string::npos);
  EXPECT_NE(enc_get.body.find("\"metadata\":\"m\\n2\""), std::string::npos);
  EXPECT_EQ(http("GET", "/v1/collections/full/docs/a%2Fb").status, 400);
  EXPECT_EQ(
      http("DELETE", "/v1/collections/full/docs/a%20b%25c", "", "timestamp=3")
          .status,
      200);

  auto searched =
      http("POST", "/v1/collections/full/search",
           R"({"vector":[1.0,0.0],"top_k":2,"ef_search":64,"tags":["t"]})");
  EXPECT_EQ(searched.status, 200);
  EXPECT_NE(searched.body.find("d1"), std::string::npos);

  EXPECT_NE(got_doc.body.find("\"metadata\":\"cb\""), std::string::npos);

  auto stats = http("GET", "/v1/collections/full/stats");
  EXPECT_EQ(stats.status, 200);
  EXPECT_NE(stats.body.find("\"name\":\"full\""), std::string::npos);
  EXPECT_NE(stats.body.find("\"dimension\":2"), std::string::npos);
  EXPECT_NE(stats.body.find("\"vectors_estimate\":"), std::string::npos);
  EXPECT_NE(stats.body.find("\"segment_count\":"), std::string::npos);
  EXPECT_NE(stats.body.find("\"memtable_rows\":"), std::string::npos);
  EXPECT_EQ(http("GET", "/v1/collections/nope/stats").status, 404);

  auto flushed = http("POST", "/v1/collections/full/flush");
  EXPECT_EQ(flushed.status, 200);

  auto compacted = http("POST", "/v1/collections/full/compact");
  EXPECT_EQ(compacted.status, 200);

  auto deleted =
      http("DELETE", "/v1/collections/full/docs/d1", "", "timestamp=99");
  EXPECT_EQ(deleted.status, 200);

  auto missing_doc = http("GET", "/v1/collections/full/docs/d1");
  EXPECT_EQ(missing_doc.status, 404);

  auto metrics = http("GET", "/metrics");
  EXPECT_EQ(metrics.status, 200);
  EXPECT_NE(metrics.content_type.find("text/plain"), std::string::npos);
  EXPECT_NE(metrics.body.find("# TYPE aster_build_info gauge"),
            std::string::npos);
  EXPECT_NE(metrics.body.find("aster_build_info{version=\"unknown\"} 1"),
            std::string::npos);
  EXPECT_NE(metrics.body.find("# TYPE aster_compaction_backlog gauge"),
            std::string::npos);
  EXPECT_NE(metrics.body.find("aster_gets_total"), std::string::npos);

  auto not_found = http("GET", "/v1/collections/missing");
  EXPECT_EQ(not_found.status, 404);

  auto bad_route = http("POST", "/v1/collections/full/unknown");
  EXPECT_EQ(bad_route.status, 404);

  auto method_bad = http("POST", "/v1/collections");
  EXPECT_EQ(method_bad.status, 405);

  auto bad_ef = http("POST", "/v1/collections/full/search",
                     R"({"vector":[1.0,0.0],"ef_search":-1})");
  EXPECT_EQ(bad_ef.status, 400);

  auto bad_limits = handler.Handle(
      HttpRequest{"PUT", "/v1/collections/lim", "",
                  R"({"dimension":2,"metric":"l2","max_vectors":-1})", ""});
  EXPECT_EQ(bad_limits.status, 400);

  auto dropped = http("DELETE", "/v1/collections/full");
  EXPECT_EQ(dropped.status, 200);
  EXPECT_FALSE(cat.value()->GetCollection("full").has_value());
}

TEST(HttpApi, ResourceLimitsReturn429) {
  const std::string dir = TempDir("aster_http_limits");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());

  auto created = handler.Handle(HttpRequest{
      "PUT", "/v1/collections/limited", "",
      R"({"dimension":2,"metric":"l2","max_vectors":1,"max_qps":1})", ""});
  ASSERT_EQ(created.status, 201);

  auto first =
      handler.Handle(HttpRequest{"PUT", "/v1/collections/limited/docs/d1", "",
                                 R"({"vector":[1.0,0.0],"timestamp":1})", ""});
  EXPECT_EQ(first.status, 200);

  auto second =
      handler.Handle(HttpRequest{"PUT", "/v1/collections/limited/docs/d2", "",
                                 R"({"vector":[0.0,1.0],"timestamp":2})", ""});
  EXPECT_EQ(second.status, 429);

  auto search =
      handler.Handle(HttpRequest{"POST", "/v1/collections/limited/search", "",
                                 R"({"vector":[1.0,0.0],"top_k":1})", ""});
  EXPECT_EQ(search.status, 200);

  auto search2 =
      handler.Handle(HttpRequest{"POST", "/v1/collections/limited/search", "",
                                 R"({"vector":[1.0,0.0],"top_k":1})", ""});
  EXPECT_EQ(search2.status, 429);
}

TEST(HttpApi, StorageModeAndIsolationOnCreate) {
  const std::string dir = TempDir("aster_http_storage");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());

  auto bad_mode = handler.Handle(HttpRequest{
      "PUT", "/v1/collections/warm", "",
      R"({"dimension":2,"metric":"cosine","storage_mode":"icy"})", ""});
  EXPECT_EQ(bad_mode.status, 400);

  auto warm_without_s3 = handler.Handle(HttpRequest{
      "PUT", "/v1/collections/warm", "",
      R"({"dimension":2,"metric":"cosine","storage_mode":"warm"})", ""});
  EXPECT_EQ(warm_without_s3.status, 400);
  EXPECT_FALSE(cat.value()->GetCollection("warm").has_value());

  auto created = handler.Handle(HttpRequest{
      "PUT", "/v1/collections/hot", "",
      R"({"dimension":2,"metric":"cosine","isolation":"DEDICATED"})", ""});
  EXPECT_EQ(created.status, 201);

  auto info = cat.value()->GetCollection("hot");
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(info->storage_mode, StorageMode::kHot);
  EXPECT_EQ(info->resource_limits.isolation, IsolationLevel::kDedicated);
}

TEST(HttpApi, DescribesAndChangesCollections) {
  const std::string dir = TempDir("aster_http_configure");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  const std::string path = "/v1/collections/c";
  const auto call = [&](const char* method, const std::string& target,
                        const std::string& body = "") {
    return ApiHandler(cat.value().get())
        .Handle(HttpRequest{method, target, "", body, ""});
  };
  const auto setting = [&](const char* key) {
    return json::GetInt(call("GET", path).body, key).value_or(-1);
  };
  const auto put_doc = [&](const char* id) {
    return call("PUT", path + "/docs/" + id, R"({"vector":[1,0]})").status;
  };

  ASSERT_EQ(call("PUT", path, R"({"dimension":2,"max_vectors":1})").status,
            201);
  EXPECT_EQ(setting("max_vectors"), 1);
  EXPECT_EQ(setting("max_qps"), 0);
#if ASTER_ENABLE_HNSW
  EXPECT_EQ(setting("hnsw_m"), 16);
  EXPECT_EQ(setting("hnsw_ef_construction"), 128);
  EXPECT_EQ(setting("hnsw_ef_search"), 64);
#endif
  // The list has the same descriptions.
  EXPECT_NE(call("GET", "/v1/collections").body.find(call("GET", path).body),
            std::string::npos);

  // A change takes effect at once and leaves the other settings alone.
  EXPECT_EQ(put_doc("a"), 200);
  EXPECT_EQ(put_doc("b"), 429);
  auto changed = call("PATCH", path, R"({"max_vectors":2})");
  EXPECT_EQ(changed.status, 200);
  EXPECT_EQ(changed.body, call("GET", path).body);
  EXPECT_EQ(put_doc("b"), 200);
  EXPECT_EQ(put_doc("c"), 429);
  EXPECT_EQ(call("PATCH", path, R"({"max_qps":7})").status, 200);
  EXPECT_EQ(setting("max_vectors"), 2);
  EXPECT_EQ(call("PATCH", path, R"({"max_vectors":0})").status, 200);
  EXPECT_EQ(put_doc("c"), 200);
#if ASTER_ENABLE_HNSW
  EXPECT_EQ(call("PATCH", path, R"({"hnsw_ef_search":200})").status, 200);
#endif

  const std::string before = call("GET", path).body;
  for (const char* bad :
       {"{}", R"({"dimension":3})", R"({"metric":"l2"})", R"({"hnsw_m":8})",
        R"({"max_qps":4294967296})", R"({"max_vectors":-1})",
        R"({"max_qps":1,"isolation":"none"})"}) {
    EXPECT_EQ(call("PATCH", path, bad).status, 400) << bad;
  }
  EXPECT_EQ(call("PATCH", "/v1/collections/none", R"({"max_qps":1})").status,
            404);
  EXPECT_EQ(call("GET", path).body, before);

  // Changes survive a restart.
  cat.value().reset();
  cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  EXPECT_EQ(call("GET", path).body, before);
  EXPECT_EQ(setting("max_qps"), 7);
}

#if ASTER_ENABLE_HNSW
TEST(HttpApi, RejectsUnusableGraphSettings) {
  const std::string dir = TempDir("aster_http_graph_settings");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());
  for (const char* bad :
       {"\"hnsw_m\":1", "\"hnsw_m\":4294967296", "\"hnsw_ef_construction\":0",
        "\"hnsw_ef_construction\":4294967295", "\"hnsw_ef_search\":0"}) {
    const std::string body = std::string("{\"dimension\":2,") + bad + "}";
    EXPECT_EQ(
        handler.Handle(HttpRequest{"PUT", "/v1/collections/c", "", body, ""})
            .status,
        400)
        << bad;
  }
  EXPECT_TRUE(cat.value()->ListCollections().empty());
}

TEST(Catalog, ChangedSearchDefaultAppliesToExistingGraphs) {
  const std::string dir = TempDir("aster_catalog_ef_change");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  CollectionInfo info;
  info.name = "c";
  info.dimension = 32;
  info.hnsw_m = 4;
  info.hnsw_ef_construction = 16;
  info.hnsw_ef_search_default = 1;
  ASSERT_TRUE(cat.value()->CreateCollection(info).ok());
  std::mt19937 rng(7);
  std::normal_distribution<float> normal;
  const auto random_vector = [&] {
    std::vector<float> v(32);
    for (float& x : v) x = normal(rng);
    return v;
  };
  std::vector<Row> rows(3000);
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i].id = std::to_string(i);
    rows[i].vector = random_vector();
    rows[i].timestamp = 1;
  }
  ASSERT_TRUE(cat.value()->UpsertBatch("c", rows).ok());
  ASSERT_TRUE(cat.value()->Flush("c").ok());

  // The default must behave like the same value given with every search.
  const auto hits_match = [&](uint32_t ef) {
    size_t same = 0;
    for (uint32_t q = 0; q < 50; ++q) {
      SearchRequest by_default;
      by_default.vector = random_vector();
      by_default.top_k = 1;
      SearchRequest given = by_default;
      given.ef_search = ef;
      const auto a = cat.value()->Search("c", by_default);
      const auto b = cat.value()->Search("c", given);
      same += a.value().at(0).id == b.value().at(0).id;
    }
    return same;
  };
  EXPECT_EQ(hits_match(1), 50u);
  ASSERT_LT(hits_match(500), 50u);  // the graph is poor enough to tell
  CollectionChanges changes;
  changes.hnsw_ef_search_default = 500;
  ASSERT_TRUE(cat.value()->UpdateCollection("c", changes).ok());
  EXPECT_EQ(hits_match(500), 50u);
}
#endif

std::string RawHttpRequest(uint16_t port, const std::string& request) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return {};
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return {};
  }
  ::send(fd, request.data(), request.size(), 0);
  std::string resp;
  char buf[4096];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    resp.append(buf, static_cast<size_t>(n));
    if (resp.find("\r\n\r\n") != std::string::npos) break;
  }
  ::close(fd);
  return resp;
}

TEST(HttpServer, RejectsMalformedHttpRequests) {
  const std::string dir = TempDir("aster_http_malformed");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());
  HttpServer::Options hop;
  hop.host = "127.0.0.1";
  hop.port = 0;
  HttpServer server(hop, handler);
  ASSERT_TRUE(server.Listen().ok());
  const uint16_t port = server.port();
  std::thread th([&] { server.Serve(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  const std::string bad_len =
      "POST /v1/collections/x/search HTTP/1.1\r\nContent-Length: "
      "99999999\r\n\r\n";
  EXPECT_NE(RawHttpRequest(port, bad_len).find(" 413 "), std::string::npos);

  const std::string bad_digits =
      "POST /v1/collections/x/search HTTP/1.1\r\nContent-Length: 12abc\r\n\r\n";
  EXPECT_NE(RawHttpRequest(port, bad_digits).find(" 400 "), std::string::npos);
  // Behind a proxy that reads this as a length, the body would be a request.
  EXPECT_NE(RawHttpRequest(
                port, "GET /health HTTP/1.1\r\nContent-Length : 1\r\n\r\nx")
                .find(" 400 "),
            std::string::npos);

  server.Stop();
  th.join();
}

TEST(HttpServer, RawSocketHandleClient) {
  const std::string dir = TempDir("aster_http_socket");
  Catalog::Options opt;
  opt.data_dir = dir;
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());
  HttpServer::Options hop;
  hop.host = "127.0.0.1";
  hop.port = 0;
  HttpServer server(hop, handler);
  ASSERT_TRUE(server.Listen().ok());
  const uint16_t port = server.port();

  std::thread th([&] { server.Serve(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  const std::string req =
      "GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  const std::string resp = RawHttpRequest(port, req);
  EXPECT_NE(resp.find("200"), std::string::npos);
  EXPECT_NE(resp.find("ok"), std::string::npos);

  const std::string auth_req =
      "GET /v1/usage HTTP/1.1\r\nAuthorization: Bearer secret\r\n"
      "Connection: close\r\n\r\n";
  ApiHandler keyed(cat.value().get(), "secret");
  HttpServer keyed_server(hop, keyed);
  ASSERT_TRUE(keyed_server.Listen().ok());
  const uint16_t port2 = keyed_server.port();
  std::thread th2([&] { keyed_server.Serve(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const std::string auth_resp = RawHttpRequest(port2, auth_req);
  EXPECT_NE(auth_resp.find("200"), std::string::npos);

  auto created =
      handler.Handle(HttpRequest{"PUT", "/v1/collections/demo", "",
                                 R"({"dimension":2,"metric":"l2"})", ""});
  ASSERT_EQ(created.status, 201);

  const std::string body = R"({"vector":[1.0,0.0],"timestamp":1})";
  std::ostringstream post;
  post << "PUT /v1/collections/demo/docs/socket1 HTTP/1.1\r\n"
       << "Content-Length: " << body.size() << "\r\n"
       << "Connection: close\r\n\r\n"
       << body;
  const std::string post_resp = RawHttpRequest(port, post.str());
  EXPECT_NE(post_resp.find("200"), std::string::npos);

  server.Stop();
  keyed_server.Stop();
  th.join();
  th2.join();
}

// A client that keeps its connection open. Reads fail after five seconds.
class PersistentClient {
 public:
  explicit PersistentClient(uint16_t port) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    timeval timeout{};
    timeout.tv_sec = 5;
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    ok_ = ::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
  }
  ~PersistentClient() { ::close(fd_); }

  bool ok() const { return ok_; }
  void Send(const std::string& bytes) {
    ASSERT_EQ(::send(fd_, bytes.data(), bytes.size(), 0),
              static_cast<ssize_t>(bytes.size()));
  }
  void Drip() { (void)::send(fd_, "x", 1, MSG_NOSIGNAL); }
  const std::string& pending() const { return in_; }
  // One whole response, headers included; empty at the end of the stream.
  std::string Receive() {
    for (;;) {
      const size_t head = in_.find("\r\n\r\n");
      if (head != std::string::npos) {
        const size_t at = in_.find("Content-Length: ");
        const size_t body =
            at < head ? std::strtoul(in_.c_str() + at + 16, nullptr, 10) : 0;
        const size_t end = head + 4 + body;
        if (in_.size() >= end) {
          const std::string out = in_.substr(0, end);
          in_.erase(0, end);
          return out;
        }
      }
      char buf[4096];
      const ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
      if (n <= 0) return {};
      in_.append(buf, static_cast<size_t>(n));
    }
  }

 private:
  int fd_ = -1;
  bool ok_ = false;
  std::string in_;
};

std::string Request(const std::string& method, const std::string& path,
                    const std::string& body, const std::string& headers = "") {
  return method + " " + path + " HTTP/1.1\r\n" + headers +
         "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

// A server on an ephemeral port over a fresh catalog.
class LiveServer {
 public:
  explicit LiveServer(const char* name, size_t max_connections = 256) {
    Catalog::Options opt;
    opt.data_dir = TempDir(name);
    opt.wal_sync = SyncPolicy::kNever;
    catalog_ = std::move(Catalog::Open(opt).value());
    HttpServer::Options hop;
    hop.port = 0;
    hop.max_connections = max_connections;
    server_ = std::make_unique<HttpServer>(hop, ApiHandler(catalog_.get()));
    EXPECT_TRUE(server_->Listen().ok());
    thread_ = std::thread([this] { server_->Serve(); });
  }
  ~LiveServer() { Stop(); }
  void Stop() {
    if (!thread_.joinable()) return;
    server_->Stop();
    thread_.join();
  }
  uint16_t port() const { return server_->port(); }
  Catalog& catalog() { return *catalog_; }

 private:
  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<HttpServer> server_;
  std::thread thread_;
};

TEST(HttpServer, KeepsConnectionsOpenAndAnswersPipelinedRequests) {
  LiveServer server("aster_http_keepalive");
  PersistentClient client(server.port());
  ASSERT_TRUE(client.ok());
  for (int i = 0; i < 3; ++i) {
    client.Send(Request("GET", "/health", ""));
    const std::string resp = client.Receive();
    EXPECT_NE(resp.find("200 OK"), std::string::npos);
    EXPECT_NE(resp.find("Connection: keep-alive"), std::string::npos);
  }
  client.Send(Request("PUT", "/v1/collections/p", R"({"dimension":2})") +
              Request("GET", "/v1/collections/p", "") +
              Request("GET", "/nope", ""));
  EXPECT_NE(client.Receive().find("201 Created"), std::string::npos);
  EXPECT_NE(client.Receive().find("\"dimension\":2"), std::string::npos);
  EXPECT_NE(client.Receive().find("404 Not Found"), std::string::npos);

  client.Send(Request("GET", "/health", "", "Connection: close\r\n"));
  EXPECT_NE(client.Receive().find("Connection: close"), std::string::npos);
  EXPECT_TRUE(client.Receive().empty());
}

TEST(HttpServer, ClosesConnectionsItCannotDelimit) {
  LiveServer server("aster_http_framing");
  {
    PersistentClient client(server.port());
    client.Send("GET /health HTTP/1.0\r\n\r\n");
    EXPECT_NE(client.Receive().find("Connection: close"), std::string::npos);
  }
  {
    PersistentClient client(server.port());
    client.Send(
        "POST /v1/collections/x/search HTTP/1.1\r\n"
        "Transfer-Encoding: chunked\r\n\r\n");
    EXPECT_NE(client.Receive().find("411 "), std::string::npos);
    EXPECT_TRUE(client.Receive().empty());
  }
  {
    PersistentClient client(server.port());
    client.Send(
        "GET /health HTTP/1.1\r\nContent-Length: 1\r\n"
        "Content-Length: 2\r\n\r\nab");
    EXPECT_NE(client.Receive().find("400 "), std::string::npos);
    EXPECT_TRUE(client.Receive().empty());
  }
  {
    PersistentClient client(server.port());
    client.Send(
        "PUT /v1/collections/e HTTP/1.1\r\nExpect: 100-continue\r\n"
        "Content-Length: 15\r\n\r\n");
    EXPECT_NE(client.Receive().find("100 Continue"), std::string::npos);
    client.Send(R"({"dimension":2})");
    EXPECT_NE(client.Receive().find("201 Created"), std::string::npos);
  }
}

TEST(HttpServer, HeadHasNoBody) {
  LiveServer server("aster_http_head");
  PersistentClient client(server.port());
  client.Send("HEAD /health HTTP/1.1\r\nConnection: close\r\n\r\n");
  // Receive() waits for a body and gives up at the end of the stream.
  EXPECT_TRUE(client.Receive().empty());
  EXPECT_NE(client.pending().find("200 OK"), std::string::npos);
  EXPECT_NE(client.pending().find("Content-Length: "), std::string::npos);
  EXPECT_TRUE(client.pending().ends_with("\r\n\r\n"));
}

TEST(HttpServer, UnfinishedRequestsGiveWay) {
  LiveServer server("aster_http_slow", /*max_connections=*/2);
  PersistentClient a(server.port()), b(server.port());
  std::atomic<bool> done{false};
  std::thread drip([&] {  // never idle, never finished
    a.Send("GET /health HTTP/1.1\r\nX: ");
    b.Send("GET /health HTTP/1.1\r\nX: ");
    while (!done.load()) {
      a.Drip();
      b.Drip();
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  PersistentClient other(server.port());
  other.Send(Request("GET", "/health", ""));
  EXPECT_NE(other.Receive().find("200 OK"), std::string::npos);
  done.store(true);
  drip.join();
}

TEST(HttpServer, IdleConnectionsBlockNeitherOthersNorStop) {
  LiveServer server("aster_http_idle", /*max_connections=*/2);
  PersistentClient a(server.port());
  PersistentClient b(server.port());
  a.Send(Request("GET", "/health", ""));
  b.Send(Request("GET", "/health", ""));
  EXPECT_FALSE(a.Receive().empty());
  EXPECT_FALSE(b.Receive().empty());
  // Both workers hold an idle connection; a third client still gets served.
  PersistentClient c(server.port());
  c.Send(Request("GET", "/health", ""));
  EXPECT_FALSE(c.Receive().empty());

  const auto t0 = std::chrono::steady_clock::now();
  server.Stop();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(3));
}

TEST(HttpServer, ServesConcurrentReadersAndBatchWriters) {
  LiveServer server("aster_http_concurrent");
  {
    PersistentClient client(server.port());
    client.Send(Request("PUT", "/v1/collections/c",
                        R"({"dimension":2,"metric":"l2"})"));
    ASSERT_NE(client.Receive().find("201"), std::string::npos);
  }
  constexpr int kThreads = 6, kRounds = 40, kDocs = 5;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      PersistentClient client(server.port());
      for (int r = 0; r < kRounds; ++r) {
        std::string docs;
        for (int d = 0; d < kDocs; ++d) {
          if (d) docs += ',';
          docs += "{\"id\":\"" + std::to_string(t) + "-" + std::to_string(r) +
                  "-" + std::to_string(d) + "\",\"vector\":[" +
                  std::to_string(t) + "," + std::to_string(r) + "]}";
        }
        client.Send(Request("POST", "/v1/collections/c/docs",
                            "{\"docs\":[" + docs + "]}"));
        if (client.Receive().find("\"upserted\":5") == std::string::npos) {
          ++failures;
        }
        // An acknowledged write is visible to the next request.
        client.Send(Request("POST", "/v1/collections/c/search",
                            "{\"vector\":[" + std::to_string(t) + "," +
                                std::to_string(r) + "],\"top_k\":1}"));
        const std::string want =
            "\"id\":\"" + std::to_string(t) + "-" + std::to_string(r) + "-";
        if (client.Receive().find(want) == std::string::npos) ++failures;
        client.Send(Request("GET", "/metrics", ""));
        if (client.Receive().find("aster_") == std::string::npos) ++failures;
      }
    });
  }
  for (auto& th : threads) th.join();
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(server.catalog().Usage().vectors_estimate,
            size_t{kThreads * kRounds * kDocs});
}

TEST(HttpServer, DropAndRecreateWhileSearching) {
  LiveServer server("aster_http_drop");
  std::atomic<bool> stop{false};
  std::atomic<int> server_errors{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&] {
      PersistentClient client(server.port());
      while (!stop.load()) {
        client.Send(Request("POST", "/v1/collections/d/search",
                            R"({"vector":[1,0],"top_k":1})"));
        const std::string resp = client.Receive();
        if (resp.empty() || resp.find(" 500 ") != std::string::npos) {
          ++server_errors;
        }
      }
    });
  }
  PersistentClient client(server.port());
  for (int i = 0; i < 30; ++i) {
    client.Send(Request("PUT", "/v1/collections/d", R"({"dimension":2})"));
    EXPECT_NE(client.Receive().find("201"), std::string::npos);
    client.Send(
        Request("PUT", "/v1/collections/d/docs/x", R"({"vector":[1,0]})"));
    EXPECT_NE(client.Receive().find("200"), std::string::npos);
    client.Send(Request("DELETE", "/v1/collections/d", ""));
    EXPECT_NE(client.Receive().find("200"), std::string::npos);
  }
  stop = true;
  for (auto& th : readers) th.join();
  EXPECT_EQ(server_errors.load(), 0);
}

TEST(ApiHandler, BatchUpsertValidatesEveryDocument) {
  Catalog::Options opt;
  opt.data_dir = TempDir("aster_http_batch");
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  ApiHandler handler(cat.value().get());
  const auto post = [&](const std::string& body) {
    return handler.Handle({"POST", "/v1/collections/b/docs", "", body, ""});
  };
  EXPECT_EQ(post(R"({"docs":[{"id":"a","vector":[1,0]}]})").status, 404);
  ASSERT_EQ(handler
                .Handle({"PUT", "/v1/collections/b", "",
                         R"({"dimension":2,"metric":"l2"})", ""})
                .status,
            201);
  EXPECT_EQ(post(R"({"docs":[
      {"id":"a","vector":[1,0],"tags":["t"],"metadata":"br}ace \"q\" ]"},
      {"id":"b","vector":[0,1],"timestamp":7}]})")
                .status,
            200);
  const auto a =
      handler.Handle({"GET", "/v1/collections/b/docs/a", "", "", ""});
  EXPECT_NE(a.body.find(R"(br}ace \"q\" ])"), std::string::npos);
  EXPECT_NE(a.body.find(R"("tags":["t"])"), std::string::npos);
  const auto b =
      handler.Handle({"GET", "/v1/collections/b/docs/b", "", "", ""});
  EXPECT_NE(b.body.find("\"timestamp\":7"), std::string::npos);
  EXPECT_EQ(post(R"({"docs":[]})").status, 200);

  // Nothing of a rejected batch is applied.
  for (const char* bad :
       {R"({"docs":[{"id":"n","vector":[1,1]},{"id":"m","vector":[1]}]})",
        R"({"docs":[{"id":"n","vector":[1,1]},{"id":"n","vector":[1,1]}]})",
        R"({"docs":[{"id":"n","vector":[1,1]},{"vector":[1,1]}]})",
        R"({"docs":[{"id":"n","vector":[1,1]},{"id":"m"}]})",
        R"({"docs":[{"id":"n","vector":[1,1]})", R"({"docs":3})", "{}"}) {
    EXPECT_EQ(post(bad).status, 400) << bad;
  }
  EXPECT_EQ(
      handler.Handle({"GET", "/v1/collections/b/docs/n", "", "", ""}).status,
      404);
}

// The fast number parser must agree with strtof to the last bit.
TEST(Json, FloatArrayMatchesStrtof) {
  std::vector<std::string> numbers = {
      "0", "-0", "0.0", "1", "-1.5", "1e5", "1E+5", "1e-5", "1.17549435e-38",
      "1e-45", "1e-60", "3.4028235e38", "0.000000000000000000000001",
      "123456789012345678901234567890", "16777217", "16777217.0000000001",
      // Halfway between two floats, and a hair to either side.
      "1.00000005960464477539", "1.000000059604644775", "1.000000059604644776",
      "0.1", "0.30000001192092896"};
  std::mt19937 rng(7);
  char buf[64];
  for (int i = 0; i < 200000; ++i) {
    const uint32_t bits = static_cast<uint32_t>(rng());
    const float f = std::bit_cast<float>(bits);
    if (!std::isfinite(f)) continue;
    std::snprintf(buf, sizeof(buf),
                  i % 3 == 0   ? "%.17g"
                  : i % 3 == 1 ? "%.9g"
                               : "%.6g",
                  static_cast<double>(f));
    numbers.push_back(buf);
    std::snprintf(buf, sizeof(buf), "%.*f", 1 + static_cast<int>(rng() % 18),
                  static_cast<double>(rng()) / 4294967296.0 * 2 - 1);
    numbers.push_back(buf);
  }
  std::string body = "{\"vector\":[";
  for (const auto& n : numbers) body += n + " ,";
  body.back() = ']';
  body += "}";
  const auto parsed = json::GetFloatArray(body, "vector");
  ASSERT_TRUE(parsed);
  ASSERT_EQ(parsed->size(), numbers.size());
  for (size_t i = 0; i < numbers.size(); ++i) {
    ASSERT_EQ(std::bit_cast<uint32_t>((*parsed)[i]),
              std::bit_cast<uint32_t>(std::strtof(numbers[i].c_str(), nullptr)))
        << numbers[i];
  }
  for (const char* bad : {"[1,,2]", "[1 2]", "[x]", "[1", "[-]", "[1,",
                          "[1e39]", "[nan]", "[inf]", "[0x1]"}) {
    EXPECT_FALSE(json::GetFloatArray(std::string("{\"v\":") + bad, "v")) << bad;
  }
}

TEST(HttpServer, ListenRejectsBadHost) {
  ApiHandler handler(nullptr);
  HttpServer::Options hop;
  hop.host = "not-an-ip";
  hop.port = 0;
  HttpServer server(hop, handler);
  EXPECT_FALSE(server.Listen().ok());
}

TEST(ApiHandler, ASingleServerSaysThatItIsNoCluster) {
  const auto dir = std::filesystem::path(::testing::TempDir()) / "no_cluster";
  std::filesystem::remove_all(dir);
  Catalog::Options options;
  options.data_dir = dir.string();
  auto catalog = Catalog::Open(options);
  ASSERT_TRUE(catalog.ok());
  ApiHandler handler(catalog.value().get());
  const auto call = [&](const std::string& method, const std::string& path,
                        const std::string& body = "",
                        const std::string& query = "") {
    HttpRequest request;
    request.method = method;
    request.path = path;
    request.query = query;
    request.body = body;
    return handler.Handle(request);
  };
  EXPECT_EQ(call("GET", "/ready").status, 200);
  EXPECT_NE(call("GET", "/v1/cluster").body.find("\"enabled\":false"),
            std::string::npos);
  const auto refused = call("PUT", "/v1/collections/c",
                            R"({"dimension":1,"replication_factor":2})");
  EXPECT_EQ(refused.status, 400);
  EXPECT_NE(refused.body.find("cluster"), std::string::npos) << refused.body;
  EXPECT_EQ(call("PUT", "/v1/collections/c",
                 R"({"dimension":1,"replication_factor":1,)"
                 R"("write_consistency":"all"})")
                .status,
            201);
  EXPECT_EQ(
      call("PATCH", "/v1/collections/c", R"({"replication_factor":3})").status,
      400);
  EXPECT_EQ(call("PATCH", "/v1/collections/c", R"({"read_consistency":"most"})")
                .status,
            400);
  // Levels are taken, for programs that also run against a cluster.
  EXPECT_EQ(call("PUT", "/v1/collections/c/docs/a", R"({"vector":[1]})",
                 "consistency=all")
                .status,
            200);
  EXPECT_EQ(
      call("GET", "/v1/collections/c/docs/a", "", "consistency=most").status,
      400);
  EXPECT_EQ(call("GET", "/v1/collections/c").body.find("replicas"),
            std::string::npos);
  EXPECT_EQ(call("DELETE", "/v1/cluster/nodes/n1").status, 404);
  EXPECT_EQ(call("PATCH", "/v1/collections/c", R"({"datacenters":{"east":0}})")
                .status,
            400);
  EXPECT_EQ(call("PATCH", "/v1/collections/c", R"({"datacenters":{"east":65}})")
                .status,
            400);
}

TEST(Catalog, LayoutAndPartsFollowTheHead) {
  Catalog::Options opt;
  opt.data_dir = TempDir("aster_catalog_layout");
  opt.wal_sync = SyncPolicy::kNever;
  auto opened = Catalog::Open(opt);
  ASSERT_TRUE(opened.ok());
  std::unique_ptr<Catalog> catalog = std::move(opened).value();
  CollectionInfo info;
  info.name = "c";
  info.dimension = 2;
  info.metric = Metric::kL2;
  ASSERT_TRUE(catalog->CreateCollection(info).ok());

  const std::string line = Catalog::ToLine(catalog->Describe("c").value());
  const auto parsed = Catalog::FromLine(line);
  ASSERT_TRUE(parsed.ok()) << parsed.status().message();
  EXPECT_EQ(parsed.value().layout, 1u);
  EXPECT_TRUE(catalog->Read("c", "missing", std::nullopt, 1).ok());

  CollectionInfo datacenters = info;
  datacenters.name = "d";
  datacenters.replication.datacenters = {{"east", 1}};
  EXPECT_EQ(catalog->CreateCollection(datacenters).code(),
            StatusCode::kInvalidArgument);

  CollectionInfo part = info;
  part.name = "c~ep~0";
  part.epoch = "ep";
  part.layout = 9;
  EXPECT_EQ(catalog->CreatePart("c", part).code(), StatusCode::kAborted);
  EXPECT_EQ(catalog->CreatePart("missing", part).code(), StatusCode::kAborted);

  CollectionChanges fence;
  fence.expected_layout = 99;
  fence.ttl_seconds = 1;
  EXPECT_EQ(catalog->UpdateCollection("c", fence).status().code(),
            StatusCode::kAborted);

  fence = {};
  fence.layout = 2;
  ASSERT_TRUE(catalog->UpdateCollection("c", fence).ok());
  std::string catalog_line = Catalog::ToLine(catalog->Describe("c").value());
  if (!catalog_line.empty() && catalog_line.back() == '\n') {
    catalog_line.pop_back();
  }
  const auto layout_at = catalog_line.find("\t+layout=");
  ASSERT_NE(layout_at, std::string::npos);
  const std::string prefix = catalog_line.substr(0, layout_at);
  EXPECT_FALSE(Catalog::FromLine(prefix + "\t+layout=0:0:0:").ok());
  EXPECT_FALSE(Catalog::FromLine(prefix + "\t+layout=1:9:0:").ok());
  EXPECT_FALSE(Catalog::FromLine(prefix + "\t+layout=1:0").ok());
  EXPECT_FALSE(Catalog::FromLine(prefix + "\t+layout=1:0:0:bad name").ok());
  EXPECT_TRUE(Catalog::FromLine(prefix + "\t+layout=2:0:0:").ok());
  EXPECT_EQ(catalog->Read("c", "x", std::nullopt, 1).status().code(),
            StatusCode::kAborted);
  EXPECT_EQ(
      catalog
          ->Export("c", 0, 1, 3, [](std::vector<Row>) { return Status::Ok(); })
          .code(),
      StatusCode::kAborted);
  EXPECT_EQ(
      catalog
          ->Export("c", 1, 1, 2, [](std::vector<Row>) { return Status::Ok(); })
          .code(),
      StatusCode::kInvalidArgument);

  const std::string big(3 << 20, 'm');
  std::vector<Row> rows;
  for (int i = 0; i < 3; ++i) {
    Row row;
    row.id = "r" + std::to_string(i);
    row.vector = {1, 0};
    row.metadata = big;
    row.timestamp = i + 1;
    rows.push_back(std::move(row));
  }
  ASSERT_TRUE(catalog->Write("c", std::move(rows), {}).ok());
  int batches = 0;
  const Status exported = catalog->Export("c", 0, 1, 2, [&](std::vector<Row>) {
    ++batches;
    if (batches == 1) {
      CollectionChanges bump;
      bump.layout = 3;
      EXPECT_TRUE(catalog->UpdateCollection("c", bump).ok());
    }
    return Status::Ok();
  });
  EXPECT_GE(batches, 1);
  EXPECT_EQ(exported.code(), StatusCode::kAborted);
}

TEST(Catalog, ExportBatchesRowsOfTheCurrentLayout) {
  Catalog::Options opt;
  opt.data_dir = TempDir("aster_catalog_export_batch");
  opt.wal_sync = SyncPolicy::kNever;
  auto opened = Catalog::Open(opt);
  ASSERT_TRUE(opened.ok());
  std::unique_ptr<Catalog> catalog = std::move(opened).value();
  CollectionInfo info;
  info.name = "c";
  info.dimension = 2;
  info.metric = Metric::kL2;
  ASSERT_TRUE(catalog->CreateCollection(info).ok());
  CollectionChanges fence;
  fence.layout = 2;
  ASSERT_TRUE(catalog->UpdateCollection("c", fence).ok());

  const std::string big(3 << 20, 'm');
  std::vector<Row> rows;
  for (int i = 0; i < 3; ++i) {
    Row row;
    row.id = "r" + std::to_string(i);
    row.vector = {1, 0};
    row.metadata = big;
    row.timestamp = i + 1;
    rows.push_back(std::move(row));
  }
  ASSERT_TRUE(catalog->Write("c", std::move(rows), {}).ok());
  int batches = 0;
  size_t exported_rows = 0;
  ASSERT_TRUE(catalog
                  ->Export("c", 0, 1, 2,
                           [&](std::vector<Row> got) {
                             ++batches;
                             exported_rows += got.size();
                             return Status::Ok();
                           })
                  .ok());
  EXPECT_GE(batches, 2);
  EXPECT_EQ(exported_rows, 3u);

  catalog.reset();
  {
    std::ofstream out(opt.data_dir + "/CATALOG", std::ios::app);
    out << "bad line\n";
  }
  const auto corrupt = Catalog::Open(opt);
  EXPECT_FALSE(corrupt.ok());
}

// Every number a client may set: the ends of its range are taken, what is
// beyond them is refused, and a refusal changes nothing.
TEST(HttpApi, SettingsHaveLimits) {
  Catalog::Options opt;
  opt.data_dir = TempDir("aster_http_limits");
  opt.wal_sync = SyncPolicy::kNever;
  auto cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok());
  const auto call = [&](const char* method, const std::string& name,
                        const std::string& body = "") {
    return ApiHandler(cat.value().get())
        .Handle(HttpRequest{method, "/v1/collections/" + name, "", body, ""});
  };
  const auto with = [](const std::string& key, const std::string& value) {
    return "{\"dimension\":2,\"" + key + "\":" + value + "}";
  };
  struct Setting {
    const char* key;
    const char* lowest;
    const char* highest;
    const char* below;
    const char* above;
    bool changeable;
  };
  const Setting settings[] = {
      {"max_vectors", "0", "9223372036854775807", "-1", nullptr, true},
      {"memory_budget_bytes", "0", "9223372036854775807", "-1", nullptr, true},
      {"storage_quota_bytes", "0", "9223372036854775807", "-1", nullptr, true},
      {"max_qps", "0", "4294967295", "-1", "4294967296", true},
      {"dimension", "1", "8192", "-1", "8193", false},
#if ASTER_ENABLE_HNSW
      {"hnsw_m", "2", nullptr, "1", "100000", false},
      {"hnsw_ef_construction", "1", nullptr, "0", "4294967297", false},
      {"hnsw_ef_search", "1", nullptr, "0", "4294967297", true},
#endif
  };
  int n = 0;
  for (const Setting& s : settings) {
    SCOPED_TRACE(s.key);
    const bool dimension = std::string(s.key) == "dimension";
    const auto body = [&](const char* value) {
      return dimension ? "{\"dimension\":" + std::string(value) + "}"
                       : with(s.key, value);
    };
    for (const char* good : {s.lowest, s.highest}) {
      if (good == nullptr) continue;
      const std::string name = "ok" + std::to_string(++n);
      const auto made = call("PUT", name, body(good));
      EXPECT_EQ(made.status, 201) << good << made.body;
      const std::string described = call("GET", name).body;
      EXPECT_NE(described.find("\"" + std::string(s.key) + "\":" + good),
                std::string::npos)
          << described;
    }
    for (const char* bad : {s.below, s.above, "\"5\"", "1.5", "[]"}) {
      if (bad == nullptr) continue;
      const std::string name = "bad" + std::to_string(++n);
      EXPECT_EQ(call("PUT", name, body(bad)).status, 400) << bad;
      EXPECT_EQ(call("GET", name).status, 404) << bad;
      if (!s.changeable) continue;
      const std::string before = call("GET", "ok1").body;
      EXPECT_EQ(
          call("PATCH", "ok1", "{\"" + std::string(s.key) + "\":" + bad + "}")
              .status,
          400)
          << bad;
      EXPECT_EQ(call("GET", "ok1").body, before) << bad;
    }
  }
  // Everything that was taken is read back after a restart.
  const std::string list = call("GET", "").body;
  cat.value().reset();
  cat = Catalog::Open(opt);
  ASSERT_TRUE(cat.ok()) << cat.status().message();
  EXPECT_EQ(call("GET", "").body, list);
}

TEST(HttpServer, HeadersDecideOnKeysAndConnections) {
  Catalog::Options opt;
  opt.data_dir = TempDir("aster_http_headers");
  opt.wal_sync = SyncPolicy::kNever;
  auto catalog = Catalog::Open(opt);
  ASSERT_TRUE(catalog.ok());
  HttpServer::Options hop;
  hop.port = 0;
  HttpServer server(hop, ApiHandler(catalog.value().get(), "secret"));
  ASSERT_TRUE(server.Listen().ok());
  std::thread thread([&] { server.Serve(); });
  const auto status = [&](const std::string& headers,
                          const std::string& version = "1.1") {
    const std::string got = RawHttpRequest(
        server.port(), "GET /v1/collections HTTP/" + version + "\r\n" +
                           headers + "Connection: close\r\n\r\n");
    return got.size() > 12 ? std::atoi(got.c_str() + 9) : 0;
  };
  EXPECT_EQ(status(""), 401);
  EXPECT_EQ(status("X-Api-Key: wrong\r\n"), 401);
  EXPECT_EQ(status("X-Api-Key: secret2\r\n"), 401);
  EXPECT_EQ(status("X-Api-Key: secre\r\n"), 401);
  EXPECT_EQ(status("Authorization: Basic secret\r\n"), 401);
  EXPECT_EQ(status("X-Api-Key: secret\r\n"), 200);
  EXPECT_EQ(status("x-api-key:\t secret \t\r\n"), 200);
  EXPECT_EQ(status("Authorization: Bearer secret\r\n"), 200);
  EXPECT_EQ(status("X-Api-Key: " + std::string(513, 'k') + "\r\n"), 400);
  EXPECT_EQ(status("X-Api-Key: secret\r\nX-Request-Id: " +
                   std::string(257, 'r') + "\r\n"),
            400);
  EXPECT_EQ(status("X-Api-Key: secret\r\nX-Aster-Client: \xff\r\n"), 400);
  EXPECT_EQ(status("X-Api-Key: secret\r\nno colon\r\n"), 400);
  EXPECT_EQ(status("X-Api-Key: secret\r\n", "1.0"), 200);

  // HTTP/1.0 closes unless asked not to.
  PersistentClient client(server.port());
  ASSERT_TRUE(client.ok());
  client.Send(
      "GET /health HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n"
      "GET /health HTTP/1.0\r\n\r\n"
      "GET /health HTTP/1.0\r\n\r\n");
  EXPECT_NE(client.Receive().find(" 200 "), std::string::npos);
  EXPECT_NE(client.Receive().find(" 200 "), std::string::npos);
  EXPECT_EQ(client.Receive(), "");
  server.Stop();
  thread.join();
}

}  // namespace
}  // namespace aster
