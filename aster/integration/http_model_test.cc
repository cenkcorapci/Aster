// Random requests to the HTTP API over several collections, with restarts and
// changes of settings in between, compared with a map that is obviously right.
//
//   ASTER_MODEL_STEPS=20000 ASTER_MODEL_SEED=7 for a longer run

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/json.h"

namespace aster {
namespace {

constexpr int kDim = 4;

struct Doc {
  std::vector<int> vector;
  std::set<std::string> tags;
  std::string metadata;
};
using Docs = std::map<std::string, Doc>;

class HttpModel : public ::testing::TestWithParam<int> {
 protected:
  void SetUp() override {
    dir_ = ::testing::TempDir() + "/aster_http_model_" +
           std::to_string(::getpid()) + "_" + std::to_string(GetParam());
    std::filesystem::remove_all(dir_);
    if (const char* seed = std::getenv("ASTER_MODEL_SEED")) {
      rng_.seed(std::strtoull(seed, nullptr, 10) * 100 + GetParam());
    }
    Open();
  }
  void TearDown() override {
    catalog_.reset();
    std::filesystem::remove_all(dir_);
  }

  void Open() {
    catalog_.reset();
    Catalog::Options options;
    options.data_dir = dir_;
    options.wal_sync = SyncPolicy::kNever;
    options.memtable_flush_bytes = 5000;
    options.compaction_tier_threshold = 3;
    auto catalog = Catalog::Open(options);
    ASSERT_TRUE(catalog.ok()) << catalog.status().message();
    catalog_ = std::move(catalog).value();
  }
  HttpResponse Call(const std::string& method, const std::string& path,
                    const std::string& body = "") {
    HttpRequest request;
    request.method = method;
    request.path = "/v1/collections" + path;
    request.body = body;
    return ApiHandler(catalog_.get()).Handle(request);
  }

  int Pick(int n) {
    return static_cast<int>(rng_() % static_cast<uint64_t>(n));
  }
  Doc RandomDoc() {
    Doc doc;
    // Integers, so that every distance is exact and JSON changes nothing.
    for (int d = 0; d < kDim; ++d) doc.vector.push_back(Pick(41) - 20);
    if (Pick(2) == 0) doc.tags.insert("red");
    if (Pick(3) == 0) doc.tags.insert("tag \"two\"\n");
    if (Pick(2) == 0) doc.metadata = "m\\ü" + std::to_string(Pick(1000));
    return doc;
  }
  static std::string Numbers(const std::vector<int>& v) {
    std::string out = "[";
    for (int x : v) out += (out.size() > 1 ? "," : "") + std::to_string(x);
    return out + "]";
  }
  static std::string Members(const Doc& doc) {
    std::string out = "\"vector\":" + Numbers(doc.vector) + ",\"tags\":[";
    for (const std::string& tag : doc.tags) {
      if (out.back() != '[') out += ',';
      out += '"' + json::Escape(tag) + '"';
    }
    return out + "],\"metadata\":\"" + json::Escape(doc.metadata) + "\"";
  }
  static int Distance(const std::vector<int>& a, const std::vector<int>& b) {
    int sum = 0;
    for (int d = 0; d < kDim; ++d) sum += (a[d] - b[d]) * (a[d] - b[d]);
    return sum;
  }

  void CheckDocument(const std::string& name, const std::string& id) {
    const auto got = Call("GET", "/" + name + "/docs/" + id);
    const Docs& docs = model_.at(name);
    const auto it = docs.find(id);
    if (it == docs.end()) {
      EXPECT_EQ(got.status, 404) << got.body;
      return;
    }
    ASSERT_EQ(got.status, 200) << got.body;
    const json::Object body(got.body);
    EXPECT_EQ(body.GetString("metadata").value_or(""), it->second.metadata);
    const auto tags =
        body.GetStringArray("tags").value_or(std::vector<std::string>());
    EXPECT_EQ(std::set<std::string>(tags.begin(), tags.end()), it->second.tags);
    const auto vector = body.GetFloatArray("vector");
    ASSERT_TRUE(vector.has_value()) << got.body;
    EXPECT_EQ(std::vector<int>(vector->begin(), vector->end()),
              it->second.vector);
  }

  // Searches with tags are exact, so the distances must be those of the model.
  // Ids may differ among equally distant documents.
  void CheckSearch(const std::string& name) {
    const Doc query = RandomDoc();
    const int k = 1 + Pick(12);
    const auto got =
        Call("POST", "/" + name + "/search",
             "{\"vector\":" + Numbers(query.vector) +
                 ",\"top_k\":" + std::to_string(k) + ",\"tags\":[\"red\"]}");
    ASSERT_EQ(got.status, 200) << got.body;
    std::vector<int> expected;
    for (const auto& [id, doc] : model_.at(name)) {
      if (doc.tags.count("red")) {
        expected.push_back(Distance(query.vector, doc.vector));
      }
    }
    std::sort(expected.begin(), expected.end());
    if (expected.size() > static_cast<size_t>(k)) expected.resize(k);
    const auto hits = json::Object(got.body).GetObjectArray("hits");
    ASSERT_TRUE(hits.has_value()) << got.body;
    std::vector<int> found;
    for (const auto& hit : *hits) {
      const std::string id = json::Object(hit).GetString("id").value_or("");
      const auto it = model_.at(name).find(id);
      ASSERT_NE(it, model_.at(name).end()) << id << " is deleted";
      found.push_back(Distance(query.vector, it->second.vector));
    }
    EXPECT_EQ(found, expected);
  }

  void CheckAll() {
    const std::string list = Call("GET", "").body;
    for (const auto& [name, docs] : model_) {
      EXPECT_NE(list.find('"' + name + '"'), std::string::npos) << list;
      for (int i = 0; i < kIds; ++i) CheckDocument(name, Id(i));
      CheckSearch(name);
    }
  }
  static std::string Id(int i) { return "doc-" + std::to_string(i); }

  void Step() {
    const std::string name = "c" + std::to_string(Pick(3));
    const auto it = model_.find(name);
    const int what = Pick(100);
    if (it == model_.end()) {
      EXPECT_EQ(Call("GET", "/" + name).status, 404);
      EXPECT_EQ(
          Call("PUT", "/" + name + "/docs/x", "{\"vector\":[1,2,3,4]}").status,
          404);
      const char* index[] = {"hnsw", "flat", "ivf"};
      const auto made = Call("PUT", "/" + name,
                             "{\"dimension\":4,\"metric\":\"l2\",\"index\":\"" +
                                 std::string(index[Pick(3)]) + "\"}");
      ASSERT_EQ(made.status, 201) << made.body;
      model_[name];
      return;
    }
    Docs& docs = it->second;
    if (what < 35) {
      const std::string id = Id(Pick(kIds));
      const Doc doc = RandomDoc();
      const auto put =
          Call("PUT", "/" + name + "/docs/" + id, "{" + Members(doc) + "}");
      ASSERT_EQ(put.status, 200) << put.body;
      docs[id] = doc;
    } else if (what < 50) {
      std::string body = "{\"docs\":[";
      Docs batch;
      for (int n = 1 + Pick(20); n > 0; --n)
        batch[Id(Pick(kIds))] = RandomDoc();
      for (const auto& [id, doc] : batch) {
        if (body.back() != '[') body += ',';
        body += "{\"id\":\"" + id + "\"," + Members(doc) + "}";
      }
      const auto put = Call("POST", "/" + name + "/docs", body + "]}");
      ASSERT_EQ(put.status, 200) << put.body;
      for (const auto& [id, doc] : batch) docs[id] = doc;
    } else if (what < 54) {
      // One bad document: none is written.
      const auto put = Call("POST", "/" + name + "/docs",
                            "{\"docs\":[{\"id\":\"doc-1\",\"vector\":[9,9,9,9]"
                            "},{\"id\":\"doc-2\",\"vector\":[1]}]}");
      ASSERT_EQ(put.status, 400) << put.body;
    } else if (what < 68) {
      const std::string id = Id(Pick(kIds));
      ASSERT_EQ(Call("DELETE", "/" + name + "/docs/" + id).status, 200);
      docs.erase(id);
    } else if (what < 78) {
      CheckDocument(name, Id(Pick(kIds)));
    } else if (what < 90) {
      CheckSearch(name);
    } else if (what < 93) {
      ASSERT_EQ(Call("POST", "/" + name + "/flush").status, 200);
    } else if (what < 95) {
      ASSERT_EQ(Call("POST", "/" + name + "/compact").status, 200);
    } else if (what < 97) {
      const int qps = 1000000 + Pick(100);
      const auto set = Call("PATCH", "/" + name,
                            "{\"max_qps\":" + std::to_string(qps) + "}");
      ASSERT_EQ(set.status, 200) << set.body;
      EXPECT_EQ(json::GetInt(Call("GET", "/" + name).body, "max_qps"), qps);
    } else if (what < 98) {
      ASSERT_EQ(Call("DELETE", "/" + name).status, 200);
      model_.erase(it);
    } else {
      Open();
      CheckAll();
    }
  }

  static constexpr int kIds = 60;
  std::string dir_;
  std::unique_ptr<Catalog> catalog_;
  std::map<std::string, Docs> model_;
  std::mt19937_64 rng_{static_cast<uint64_t>(GetParam())};
};

TEST_P(HttpModel, AnswersLikeAMap) {
  const char* steps = std::getenv("ASTER_MODEL_STEPS");
  const int n = steps != nullptr ? std::atoi(steps) : 1500;
  for (int i = 0; i < n && !HasFailure(); ++i) {
    SCOPED_TRACE("step " + std::to_string(i));
    Step();
  }
  Open();
  CheckAll();
}

INSTANTIATE_TEST_SUITE_P(Seeds, HttpModel, ::testing::Range(1, 5));

}  // namespace
}  // namespace aster
