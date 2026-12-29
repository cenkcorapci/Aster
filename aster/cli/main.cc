// Aster CLI:
//   bazel run //aster/cli:aster -- demo [--data-dir PATH]
//   bazel run //aster/cli:aster -- serve --data-dir PATH [--port 8080] [--api-key KEY]
//   bazel run //aster/cli:aster -- serve-rpc --data-dir PATH [--port 9090]
//
// `serve` is the Firebase-style HTTP API for local / single-node SaaS.
// `serve-rpc` is the framed-TCP Thrift Aster service (M4-T02).
// Container: ASTER_DATA_DIR=/data

#include <signal.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>

#include "aster/core/version.h"
#include "aster/db/db.h"
#include "aster/distributed/ring.h"
#include "aster/rpc/handler.h"
#include "aster/rpc/server.h"
#include "aster/server/catalog.h"
#include "aster/server/http_api.h"
#include "aster/cli/toml_config_loader.h"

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
               "\n"
               "TOML config:\n"
               "  --config PATH    Loads server + catalog knobs\n"
               "\n"
               "Aster %s\n",
               argv0, argv0, argv0, argv0, kVersion);
}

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
              hits.empty() ? "doc-0" : hits[0].id.c_str(),
              replicas[0].c_str(), replicas[1].c_str());
  return 0;
}

sigset_t StopSignals() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGTERM);
  sigaddset(&set, SIGINT);
  return set;
}

// Before any thread starts, as threads inherit it.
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

bool IsLoopback(const std::string& host) { return host.starts_with("127."); }

int RunServe(int argc, char** argv) {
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
  bool have_toml = false;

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
    have_toml = true;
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
    std::fprintf(
        stderr,
        "error: serve requires --data-dir or ASTER_DATA_DIR (or catalog.data_dir in --config)\n");
    return 2;
  }

  aster::Catalog::Options opt;
  opt.data_dir = data_dir;
  if (have_toml) {
    if (toml_cfg.catalog.wal_sync.has_value()) {
      opt.wal_sync = *toml_cfg.catalog.wal_sync;
    }
    if (toml_cfg.catalog.memtable_flush_bytes.has_value()) {
      opt.memtable_flush_bytes = *toml_cfg.catalog.memtable_flush_bytes;
    }
    if (toml_cfg.catalog.compaction_tier_threshold.has_value()) {
      opt.compaction_tier_threshold =
          *toml_cfg.catalog.compaction_tier_threshold;
    }
    if (toml_cfg.catalog.max_segments_before_compact.has_value()) {
      opt.max_segments_before_compact =
          *toml_cfg.catalog.max_segments_before_compact;
    }
    if (toml_cfg.catalog.idle_compaction_ms.has_value()) {
      opt.idle_compaction_ms = *toml_cfg.catalog.idle_compaction_ms;
    }
  }
  BlockStopSignals();
  auto catalog = aster::Catalog::Open(opt);
  if (!catalog.ok()) {
    std::fprintf(stderr, "error: catalog open failed: %s\n",
                 catalog.status().message().c_str());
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
  std::printf("endpoints: /health /metrics /v1/collections /v1/usage /v1/collections/{name}/stats\n");
  ServeUntilStopped(server);
  std::printf("stopped\n");
  return 0;
}

int RunServeRpc(int argc, char** argv) {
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
  bool have_toml = false;
  if (config_path != nullptr) {
    auto cfg = aster::cli::LoadTomlConfigFile(config_path);
    if (!cfg.ok()) {
      std::fprintf(stderr, "error: config load failed: %s\n",
                   cfg.status().message().c_str());
      return 2;
    }
    have_toml = true;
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
                 "error: serve-rpc requires --data-dir or ASTER_DATA_DIR (or catalog.data_dir in --config)\n");
    return 2;
  }

  aster::Catalog::Options opt;
  opt.data_dir = data_dir;
  if (have_toml) {
    if (toml_cfg.catalog.wal_sync.has_value()) {
      opt.wal_sync = *toml_cfg.catalog.wal_sync;
    }
    if (toml_cfg.catalog.memtable_flush_bytes.has_value()) {
      opt.memtable_flush_bytes = *toml_cfg.catalog.memtable_flush_bytes;
    }
    if (toml_cfg.catalog.compaction_tier_threshold.has_value()) {
      opt.compaction_tier_threshold =
          *toml_cfg.catalog.compaction_tier_threshold;
    }
    if (toml_cfg.catalog.max_segments_before_compact.has_value()) {
      opt.max_segments_before_compact =
          *toml_cfg.catalog.max_segments_before_compact;
    }
    if (toml_cfg.catalog.idle_compaction_ms.has_value()) {
      opt.idle_compaction_ms = *toml_cfg.catalog.idle_compaction_ms;
    }
  }
  BlockStopSignals();
  auto catalog = aster::Catalog::Open(opt);
  if (!catalog.ok()) {
    std::fprintf(stderr, "error: catalog open failed: %s\n",
                 catalog.status().message().c_str());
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

  std::printf(
      "aster %s serve-rpc  thrift://%s:%u (framed TCP%s)\n", kVersion,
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

  // demo (explicit or legacy flags)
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
