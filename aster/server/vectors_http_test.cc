// Metrics, indexes, named vectors and searches with them through the HTTP API.

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/json.h"

namespace aster {
namespace {

class VectorsHttp : public testing::Test {
 protected:
  void SetUp() override {
    dir_ = testing::TempDir() + "/aster_http_XXXXXX";
    ASSERT_NE(::mkdtemp(dir_.data()), nullptr);
    Restart();
  }
  void TearDown() override {
    api_.reset();
    catalog_.reset();
    std::filesystem::remove_all(dir_);
  }
  void Restart() {
    api_.reset();
    catalog_.reset();
    Catalog::Options options;
    options.data_dir = dir_;
    auto catalog = Catalog::Open(options);
    ASSERT_TRUE(catalog.ok()) << catalog.status().message();
    catalog_ = std::move(catalog).value();
    api_ = std::make_unique<ApiHandler>(catalog_.get());
  }
  HttpResponse Call(const std::string& method, const std::string& path,
                    const std::string& body = "") {
    HttpRequest request;
    request.method = method;
    const size_t q = path.find('?');
    request.path = "/v1/collections/" + path.substr(0, q);
    if (q != std::string::npos) request.query = path.substr(q + 1);
    request.body = body;
    return api_->Handle(request);
  }
  void Ok(const std::string& method, const std::string& path,
          const std::string& body = "") {
    const HttpResponse r = Call(method, path, body);
    ASSERT_LT(r.status, 300) << path << ' ' << body << ' ' << r.body;
  }
  // The ids of a search's hits, comma separated, or its error.
  std::string Hits(const std::string& collection, const std::string& body) {
    const HttpResponse r = Call("POST", collection + "/search", body);
    if (r.status != 200) return std::to_string(r.status) + r.body;
    std::string ids;
    const auto hits = json::GetObjectArray(r.body, "hits");
    for (const std::string& hit : *hits) {
      ids += (ids.empty() ? "" : ",") + *json::GetString(hit, "id");
    }
    return ids;
  }

  std::string dir_;
  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<ApiHandler> api_;
};

TEST_F(VectorsHttp, EveryMetricEncodingAndIndex) {
  int n = 0;
  for (const std::string metric : {"l2", "dot", "cosine", "l1"}) {
    for (const std::string encoding : {"float32", "float16", "int8", "binary"}) {
      for (const std::string index : {"hnsw", "ivf", "flat"}) {
        const std::string c = "c" + std::to_string(n++);
        Ok("PUT", c,
           R"({"dimension":4,"metric":")" + metric + R"(","encoding":")" +
               encoding + R"(","index":")" + index + "\"}");
        Ok("POST", c + "/docs",
           R"({"docs":[{"id":"a","vector":[1,2,3,4]},)"
           R"({"id":"b","vector":[-4,3,-2,1]}]})");
        EXPECT_EQ(Hits(c, R"({"vector":[1,2,3,4]})"), "a,b") << metric;
        Ok("POST", c + "/flush");
        EXPECT_EQ(Hits(c, R"({"vector":[1,2,3,4]})"), "a,b")
            << metric << ' ' << encoding << ' ' << index;
        const std::string info = Call("GET", c).body;
        EXPECT_EQ(json::GetString(info, "metric"), metric);
        EXPECT_EQ(json::GetString(info, "encoding"), encoding);
        EXPECT_EQ(json::GetString(info, "index"), index);
      }
    }
  }
  Restart();
  for (int i = 0; i < n; ++i) {
    EXPECT_EQ(Hits("c" + std::to_string(i), R"({"vector":[1,2,3,4]})"), "a,b");
  }
}

TEST_F(VectorsHttp, BitVectors) {
  for (const std::string metric : {"hamming", "jaccard"}) {
    Ok("PUT", metric, R"({"dimension":4,"metric":")" + metric + "\"}");
    EXPECT_EQ(json::GetString(Call("GET", metric).body, "encoding"), "bits");
    Ok("PUT", metric + "/docs/a", R"({"vector":[1,1,0,0]})");
    Ok("PUT", metric + "/docs/b", R"({"vector":[1,1,1,0]})");
    EXPECT_EQ(Call("PUT", metric + "/docs/c", R"({"vector":[1,0.5,0,0]})").status,
              400);
    EXPECT_EQ(Hits(metric, R"({"vector":[1,1,0,0]})"), "a,b");
    EXPECT_EQ(Hits(metric, R"({"vector":[2,1,0,0]})").substr(0, 3), "400");
    Ok("POST", metric + "/flush");
    const std::string hits =
        Call("POST", metric + "/search", R"({"vector":[1,1,0,0]})").body;
    EXPECT_EQ(hits,
              metric == "hamming"
                  ? R"({"hits":[{"id":"a","score":0},{"id":"b","score":-1}]})"
                  : R"({"hits":[{"id":"a","score":1},{"id":"b","score":0.6666667}]})");
    EXPECT_NE(Call("GET", metric + "/docs/b").body.find("[1,1,1,0]"),
              std::string::npos);
  }
}

TEST_F(VectorsHttp, NamedVectors) {
  Ok("PUT", "shop", R"({"vectors":{
      "title":{"dimension":2,"metric":"cosine","hnsw_m":8},
      "image":{"dimension":3,"metric":"l2","index":"ivf","encoding":"int8"}},
      "hnsw_ef_search":90,"max_vectors":100})");
  const std::string info = Call("GET", "shop").body;
  EXPECT_NE(
      info.find(
          R"("dimension":5,"vectors":{"title":{"dimension":2,"metric":"cosine",)"
          R"("encoding":"float32","index":"hnsw","hnsw_m":8,)"
          R"("hnsw_ef_construction":128,"hnsw_ef_search":90},)"
          R"("image":{"dimension":3,"metric":"l2","encoding":"int8",)"
          R"("index":"ivf"}})"),
      std::string::npos)
      << info;

  Ok("POST", "shop/docs", R"({"docs":[
      {"id":"both","vectors":{"title":[1,0.2],"image":[1,0,0.2]},"tags":["x"]},
      {"id":"title","vectors":{"title":[1,0]}},
      {"id":"image","vectors":{"image":[1,0,0]}},
      {"id":"far","vectors":{"title":[-1,0],"image":[-1,0,0]},"tags":["x"]}]})");
  for (const char* state : {"memtable", "segment", "restarted"}) {
    SCOPED_TRACE(state);
    if (state == std::string("segment")) Ok("POST", "shop/flush");
    if (state == std::string("restarted")) Restart();
    EXPECT_EQ(Hits("shop", R"({"vectors":{"title":[1,0]}})"),
              "title,both,far");
    EXPECT_EQ(Hits("shop",
                   R"({"vectors":{"title":[1,0],"image":[1,0,0]}})"),
              "both,far,image,title");
    EXPECT_EQ(Hits("shop",
                   R"({"vectors":{"title":[1,0],"image":[1,0,0]},"top_k":1,
                       "offset":1,"weights":{"image":3},"fusion":"score"})"),
              "image");
    EXPECT_EQ(Hits("shop", R"({"like":"title"})"), "both,far");
    EXPECT_EQ(Hits("shop", R"({"like":"both","fields":["image"]})"),
              "image,far");
    EXPECT_EQ(Hits("shop", R"({"like":"both","weights":{"title":1}})"),
              "title,far");
    EXPECT_EQ(Hits("shop", R"({"vectors":{"title":[1,0]},"tags":["x"]})"),
              "both,far");
    EXPECT_EQ(Hits("shop", R"({"vectors":{"title":[1,0]},"min_score":0.9})"),
              "title,both");
    const std::string hit =
        Call("POST", "shop/search",
             R"({"vectors":{"title":[1,0],"image":[1,0,0]},"top_k":4})")
            .body;
    EXPECT_NE(hit.find(R"("id":"title","score":0.016393442,"scores":{"title":1})"),
              std::string::npos)
        << hit;
    const std::string doc = Call("GET", "shop/docs/title").body;
    EXPECT_NE(doc.find(R"("vectors":{"title":[1,0]},"tags":[])"),
              std::string::npos)
        << doc;
  }

  Ok("PATCH", "shop", R"({"hnsw_ef_search":70,"ivf_probes":5})");
  const std::string changed = Call("GET", "shop").body;
  EXPECT_NE(changed.find(R"("hnsw_ef_search":70)"), std::string::npos);
  EXPECT_NE(changed.find(R"("ivf_probes":5)"), std::string::npos);
}

TEST_F(VectorsHttp, LikeWithASingleVector) {
  Ok("PUT", "c", R"({"dimension":2,"metric":"l2"})");
  for (const char* doc : {"0", "1", "2", "3"}) {
    Ok("PUT", std::string("c/docs/") + doc,
       std::string("{\"vector\":[") + doc + ",0]}");
  }
  EXPECT_EQ(Hits("c", R"({"like":"0"})"), "1,2,3");
  EXPECT_EQ(Hits("c", R"({"like":"0","top_k":1,"offset":1})"), "2");
  EXPECT_EQ(Hits("c", R"({"like":"0","min_score":-4})"), "1,2");
  EXPECT_EQ(Hits("c", R"({"like":"9"})").substr(0, 3), "404");
}

TEST_F(VectorsHttp, RefusesBadRequests) {
  const auto status = [&](const char* method, const char* path,
                          const std::string& body) {
    return Call(method, path, body).status;
  };
  for (const char* body :
       {R"({"dimension":2,"metric":"manhattan"})",
        R"({"dimension":2,"metric":7})", R"({"dimension":2,"index":"tree"})",
        R"({"dimension":2,"encoding":"int4"})",
        R"({"dimension":2,"encoding":"bits"})",
        R"({"dimension":2,"metric":"hamming","encoding":"int8"})",
        R"({"dimension":2,"ivf_lists":0})", R"({"dimension":2,"hnsw_m":"x"})",
        R"({"dimension":"2"})", R"({"dimension":2.5})", R"({"vectors":{}})",
        R"({"vectors":[]})", R"({"vectors":{"a":3}})",
        R"({"vectors":{"a":{}}})", R"({"vectors":{"":{"dimension":2}}})",
        R"({"vectors":{"a:b":{"dimension":2}}})",
        R"({"vectors":{"a\tb":{"dimension":2}}})",
        R"({"vectors":{"a":{"dimension":2},"a":{"dimension":2}}})",
        R"({"vectors":{"a":{"dimension":2}},"dimension":2})",
        R"({"vectors":{"a":{"dimension":9000}}})",
        R"({"vectors":{"a":{"dimension":8192},"b":{"dimension":8192},"c":{"dimension":1}}})",
        "{}", "", "[", "{\"dimension\""}) {
    EXPECT_EQ(status("PUT", "bad", body), 400) << body;
  }
  EXPECT_EQ(status("GET", "bad", ""), 404);

  Ok("PUT", "one", R"({"dimension":2})");
  Ok("PUT", "two", R"({"vectors":{"a":{"dimension":2},"b":{"dimension":2}}})");
  for (const char* body :
       {R"({"vector":[1,2,3]})", R"({"vector":[1,nan]})",
        R"({"vector":[1,1e99]})", R"({"vector":[1,Infinity]})",
        R"({"vector":[1,0x2]})", R"({"vector":[1,2],"timestamp":-1})",
        R"({"vector":[1,2],"timestamp":"x"})", R"({"vector":[1,2],"tags":"x"})",
        R"({"vector":[1,2],"metadata":{}})", R"({"vectors":{"a":[1,2]}})",
        R"({"metadata":"{\"vector\":[1,2]}"})", R"({"x":{"vector":[1,2]}})"}) {
    EXPECT_EQ(status("PUT", "one/docs/x", body), 400) << body;
  }
  for (const char* body :
       {R"({"vector":[1,2]})", R"({"vectors":{"c":[1,2]}})",
        R"({"vectors":{"a":[1]}})", R"({"vectors":{}})", R"({"vectors":[1,2]})",
        R"({"vectors":{"a":[1,2]},"vector":[1,2]})"}) {
    EXPECT_EQ(status("PUT", "two/docs/x", body), 400) << body;
  }
  EXPECT_EQ(status("PUT", "none/docs/x", R"({"vectors":{"a":[1,2]}})"), 404);
  EXPECT_EQ(status("DELETE", "one/docs/x?timestamp=abc", ""), 400);
  EXPECT_EQ(status("DELETE", "one/docs/x?timestamp=99999999999999999999999", ""),
            400);

  Ok("PUT", "two/docs/x", R"({"vectors":{"a":[1,2]}})");
  for (const char* body :
       {"{}", R"({"vector":[1,2]})", R"({"vectors":{"a":[1]}})",
        R"({"vectors":{"a":[1,2]},"like":"x"})", R"({"like":""})",
        R"({"like":"x","fields":["b"]})", R"({"like":"x","fields":["z"]})",
        R"({"like":"x","fields":["a","a"]})", R"({"like":"x","fields":[]})",
        R"({"vectors":{"a":[1,2]},"fields":["a"]})",
        R"({"vectors":{"a":[1,2]},"weights":{"b":1}})",
        R"({"vectors":{"a":[1,2]},"weights":{"a":-1}})",
        R"({"vectors":{"a":[1,2]},"weights":[1]})",
        R"({"vectors":{"a":[1,2]},"fusion":"magic"})",
        R"({"vectors":{"a":[1,2]},"top_k":0})",
        R"({"vectors":{"a":[1,2]},"top_k":"5"})",
        R"({"vectors":{"a":[1,2]},"offset":-1})",
        R"({"vectors":{"a":[1,2]},"probes":99999999})",
        R"({"vectors":{"a":[1,2]},"min_score":"high"})"}) {
    EXPECT_EQ(status("POST", "two/search", body), 400) << body;
  }
  for (const char* body :
       {R"({"vectors":{}})", R"({"index":"ivf"})", R"({"encoding":"int8"})",
        R"({"ivf_lists":4})", R"({"ivf_probes":0})", "{}"}) {
    EXPECT_EQ(status("PATCH", "one", body), 400) << body;
  }
}

TEST_F(VectorsHttp, NumbersKeepTheirPrecision) {
  Ok("PUT", "c", R"({"dimension":3,"metric":"l2"})");
  Ok("PUT", "c/docs/a", R"({"vector":[0.12345679,3.4028235e+38,-1e-07]})");
  EXPECT_NE(Call("GET", "c/docs/a")
                .body.find("[0.12345679,3.4028235e+38,-1e-07]"),
            std::string::npos)
      << Call("GET", "c/docs/a").body;
  // An infinite distance is still valid JSON.
  const std::string hits =
      Call("POST", "c/search", R"({"vector":[0,-3e38,0]})").body;
  EXPECT_NE(hits.find("-3.4028235e+38"), std::string::npos) << hits;
}

TEST_F(VectorsHttp, DroppingDoesNotFollowLinks) {
  Ok("PUT", "c", R"({"dimension":3})");
  const std::string outside = dir_ + "_outside";
  std::filesystem::create_directory(outside);
  std::ofstream(outside + "/keep") << "x";
  ASSERT_EQ(::symlink(outside.c_str(), (dir_ + "/c/link").c_str()), 0);
  Ok("DELETE", "c");
  EXPECT_TRUE(std::filesystem::exists(outside + "/keep"));
  EXPECT_FALSE(std::filesystem::exists(dir_ + "/c"));
  std::filesystem::remove_all(outside);
}

TEST_F(VectorsHttp, CatalogFile) {
  Ok("PUT", "plain", R"({"dimension":3,"metric":"l2"})");
  const auto text = [&] {
    std::ifstream in(dir_ + "/CATALOG");
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  // As 1.6.0 wrote it, so that one can go back.
  EXPECT_EQ(text(), "plain\t3\tl2\tHOT\t0\t0\t0\t0\tSHARED\t0\t0\t0\n");
  Ok("DELETE", "plain");
  Ok("PUT", "n", R"({"vectors":{"a":{"dimension":3}}})");
  EXPECT_EQ(text(),
            "n\t3\tnamed\tHOT\t0\t0\t0\t0\tSHARED\t0\t0\t0\tfloat32\thnsw\t0\t0"
            "\ta:3:cosine:float32:hnsw:0:0:0:0:0\n");

  api_.reset();
  catalog_.reset();
  Catalog::Options options;
  options.data_dir = dir_;
  for (const char* bad :
       {"x", "a\tb\tl2", "a\t99999999999999999999\tl2", "a\t3\tl9",
        "a\t3\tl2\tHOT\t1", "a\t3\tl2\tHOT\tx\t0\t0\t0\tshared",
        "a\t3\tl2\tHOT\t0\t0\t0\t0\tshared\t0\t0\t0\tfloat32",
        "a\t3\tnamed\tHOT\t0\t0\t0\t0\tshared\t0\t0\t0\tfloat32\thnsw\t0\t0",
        "n\t3\tnamed\tHOT\t0\t0\t0\t0\tshared\t0\t0\t0\tfloat32\thnsw\t0\t0\ta:3",
        "../a\t3\tl2"}) {
    std::ofstream(dir_ + "/CATALOG", std::ios::trunc) << bad << "\n";
    EXPECT_FALSE(Catalog::Open(options).ok()) << bad;
  }
}

TEST(JsonObject, ReadsOnlyItsOwnMembers) {
  const std::string text =
      R"( { "a" : {"b":1,"c":"}"} , "b":[1,[2,"]"]],"s":"x\"b\":9","b":5,)"
      R"("n":null,"\u0062b":-7, "f":1e2 } )";
  const json::Object object(text);
  EXPECT_EQ(object.members().size(), 7u);
  EXPECT_EQ(object.Raw("b"), R"([1,[2,"]"]])");
  EXPECT_FALSE(object.Has("c"));
  EXPECT_FALSE(object.Has("n"));
  EXPECT_EQ(object.GetInt("bb"), -7);
  EXPECT_EQ(object.GetInt("f"), 100);
  EXPECT_EQ(object.GetObject("a")->GetInt("b"), 1);
  for (const std::string bad :
       {"", "[]", "{", "{\"a\"", "{\"a\":", "{\"a\":}", "{\"a\":[", "{\"a\":\"",
        "{\"a\":{\"b\":1}", "{a:1}", "{\"a\":1,}", "{\"a\":1 \"b\":2}", "{\"a\\", "{\"a\":\"\\"}) {
    EXPECT_TRUE(json::Object(bad).members().empty()) << bad;
  }
  // Deeply nested text must not exhaust the stack.
  const std::string deep = "{\"a\":" + std::string(1 << 20, '[');
  EXPECT_TRUE(json::Object(deep).members().empty());
}

}  // namespace
}  // namespace aster
