#include "aster/client/aster_client.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_api.h"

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
    server_ = std::make_unique<HttpServer>(options, ApiHandler(catalog_.get(), "key"));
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
  col.Upsert({.id = "a b", .vector = {1, 0.1f}, .tags = {"x"}, .timestamp = 9,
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

}  // namespace
}  // namespace aster::client
