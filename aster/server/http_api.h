#pragma once

// The operations of the HTTP API, on top of any CollectionStore: a Catalog, a
// PartitionedStore or a cluster.

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "aster/server/catalog.h"
#include "aster/server/http_message.h"

namespace aster {

// Answers requests. Handle() may be called from several threads at once.
class ApiHandler {
 public:
  // `catalog` must outlive the handler. With an empty key every request is
  // let in.
  explicit ApiHandler(CollectionStore* catalog,
                      std::string expected_api_key = {});

  HttpResponse Handle(const HttpRequest& req) const;

  // Whether the request has the API key, if one is needed.
  bool Authorized(const HttpRequest& req) const;

  // Reported via the aster_build_info metric.
  void set_version(std::string version) { version_ = std::move(version); }

 private:
  // /v1/collections/{name}
  HttpResponse OnCollection(const HttpRequest& req,
                            const std::string& name) const;
  // /v1/collections/{name}/{action}[/{id}]
  HttpResponse OnContents(const HttpRequest& req,
                          const std::vector<std::string>& parts) const;

  HttpResponse Metrics() const;
  HttpResponse Usage() const;
  HttpResponse Cluster() const;
  HttpResponse Drain() const;
  HttpResponse Queries(const HttpRequest& req,
                       const std::vector<std::string>& parts) const;

  HttpResponse ListCollections() const;
  HttpResponse CreateCollection(const HttpRequest& req,
                                const std::string& name) const;
  HttpResponse Statistics(const std::string& name) const;
  HttpResponse Flush(const HttpRequest& req, const std::string& name) const;
  HttpResponse Compact(const HttpRequest& req, const std::string& name) const;

  HttpResponse WriteBatch(const HttpRequest& req, const std::string& name,
                          std::optional<Consistency> consistency) const;
  HttpResponse ReadDocument(const HttpRequest& req, const std::string& name,
                            const std::string& id,
                            std::optional<Consistency> consistency) const;
  HttpResponse WriteDocument(const HttpRequest& req, const std::string& name,
                             const std::string& id,
                             std::optional<Consistency> consistency) const;
  HttpResponse DeleteDocument(const HttpRequest& req, const std::string& name,
                              const std::string& id,
                              std::optional<Consistency> consistency) const;
  HttpResponse Search(const HttpRequest& req, const std::string& name,
                      std::optional<Consistency> consistency) const;

  // Lists the request among the running queries until the result is destroyed.
  // `id` receives the name it has there.
  QueryRegistry::Running Begin(const HttpRequest& req,
                               const std::string& collection,
                               const char* operation, bool can_stop = false,
                               std::string* id = nullptr) const;

  CollectionStore* catalog_;
  std::string expected_api_key_;
  std::string version_ = "unknown";
};

}  // namespace aster
