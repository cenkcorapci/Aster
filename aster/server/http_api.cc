// Routes of the HTTP API. Handle() finds out which operation a request asks
// for; there is one method for each. Reading and writing JSON is left to
// api_json.

#include "aster/server/http_api.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "aster/metrics/metrics.h"
#include "aster/query/refine.h"
#include "aster/server/api_json.h"
#include "aster/server/column_json.h"
#include "aster/server/json.h"

namespace aster {
namespace {

using api::FromStatus;
using api::JsonStatus;
using api::PercentDecode;
using api::QueryParam;

constexpr size_t kMaxBatchDocs = 10'000;

bool ConstantTimeEqual(const std::string& a, const std::string& b) {
  // Length leak is acceptable for API keys; avoid early-exit on content.
  const size_t n = a.size() > b.size() ? a.size() : b.size();
  unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
  for (size_t i = 0; i < n; ++i) {
    const unsigned char ac =
        i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
    const unsigned char bc =
        i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
    diff = static_cast<unsigned char>(diff | (ac ^ bc));
  }
  return diff == 0;
}

std::string NewQueryId() {
  static const uint64_t start = std::random_device{}();
  static std::atomic<uint64_t> next{0};
  std::ostringstream id;
  id << "q-" << std::hex << start << '-' << ++next;
  return id.str();
}

Timestamp NowMicros() {
  return static_cast<Timestamp>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

// Time since it was made, for the latency metrics.
class Stopwatch {
 public:
  void Report(const char* histogram) const {
    const std::chrono::duration<double, std::milli> passed =
        std::chrono::steady_clock::now() - begin_;
    MetricsRegistry::Instance().Histogram(histogram).Observe(passed.count());
  }

 private:
  std::chrono::steady_clock::time_point begin_ =
      std::chrono::steady_clock::now();
};

// Searches for as many candidates as it takes to fill the result.
Result<RefinedHits> FindAndRefine(const CollectionStore& store,
                                  const std::string& collection,
                                  SearchRequest search,
                                  const Refinement& refinement,
                                  const CollectionShape* shape,
                                  std::optional<Consistency> consistency) {
  RefinedHits out;
  if (!refinement.active()) {
    auto hits = store.Find(collection, search, consistency);
    if (!hits.ok()) return hits.status();
    out.hits = std::move(hits).value();
    return out;
  }
  // Conditions and groups are applied to the hits of a search. If too few
  // remain, search again for four times as many, up to kMaxCandidates. A
  // request that says how many candidates to look at gets exactly one
  // search.
  const uint32_t limit = search.top_k;
  const uint32_t offset = search.offset;
  constexpr uint64_t kMinCandidates = 100;
  // A group takes a few rows to show up.
  const uint64_t wanted = uint64_t{limit} + offset;
  uint64_t candidates =
      refinement.candidates > 0
          ? refinement.candidates
          : std::clamp<uint64_t>(wanted * refinement.group_size * 4,
                                 kMinCandidates, kMaxCandidates);
  search.offset = 0;
  for (;;) {
    search.top_k = static_cast<uint32_t>(candidates);
    auto hits = store.Find(collection, search, consistency);
    if (!hits.ok()) return hits.status();
    // Fewer than asked for: there are no others.
    const bool more = hits.value().size() >= candidates;
    out = Refine(refinement, shape->columns, std::move(hits).value(), offset,
                 limit, search.cancel);
    if (search.cancel != nullptr && *search.cancel) {
      return Status::Cancelled("query stopped");
    }
    if (out.full || !more || refinement.candidates > 0 ||
        candidates == kMaxCandidates) {
      return out;
    }
    candidates = std::min<uint64_t>(candidates * 4, kMaxCandidates);
  }
}

HttpResponse MethodNotAllowed() {
  return JsonStatus(405, "method not allowed");
}

}  // namespace

ApiHandler::ApiHandler(CollectionStore* catalog, std::string expected_api_key)
    : catalog_(catalog), expected_api_key_(std::move(expected_api_key)) {}

bool ApiHandler::Authorized(const HttpRequest& req) const {
  return expected_api_key_.empty() ||
         ConstantTimeEqual(req.api_key, expected_api_key_);
}

HttpResponse ApiHandler::Handle(const HttpRequest& req) const {
  if (req.method == "HEAD") {
    HttpRequest get = req;
    get.method = "GET";
    return Handle(get);
  }
  const bool get = req.method == "GET";

  // These two are for load balancers and rolling restarts, which have no key.
  if (get && req.path == "/health") {
    return {200, "application/json", "{\"ok\":true}"};
  }
  if (get && req.path == "/ready") {
    const bool ready = catalog_->Ready();
    return {ready ? 200 : 503, "application/json",
            ready ? "{\"ready\":true}" : "{\"ready\":false}"};
  }

  // Everything below needs the key.
  if (!Authorized(req)) return JsonStatus(401, "unauthorized");
  if (!json::IsUtf8(req.body)) return JsonStatus(400, "body is not UTF-8");

  if (get && req.path == "/metrics") return Metrics();
  if (get && req.path == "/v1/usage") return Usage();
  if (get && req.path == "/v1/cluster") return Cluster();
  if (req.method == "POST" && req.path == "/v1/admin/drain") return Drain();

  const std::vector<std::string> parts = api::SplitPath(req.path);
  if (parts.size() < 2 || parts.size() > 5 || parts[0] != "v1") {
    return JsonStatus(404, "not found");
  }
  if (parts[1] == "queries" && parts.size() <= 3) return Queries(req, parts);
  if (parts[1] == "cluster" && parts.size() == 4 && parts[2] == "nodes") {
    if (req.method != "DELETE") return MethodNotAllowed();
    const std::string force = QueryParam(req.query, "force");
    if (!force.empty() && force != "true" && force != "false") {
      return JsonStatus(400, "force must be true or false");
    }
    const Status status = catalog_->RemoveNode(parts[3], force == "true");
    if (!status.ok()) return FromStatus(status);
    return {202, "application/json", "{\"status\":\"accepted\"}"};
  }
  if (parts[1] != "collections") return JsonStatus(404, "not found");
  switch (parts.size()) {
    case 2:
      return get ? ListCollections() : MethodNotAllowed();
    case 3:
      return OnCollection(req, parts[2]);
    default:
      return OnContents(req, parts);
  }
}

HttpResponse ApiHandler::OnCollection(const HttpRequest& req,
                                      const std::string& name) const {
  if (req.method == "GET") {
    const auto info = catalog_->Describe(name);
    if (!info.ok()) return FromStatus(info.status());
    return {200, "application/json", api::DescribeCollection(info.value())};
  }
  if (req.method == "PUT") return CreateCollection(req, name);
  if (req.method == "PATCH") {
    CollectionChanges changes;
    if (auto error = api::ParseUpdate(json::Object(req.body), &changes)) {
      return *error;
    }
    const auto updated = catalog_->UpdateCollection(name, changes);
    if (!updated.ok()) return FromStatus(updated.status());
    return {200, "application/json", api::DescribeCollection(updated.value())};
  }
  if (req.method == "DELETE") {
    if (auto st = catalog_->DropCollection(name); !st.ok()) {
      return FromStatus(st);
    }
    return {200, "application/json", "{\"status\":\"dropped\"}"};
  }
  return MethodNotAllowed();
}

HttpResponse ApiHandler::OnContents(
    const HttpRequest& req, const std::vector<std::string>& parts) const {
  // For this request only; else the collection's setting counts.
  std::optional<Consistency> consistency;
  if (const std::string level = QueryParam(req.query, "consistency");
      !level.empty()) {
    const auto parsed = Catalog::ConsistencyFromString(level);
    if (!parsed.ok()) return FromStatus(parsed.status());
    consistency = parsed.value();
  }
  const std::string& name = parts[2];
  const std::string& action = parts[3];

  if (parts.size() == 4) {
    if (req.method == "GET" && action == "stats") return Statistics(name);
    if (req.method == "POST") {
      if (action == "docs") return WriteBatch(req, name, consistency);
      if (action == "search") return Search(req, name, consistency);
      if (action == "flush") return Flush(req, name);
      if (action == "compact") return Compact(req, name);
    }
    return JsonStatus(404, "not found");
  }

  if (action != "docs") return JsonStatus(404, "not found");
  const std::string& id = parts[4];
  if (!api::ValidDocId(id)) return JsonStatus(400, "invalid document id");
  if (req.method == "GET") return ReadDocument(req, name, id, consistency);
  if (req.method == "PUT") return WriteDocument(req, name, id, consistency);
  if (req.method == "DELETE") return DeleteDocument(req, name, id, consistency);
  return MethodNotAllowed();
}

QueryRegistry::Running ApiHandler::Begin(const HttpRequest& req,
                                         const std::string& collection,
                                         const char* operation, bool can_stop,
                                         std::string* id_out) const {
  std::string id = req.request_id.empty() ? NewQueryId() : req.request_id;
  if (id_out != nullptr) *id_out = id;
  return catalog_->queries().Begin(
      {std::move(id), req.client, collection, operation, 0, {}}, can_stop);
}

// --- The server as a whole ---------------------------------------------------

HttpResponse ApiHandler::Metrics() const {
  const auto u = catalog_->Usage();
  auto& reg = MetricsRegistry::Instance();
  reg.Gauge("collection_count").Set(static_cast<int64_t>(u.collections));
  reg.Gauge("vectors_estimate").Set(static_cast<int64_t>(u.vectors_estimate));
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
  r.body += "aster_build_info{version=\"" + json::Escape(version_) + "\"} 1\n";
  return r;
}

HttpResponse ApiHandler::Usage() const {
  const auto u = catalog_->Usage();
  std::ostringstream os;
  os << "{\"collections\":" << u.collections
     << ",\"vectors_estimate\":" << u.vectors_estimate
     << ",\"upserts\":" << u.upserts << ",\"deletes\":" << u.deletes
     << ",\"searches\":" << u.searches << ",\"gets\":" << u.gets << "}";
  return {200, "application/json", os.str()};
}

HttpResponse ApiHandler::Cluster() const {
  const auto cluster = catalog_->Cluster();
  if (!cluster) {
    return {200, "application/json", "{\"enabled\":false,\"nodes\":[]}"};
  }
  std::string out =
      "{\"enabled\":true,\"node_id\":\"" + json::Escape(cluster->node_id) +
      "\",\"epoch\":" + std::to_string(cluster->epoch) +
      ",\"settled\":" + (cluster->settled ? "true" : "false") + ",\"nodes\":[";
  for (const NodeState& node : cluster->nodes) {
    if (out.back() == '}') out += ',';
    out += "{\"id\":\"" + json::Escape(node.id) + "\",\"address\":\"" +
           json::Escape(node.address) + "\",\"datacenter\":\"" +
           json::Escape(node.datacenter) + "\",\"rack\":\"" +
           json::Escape(node.rack) + "\",\"state\":\"" + node.state +
           "\",\"voter\":" + (node.voter ? "true" : "false") +
           ",\"up\":" + (node.up ? "true" : "false") +
           ",\"ready\":" + (node.ready ? "true" : "false");
    if (!node.error.empty()) {
      out += ",\"error\":\"" + json::Escape(node.error) + '"';
    }
    out += '}';
  }
  return {200, "application/json", out + "]}"};
}

// Before a node is stopped: writes everything out, so that it starts quickly
// again. Harmless to repeat.
HttpResponse ApiHandler::Drain() const {
  size_t flushed = 0;
  if (auto st = catalog_->FlushAll(&flushed); !st.ok()) {
    return JsonStatus(500, "drain flush failed: " + st.message());
  }
  std::ostringstream os;
  os << "{\"status\":\"drained\",\"collections_flushed\":" << flushed << "}";
  MetricsRegistry::Instance().Counter("drain_total").Inc();
  return {200, "application/json", os.str()};
}

HttpResponse ApiHandler::Queries(const HttpRequest& req,
                                 const std::vector<std::string>& parts) const {
  const std::string client = PercentDecode(QueryParam(req.query, "client"));
  if (req.method == "GET" && parts.size() == 2) {
    std::string out = "{\"queries\":[";
    for (const QueryInfo& query : catalog_->Queries(client)) {
      if (out.back() == '}') out += ',';
      out += "{\"id\":\"" + json::Escape(query.id) + "\",\"client\":\"" +
             json::Escape(query.client) + "\",\"collection\":\"" +
             json::Escape(query.collection) + "\",\"operation\":\"" +
             json::Escape(query.operation) +
             "\",\"running_ms\":" + std::to_string(query.running_ms);
      if (!query.node.empty()) {
        out += ",\"node\":\"" + json::Escape(query.node) + '"';
      }
      out += '}';
    }
    return {200, "application/json", out + "]}"};
  }
  if (req.method == "DELETE") {
    const std::string id = parts.size() == 3 ? parts[2] : std::string();
    if (id.empty() && client.empty()) {
      return JsonStatus(400,
                        "tell which queries: /v1/queries/{id}, or "
                        "/v1/queries?client=...");
    }
    const size_t stopped = catalog_->StopQueries(id, client);
    if (!id.empty() && stopped == 0) {
      return JsonStatus(404, "no such query, or it cannot be stopped");
    }
    return {200, "application/json",
            "{\"stopped\":" + std::to_string(stopped) + "}"};
  }
  return JsonStatus(405, "method not allowed");
}

// --- Collections -------------------------------------------------------------

HttpResponse ApiHandler::ListCollections() const {
  std::ostringstream os;
  os << "{\"collections\":[";
  bool first = true;
  for (const auto& c : catalog_->ListCollections()) {
    if (!first) os << ',';
    first = false;
    os << api::DescribeCollection(c);
  }
  os << "]}";
  return {200, "application/json", os.str()};
}

HttpResponse ApiHandler::CreateCollection(const HttpRequest& req,
                                          const std::string& name) const {
  CollectionInfo info;
  info.name = name;
  if (auto error = api::ParseNewCollection(json::Object(req.body), &info)) {
    return *error;
  }
  auto st = catalog_->CreateCollection(info);
  if (!st.ok()) {
    const std::string& msg = st.message();
    // Creating a collection twice is not an error, so that clients can do
    // it at every start.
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

HttpResponse ApiHandler::Statistics(const std::string& name) const {
  const auto got = catalog_->Statistics(name);
  if (!got.ok()) return FromStatus(got.status());
  const CollectionStats* stats = &got.value();
  std::ostringstream os;
  os << "{\"name\":\"" << json::Escape(name)
     << "\",\"dimension\":" << stats->dimension;
  if (stats->vectors.empty() && stats->dimension > 0) {
    os << ",\"metric\":\"" << Catalog::MetricToString(stats->metric) << "\"";
  }
  os << ",\"vectors_estimate\":" << stats->vectors_estimate
     << ",\"segment_count\":" << stats->segments
     << ",\"memtable_rows\":" << stats->memtable_rows
     << ",\"write_memory_bytes\":" << stats->write_memory_bytes
     << ",\"compaction_backlog\":" << stats->compaction_backlog
     << ",\"column_bytes\":" << stats->column_bytes
     << ",\"idle_merge_pending\":"
     << (stats->idle_merge_pending ? "true" : "false") << "}";
  return {200, "application/json", os.str()};
}

HttpResponse ApiHandler::Flush(const HttpRequest& req,
                               const std::string& name) const {
  const auto query = Begin(req, name, "flush");
  const Stopwatch watch;
  CatalogFlushStats flush_stats;
  auto st = catalog_->Flush(name, &flush_stats);
  watch.Report("flush_latency_ms");
  if (!st.ok()) return FromStatus(st);
  std::ostringstream os;
  os << "{\"status\":\"flushed\""
     << ",\"memtable_flush_seconds\":" << flush_stats.memtable_flush_seconds
     << ",\"index_build_seconds\":" << flush_stats.index_build_seconds << "}";
  return {200, "application/json", os.str()};
}

HttpResponse ApiHandler::Compact(const HttpRequest& req,
                                 const std::string& name) const {
  const auto query = Begin(req, name, "compact");
  auto st = catalog_->Compact(name);
  if (!st.ok()) return FromStatus(st);
  return {200, "application/json", "{\"status\":\"compacted\"}"};
}

// --- Documents and searches --------------------------------------------------

HttpResponse ApiHandler::WriteBatch(
    const HttpRequest& req, const std::string& name,
    std::optional<Consistency> consistency) const {
  const auto docs = json::Object(req.body).GetObjectArray("docs");
  if (!docs) return JsonStatus(400, "docs must be an array of objects");
  if (docs->size() > kMaxBatchDocs) {
    return JsonStatus(400, "too many docs in one batch");
  }
  const Timestamp now = NowMicros();
  std::vector<Row> rows;
  rows.reserve(docs->size());
  std::unordered_set<std::string> ids;
  api::ShapeOf shape(catalog_, name);
  for (size_t i = 0; i < docs->size(); ++i) {
    const auto fail = [i](const std::string& what) {
      return JsonStatus(400, "docs[" + std::to_string(i) + "]: " + what);
    };
    const json::Object doc((*docs)[i]);
    Row row;
    if (auto id = doc.GetString("id")) row.id = std::move(*id);
    if (!api::ValidDocId(row.id)) return fail("invalid document id");
    if (!ids.insert(row.id).second) return fail("duplicate document id");
    if (auto st = api::ParseDocument(doc, now, shape, &row); !st.ok()) {
      return st.code() == StatusCode::kInvalidArgument ? fail(st.message())
                                                       : FromStatus(st);
    }
    rows.push_back(std::move(row));
  }
  const size_t n = rows.size();
  const auto query = Begin(req, name, "upsert");
  const Stopwatch watch;
  const auto st = catalog_->Write(name, std::move(rows), {consistency, now});
  watch.Report("write_latency_ms");
  if (!st.ok()) return FromStatus(st);
  MetricsRegistry::Instance().Counter("upserts_total").Inc(n);
  return {200, "application/json",
          "{\"status\":\"ok\",\"upserted\":" + std::to_string(n) + "}"};
}

HttpResponse ApiHandler::ReadDocument(
    const HttpRequest& req, const std::string& name, const std::string& id,
    std::optional<Consistency> consistency) const {
  const auto query = Begin(req, name, "get");
  const auto row = catalog_->Read(name, id, consistency);
  if (!row.ok()) return FromStatus(row.status());
  MetricsRegistry::Instance().Counter("gets_total").Inc();
  if (!row.value()) return JsonStatus(404, "document not found");
  const auto shape = catalog_->Shape(name);
  if (!shape.ok()) return FromStatus(shape.status());
  return {200, "application/json",
          api::DescribeDocument(*row.value(), *shape.value())};
}

HttpResponse ApiHandler::WriteDocument(
    const HttpRequest& req, const std::string& name, const std::string& id,
    std::optional<Consistency> consistency) const {
  if (!json::IsUtf8(id)) return JsonStatus(400, "invalid document id");
  const Timestamp now = NowMicros();
  Row row;
  row.id = id;
  {
    api::ShapeOf shape(catalog_, name);
    if (auto st = api::ParseDocument(json::Object(req.body), now, shape, &row);
        !st.ok()) {
      return FromStatus(st);
    }
  }
  const auto query = Begin(req, name, "upsert");
  const Stopwatch watch;
  std::vector<Row> rows;
  rows.push_back(std::move(row));
  auto st = catalog_->Write(name, std::move(rows), {consistency, now});
  watch.Report("write_latency_ms");
  if (!st.ok()) return FromStatus(st);
  MetricsRegistry::Instance().Counter("upserts_total").Inc();
  return {200, "application/json", "{\"status\":\"ok\"}"};
}

HttpResponse ApiHandler::DeleteDocument(
    const HttpRequest& req, const std::string& name, const std::string& id,
    std::optional<Consistency> consistency) const {
  const Timestamp now = NowMicros();
  Timestamp ts = now;
  const std::string param = QueryParam(req.query, "timestamp");
  const json::Object body(req.body);
  if (!param.empty() || body.Has("timestamp")) {
    int64_t given = -1;
    if (param.empty()) {
      given = body.GetInt("timestamp").value_or(-1);
    } else if (const auto [end, error] = std::from_chars(
                   param.data(), param.data() + param.size(), given);
               error != std::errc() || end != param.data() + param.size()) {
      given = -1;
    }
    if (given < 0) {
      return JsonStatus(400, "timestamp must be a whole number >= 0");
    }
    ts = static_cast<Timestamp>(given);
  }
  const auto query = Begin(req, name, "delete");
  const Stopwatch watch;
  auto st = catalog_->Remove(name, id, ts, {consistency, now});
  watch.Report("delete_latency_ms");
  if (!st.ok()) return FromStatus(st);
  MetricsRegistry::Instance().Counter("deletes_total").Inc();
  return {200, "application/json", "{\"status\":\"deleted\"}"};
}

HttpResponse ApiHandler::Search(const HttpRequest& req, const std::string& name,
                                std::optional<Consistency> consistency) const {
  SearchRequest search;
  const json::Object body(req.body);
  if (auto st = api::ParseSearch(body, &search); !st.ok()) {
    return FromStatus(st);
  }
  std::shared_ptr<const CollectionShape> shape;
  Refinement refinement;
  std::vector<size_t> returned;  // columns
  if (body.Has("columns") || body.Has("refine")) {
    auto got = catalog_->Shape(name);
    if (!got.ok()) return FromStatus(got.status());
    shape = std::move(got).value();
    const ColumnSchema& schema = shape->columns;
    if (body.Has("refine")) {
      const auto refine = body.GetObject("refine");
      if (!refine) return JsonStatus(400, "refine must be an object");
      if (auto st = ParseRefinement(*refine, schema, &refinement); !st.ok()) {
        return FromStatus(st);
      }
    }
    if (auto st = api::ParseReturned(body, schema, &returned); !st.ok()) {
      return FromStatus(st);
    }
    // The search has to fetch what is refined by as well; AppendHits()
    // leaves out what was not asked for.
    std::vector<size_t> needed = refinement.Columns();
    needed.insert(needed.end(), returned.begin(), returned.end());
    for (const size_t column : needed) {
      search.columns.push_back(schema.columns()[column].name);
    }
  }
  const auto query =
      Begin(req, name, "search", /*can_stop=*/true, &search.query_id);
  search.client = req.client;
  search.cancel = query.cancel();
  const Stopwatch watch;
  auto found = FindAndRefine(*catalog_, name, search, refinement, shape.get(),
                             consistency);
  watch.Report("read_latency_ms");
  watch.Report("hnsw_search_latency");
  if (!found.ok()) return FromStatus(found.status());
  MetricsRegistry::Instance().Counter("searches_total").Inc();
  std::string out;
  api::AppendHits(found.value(), refinement, shape.get(), returned, &out);
  return {200, "application/json", std::move(out)};
}

}  // namespace aster
