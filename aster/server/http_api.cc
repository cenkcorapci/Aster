#include "aster/server/http_api.h"

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "aster/metrics/metrics.h"
#include "aster/server/json.h"

namespace aster {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 16 * 1024 * 1024;  // 16 MiB JSON body cap
constexpr uint32_t kMaxTopK = 1000;
constexpr size_t kMaxDocIdLen = 512;
constexpr size_t kMaxBatchDocs = 10'000;
constexpr int64_t kMaxHnswM = 1024;
constexpr int64_t kMaxEfConstruction = 10'000;
constexpr int64_t kMaxEfSearch = 100'000;
constexpr int kSocketTimeoutSec = 30;  // one recv or send without progress

bool ConstantTimeEqual(const std::string& a, const std::string& b) {
  // Length leak is acceptable for API keys; avoid early-exit on content.
  const size_t n = a.size() > b.size() ? a.size() : b.size();
  unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
  for (size_t i = 0; i < n; ++i) {
    const unsigned char ac = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
    const unsigned char bc = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
    diff = static_cast<unsigned char>(diff | (ac ^ bc));
  }
  return diff == 0;
}

bool ValidDocId(const std::string& id) {
  if (id.empty() || id.size() > kMaxDocIdLen) return false;
  if (id == "." || id == "..") return false;
  for (char c : id) {
    if (c == '/' || c == '\\' || c == '\0') return false;
  }
  return true;
}

HttpResponse JsonStatus(int code, const std::string& msg) {
  HttpResponse r;
  r.status = code;
  r.body = std::string("{\"error\":\"") + json::Escape(msg) + "\"}";
  return r;
}

HttpResponse FromStatus(const Status& st) {
  int code = 500;
  switch (st.code()) {
    case StatusCode::kOk:
      code = 200;
      break;
    case StatusCode::kNotFound:
      code = 404;
      break;
    case StatusCode::kInvalidArgument:
      code = 400;
      break;
    case StatusCode::kIoError:
      code = 500;
      break;
    case StatusCode::kCorruption:
      code = 500;
      break;
    case StatusCode::kResourceExhausted:
      code = 429;
      break;
    case StatusCode::kUnavailable:
      code = 503;
      break;
    default:
      code = 500;
      break;
  }
  return JsonStatus(code, st.message().empty() ? "error" : st.message());
}

std::string QueryParam(const std::string& query, const char* key) {
  const std::string prefix = std::string(key) + "=";
  size_t i = 0;
  while (i < query.size()) {
    size_t amp = query.find('&', i);
    if (amp == std::string::npos) amp = query.size();
    const std::string part = query.substr(i, amp - i);
    if (part.rfind(prefix, 0) == 0) return part.substr(prefix.size());
    i = amp + 1;
  }
  return {};
}

Timestamp NowMicros() {
  return static_cast<Timestamp>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

// Reads vector, tags, metadata and timestamp (default: `now`) of a document.
// False when the vector is missing or malformed.
bool ParseDocument(const std::string& body, Timestamp now, Row* row) {
  auto vec = json::GetFloatArray(body, "vector");
  if (!vec) return false;
  row->vector = std::move(*vec);
  if (auto tags = json::GetStringArray(body, "tags")) {
    row->tags.insert(tags->begin(), tags->end());
  }
  if (auto meta = json::GetString(body, "metadata")) row->metadata = *meta;
  const auto ts = json::GetInt(body, "timestamp");
  row->timestamp = ts ? static_cast<Timestamp>(*ts) : now;
  return true;
}

std::string Lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

// Reads an optional integer setting. False when it is not within [min, max].
template <typename T>
bool ReadSetting(const std::string& body, const char* key, int64_t min,
                 int64_t max, std::optional<T>* out) {
  const auto value = json::GetInt(body, key);
  if (!value) return true;
  if (*value < min || *value > max) return false;
  *out = static_cast<T>(*value);
  return true;
}

HttpResponse BadSetting(const char* key, int64_t min, int64_t max) {
  return JsonStatus(400, std::string(key) + " must be between " +
                             std::to_string(min) + " and " +
                             std::to_string(max));
}

// Reads the settings that can change while a collection is in use, for both
// creating and changing one. Returns the answer for an invalid one. `any` tells
// whether there was one.
std::optional<HttpResponse> ParseChanges(const std::string& body,
                                         CollectionChanges* changes,
                                         bool* any = nullptr) {
  constexpr int64_t kMax64 = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMax32 = std::numeric_limits<uint32_t>::max();
  if (!ReadSetting(body, "max_vectors", 0, kMax64, &changes->max_vectors)) {
    return BadSetting("max_vectors", 0, kMax64);
  }
  if (!ReadSetting(body, "memory_budget_bytes", 0, kMax64,
                   &changes->memory_budget_bytes)) {
    return BadSetting("memory_budget_bytes", 0, kMax64);
  }
  if (!ReadSetting(body, "max_qps", 0, kMax32, &changes->max_qps)) {
    return BadSetting("max_qps", 0, kMax32);
  }
  if (!ReadSetting(body, "storage_quota_bytes", 0, kMax64,
                   &changes->storage_quota_bytes)) {
    return BadSetting("storage_quota_bytes", 0, kMax64);
  }
  if (auto isolation = json::GetString(body, "isolation")) {
    changes->isolation = IsolationLevelFromString(*isolation);
    if (!changes->isolation) return JsonStatus(400, "unknown isolation");
  }
  bool found = changes->max_vectors || changes->memory_budget_bytes ||
               changes->max_qps || changes->storage_quota_bytes ||
               changes->isolation;
#if ASTER_ENABLE_HNSW
  // The second name is the older one.
  for (const char* key : {"hnsw_ef_search", "hnsw_ef_search_default"}) {
    if (!ReadSetting(body, key, 1, kMaxEfSearch,
                     &changes->hnsw_ef_search_default)) {
      return BadSetting(key, 1, kMaxEfSearch);
    }
  }
  found = found || changes->hnsw_ef_search_default;
#endif
  if (any != nullptr) *any = found;
  return std::nullopt;
}

// The configuration in effect, with the names that PUT and PATCH take.
std::string DescribeCollection(const CollectionInfo& info) {
  const ResourceLimits& limits = info.resource_limits;
  std::ostringstream os;
  os << "{\"name\":\"" << json::Escape(info.name)
     << "\",\"dimension\":" << info.dimension << ",\"metric\":\""
     << Catalog::MetricToString(info.metric) << "\",\"storage_mode\":\""
     << Lower(ToString(info.storage_mode)) << "\"";
#if ASTER_ENABLE_HNSW
  const HnswParams defaults;
  const auto or_default = [](uint32_t value, uint32_t fallback) {
    return value > 0 ? value : fallback;
  };
  os << ",\"hnsw_m\":" << or_default(info.hnsw_m, defaults.m)
     << ",\"hnsw_ef_construction\":"
     << or_default(info.hnsw_ef_construction, defaults.ef_construction)
     << ",\"hnsw_ef_search\":"
     << or_default(info.hnsw_ef_search_default, defaults.ef_search_default);
  // The name before 1.6.0.
  if (info.hnsw_ef_search_default > 0) {
    os << ",\"hnsw_ef_search_default\":" << info.hnsw_ef_search_default;
  }
#endif
  os << ",\"max_vectors\":" << limits.max_vectors
     << ",\"memory_budget_bytes\":" << limits.memory_budget_bytes
     << ",\"max_qps\":" << limits.max_qps
     << ",\"storage_quota_bytes\":" << limits.storage_quota_bytes
     << ",\"isolation\":\"" << Lower(ToString(limits.isolation)) << "\"}";
  return os.str();
}

// Decodes %XX escapes (invalid escapes are kept verbatim). '+' is left as-is
// because this is applied to path segments, not form data.
std::string PercentDecode(const std::string& in) {
  auto hexval = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size() && hexval(in[i + 1]) >= 0 &&
        hexval(in[i + 2]) >= 0) {
      out += static_cast<char>(hexval(in[i + 1]) * 16 + hexval(in[i + 2]));
      i += 2;
    } else {
      out += in[i];
    }
  }
  return out;
}

std::vector<std::string> SplitPath(const std::string& path) {
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') ++i;
    if (i >= path.size()) break;
    size_t j = i;
    while (j < path.size() && path[j] != '/') ++j;
    parts.push_back(PercentDecode(path.substr(i, j - i)));
    i = j;
  }
  return parts;
}

// accept() on a listening socket is not woken by shutdown() on Darwin.
// A short self-connect unblocks it without closing the descriptor out from
// under Serve(), which would race a concurrent accept().
void WakeListenSocket(const std::string& host, uint16_t port) {
  if (port == 0) return;
  std::string dest = host;
  if (dest.empty() || dest == "0.0.0.0") dest = "127.0.0.1";
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return;
  sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, dest.c_str(), &addr.sin_addr) == 1) {
    ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  }
  ::close(fd);
}

bool SendAll(int fd, std::string_view bytes) {
  while (!bytes.empty()) {
    const ssize_t n = ::send(fd, bytes.data(), bytes.size(), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    bytes.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

// Appends what the socket has to *in. False on EOF, timeout or error.
bool ReceiveSome(int fd, std::string* in) {
  char buf[16 * 1024];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    in->append(buf, static_cast<size_t>(n));
    return true;
  }
}

struct RequestHead {
  HttpRequest request;  // without the body
  size_t body_bytes = 0;
  bool keep_alive = true;
  bool expects_continue = false;
  bool has_transfer_encoding = false;
};

// Parses the request line and headers, without the final blank line. False if
// they are malformed or over a limit.
bool ParseHead(std::string_view text, RequestHead* head) {
  const auto next_line = [&text] {
    const size_t end = text.find("\r\n");
    const std::string_view line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 2);
    return line;
  };

  HttpRequest& req = head->request;
  std::string_view line = next_line();
  const size_t method_end = line.find(' ');
  if (method_end == std::string_view::npos) return false;
  req.method = line.substr(0, method_end);
  line.remove_prefix(method_end + 1);
  const size_t target_end = line.find(' ');
  const std::string_view target = line.substr(0, target_end);
  if (target.empty() || target.size() > 2048) return false;
  const size_t q = target.find('?');
  req.path = target.substr(0, q);
  if (q != std::string_view::npos) req.query = target.substr(q + 1);
  head->keep_alive = target_end != std::string_view::npos &&
                     line.substr(target_end + 1) == "HTTP/1.1";

  bool saw_length = false;
  while (!text.empty()) {
    line = next_line();
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string key = Lower(line.substr(0, colon));
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
      val.remove_prefix(1);
    }
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) {
      val.remove_suffix(1);
    }
    if (key == "content-length") {
      if (val.empty() || val.size() > 10) return false;
      size_t want = 0;
      for (char c : val) {
        if (c < '0' || c > '9') return false;
        want = want * 10 + static_cast<size_t>(c - '0');
      }
      if (want > kMaxBodyBytes) return false;
      // Two lengths would leave it open where the next request starts.
      if (saw_length && want != head->body_bytes) return false;
      saw_length = true;
      head->body_bytes = want;
    } else if (key == "transfer-encoding") {
      head->has_transfer_encoding = true;
    } else if (key == "connection") {
      const std::string options = Lower(val);
      if (options.find("close") != std::string::npos) {
        head->keep_alive = false;
      } else if (options.find("keep-alive") != std::string::npos) {
        head->keep_alive = true;
      }
    } else if (key == "expect") {
      head->expects_continue = Lower(val) == "100-continue";
    } else if (key == "x-api-key") {
      if (val.size() > 512) return false;
      req.api_key = val;
    } else if (key == "authorization" && val.starts_with("Bearer ")) {
      if (val.size() > 512 + 7) return false;
      req.api_key = val.substr(7);
    }
  }
  return true;
}

const char* ReasonPhrase(int status) {
  switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 411: return "Length Required";
    case 429: return "Too Many Requests";
    case 503: return "Service Unavailable";
    default: return "Error";
  }
}

bool SendResponse(int fd, const HttpResponse& resp, bool keep_alive) {
  std::string out;
  out.reserve(resp.body.size() + 160);
  out += "HTTP/1.1 ";
  out += std::to_string(resp.status);
  out += ' ';
  out += ReasonPhrase(resp.status);
  out += "\r\nContent-Type: ";
  out += resp.content_type;
  out += "\r\nContent-Length: ";
  out += std::to_string(resp.body.size());
  out += keep_alive ? "\r\nConnection: keep-alive\r\n\r\n"
                    : "\r\nConnection: close\r\n\r\n";
  out += resp.body;
  return SendAll(fd, out);
}

}  // namespace

ApiHandler::ApiHandler(Catalog* catalog, std::string expected_api_key)
    : catalog_(catalog), expected_api_key_(std::move(expected_api_key)) {}

HttpResponse ApiHandler::Handle(const HttpRequest& req) const {
  if (req.method == "GET" && req.path == "/health") {
    return {200, "application/json", "{\"ok\":true}"};
  }

  if (!expected_api_key_.empty() &&
      !ConstantTimeEqual(req.api_key, expected_api_key_)) {
    return JsonStatus(401, "unauthorized");
  }

  if (req.method == "GET" && req.path == "/metrics") {
    const auto u = catalog_->Usage();
    auto& reg = MetricsRegistry::Instance();
    reg.Gauge("collection_count").Set(static_cast<int64_t>(u.collections));
    reg.Gauge("vectors_estimate")
        .Set(static_cast<int64_t>(u.vectors_estimate));
    reg.Gauge("segment_count").Set(static_cast<int64_t>(u.segments));
    reg.Gauge("memtable_rows").Set(static_cast<int64_t>(u.memtable_rows));
    reg.Gauge("compaction_backlog")
        .Set(static_cast<int64_t>(u.compaction_backlog));
    HttpResponse r;
    r.status = 200;
    r.content_type = "text/plain; version=0.0.4; charset=utf-8";
    r.body = reg.RenderPrometheus();
    r.body += "# HELP aster_build_info Build information (value is always 1)\n";
    r.body += "# TYPE aster_build_info gauge\n";
    r.body += "aster_build_info{version=\"" + json::Escape(version_) +
              "\"} 1\n";
    return r;
  }
  if (req.method == "GET" && req.path == "/v1/usage") {
    const auto u = catalog_->Usage();
    std::ostringstream os;
    os << "{\"collections\":" << u.collections
       << ",\"vectors_estimate\":" << u.vectors_estimate
       << ",\"upserts\":" << u.upserts << ",\"deletes\":" << u.deletes
       << ",\"searches\":" << u.searches << ",\"gets\":" << u.gets << "}";
    return {200, "application/json", os.str()};
  }

  // Durable scale-down hook: flush every collection so WAL is sealed before
  // the pod is killed (preStop / drain). Idempotent.
  if (req.method == "POST" && req.path == "/v1/admin/drain") {
    const auto cols = catalog_->ListCollections();
    size_t flushed = 0;
    for (const auto& c : cols) {
      if (c.dimension == 0) continue;  // created but not configured: no data
      auto st = catalog_->Flush(c.name);
      if (st.code() == StatusCode::kNotFound) continue;  // dropped meanwhile
      if (!st.ok()) {
        return JsonStatus(500, "drain flush failed: " + st.message());
      }
      ++flushed;
    }
    std::ostringstream os;
    os << "{\"status\":\"drained\",\"collections_flushed\":" << flushed << "}";
    MetricsRegistry::Instance().Counter("drain_total").Inc();
    return {200, "application/json", os.str()};
  }

  const auto parts = SplitPath(req.path);
  // /v1/collections
  if (parts.size() == 2 && parts[0] == "v1" && parts[1] == "collections") {
    if (req.method == "GET") {
      std::ostringstream os;
      os << "{\"collections\":[";
      bool first = true;
      for (const auto& c : catalog_->ListCollections()) {
        if (!first) os << ',';
        first = false;
        os << DescribeCollection(c);
      }
      os << "]}";
      return {200, "application/json", os.str()};
    }
    return JsonStatus(405, "method not allowed");
  }

  // /v1/collections/{name}
  if (parts.size() == 3 && parts[0] == "v1" && parts[1] == "collections") {
    const std::string& name = parts[2];
    if (req.method == "GET") {
      auto info = catalog_->GetCollection(name);
      if (!info) return JsonStatus(404, "collection not found");
      return {200, "application/json", DescribeCollection(*info)};
    }
    if (req.method == "PATCH") {
      for (const char* key : {"dimension", "metric", "storage_mode", "hnsw_m",
                              "hnsw_ef_construction"}) {
        if (json::GetInt(req.body, key) || json::GetString(req.body, key)) {
          return JsonStatus(400, std::string(key) +
                                     " is fixed when a collection is created");
        }
      }
      CollectionChanges changes;
      bool any = false;
      if (auto error = ParseChanges(req.body, &changes, &any)) return *error;
      if (!any) return JsonStatus(400, "no setting to change");
      auto updated = catalog_->UpdateCollection(name, changes);
      if (!updated.ok()) return FromStatus(updated.status());
      return {200, "application/json", DescribeCollection(updated.value())};
    }
    if (req.method == "PUT") {
      CollectionInfo info;
      info.name = name;
      auto dim = json::GetInt(req.body, "dimension");
      if (!dim || *dim <= 0) return JsonStatus(400, "dimension required");
      if (*dim > static_cast<int64_t>(Catalog::kMaxDimension)) {
        return JsonStatus(400, "dimension too large");
      }
      info.dimension = static_cast<uint32_t>(*dim);
      auto metric_s = json::GetString(req.body, "metric");
      const std::string metric_name =
          metric_s.has_value() && !metric_s->empty() ? *metric_s : "cosine";
      auto metric = Catalog::MetricFromString(metric_name);
      if (!metric.ok()) return FromStatus(metric.status());
      info.metric = metric.value();
      if (auto sm = json::GetString(req.body, "storage_mode")) {
        const std::string& mode = *sm;
        if (mode == "hot" || mode == "HOT") {
          info.storage_mode = StorageMode::kHot;
        } else if (mode == "warm" || mode == "WARM") {
          info.storage_mode = StorageMode::kWarm;
        } else if (mode == "cold" || mode == "COLD") {
          info.storage_mode = StorageMode::kCold;
        } else {
          return JsonStatus(400, "unknown storage_mode");
        }
      }
      CollectionChanges settings;
      if (auto error = ParseChanges(req.body, &settings)) return *error;
      settings.ApplyTo(&info);
#if ASTER_ENABLE_HNSW
      std::optional<uint32_t> m, ef_construction;
      if (!ReadSetting(req.body, "hnsw_m", 2, kMaxHnswM, &m)) {
        return BadSetting("hnsw_m", 2, kMaxHnswM);
      }
      if (!ReadSetting(req.body, "hnsw_ef_construction", 1, kMaxEfConstruction,
                       &ef_construction)) {
        return BadSetting("hnsw_ef_construction", 1, kMaxEfConstruction);
      }
      info.hnsw_m = m.value_or(0);
      info.hnsw_ef_construction = ef_construction.value_or(0);
#endif
      auto st = catalog_->CreateCollection(info);
      if (!st.ok()) {
        const std::string& msg = st.message();
        if (msg.find("already exists") != std::string::npos ||
            msg.find("already configured") != std::string::npos) {
          return {200, "application/json",
                  std::string("{\"name\":\"") + json::Escape(name) +
                      "\",\"status\":\"exists\"}"};
        }
        return FromStatus(st);
      }
      return {201, "application/json",
              std::string("{\"name\":\"") + json::Escape(name) +
                  "\",\"status\":\"created\"}"};
    }
    if (req.method == "DELETE") {
      auto st = catalog_->DropCollection(name);
      if (!st.ok()) return FromStatus(st);
      return {200, "application/json", "{\"status\":\"dropped\"}"};
    }
    return JsonStatus(405, "method not allowed");
  }

  // /v1/collections/{name}/docs|flush|compact|search|stats
  if (parts.size() == 4 && parts[0] == "v1" && parts[1] == "collections") {
    const std::string& name = parts[2];
    const std::string& action = parts[3];
    if (action == "stats" && req.method == "GET") {
      auto stats = catalog_->Stats(name);
      if (!stats) return JsonStatus(404, "collection not found");
      std::ostringstream os;
      os << "{\"name\":\"" << json::Escape(name)
         << "\",\"dimension\":" << stats->dimension << ",\"metric\":\""
         << Catalog::MetricToString(stats->metric)
         << "\",\"vectors_estimate\":" << stats->vectors_estimate
         << ",\"segment_count\":" << stats->segments
         << ",\"memtable_rows\":" << stats->memtable_rows
         << ",\"write_memory_bytes\":" << stats->write_memory_bytes
         << ",\"compaction_backlog\":" << stats->compaction_backlog
         << ",\"idle_merge_pending\":"
         << (stats->idle_merge_pending ? "true" : "false") << "}";
      return {200, "application/json", os.str()};
    }
    if (action == "docs" && req.method == "POST") {
      const auto docs = json::GetObjectArray(req.body, "docs");
      if (!docs) return JsonStatus(400, "docs must be an array of objects");
      if (docs->size() > kMaxBatchDocs) {
        return JsonStatus(400, "too many docs in one batch");
      }
      const Timestamp now = NowMicros();
      std::vector<Row> rows;
      rows.reserve(docs->size());
      std::unordered_set<std::string> ids;
      for (size_t i = 0; i < docs->size(); ++i) {
        const auto fail = [i](const char* what) {
          return JsonStatus(400, "docs[" + std::to_string(i) + "]: " + what);
        };
        Row row;
        if (auto id = json::GetString((*docs)[i], "id")) row.id = std::move(*id);
        if (!ValidDocId(row.id)) return fail("invalid document id");
        if (!ids.insert(row.id).second) return fail("duplicate document id");
        if (!ParseDocument((*docs)[i], now, &row)) return fail("vector required");
        rows.push_back(std::move(row));
      }
      const size_t n = rows.size();
      const auto t0 = std::chrono::steady_clock::now();
      const auto st = catalog_->UpsertBatch(name, std::move(rows));
      const auto ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
      MetricsRegistry::Instance().Histogram("write_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      MetricsRegistry::Instance().Counter("upserts_total").Inc(n);
      return {200, "application/json",
              "{\"status\":\"ok\",\"upserted\":" + std::to_string(n) + "}"};
    }
    if (action == "flush" && req.method == "POST") {
      const auto t0 = std::chrono::steady_clock::now();
      CatalogFlushStats flush_stats;
      auto st = catalog_->Flush(name, &flush_stats);
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("flush_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      std::ostringstream os;
      os << "{\"status\":\"flushed\""
         << ",\"memtable_flush_seconds\":" << flush_stats.memtable_flush_seconds
         << ",\"index_build_seconds\":" << flush_stats.index_build_seconds
         << "}";
      return {200, "application/json", os.str()};
    }
    if (action == "compact" && req.method == "POST") {
      auto st = catalog_->Compact(name);
      if (!st.ok()) return FromStatus(st);
      return {200, "application/json", "{\"status\":\"compacted\"}"};
    }
    if (action == "search" && req.method == "POST") {
      auto vec = json::GetFloatArray(req.body, "vector");
      if (!vec) return JsonStatus(400, "vector required");
      SearchRequest search;
      search.vector = std::move(*vec);
      if (auto k = json::GetInt(req.body, "top_k")) {
        if (*k <= 0 || *k > static_cast<int64_t>(kMaxTopK)) {
          return JsonStatus(400, "top_k out of range");
        }
        search.top_k = static_cast<uint32_t>(*k);
      }
      if (auto ef = json::GetInt(req.body, "ef_search")) {
        if (*ef < 0 || *ef > kMaxEfSearch) {
          return JsonStatus(400, "ef_search out of range");
        }
        search.ef_search = static_cast<uint32_t>(*ef);
      }
      if (auto tags = json::GetStringArray(req.body, "tags")) {
        search.tags.insert(tags->begin(), tags->end());
      }
      const auto t0 = std::chrono::steady_clock::now();
      auto hits = catalog_->Search(name, search);
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("read_latency_ms").Observe(ms);
      MetricsRegistry::Instance()
          .Histogram("hnsw_search_latency")
          .Observe(ms);
      if (!hits.ok()) return FromStatus(hits.status());
      MetricsRegistry::Instance().Counter("searches_total").Inc();
      std::ostringstream os;
      os << "{\"hits\":[";
      bool first = true;
      for (const auto& h : hits.value()) {
        if (!first) os << ',';
        first = false;
        os << "{\"id\":\"" << json::Escape(h.id) << "\",\"score\":" << h.score
           << "}";
      }
      os << "]}";
      return {200, "application/json", os.str()};
    }
    return JsonStatus(404, "not found");
  }

  // /v1/collections/{name}/docs/{id}
  if (parts.size() == 5 && parts[0] == "v1" && parts[1] == "collections" &&
      parts[3] == "docs") {
    const std::string& name = parts[2];
    const std::string& id = parts[4];
    if (!ValidDocId(id)) return JsonStatus(400, "invalid document id");
    if (req.method == "GET") {
      auto row = catalog_->Get(name, id);
      if (!row.ok()) return FromStatus(row.status());
      MetricsRegistry::Instance().Counter("gets_total").Inc();
      if (!row.value()) return JsonStatus(404, "document not found");
      const Row& r = *row.value();
      std::ostringstream os;
      os << "{\"id\":\"" << json::Escape(r.id) << "\",\"vector\":[";
      for (size_t i = 0; i < r.vector.size(); ++i) {
        if (i) os << ',';
        os << r.vector[i];
      }
      os << "],\"tags\":[";
      bool first = true;
      for (const auto& t : r.tags) {
        if (!first) os << ',';
        first = false;
        os << '"' << json::Escape(t) << '"';
      }
      os << "],\"timestamp\":" << r.timestamp << ",\"metadata\":\""
         << json::Escape(r.metadata) << "\"}";
      return {200, "application/json", os.str()};
    }
    if (req.method == "PUT") {
      Row row;
      row.id = id;
      if (!ParseDocument(req.body, NowMicros(), &row)) {
        return JsonStatus(400, "vector required");
      }
      const auto t0 = std::chrono::steady_clock::now();
      auto st = catalog_->Upsert(name, std::move(row));
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("write_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      MetricsRegistry::Instance().Counter("upserts_total").Inc();
      return {200, "application/json", "{\"status\":\"ok\"}"};
    }
    if (req.method == "DELETE") {
      Timestamp ts = 0;
      if (auto q = QueryParam(req.query, "timestamp"); !q.empty()) {
        ts = static_cast<Timestamp>(std::stoull(q));
      } else if (auto body_ts = json::GetInt(req.body, "timestamp")) {
        ts = static_cast<Timestamp>(*body_ts);
      } else {
        ts = static_cast<Timestamp>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
      }
      const auto t0 = std::chrono::steady_clock::now();
      auto st = catalog_->Delete(name, id, ts);
      const auto ms =
          std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - t0)
              .count();
      MetricsRegistry::Instance().Histogram("delete_latency_ms").Observe(ms);
      if (!st.ok()) return FromStatus(st);
      MetricsRegistry::Instance().Counter("deletes_total").Inc();
      return {200, "application/json", "{\"status\":\"deleted\"}"};
    }
    return JsonStatus(405, "method not allowed");
  }

  return JsonStatus(404, "not found");
}

HttpServer::HttpServer(Options options, ApiHandler handler)
    : options_(std::move(options)), handler_(std::move(handler)) {}

HttpServer::~HttpServer() {
  Stop();
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
}

Status HttpServer::Listen() {
  // A client disconnecting mid-response must not kill the process.
  std::signal(SIGPIPE, SIG_IGN);
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) return Status::IoError("socket failed");
  int yes = 1;
  ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(options_.port);
  if (::inet_pton(AF_INET, options_.host.c_str(), &addr.sin_addr) != 1) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return Status::InvalidArgument("bad host");
  }
  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) <
      0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return Status::IoError("bind failed");
  }
  if (::listen(listen_fd_, 512) < 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return Status::IoError("listen failed");
  }
  sockaddr_in bound {};
  socklen_t len = sizeof(bound);
  if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &len) ==
      0) {
    bound_port_ = ntohs(bound.sin_port);
  } else {
    bound_port_ = options_.port;
  }
  return Status::Ok();
}

void HttpServer::Stop() {
  stop_.store(true);
  // Serve() snapshots listen_fd_ and may still be blocked in accept().
  // The self-connect wakes it; the descriptor stays open until the destructor,
  // after the caller has joined the serve thread.
  WakeListenSocket(options_.host, bound_port_);
}

bool HttpServer::Crowded() const {
  std::lock_guard lock(mu_);
  return !waiting_.empty() && workers_.size() >= options_.max_connections;
}

// Waits for the first byte of the next request.
bool HttpServer::WaitForRequest(int fd) const {
  constexpr int kSliceMs = 250;
  for (int waited = 0; waited < options_.idle_timeout_ms; waited += kSliceMs) {
    pollfd p{fd, POLLIN, 0};
    const int n = ::poll(&p, 1, kSliceMs);
    if (n > 0) return true;
    if (n < 0 && errno != EINTR) return false;
    if (stop_.load() || Crowded()) return false;
  }
  return false;
}

void HttpServer::HandleClient(int fd) {
  const int yes = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
  timeval timeout{};
  timeout.tv_sec = kSocketTimeoutSec;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  std::string in;  // received but not consumed; may hold pipelined requests
  while (!stop_.load()) {
    if (in.empty() && !WaitForRequest(fd)) return;

    size_t head_end;
    size_t scanned = 0;
    while ((head_end = in.find("\r\n\r\n", scanned)) == std::string::npos) {
      if (in.size() > kMaxHeaderBytes) return;
      scanned = in.size() < 3 ? 0 : in.size() - 3;
      if (!ReceiveSome(fd, &in)) return;
    }
    RequestHead head;
    if (!ParseHead(std::string_view(in).substr(0, head_end), &head)) return;
    if (head.has_transfer_encoding) {
      SendResponse(fd, JsonStatus(411, "Content-Length required"), false);
      return;
    }
    const size_t body_begin = head_end + 4;
    const size_t end = body_begin + head.body_bytes;
    if (in.size() < end) {
      if (head.expects_continue &&
          !SendAll(fd, "HTTP/1.1 100 Continue\r\n\r\n")) {
        return;
      }
      in.reserve(end);
      while (in.size() < end) {
        if (!ReceiveSome(fd, &in)) return;
      }
    }
    if (in.size() == end) {  // the usual case: no copy
      in.erase(0, body_begin);
      head.request.body = std::move(in);
      in = std::string();
    } else {
      head.request.body = in.substr(body_begin, head.body_bytes);
      in.erase(0, end);
    }

    HttpResponse resp;
    try {
      resp = handler_.Handle(head.request);
    } catch (const std::exception& e) {
      resp = JsonStatus(500, e.what());
    }
    const bool keep = head.keep_alive && !stop_.load() && !Crowded();
    if (!SendResponse(fd, resp, keep) || !keep) return;
  }
}

void HttpServer::Work() {
  std::unique_lock lock(mu_);
  for (;;) {
    ++idle_workers_;
    work_ready_.wait(lock, [&] { return !waiting_.empty() || stop_.load(); });
    --idle_workers_;
    if (waiting_.empty()) return;
    const int fd = waiting_.front();
    waiting_.pop_front();
    open_.insert(fd);
    lock.unlock();
    HandleClient(fd);
    lock.lock();
    open_.erase(fd);  // before close(): the number may be reused at once
    ::close(fd);
  }
}

void HttpServer::Dispatch(int fd) {
  std::lock_guard lock(mu_);
  waiting_.push_back(fd);
  if (idle_workers_ < waiting_.size() &&
      workers_.size() < std::max<size_t>(1, options_.max_connections)) {
    try {
      workers_.emplace_back([this] { Work(); });
    } catch (const std::system_error&) {
      // Out of threads: existing workers get to it. Without any, refuse.
      if (workers_.empty()) {
        waiting_.pop_back();
        ::close(fd);
      }
    }
  }
  work_ready_.notify_one();
}

void HttpServer::Serve() {
  const int listen_fd = listen_fd_;
  while (!stop_.load() && listen_fd >= 0) {
    const int fd = ::accept(listen_fd, nullptr, nullptr);
    if (fd < 0) {
      if (stop_.load()) break;
      if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
        // Nothing to accept with until a connection closes; do not spin.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      continue;
    }
    if (stop_.load()) {
      ::close(fd);
      break;
    }
    Dispatch(fd);
  }

  std::vector<std::thread> workers;
  {
    std::lock_guard lock(mu_);
    for (int fd : waiting_) ::close(fd);
    waiting_.clear();
    // Wakes workers blocked in recv(); responses can still be sent.
    for (int fd : open_) ::shutdown(fd, SHUT_RD);
    workers.swap(workers_);
  }
  work_ready_.notify_all();
  for (std::thread& t : workers) t.join();
}

}  // namespace aster
