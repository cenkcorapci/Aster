// The `aster` program:
//   aster demo [--data-dir PATH]
//   aster serve --data-dir PATH [--port 8080] [--api-key KEY]
//   aster serve-rpc --data-dir PATH [--port 9090]
//
// `serve` is the HTTP API (docs/tutorials/http-api.md), `serve-rpc` the
// framed-TCP Thrift service. Both serve one data directory, alone or as a node
// of a cluster. docs/server-config.md describes the settings and which of
// arguments, file and environment wins. With Bazel:
//   bazel run //aster/cli:aster -- serve --data-dir PATH

#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>

#include "aster/cli/toml_config_loader.h"
#include "aster/cluster/cluster_catalog.h"
#include "aster/core/version.h"
#include "aster/db/db.h"
#include "aster/distributed/ring.h"
#include "aster/rpc/handler.h"
#include "aster/rpc/server.h"
#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/server/http_server.h"
#include "aster/server/partitioned_store.h"

namespace {
constexpr const char* kVersion = ASTER_VERSION_STRING;
constexpr uint32_t kDim = 16;
constexpr int kRows = 1000;

uint16_t ParsePortOrExit(const char* text) {
  char* end = nullptr;
  const long v = std::strtol(text, &end, 10);
  if (end == text || *end != '\0' || v < 0 || v > 65535) {
    std::fprintf(stderr, "error: invalid --port: %s (expected 0..65535)\n",
                 text);
    std::exit(2);
  }
  return static_cast<uint16_t>(v);
}

void PrintUsage(const char* argv0) {
  std::fprintf(stderr,
               "Usage:\n"
               "  %s demo [--data-dir PATH]\n"
               "  %s serve --data-dir PATH [--host 127.0.0.1] [--port 8080] "
               "[--api-key KEY] [--config PATH]\n"
               "  %s serve-rpc --data-dir PATH [--host 127.0.0.1] "
               "[--port 9090] [--config PATH] [--tls] [--tls-insecure] "
               "[--tls-cert PATH] [--tls-key PATH] [--tls-ca PATH]\n"
               "  %s [--data-dir PATH]          # same as demo\n"
               "\n"
               "Environment:\n"
               "  ASTER_DATA_DIR   Default data directory\n"
               "  ASTER_API_KEY    Optional API key for serve\n"
               "  ASTER_CLUSTER_KEY  Required in a cluster; not the API key\n"
               "\n"
               "Cluster (docs/cluster.md), for serve and serve-rpc:\n"
               "  --node-id ID                      or ASTER_NODE_ID\n"
               "  --cluster-address HOST:PORT       or ASTER_CLUSTER_ADDRESS\n"
               "  --cluster-seeds HOST:PORT,...     or ASTER_CLUSTER_SEEDS\n"
               "  --cluster-key KEY                 or ASTER_CLUSTER_KEY\n"
               "  --datacenter NAME                 or ASTER_DATACENTER\n"
               "  --rack NAME                       or ASTER_RACK\n"
               "\n"
               "TOML config:\n"
               "  --config PATH    Loads server, catalog and cluster knobs\n"
               "\n"
               "Aster %s\n",
               argv0, argv0, argv0, argv0, kVersion);
}

// Fills a small Db, searches and compacts it, and prints what happens.
int RunDemo(const std::string& data_dir) {
  std::printf("aster %s (single-node demo)\n", kVersion);
  if (data_dir.empty()) {
    std::printf("mode: in-memory\n\n");
  } else {
    std::printf("mode: durable  data_dir=%s\n\n", data_dir.c_str());
  }

  aster::Db::Options options;
  options.dimension = kDim;
  options.metric = aster::Metric::kCosine;
  options.data_dir = data_dir;

  std::unique_ptr<aster::Db> owned;
  aster::Db* db = nullptr;
  if (!data_dir.empty()) {
    auto opened = aster::Db::Open(options);
    if (!opened.ok()) {
      std::fprintf(stderr, "error: open failed: %s\n",
                   opened.status().message().c_str());
      return 1;
    }
    owned = std::move(opened.value());
    db = owned.get();
  } else {
    owned = std::make_unique<aster::Db>(options);
    db = owned.get();
  }

  std::mt19937 rng(42);
  std::normal_distribution<float> dist(0.0f, 1.0f);

  for (int i = 0; i < kRows; ++i) {
    aster::Row row;
    row.id = "doc-" + std::to_string(i);
    row.vector.resize(kDim);
    for (auto& x : row.vector) x = dist(rng);
    row.timestamp = static_cast<aster::Timestamp>(i + 1);
    row.tags.insert(i % 2 == 0 ? "even" : "odd");
    if (!db->Upsert(std::move(row)).ok()) return 1;
    if ((i + 1) % 250 == 0) {
      if (!db->Flush().ok()) return 1;
    }
  }
  std::printf("inserted %d rows across %zu segments (+ memtable rows: %zu)\n",
              kRows, db->segment_count(), db->memtable_rows());

  aster::SearchRequest req;
  req.vector.resize(kDim);
  for (auto& x : req.vector) x = dist(rng);
  req.top_k = 5;
  req.tags = {"even"};

  auto hits = db->Search(req);
  std::printf("top-%u results (tag filter: even):\n", req.top_k);
  for (const auto& hit : hits) {
    std::printf("  %-10s score=%.4f\n", hit.id.c_str(), hit.score);
  }

  if (!db->Compact().ok()) return 1;
  std::printf("\nafter full compaction: %zu segment(s)\n", db->segment_count());

  aster::Ring ring(64);
  ring.AddNode("node-a");
  ring.AddNode("node-b");
  ring.AddNode("node-c");
  auto replicas = ring.GetReplicas(hits.empty() ? "doc-0" : hits[0].id, 2);
  std::printf("ring placement (RF=2): %s -> [%s, %s]\n",
              hits.empty() ? "doc-0" : hits[0].id.c_str(), replicas[0].c_str(),
              replicas[1].c_str());
  return 0;
}

sigset_t StopSignals() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGTERM);
  sigaddset(&set, SIGINT);
  return set;
}

// Before any thread starts, as threads inherit it. Then only the sigwait() in
// ServeUntilStopped() receives the signals.
void BlockStopSignals() {
  const sigset_t set = StopSignals();
  ::pthread_sigmask(SIG_BLOCK, &set, nullptr);
}

// Runs server.Serve() until SIGTERM or SIGINT, then lets requests in progress
// finish. The signals must be blocked already, see BlockStopSignals().
template <typename Server>
void ServeUntilStopped(Server& server) {
  std::thread waiter([&server] {
    sigset_t set = StopSignals();
    int signal = 0;
    ::sigwait(&set, &signal);
    // Another one ends the process at once.
    std::signal(SIGTERM, SIG_DFL);
    std::signal(SIGINT, SIG_DFL);
    ::pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    server.Stop();
  });
  server.Serve();
  waiter.join();
}

// Whether only this machine can connect.
bool IsLoopback(const std::string& host) { return host.starts_with("127."); }

// What the arguments and the environment say about the cluster. Wins over the
// file, so that all nodes can share one.
struct ClusterFlags {
  std::string node_id;
  std::string address;
  std::string seeds;  // separated by commas
  std::string datacenter;
  std::string rack;
  std::string key;

  ClusterFlags() {
    const auto env = [](const char* name, std::string* to) {
      if (const char* value = std::getenv(name)) *to = value;
    };
    env("ASTER_NODE_ID", &node_id);
    env("ASTER_CLUSTER_ADDRESS", &address);
    env("ASTER_CLUSTER_SEEDS", &seeds);
    env("ASTER_CLUSTER_KEY", &key);
    env("ASTER_DATACENTER", &datacenter);
    env("ASTER_RACK", &rack);
  }
  // True if `argv[*i]` is one of the flags; its value is taken then.
  bool Take(int argc, char** argv, int* i) {
    for (const auto& [flag, to] :
         {std::pair{"--node-id", &node_id},
          std::pair{"--cluster-address", &address},
          std::pair{"--cluster-seeds", &seeds},
          std::pair{"--cluster-key", &key},
          std::pair{"--datacenter", &datacenter}, std::pair{"--rack", &rack}}) {
      if (std::strcmp(argv[*i], flag) != 0) continue;
      if (*i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", flag);
        std::exit(2);
      }
      *to = argv[++*i];
      return true;
    }
    return false;
  }
  void ApplyTo(aster::cli::TomlClusterConfig* config) const {
    if (!node_id.empty()) config->node_id = node_id;
    if (!address.empty()) config->address = address;
    if (!datacenter.empty()) config->datacenter = datacenter;
    if (!rack.empty()) config->rack = rack;
    if (!key.empty()) config->key = key;
    if (seeds.empty()) return;
    config->seeds.emplace();
    for (size_t begin = 0; begin <= seeds.size();) {
      const size_t end = std::min(seeds.find(',', begin), seeds.size());
      if (end > begin) {
        config->seeds->push_back(seeds.substr(begin, end - begin));
      }
      begin = end + 1;
    }
  }
};

// The collections of this server, or those of the cluster it is a node of.
aster::Result<std::unique_ptr<aster::CollectionStore>> OpenStore(
    const std::string& data_dir, const aster::cli::TomlConfig& config) {
  aster::Catalog::Options local;
  local.data_dir = data_dir;
  const auto take = [](const auto& from, auto* to) {
    if (from.has_value()) *to = *from;
  };
  take(config.catalog.wal_sync, &local.wal_sync);
  take(config.catalog.memtable_flush_bytes, &local.memtable_flush_bytes);
  take(config.catalog.compaction_tier_threshold,
       &local.compaction_tier_threshold);
  take(config.catalog.max_segments_before_compact,
       &local.max_segments_before_compact);
  take(config.catalog.idle_compaction_ms, &local.idle_compaction_ms);

  const aster::cli::TomlClusterConfig& cluster = config.cluster;
  if (!cluster.node_id && !cluster.address && !cluster.seeds) {
    // Without this, a node whose settings got lost would serve what it has.
    if (::access((data_dir + "/CLUSTER").c_str(), F_OK) == 0) {
      return aster::Status::InvalidArgument(
          "cluster: this is a node of a cluster, but it is not configured as "
          "one (cluster.node_id and cluster.address, or ASTER_NODE_ID and "
          "ASTER_CLUSTER_ADDRESS)");
    }
    auto catalog = aster::Catalog::Open(std::move(local));
    if (!catalog.ok()) {
      return aster::Status(
          catalog.status().code(),
          "catalog open failed: " + catalog.status().message());
    }
    return std::unique_ptr<aster::CollectionStore>(
        std::make_unique<aster::PartitionedStore>(std::move(catalog).value()));
  }
  aster::cluster::ClusterOptions options;
  // The API key opens the client port. The nodes greet with the cluster key.
  if (!cluster.key || cluster.key->empty()) {
    return aster::Status::InvalidArgument(
        "cluster: a cluster key is required (cluster.key, --cluster-key or "
        "ASTER_CLUSTER_KEY)");
  }
  options.key = *cluster.key;
  take(cluster.node_id, &options.node_id);
  take(cluster.address, &options.address);
  take(cluster.seeds, &options.seeds);
  take(cluster.datacenter, &options.datacenter);
  take(cluster.rack, &options.rack);
  take(cluster.voters, &options.voters);
  take(cluster.host, &options.host);
  take(cluster.replication_factor, &options.replication_factor);
  take(cluster.write_consistency, &options.write_consistency);
  take(cluster.read_consistency, &options.read_consistency);
  take(cluster.request_timeout_ms, &options.request_timeout_ms);
  if (cluster.repair_interval_seconds.has_value()) {
    options.repair_interval_ms = *cluster.repair_interval_seconds * 1000;
  }
  auto opened = aster::cluster::ClusterCatalog::Open(std::move(options),
                                                     std::move(local));
  if (!opened.ok()) return opened.status();
  std::printf("cluster node %s, listening to the others on port %u\n",
              opened.value()->Cluster()->node_id.c_str(),
              opened.value()->port());
  return std::unique_ptr<aster::CollectionStore>(
      std::make_unique<aster::PartitionedStore>(std::move(opened).value()));
}

int RunServe(int argc, char** argv) {
  ClusterFlags cluster;
  const char* env_dir = std::getenv("ASTER_DATA_DIR");
  const char* env_key = std::getenv("ASTER_API_KEY");
  std::string data_dir = env_dir ? env_dir : "";
  std::string host = "127.0.0.1";
  uint16_t port = 8080;
  std::string api_key = env_key ? env_key : "";
  const char* config_path = nullptr;

  bool host_set = false;
  bool port_set = false;
  bool data_dir_set = false;
  aster::cli::TomlConfig toml_cfg;

  for (int i = 2; i < argc; ++i) {
    if (std::strcmp(argv[i], "--help") == 0 ||
        std::strcmp(argv[i], "-h") == 0) {
      PrintUsage(argv[0]);
      return 0;
    }
    auto need = [&](const char* flag) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "error: %s requires a value\n", flag);
        std::exit(2);
      }
      return argv[++i];
    };
    if (std::strcmp(argv[i], "--config") == 0) {
      config_path = need("--config");
    } else if (std::strcmp(argv[i], "--data-dir") == 0) {
      data_dir = need("--data-dir");
      data_dir_set = true;
    } else if (std::strcmp(argv[i], "--host") == 0) {
      host = need("--host");
      host_set = true;
    } else if (std::strcmp(argv[i], "--port") == 0) {
      port = ParsePortOrExit(need("--port"));
      port_set = true;
    } else if (cluster.Take(argc, argv, &i)) {
    } else if (std::strcmp(argv[i], "--api-key") == 0) {
      api_key = need("--api-key");
    } else {
      std::fprintf(stderr, "error: unknown argument: %s\n", argv[i]);
      PrintUsage(argv[0]);
      return 2;
    }
  }

  if (config_path != nullptr) {
    auto cfg_res = aster::cli::LoadTomlConfigFile(config_path);
    if (!cfg_res.ok()) {
      std::fprintf(stderr, "error: config load failed: %s\n",
                   cfg_res.status().message().c_str());
      return 2;
    }
    toml_cfg = cfg_res.value();
    // CLI overrides TOML for host/port/data_dir.
    if (!host_set && toml_cfg.server.host.has_value()) {
      host = *toml_cfg.server.host;
    }
    if (!port_set && toml_cfg.server.port.has_value()) {
      port = *toml_cfg.server.port;
    }
    if (!data_dir_set && toml_cfg.catalog.data_dir.has_value()) {
      data_dir = *toml_cfg.catalog.data_dir;
    }
  }

  if (data_dir.empty()) {
    std::fprintf(stderr,
                 "error: serve requires --data-dir or ASTER_DATA_DIR (or "
                 "catalog.data_dir in --config)\n");
    return 2;
  }

  cluster.ApplyTo(&toml_cfg.cluster);
  BlockStopSignals();
  auto catalog = OpenStore(data_dir, toml_cfg);
  if (!catalog.ok()) {
    std::fprintf(stderr, "error: %s\n", catalog.status().message().c_str());
    return 1;
  }

  aster::ApiHandler handler(catalog.value().get(), api_key);
  handler.set_version(kVersion);
  aster::HttpServer::Options hop;
  hop.host = host;
  hop.port = port;
  aster::HttpServer server(hop, handler);
  if (auto st = server.Listen(); !st.ok()) {
    std::fprintf(stderr, "error: listen failed: %s\n", st.message().c_str());
    return 1;
  }

  std::printf("aster %s serve  http://%s:%u\n", kVersion, host.c_str(),
              server.port());
  std::printf("data_dir=%s  api_key=%s\n", data_dir.c_str(),
              api_key.empty() ? "(none)" : "(set)");
  if (api_key.empty() && !IsLoopback(host)) {
    std::fprintf(stderr,
                 "warning: no API key: anyone who can reach this address can "
                 "read and change all data (set ASTER_API_KEY)\n");
  }
  std::printf(
      "endpoints: /health /metrics /v1/collections /v1/usage "
      "/v1/collections/{name}/stats /v1/cluster\n");
  ServeUntilStopped(server);
  std::printf("stopped\n");
  return 0;
}

int RunServeRpc(int argc, char** argv) {
  ClusterFlags cluster;
  const char* env_dir = std::getenv("ASTER_DATA_DIR");
  std::string data_dir = env_dir ? env_dir : "";
  std::string host = "127.0.0.1";
  uint16_t port = 9090;
  const char* config_path = nullptr;

  bool host_set = false;
  bool port_set = false;
  bool data_dir_set = false;
  bool tls = false;
  std::optional<bool> insecure;
  std::string tls_cert_file;
  std::string tls_key_file;
  std::string tls_ca_file;

  for (int i = 2; i < argc; ++i) {
    if (std::strcmp(argv[i], "--help") == 0 ||
        std::strcmp(argv[i], "-h") == 0) {
      PrintUsage(argv[0]);
      return 0;
    }
    auto need = [&](const char* flag) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "error: %s requires a value\n", flag);
        std::exit(2);
      }
      return argv[++i];
    };
    if (std::strcmp(argv[i], "--config") == 0) {
      config_path = need("--config");
    } else if (std::strcmp(argv[i], "--data-dir") == 0) {
      data_dir = need("--data-dir");
      data_dir_set = true;
    } else if (std::strcmp(argv[i], "--host") == 0) {
      host = need("--host");
      host_set = true;
    } else if (std::strcmp(argv[i], "--port") == 0) {
      port = ParsePortOrExit(need("--port"));
      port_set = true;
    } else if (cluster.Take(argc, argv, &i)) {
    } else if (std::strcmp(argv[i], "--tls") == 0) {
      tls = true;
    } else if (std::strcmp(argv[i], "--tls-insecure") == 0) {
      insecure = true;
    } else if (std::strcmp(argv[i], "--tls-cert") == 0) {
      tls_cert_file = need("--tls-cert");
    } else if (std::strcmp(argv[i], "--tls-key") == 0) {
      tls_key_file = need("--tls-key");
    } else if (std::strcmp(argv[i], "--tls-ca") == 0) {
      tls_ca_file = need("--tls-ca");
    } else {
      std::fprintf(stderr, "error: unknown argument: %s\n", argv[i]);
      PrintUsage(argv[0]);
      return 2;
    }
  }

  // A CA is given to check the clients with.
  const bool tls_insecure = insecure.value_or(tls_ca_file.empty());

  aster::cli::TomlConfig toml_cfg;
  if (config_path != nullptr) {
    auto cfg = aster::cli::LoadTomlConfigFile(config_path);
    if (!cfg.ok()) {
      std::fprintf(stderr, "error: config load failed: %s\n",
                   cfg.status().message().c_str());
      return 2;
    }
    toml_cfg = cfg.value();
    // CLI overrides TOML for host/port/data_dir.
    if (!host_set && toml_cfg.server.host.has_value()) {
      host = *toml_cfg.server.host;
    }
    if (!port_set && toml_cfg.server.port.has_value()) {
      port = *toml_cfg.server.port;
    }
    if (!data_dir_set && toml_cfg.catalog.data_dir.has_value()) {
      data_dir = *toml_cfg.catalog.data_dir;
    }
  }

  if (data_dir.empty()) {
    std::fprintf(stderr,
                 "error: serve-rpc requires --data-dir or ASTER_DATA_DIR (or "
                 "catalog.data_dir in --config)\n");
    return 2;
  }

  cluster.ApplyTo(&toml_cfg.cluster);
  BlockStopSignals();
  auto catalog = OpenStore(data_dir, toml_cfg);
  if (!catalog.ok()) {
    std::fprintf(stderr, "error: %s\n", catalog.status().message().c_str());
    return 1;
  }

  auto handler =
      std::make_shared<aster::rpc::AsterHandler>(catalog.value().get());
  aster::rpc::ThriftServer::Options sop;
  sop.host = host;
  sop.port = port;
  sop.tls = tls;
  sop.tls_insecure = tls_insecure;
  sop.tls_cert_file = tls_cert_file;
  sop.tls_key_file = tls_key_file;
  sop.tls_ca_file = tls_ca_file;
  aster::rpc::ThriftServer server(sop, handler);
  if (auto st = server.Listen(); !st.ok()) {
    std::fprintf(stderr, "error: thrift listen failed: %s\n",
                 st.message().c_str());
    return 1;
  }

  std::printf("aster %s serve-rpc  thrift://%s:%u (framed TCP%s)\n", kVersion,
              host.c_str(), server.port(), tls ? " + TLS" : "");
  std::printf("data_dir=%s\n", data_dir.c_str());
  if (!IsLoopback(host) && (!tls || tls_insecure)) {
    std::fprintf(stderr,
                 "warning: clients are not authenticated: anyone who can reach "
                 "this address can read and change all data\n");
  }
  std::printf("service: Aster (createCollection/upsert/get/remove/search)\n");
  ServeUntilStopped(server);
  std::printf("stopped\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "serve") == 0) {
    return RunServe(argc, argv);
  }
  if (argc >= 2 && std::strcmp(argv[1], "serve-rpc") == 0) {
    return RunServeRpc(argc, argv);
  }

  // The demo, also without naming it.
  const char* env = std::getenv("ASTER_DATA_DIR");
  std::string data_dir = env ? env : "";
  int start = 1;
  if (argc >= 2 && std::strcmp(argv[1], "demo") == 0) start = 2;
  for (int i = start; i < argc; ++i) {
    if (std::strcmp(argv[i], "--help") == 0 ||
        std::strcmp(argv[i], "-h") == 0) {
      PrintUsage(argv[0]);
      return 0;
    }
    if (std::strcmp(argv[i], "--data-dir") == 0) {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "error: --data-dir requires a path\n");
        return 2;
      }
      data_dir = argv[++i];
      continue;
    }
    std::fprintf(stderr, "error: unknown argument: %s\n", argv[i]);
    PrintUsage(argv[0]);
    return 2;
  }
  return RunDemo(data_dir);
}
