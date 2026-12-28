#pragma once

// C++ client for the Aster vector database. Talks to `aster serve` over its
// HTTP JSON API with plain sockets: no TLS, so use it on trusted networks or
// through a local TLS proxy.
//
//   aster::client::Client client({.host = "127.0.0.1", .port = 8080});
//   auto products = client.CreateCollection("products", 384);
//   products.Upsert({.id = "doc-1", .vector = vec, .tags = {"electronics"}});
//   auto hits = products.Search(query, {.top_k = 10});
//
// Not to be confused with aster::Db (aster/db/db.h), the engine itself.

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace aster::client {

struct ClientOptions {
  std::string host = "127.0.0.1";
  uint16_t port = 8080;
  std::string api_key;
  // Longest wait for one send or receive to make progress.
  uint32_t timeout_ms = 30'000;
};

struct Document {
  std::string id;
  std::vector<float> vector;
  std::vector<std::string> tags;
  int64_t timestamp = 0;  // microseconds, newest wins; 0 = now
  std::string metadata;
};

struct SearchOptions {
  uint32_t top_k = 10;
  uint32_t ef_search = 0;  // 0 = collection default
  std::vector<std::string> tags;
};

struct Hit {
  std::string id;
  double score = 0.0;  // higher is better for every metric
};

// Thrown by every call that fails. status() is the HTTP status, or 0 when no
// answer arrived.
class Error : public std::runtime_error {
 public:
  Error(int status, const std::string& message)
      : std::runtime_error(message), status_(status) {}
  int status() const { return status_; }

 private:
  int status_;
};

class Connection;

// Handle to one collection. Cheap to copy; shares the client's connection.
class Collection {
 public:
  void Upsert(const Document& document);
  // One request for many documents (server 1.2.0 or newer). Limited to 16 MiB
  // and 10,000 documents with distinct ids.
  void UpsertBatch(std::span<const Document> documents);
  std::optional<Document> Get(const std::string& id);
  void Delete(const std::string& id);
  // Nearest documents, best first.
  std::vector<Hit> Search(std::span<const float> vector,
                          const SearchOptions& options = {});
  // Seals recent writes and waits for their index.
  void Flush();
  // Deletes the collection and its data.
  void Drop();

 private:
  friend class Client;
  Collection(std::shared_ptr<Connection> connection, std::string path)
      : connection_(std::move(connection)), path_(std::move(path)) {}

  std::shared_ptr<Connection> connection_;
  std::string path_;
};

// Safe for concurrent use, but requests take turns on one connection; use a
// client per thread for parallel requests.
class Client {
 public:
  explicit Client(ClientOptions options = {});

  // Throws unless the server answers.
  void Health();
  // Creates a collection, or returns the existing one of that name. `metric`
  // is "cosine", "l2" or "dot".
  Collection CreateCollection(const std::string& name, uint32_t dimension,
                              const std::string& metric = "cosine");
  // Performs no I/O.
  Collection OpenCollection(const std::string& name);

 private:
  std::shared_ptr<Connection> connection_;
};

}  // namespace aster::client
