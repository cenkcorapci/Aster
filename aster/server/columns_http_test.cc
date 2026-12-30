// Columns, full-text and sparse search, refining, expiry and stopping queries
// through the HTTP API.

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/json.h"
#include "aster/server/partitioned_store.h"

namespace aster {
namespace {

class ColumnsHttp : public testing::Test {
 protected:
  void SetUp() override {
    dir_ = testing::TempDir() + "/aster_columns_XXXXXX";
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
  HttpResponse Raw(const std::string& method, const std::string& target,
                   const std::string& body = "", const std::string& client = "",
                   const std::string& id = "") {
    HttpRequest request;
    request.method = method;
    const size_t q = target.find('?');
    request.path = target.substr(0, q);
    if (q != std::string::npos) request.query = target.substr(q + 1);
    request.body = body;
    request.client = client;
    request.request_id = id;
    return api_->Handle(request);
  }
  HttpResponse Call(const std::string& method, const std::string& path,
                    const std::string& body = "") {
    return Raw(method, "/v1/collections/" + path, body);
  }
  void Ok(const std::string& method, const std::string& path,
          const std::string& body = "") {
    const HttpResponse r = Call(method, path, body);
    ASSERT_LT(r.status, 300) << path << ' ' << body << ' ' << r.body;
  }
  void Refused(const std::string& method, const std::string& path,
               const std::string& body, const std::string& why) {
    const HttpResponse r = Call(method, path, body);
    EXPECT_EQ(r.status, 400) << body << ' ' << r.body;
    EXPECT_NE(r.body.find(why), std::string::npos) << body << ' ' << r.body;
  }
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
  // What follows "hits".
  std::string Groups(const std::string& collection, const std::string& body) {
    const HttpResponse r = Call("POST", collection + "/search", body);
    const size_t at = r.body.find("\"groups\":");
    return at == std::string::npos ? r.body : r.body.substr(at + 9);
  }
  void MakeShop() {
    Ok("PUT", "shop", R"({"dimension":2,"metric":"l2","columns":{
        "title":{"type":"string","search":true,"stemmer":"english",
                 "stopwords":["_english_","foo bar","x:y,z"]},
        "price":"float","stock":"int","debt":"bignumber","brand":"string",
        "notes":"text","attributes":{"type":"json"},"splade":"sparse"}})");
    Ok("POST", "shop/docs", R"({"docs":[
      {"id":"a","vector":[1,0],"columns":{"title":"The desk lamps","price":9.5,
        "stock":-3,"debt":"123456789012345678901234567890.50","brand":"acme",
        "notes":"line\nbreak \"q\"","attributes":{"k":[1,{"z":null}]},
        "splade":{"indices":[7,3],"values":[1.5,0.5]}}},
      {"id":"b","vector":[2,0],"columns":{"title":"Lamp of brass","price":20,
        "stock":9007199254740993,"brand":"acme","debt":5}},
      {"id":"c","vector":[3,0],"columns":{"title":"chair","price":15,
        "brand":"other","splade":{"indices":[3],"values":[2]}}},
      {"id":"d","vector":[4,0]}]})");
  }

  std::string dir_;
  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<ApiHandler> api_;
};

TEST_F(ColumnsHttp, ValuesComeBackAsTheyWere) {
  MakeShop();
  const std::string a =
      R"("columns":{"title":"The desk lamps","price":9.5,"stock":-3,)"
      R"("debt":"123456789012345678901234567890.5","brand":"acme",)"
      R"("notes":"line\nbreak \"q\"","attributes":{"k":[1,{"z":null}]},)"
      R"("splade":{"indices":[3,7],"values":[0.5,1.5]}})";
  for (int round = 0; round < 3; ++round) {
    EXPECT_NE(Call("GET", "shop/docs/a").body.find(a), std::string::npos)
        << Call("GET", "shop/docs/a").body;
    EXPECT_NE(Call("GET", "shop/docs/b").body.find("9007199254740993"),
              std::string::npos);
    EXPECT_NE(Call("GET", "shop/docs/d").body.find("\"columns\":{}"),
              std::string::npos);
    const std::string found =
        Call("POST", "shop/search",
             R"({"vector":[1,0],"top_k":1,"columns":["*"]})")
            .body;
    EXPECT_NE(found.find(a), std::string::npos) << found;
    EXPECT_NE(Call("POST", "shop/search",
                   R"({"vector":[1,0],"top_k":1,"columns":["stock","price"]})")
                  .body.find(R"("columns":{"price":9.5,"stock":-3}}]})"),
              std::string::npos);
    if (round == 0) Ok("POST", "shop/flush");
    if (round == 1) Restart();
  }
}

TEST_F(ColumnsHttp, SettingsSurviveARestart) {
  MakeShop();
  const std::string before = Call("GET", "shop").body;
  EXPECT_NE(before.find(
                R"("title":{"type":"string","search":true,"tokenizer":"word",)"
                R"("stemmer":"english","lowercase":true,"fold_accents":true,)"
                R"("turkish":false,"min_length":1,"max_length":40,"k1":1.2,)"
                R"("b":0.75,"stopwords":["_english_","foo bar","x:y,z"]})"),
            std::string::npos)
      << before;
  Restart();
  EXPECT_EQ(Call("GET", "shop").body, before);
  // What it answers can be sent again.
  const std::string columns(json::Object(before).Raw("columns"));
  Ok("PUT", "copy", R"({"dimension":2,"columns":)" + columns + "}");
  const std::string copy = Call("GET", "copy").body;
  EXPECT_EQ(json::Object(copy).Raw("columns"), columns);
}

TEST_F(ColumnsHttp, MatchesTextAndSparse) {
  MakeShop();
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(Hits("shop", R"({"match":{"column":"title","text":"lamp the"}})"),
              "a,b");
    EXPECT_EQ(
        Hits("shop",
             R"({"match":{"column":"title","text":"brass lamp","all":true}})"),
        "b");
    EXPECT_EQ(Hits("shop", R"({"match":{"column":"title","text":"the of"}})"),
              "");
    EXPECT_EQ(
        Hits(
            "shop",
            R"({"match":{"column":"splade","sparse":{"indices":[3],"values":[1]}}})"),
        "c,a");
    // Both, with a vector near to d.
    const std::string body =
        R"({"vector":[4,0],"weight":0.5,"top_k":10,"match":[
            {"column":"title","text":"chair","weight":3}]})";
    EXPECT_EQ(Hits("shop", body).substr(0, 1), "c");
    const std::string found = Call("POST", "shop/search", body).body;
    EXPECT_NE(found.find(R"("scores":{"title":1.17)"), std::string::npos)
        << found;
    EXPECT_NE(found.find(R"(,"vector":-1}})"), std::string::npos) << found;
    Ok("POST", "shop/flush");
  }
}

TEST_F(ColumnsHttp, CollectionsWithoutVectors) {
  Ok("PUT", "texts", R"({"columns":{"body":{"type":"text","search":true,
      "tokenizer":"prefix"}}})");
  Ok("PUT", "texts/docs/1", R"({"columns":{"body":"Aster stores vectors"}})");
  Ok("PUT", "texts/docs/2",
     R"({"columns":{"body":"vectorised"},"tags":["t"]})");
  Restart();
  EXPECT_EQ(Hits("texts", R"({"match":{"column":"body","text":"vector"}})"),
            "2,1");
  EXPECT_EQ(Hits("texts",
                 R"({"match":{"column":"body","text":"vector"},"tags":["t"]})"),
            "2");
  Refused("POST", "texts/search", R"({"vector":[1]})", "no vectors");
  Refused("PUT", "texts/docs/3", R"({"vector":[1],"columns":{}})", "");
  const std::string got = Call("GET", "texts/docs/1").body;
  EXPECT_EQ(got.find("\"vector\""), std::string::npos);
  EXPECT_EQ(Call("GET", "texts").body.find("metric"), std::string::npos);
  EXPECT_EQ(Call("PUT", "texts/docs/4", "{}").status, 200);
}

TEST_F(ColumnsHttp, Refining) {
  MakeShop();
  const auto refine = [&](const std::string& how) {
    return Hits("shop", R"({"vector":[1,0],"refine":)" + how + "}");
  };
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(refine(R"({"where":{"price":{"lt":16}}})"), "a,c");
    EXPECT_EQ(
        refine(R"({"where":{"price":{"gt":9.5,"lte":20},"brand":"acme"}})"),
        "b");
    EXPECT_EQ(refine(R"({"where":[{"brand":"other"},{"stock":{"lt":0}}]})"),
              "a,c");
    EXPECT_EQ(refine(R"({"where":{"brand":["other","acme"]}})"), "a,b,c");
    EXPECT_EQ(refine(R"({"where":{"brand":{"not_in":["other"]}}})"), "a,b");
    EXPECT_EQ(refine(R"({"where":{"brand":null}})"), "d");
    EXPECT_EQ(refine(R"({"where":{"attributes":null}})"), "b,c,d");
    EXPECT_EQ(refine(R"({"where":{"attributes":{"eq":null}}})"), "b,c,d");
    EXPECT_EQ(refine(R"({"where":{"splade":{"ne":null}}})"), "a,c");
    EXPECT_NE(refine(R"({"where":{"attributes":{"ne":"x"}}})")
                  .find("cannot be compared"),
              std::string::npos);
    EXPECT_NE(refine(R"({"where":[]})").find("empty"), std::string::npos);
    EXPECT_EQ(refine(R"({"where":{"brand":{"ne":null}}})"), "a,b,c");
    EXPECT_EQ(refine(R"({"where":{"title":{"contains":"amp"}}})"), "a,b");
    EXPECT_EQ(refine(R"({"where":{"title":{"prefix":"Lamp"}}})"), "b");
    EXPECT_EQ(
        refine(R"({"where":{"debt":{"gt":"123456789012345678901234567890"}}})"),
        "a");
    EXPECT_EQ(refine(R"({"where":{"stock":9007199254740993}})"), "b");
    EXPECT_EQ(refine(R"({"sort":"price"})"), "a,c,b,d");
    EXPECT_EQ(refine(R"({"sort":"-price"})"), "b,c,a,d");
    EXPECT_EQ(refine(R"({"sort":["brand","-price"]})"), "b,a,c,d");
    EXPECT_EQ(refine(R"({"sort":["brand","score"]})"), "a,b,c,d");
    EXPECT_EQ(refine(R"({"sort":"-price","candidates":2})"), "b,a");
    EXPECT_EQ(Hits("shop", R"({"vector":[1,0],"top_k":1,"offset":1,
        "refine":{"sort":"price"}})"),
              "c");
    // One of each brand.
    EXPECT_EQ(refine(R"({"group_by":"brand"})"), "a,c,d");
    EXPECT_EQ(
        Groups("shop", R"({"vector":[1,0],"refine":{"group_by":"brand",
        "group_size":2,"aggregate":{"n":"count","cheapest":{"min":"price"},
        "mean":{"avg":"price"},"all":{"sum":"debt"},"stock":{"sum":"stock"},
        "titles":{"count":"title"},"last":{"max":"title"}}}})"),
        R"([{"value":"acme","hits":2,"count":2,"aggregates":{"n":2,)"
        R"("cheapest":9.5,"mean":14.75,)"
        R"("all":"123456789012345678901234567895.5",)"
        R"("stock":9007199254740990,"titles":2,"last":"The desk lamps"}},)"
        R"({"value":"other","hits":1,"count":1,"aggregates":{"n":1,)"
        R"("cheapest":15,"mean":15,"all":"0","stock":0,"titles":1,)"
        R"("last":"chair"}},)"
        R"({"value":null,"hits":1,"count":1,"aggregates":{"n":1,)"
        R"("cheapest":null,"mean":null,"all":"0","stock":0,"titles":0,)"
        R"("last":null}}]})");
    EXPECT_EQ(Groups("shop", R"({"vector":[1,0],"top_k":1,"refine":{
        "where":{"price":{"lt":0}},"aggregate":{"n":"count"}}})"),
              R"([{"hits":0,"count":0,"aggregates":{"n":0}}]})");
    // Only what was asked for comes back.
    EXPECT_EQ(Call("POST", "shop/search",
                   R"({"vector":[1,0],"top_k":1,"refine":{"sort":"price"}})")
                  .body,
              R"({"hits":[{"id":"a","score":0}]})");
    Ok("POST", "shop/flush");
  }
}

TEST_F(ColumnsHttp, LooksFurtherWhenTooFewRemain) {
  Ok("PUT", "many", R"({"dimension":1,"metric":"l2","columns":{"n":"int"}})");
  std::string docs;
  for (int i = 0; i < 3000; ++i) {
    docs += (i > 0 ? "," : "") + std::string("{\"id\":\"") + std::to_string(i) +
            "\",\"vector\":[" + std::to_string(i) +
            "],\"columns\":{\"n\":" + std::to_string(i) + "}}";
  }
  Ok("POST", "many/docs", "{\"docs\":[" + docs + "]}");
  Ok("POST", "many/flush");
  EXPECT_EQ(Hits("many", R"({"vector":[0],"top_k":2,
      "refine":{"where":{"n":{"gte":2500}}}})"),
            "2500,2501");
  // A number of candidates that is given counts.
  EXPECT_EQ(Hits("many", R"({"vector":[0],"top_k":2,
      "refine":{"candidates":2400,"where":{"n":{"gte":2500}}}})"),
            "");
}

TEST_F(ColumnsHttp, RefusesWhatMakesNoSense) {
  MakeShop();
  const std::vector<std::pair<std::string, std::string>> configs = {
      {R"({"columns":{}})", "columns"},
      {R"({"columns":["a"]})", "columns"},
      {R"({"columns":{"a":"varchar"}})", "type must be"},
      {R"({"columns":{"a":5}})", "expected a type"},
      {R"({"columns":{"a b":"int"}})", "column names"},
      {R"({"columns":{"a":"int","a":"int"}})", "twice"},
      {R"({"columns":{"vector":"int"}})", "name of a vector"},
      {R"({"columns":{"a":{"type":"int","search":true}}})", "only string"},
      {R"({"columns":{"a":{"type":"string","stemmer":"english"}}})", "search"},
      {R"({"columns":{"a":{"type":"string","search":true,"stemmer":"x"}}})",
       "none or english"},
      {R"({"columns":{"a":{"type":"string","search":true,"stopwords":"klingon"}}})",
       "stopwords for"},
      {R"({"columns":{"a":{"type":"string","search":true,"colour":1}}})",
       "unknown setting"},
      {R"({"columns":{"a":{"type":"string","search":true,"b":7}}})", "k1 or b"},
      {R"({"vectors":{"a":{"dimension":2}},"columns":{"a":"int"}})",
       "name of a vector"},
      {R"({"dimension":2,"ttl_seconds":-1})", "ttl_seconds"},
      {R"({"dimension":2,"ttl_seconds":"1"})", "ttl_seconds"},
  };
  for (const auto& [body, why] : configs) Refused("PUT", "x", body, why);
  EXPECT_EQ(Call("GET", "x").status, 404);

  const std::string long_string(257, 'x');
  const std::vector<std::pair<std::string, std::string>> docs = {
      {R"({"nope":1})", "unknown column"},
      {R"({"stock":1.5})", "whole number"},
      {R"({"stock":9223372036854775808})", "whole number"},
      {R"({"stock":1e30})", "whole number"},
      {R"({"price":"9"})", "a number"},
      {R"({"debt":"1e5"})", "decimal number"},
      {R"({"debt":true})", "decimal number"},
      {R"({"brand":5})", "a string"},
      {R"({"brand":")" + long_string + "\"}", "256"},
      {R"({"attributes":{"a":01}})", ""},
      {R"({"attributes":{"a":'x'}})", ""},
      {R"({"attributes":[1,2,})", ""},
      {R"({"splade":{"indices":[1,1],"values":[1,2]}})", "splade"},
      {R"({"splade":{"indices":[1],"values":[1,2]}})", "as many"},
      {R"({"splade":{"indices":[-1],"values":[1]}})", "indices"},
      {R"({"splade":{"indices":[4294967296],"values":[1]}})", "indices"},
  };
  for (const auto& [columns, why] : docs) {
    Refused("PUT", "shop/docs/x",
            R"({"vector":[1,2],"columns":)" + columns + "}", why);
  }
  Refused("PUT", "shop/docs/x", R"({"vector":[1,2],"columns":7})", "columns");
  Refused("PUT", "shop/docs/x", R"({"vector":[1,2],"ttl_seconds":-1})", "ttl");
  Refused("PUT", "shop/docs/x", R"({"columns":{"price":1}})",
          "vector required");

  const std::vector<std::pair<std::string, std::string>> searches = {
      {R"({"match":{"text":"x"}})", "column"},
      {R"({"match":[]})", "1 to 16"},
      {R"({"match":{"column":"title"}})", "either"},
      {R"({"match":{"column":"nope","text":"x"}})", "unknown column"},
      {R"({"match":{"column":"brand","text":"x"}})", "not searchable"},
      {R"({"match":{"column":"splade","text":"x"}})", "sparse"},
      {R"({"match":{"column":"title","text":"x","weight":-1}})", "weight"},
      {R"({"match":{"column":"title","text":")" + std::string(9000, 'x') +
           "\"}}",
       "too long"},
      {R"({"vector":[1,0],"columns":["nope"]})", "unknown column"},
      {R"({"vector":[1,0],"columns":"title"})", "names"},
      {R"({"vector":[1,0],"refine":[]})", "object"},
      {R"({"vector":[1,0],"refine":{"wear":{}}})", "unknown setting"},
      {R"({"vector":[1,0],"refine":{"where":{}}})", "where"},
      {R"({"vector":[1,0],"refine":{"where":[1]}})", "where"},
      {R"({"vector":[1,0],"refine":{"where":{"price":{"like":1}}}})",
       "unknown"},
      {R"({"vector":[1,0],"refine":{"where":{"price":{"prefix":1}}}})",
       "string"},
      {R"({"vector":[1,0],"refine":{"where":{"price":{"lt":null}}}})", "null"},
      {R"({"vector":[1,0],"refine":{"where":{"attributes":1}}})", "compared"},
      {R"({"vector":[1,0],"refine":{"sort":"splade"}})", "compared"},
      {R"({"vector":[1,0],"refine":{"sort":5}})", "sort"},
      {R"({"vector":[1,0],"refine":{"group_size":2}})", "group_by"},
      {R"({"vector":[1,0],"refine":{"candidates":0}})", "candidates"},
      {R"({"vector":[1,0],"refine":{"candidates":10001}})", "candidates"},
      {R"({"vector":[1,0],"refine":{"aggregate":{"x":{"sum":"brand"}}}})",
       "no numbers"},
      {R"({"vector":[1,0],"refine":{"aggregate":{"x":"sum"}}})", "aggregate x"},
  };
  for (const auto& [body, why] : searches) {
    Refused("POST", "shop/search", body, why);
  }
}

TEST_F(ColumnsHttp, DocumentsExpire) {
  Ok("PUT", "short", R"({"dimension":1,"metric":"l2","ttl_seconds":1})");
  EXPECT_NE(Call("GET", "short").body.find("\"ttl_seconds\":1,"),
            std::string::npos);
  Ok("PUT", "short/docs/usual", R"({"vector":[1]})");
  Ok("PUT", "short/docs/stays", R"({"vector":[2],"ttl_seconds":0})");
  Ok("PUT", "short/docs/long", R"({"vector":[3],"ttl_seconds":1000})");
  Ok("PUT", "short/docs/flushed", R"({"vector":[4]})");
  Ok("POST", "short/flush");
  Ok("PUT", "short/docs/later", R"({"vector":[5]})");
  EXPECT_NE(Call("GET", "short/docs/long").body.find("\"expires_at\":"),
            std::string::npos);
  EXPECT_EQ(Call("GET", "short/docs/stays").body.find("expires_at"),
            std::string::npos);
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  EXPECT_EQ(Hits("short", R"({"vector":[0]})"), "stays,long");
  EXPECT_EQ(Call("GET", "short/docs/usual").status, 404);
  EXPECT_EQ(Call("GET", "short/docs/later").status, 404);
  Restart();
  EXPECT_EQ(Hits("short", R"({"vector":[0]})"), "stays,long");
  // Documents from now on stay.
  Ok("PATCH", "short", R"({"ttl_seconds":0})");
  Ok("PUT", "short/docs/new", R"({"vector":[1]})");
  Restart();
  EXPECT_EQ(Call("GET", "short/docs/new").body.find("expires_at"),
            std::string::npos);
  EXPECT_EQ(Call("GET", "short/docs/new").status, 200);
}

TEST_F(ColumnsHttp, ReplicationIsFixed) {
  Ok("PUT", "c", R"({"dimension":1})");
  for (const char* key :
       {R"("replication_factor":1)", R"("write_consistency":"one")",
        R"("read_consistency":"one")", R"("datacenters":{"dc1":1})",
        R"("columns":{})"}) {
    Refused("PATCH", "c", std::string("{") + key + "}", "is fixed");
  }
}

TEST_F(ColumnsHttp, QueriesCanBeStopped) {
  EXPECT_EQ(Raw("GET", "/v1/queries").body, R"({"queries":[]})");
  EXPECT_EQ(Raw("DELETE", "/v1/queries").status, 400);
  EXPECT_EQ(Raw("DELETE", "/v1/queries/nope").status, 404);
  EXPECT_EQ(Raw("DELETE", "/v1/queries?client=nobody").body,
            R"({"stopped":0})");
  // Slow to look through, as all of it is in the memtable.
  Ok("PUT", "slow", R"({"columns":{"body":{"type":"text","search":true}}})");
  std::string docs;
  for (int i = 0; i < 10000; ++i) {
    docs += (i > 0 ? "," : "") + std::string("{\"id\":\"") + std::to_string(i) +
            R"(","columns":{"body":"one two three four five six seven"}})";
  }
  for (int i = 0; i < 1; ++i)
    Ok("POST", "slow/docs", "{\"docs\":[" + docs + "]}");
  std::atomic<bool> done{false};
  std::atomic<int> stopped{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      while (!done) {
        const HttpResponse r = Raw(
            "POST", "/v1/collections/slow/search",
            R"({"top_k":1000,"match":{"column":"body","text":"one two three"}})",
            t == 0 ? "other" : "svc a", "id" + std::to_string(t));
        if (r.status == 499) {
          EXPECT_EQ(r.body, R"({"error":"query stopped"})");
          EXPECT_NE(t, 0);
          ++stopped;
        } else {
          EXPECT_EQ(r.status, 200) << r.body;
        }
      }
    });
  }
  bool listed = false;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while ((stopped < 5 || !listed) && std::chrono::steady_clock::now() < end) {
    const std::string list = Raw("GET", "/v1/queries?client=svc%20a").body;
    EXPECT_EQ(list.find("other"), std::string::npos);
    listed = listed || list.find(R"("client":"svc a","collection":"slow",)"
                                 R"("operation":"search","running_ms":)") !=
                           std::string::npos;
    (void)Raw("DELETE", "/v1/queries?client=svc%20a");
    (void)Raw("DELETE", "/v1/queries/id1");
  }
  done = true;
  for (std::thread& t : threads) t.join();
  EXPECT_GE(stopped, 5);
  EXPECT_TRUE(listed);
  EXPECT_EQ(Raw("GET", "/v1/queries").body, R"({"queries":[]})");
}

TEST_F(ColumnsHttp, VectorsOfAnotherSizeAreRefused) {
  Ok("PUT", "c",
     R"({"dimension":3,"columns":{"t":{"type":"text","search":true}}})");
  Ok("PUT", "c/docs/a", R"({"vector":[1,2,3],"columns":{"t":"lamp"}})");
  std::string longer = "0";
  for (int i = 0; i < 100000; ++i) longer += ",0";
  for (const std::string& vector : {std::string("1"), longer}) {
    for (const char* match : {"", R"(,"match":{"column":"t","text":"lamp"})"}) {
      const HttpResponse r = Call("POST", "c/search",
                                  "{\"vector\":[" + vector + "]" + match + "}");
      EXPECT_EQ(r.status, 400) << r.body;
    }
  }
}

TEST_F(ColumnsHttp, SmallRequestsStaySmall) {
  Ok("PUT", "c", R"({"dimension":1,"columns":{"n":"int","raw":"json"}})");
  // Repeated names change nothing, repeated settings are refused.
  Ok("PUT", "c/docs/a", R"({"vector":[1],"columns":{"n":1}})");
  EXPECT_NE(
      Call("POST", "c/search", R"({"vector":[1],"columns":["*","n","*","n"]})")
          .body.find(R"("columns":{"n":1}})"),
      std::string::npos);
  Refused("POST", "c/search",
          R"({"vector":[1],"refine":{"sort":"n","sort":"n"}})", "given twice");
  // More than a search may read into memory.
  const std::string large = R"({"vector":[1],"columns":{"n":1,"raw":")" +
                            std::string(65000, 'x') + "\"}}";
  for (int i = 0; i < 1100; ++i) {
    Ok("PUT", "c/docs/" + std::to_string(i), large);
  }
  Refused(
      "POST", "c/search",
      R"({"vector":[1],"top_k":1,"columns":["raw"],"refine":{"candidates":1100,"sort":"n"}})",
      "fewer candidates");
  EXPECT_EQ(
      Call("POST", "c/search", R"({"vector":[1],"top_k":1000,"columns":["n"]})")
          .status,
      200);
}

TEST_F(ColumnsHttp, VirtualNodesGiveTheSameAnswers) {
  api_.reset();
  catalog_.reset();
  std::unique_ptr<PartitionedStore> store;
  const auto open = [&] {
    store.reset();
    Catalog::Options options;
    options.data_dir = dir_;
    auto catalog = Catalog::Open(options);
    ASSERT_TRUE(catalog.ok()) << catalog.status().message();
    store = std::make_unique<PartitionedStore>(std::move(catalog).value());
    api_ = std::make_unique<ApiHandler>(store.get());
  };
  open();
  const std::string config =
      R"("vectors":{"a":{"dimension":2,"metric":"l2","index":"flat"},
                    "b":{"dimension":1,"metric":"dot","index":"flat"}},
         "columns":{"n":"int","g":"string","s":"sparse"}})";
  Ok("PUT", "whole", "{" + config);
  Ok("PUT", "split", R"({"virtual_nodes":7,)" + config);
  Ok("PATCH", "split", R"({"ttl_seconds":3600})");
  Ok("PATCH", "split", R"({"ttl_seconds":0})");
  EXPECT_NE(Call("GET", "split").body.find("\"virtual_nodes\":7"),
            std::string::npos);
  std::mt19937 rng(7);
  const auto both = [&](const std::string& method, const std::string& path,
                        const std::string& body = "") {
    const HttpResponse whole = Call(method, "whole" + path, body);
    const HttpResponse split = Call(method, "split" + path, body);
    ASSERT_EQ(whole.status, split.status) << path << split.body;
    ASSERT_EQ(whole.body, split.body) << path << body;
  };
  const auto number = [&](int n) { return std::to_string(rng() % n); };
  // Fine enough that no two scores are the same.
  const auto real = [&] {
    return std::to_string(std::uniform_real_distribution<double>(0, 1000)(rng));
  };
  for (int round = 0; round < 40; ++round) {
    std::string docs;
    for (int i = 0; i < 20; ++i) {
      const std::string id = std::to_string((rng() % 40) * 20 + i);
      docs += (i > 0 ? "," : "") + std::string("{\"id\":\"") + id +
              R"(","timestamp":)" + std::to_string(round + 1) +
              R"(,"vectors":{"a":[)" + real() + "," + real() + R"(],"b":[)" +
              real() + R"(]},"columns":{"n":)" + number(50) + R"(,"g":"g)" +
              number(9) + R"(","s":{"indices":[)" + number(5) +
              R"(],"values":[)" + number(1000) + "]}}}";
    }
    both("POST", "/docs", "{\"docs\":[" + docs + "]}");
    both("DELETE",
         "/docs/" + number(800) + "?timestamp=" + std::to_string(round + 1));
    both("GET", "/docs/" + number(800));
    const std::string a = R"("vectors":{"a":[)" + real() + "," + real() + "]}";
    both("POST", "/search",
         "{" + a + R"(,"top_k":15,"offset":3,"columns":["*"]})");
    both("POST", "/search", "{" + a + R"(,"top_k":5,"min_score":-20000})");
    // Weights of 16 bits make the same scores: compare without the order.
    std::multiset<std::string> matched[2];
    for (const int split : {0, 1}) {
      const std::string body =
          Call("POST", split != 0 ? "split/search" : "whole/search",
               R"({"top_k":1000,"match":{"column":"s",
                   "sparse":{"indices":[1,2],"values":[1,2]}}})")
              .body;
      const auto hits = json::GetObjectArray(body, "hits");
      matched[split].insert(hits->begin(), hits->end());
    }
    ASSERT_EQ(matched[0], matched[1]);
    ASSERT_FALSE(matched[0].empty());
    both("POST", "/search",
         "{" + a +
             R"(,"top_k":4,"refine":{"candidates":60,"where":{"n":{"lt":30}},
             "group_by":"g","aggregate":{"sum":{"sum":"n"}}}})");
    // With every document as a candidate, fused scores are the same as well.
    both("POST", "/search", "{" + a.substr(0, a.size() - 1) + R"(,"b":[3]},
             "top_k":1000,"fusion":"rank"})");
    if (round % 10 == 5) {
      if (round == 25) {
        EXPECT_GT(json::GetInt(Call("GET", "split/stats").body, "column_bytes")
                      .value_or(0),
                  1000);
      }
      both("POST", "/compact");
      Ok("POST", "split/flush");
      Ok("POST", "whole/flush");
    }
    if (round == 20) {
      open();
      both("GET", "/docs/1");
    }
  }
  const std::string like = R"({"like":"5","top_k":500})";
  Ok("PUT", "whole/docs/5", R"({"vectors":{"a":[1,1]},"timestamp":100})");
  Ok("PUT", "split/docs/5", R"({"vectors":{"a":[1,1]},"timestamp":100})");
  both("POST", "/search", like);
  EXPECT_EQ(Raw("GET", "/v1/collections").body.find('~'), std::string::npos);
  EXPECT_NE(Raw("GET", "/v1/usage").body.find("\"collections\":2,"),
            std::string::npos);
}

TEST_F(ColumnsHttp, VirtualNodesSurviveCrashes) {
  api_.reset();
  catalog_.reset();
  const auto names = [&] {
    std::set<std::string> out;
    for (const auto& e : std::filesystem::directory_iterator(dir_)) {
      if (e.is_directory()) out.insert(e.path().filename().string());
    }
    return out;
  };
  const auto open = [&] {
    Catalog::Options options;
    options.data_dir = dir_;
    return Catalog::Open(options).value();
  };
  {
    PartitionedStore store(open());
    api_ = std::make_unique<ApiHandler>(&store);
    Ok("PUT", "c", R"({"dimension":1,"metric":"l2","virtual_nodes":4})");
    // The head holds no rows: it and its four parts, NAME~EPOCH~i.
    EXPECT_EQ(names().size(), 5u);
    EXPECT_EQ(Call("GET", "c").status, 200);
    for (const std::string& name : names()) {
      // Parts are nobody's business.
      if (name == "c") continue;
      EXPECT_EQ(Call("GET", name).status, 404);
      EXPECT_EQ(Call("POST", name + "/search", R"({"vector":[1]})").status,
                404);
      EXPECT_EQ(Call("PUT", name + "/docs/a", R"({"vector":[1]})").status, 404);
      EXPECT_EQ(Call("DELETE", name).status, 404);
    }
    EXPECT_EQ(Call("PUT", "a~b~1", R"({"dimension":1})").status, 400);
    Refused("PUT", "d", R"({"dimension":1,"virtual_nodes":65})", "64");
    Refused("PATCH", "c", R"({"virtual_nodes":65})", "64");
  }
  std::set<std::string> before = names();
  {  // Creating it did not get to all parts.
    auto catalog = open();
    int dropped = 0;
    for (const std::string& name : before) {
      if (name != "c" && ++dropped < 3) {
        ASSERT_TRUE(catalog->DropCollection(name).ok());
      }
    }
  }
  EXPECT_EQ(names().size(), 3u);
  {
    PartitionedStore store(open());
    api_ = std::make_unique<ApiHandler>(&store);
    EXPECT_EQ(Hits("c", R"({"vector":[1]})"), "");
    for (int i = 0; i < 20; ++i) {
      Ok("PUT", "c/docs/" + std::to_string(i),
         "{\"vector\":[" + std::to_string(i) + "]}");
    }
    EXPECT_EQ(Hits("c", R"({"vector":[0],"top_k":4})"), "0,1,2,3");
  }
  EXPECT_EQ(names(), before);
  {  // Dropping it did not get to all parts.
    auto catalog = open();
    ASSERT_TRUE(catalog->DropCollection("c").ok());
  }
  {
    PartitionedStore store(open());
    api_ = std::make_unique<ApiHandler>(&store);
    Ok("PUT", "c", R"({"dimension":1,"metric":"l2","virtual_nodes":2})");
    // The parts of the dropped collection go once the worker has looked
    // (it may have looked already).
    ASSERT_TRUE(store.Work().ok());
    EXPECT_EQ(names().size(), 3u);
    EXPECT_EQ(Hits("c", R"({"vector":[0]})"), "");
    EXPECT_EQ(Raw("GET", "/v1/collections").body.find('~'), std::string::npos);
    Ok("DELETE", "c");
    EXPECT_TRUE(names().empty());
  }
}

TEST_F(ColumnsHttp, PartsAgreeOnPagesAndBatches) {
  api_.reset();
  catalog_.reset();
  Catalog::Options options;
  options.data_dir = dir_;
  auto catalog = Catalog::Open(options);
  ASSERT_TRUE(catalog.ok());
  PartitionedStore store(std::move(catalog).value());
  api_ = std::make_unique<ApiHandler>(&store);
  Ok("PUT", "c", R"({"virtual_nodes":8,"dimension":1,
      "columns":{"t":{"type":"string","search":true}}})");
  // One that is wrong, and none is written.
  std::string docs;
  for (int i = 0; i < 200; ++i) {
    docs += "{\"id\":\"d" + std::to_string(i) +
            R"(","vector":[1],"columns":{"t":"lamp"}},)";
  }
  Refused("POST", "c/docs",
          "{\"docs\":[" + docs + R"({"id":"x","vector":[1,2]}]})", "dimension");
  EXPECT_EQ(Hits("c", R"({"vector":[1]})"), "");
  docs.pop_back();
  Ok("POST", "c/docs", "{\"docs\":[" + docs + "]}");
  // All score the same, and every page has others.
  for (const char* what :
       {R"("vector":[1])", R"("match":{"column":"t","text":"lamp"})"}) {
    std::set<std::string> seen;
    for (int offset = 0; offset < 200; offset += 10) {
      const auto r =
          Call("POST", "c/search",
               std::string("{") + what +
                   ",\"top_k\":10,\"offset\":" + std::to_string(offset) + "}");
      const auto hits = json::GetObjectArray(r.body, "hits");
      ASSERT_TRUE(hits.has_value()) << r.body;
      for (const std::string& hit : *hits)
        seen.insert(*json::GetString(hit, "id"));
    }
    EXPECT_EQ(seen.size(), 200u) << what;
  }
  api_.reset();
}

TEST(JsonValid, TakesJsonOnly) {
  for (const char* good : {"1", "-0.5e+3", "\"\\u00e9\\n\"", "[]", "{}",
                           " [1, {\"a\": [true]}] ", "null", "[\"\\\"]\"]"}) {
    EXPECT_TRUE(json::IsValid(good)) << good;
  }
  for (const char* bad :
       {"", "01", "1.", ".5", "+1", "[1,]", "{\"a\"}", "{\"a\":1,}", "{a:1}",
        "\"\\x\"", "\"\n\"", "[1] 2", "\"abc", "[", "nul", "\"\\u12g4\"",
        "{\"a\":1 \"b\":2}", "[1 2]", "-"}) {
    EXPECT_FALSE(json::IsValid(bad)) << bad;
  }
  EXPECT_TRUE(json::IsValid(std::string(64, '[') + std::string(64, ']')));
  EXPECT_FALSE(json::IsValid(std::string(65, '[') + std::string(65, ']')));
  EXPECT_FALSE(json::IsValid(std::string(1'000'000, '[')));
}

}  // namespace
}  // namespace aster
