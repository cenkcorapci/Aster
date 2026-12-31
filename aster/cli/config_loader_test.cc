#include <gtest/gtest.h>

#include "aster/cli/toml_config_loader.h"

namespace aster {
namespace cli {
namespace {

TEST(TomlConfigLoader, ParsesServerAndCatalogKnobs) {
  const std::string text = R"([server]
host = "127.0.0.1"
port = 9091

[catalog]
data_dir = "/tmp/aster"
wal_sync = "every_ms"
memtable_flush_bytes = 67108864
compaction_tier_threshold = 4
max_segments_before_compact = 8
idle_compaction_ms = 0
)";

  auto res = LoadTomlConfigText("test.toml", text);
  ASSERT_TRUE(res.ok()) << res.status().message();

  ASSERT_TRUE(res.value().server.host.has_value());
  EXPECT_EQ(*res.value().server.host, "127.0.0.1");
  ASSERT_TRUE(res.value().server.port.has_value());
  EXPECT_EQ(*res.value().server.port, 9091);

  ASSERT_TRUE(res.value().catalog.data_dir.has_value());
  EXPECT_EQ(*res.value().catalog.data_dir, "/tmp/aster");

  ASSERT_TRUE(res.value().catalog.wal_sync.has_value());
  EXPECT_EQ(*res.value().catalog.wal_sync, SyncPolicy::kEveryMs);

  ASSERT_TRUE(res.value().catalog.memtable_flush_bytes.has_value());
  EXPECT_EQ(*res.value().catalog.memtable_flush_bytes, 64u << 20);
  ASSERT_TRUE(res.value().catalog.compaction_tier_threshold.has_value());
  EXPECT_EQ(*res.value().catalog.compaction_tier_threshold, 4u);
  EXPECT_EQ(res.value().catalog.idle_compaction_ms, uint64_t{0});
  ASSERT_TRUE(res.value().catalog.max_segments_before_compact.has_value());
  EXPECT_EQ(*res.value().catalog.max_segments_before_compact, 8u);
}

TEST(TomlConfigLoader, UnknownSectionReturnsClearError) {
  const std::string text = R"([nope]
h = 1
)";
  auto res = LoadTomlConfigText("test.toml", text);
  ASSERT_FALSE(res.ok());
  EXPECT_NE(res.status().message().find("test.toml:1:"), std::string::npos);
  EXPECT_NE(res.status().message().find("unknown table"), std::string::npos);
}

TEST(TomlConfigLoader, UnknownKeyReturnsClearErrorWithLine) {
  const std::string text = R"([server]
foo = "bar"
)";
  auto res = LoadTomlConfigText("test.toml", text);
  ASSERT_FALSE(res.ok());
  EXPECT_NE(res.status().message().find("test.toml:2:"), std::string::npos);
  EXPECT_NE(res.status().message().find("unknown key 'foo'"),
            std::string::npos);
}

TEST(TomlConfigLoader, BadPortRangeReturnsClearError) {
  const std::string text = R"([server]
port = 70000
)";
  auto res = LoadTomlConfigText("test.toml", text);
  ASSERT_FALSE(res.ok());
  EXPECT_NE(res.status().message().find("server.port"), std::string::npos);
  EXPECT_NE(res.status().message().find("0..65535"), std::string::npos);
}

TEST(TomlConfigLoader, MalformedKeyValueReturnsClearError) {
  const std::string text = R"([server]
host
)";
  auto res = LoadTomlConfigText("test.toml", text);
  ASSERT_FALSE(res.ok());
  EXPECT_NE(res.status().message().find("expected key = value"),
            std::string::npos);
}

TEST(TomlConfigLoader, UnterminatedStringReturnsClearError) {
  const std::string text = R"([server]
host = "127.0.0.1
)";
  auto res = LoadTomlConfigText("test.toml", text);
  ASSERT_FALSE(res.ok());
  EXPECT_NE(res.status().message().find("server.host"), std::string::npos);
  EXPECT_NE(res.status().message().find("double-quoted"), std::string::npos);
}

TEST(TomlConfigLoader, InvalidWalSyncReturnsClearError) {
  const std::string text = R"([catalog]
data_dir = "/tmp/aster"
wal_sync = "nope"
)";
  auto res = LoadTomlConfigText("test.toml", text);
  ASSERT_FALSE(res.ok());
  EXPECT_NE(res.status().message().find("wal_sync must be one of"),
            std::string::npos);
}

TEST(TomlConfigLoader, ReadsCluster) {
  const auto config = LoadTomlConfigText("c", R"(
[cluster]
node_id = "n1"
address = "10.0.0.1:7946"
seeds = [
  "10.0.0.1:7946",  # this one, a = [
  "10.0.0.2:7946",
]
datacenter = "east"
rack = "r2"
voters = 3
host = "0.0.0.0"
key = "cluster-secret"
replication_factor = 2
write_consistency = "all"
read_consistency = "one"
request_timeout_ms = 5000
repair_interval_seconds = 60
)");
  ASSERT_TRUE(config.ok()) << config.status().message();
  const TomlClusterConfig& cluster = config.value().cluster;
  EXPECT_EQ(cluster.node_id, "n1");
  EXPECT_EQ(cluster.address, "10.0.0.1:7946");
  ASSERT_EQ(cluster.seeds->size(), 2u);
  EXPECT_EQ(cluster.seeds->at(1), "10.0.0.2:7946");
  EXPECT_EQ(cluster.datacenter, "east");
  EXPECT_EQ(cluster.rack, "r2");
  EXPECT_EQ(cluster.voters, 3u);
  EXPECT_EQ(cluster.key, "cluster-secret");
  EXPECT_EQ(cluster.replication_factor, 2u);
  EXPECT_EQ(cluster.write_consistency, Consistency::kAll);
  EXPECT_EQ(cluster.read_consistency, Consistency::kOne);
  EXPECT_EQ(cluster.repair_interval_seconds, 60u);
  for (const char* bad :
       {"seeds = \"a\"", "seeds = [\"a\"", "seeds = [a]",
        "seeds = [\"a\" \"b\"]", "seeds = [,\"a\"]", "voters = 10",
        "voters = 0", "nodes = [\"a=b:1\"]", "leaving = []", "address = \"\"",
        "rack = 1", "write_consistency = \"two\"", "replication_factor = 0",
        "replication_factor = 65", "request_timeout_ms = 60001", "x = 1",
        "node_id = \"\"", "node_id = \"a\"\nnode_id = \"b\"", "key = \"\""}) {
    EXPECT_FALSE(LoadTomlConfigText("c", std::string("[cluster]\n") + bad).ok())
        << bad;
  }
}

}  // namespace
}  // namespace cli
}  // namespace aster
