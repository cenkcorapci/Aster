#pragma once

// The file behind --config. docs/server-config.md lists the keys; main.cc
// merges the values with arguments and environment.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "aster/core/status.h"
#include "aster/rpc/server.h"
#include "aster/server/catalog.h"

namespace aster {
namespace cli {

// What the file says. An empty optional means that it does not mention the
// setting, so that arguments, environment or defaults decide.
struct TomlServerConfig {
  std::optional<std::string> host;
  std::optional<uint16_t> port;
};

struct TomlCatalogConfig {
  // The servers need one, from here, --data-dir or ASTER_DATA_DIR.
  std::optional<std::string> data_dir;

  std::optional<SyncPolicy> wal_sync;
  std::optional<size_t> memtable_flush_bytes;
  std::optional<size_t> compaction_tier_threshold;
  std::optional<size_t> max_segments_before_compact;
  std::optional<uint64_t> idle_compaction_ms;
};

// Present when this server is a node of a cluster (docs/cluster.md).
struct TomlClusterConfig {
  std::optional<std::string> node_id;
  std::optional<std::string> address;             // "host:port"
  std::optional<std::vector<std::string>> seeds;  // "host:port"
  std::optional<std::string> datacenter;
  std::optional<std::string> rack;
  std::optional<uint32_t> voters;
  std::optional<std::string> host;
  std::optional<std::string> key;  // shared by the nodes; not the API key
  std::optional<uint32_t> replication_factor;
  std::optional<Consistency> write_consistency;
  std::optional<Consistency> read_consistency;
  std::optional<uint64_t> request_timeout_ms;
  std::optional<uint64_t> repair_interval_seconds;
};

struct TomlConfig {
  TomlServerConfig server;
  TomlCatalogConfig catalog;
  TomlClusterConfig cluster;
};

// Parses TOML from a string. Errors are InvalidArgument and begin with
// "source_name:line: ".
Result<TomlConfig> LoadTomlConfigText(std::string_view source_name,
                                      std::string_view toml_text);

// The same for a file. IoError when it cannot be opened.
Result<TomlConfig> LoadTomlConfigFile(const std::string& path);

}  // namespace cli
}  // namespace aster
