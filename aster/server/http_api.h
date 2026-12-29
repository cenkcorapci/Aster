#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "aster/core/status.h"
#include "aster/server/catalog.h"

namespace aster {

struct HttpRequest {
  std::string method;
  std::string path;
  std::string query;
  std::string body;
  std::string api_key;
  std::string client = {};      // X-Aster-Client
  std::string request_id = {};  // X-Request-Id
};

struct HttpResponse {
  int status = 200;
  std::string content_type = "application/json";
  std::string body;
};

// Routes Firebase-style REST over a CollectionStore. Handle() may be called from several
// threads at once.
class ApiHandler {
 public:
  explicit ApiHandler(CollectionStore* catalog, std::string expected_api_key = {});

  HttpResponse Handle(const HttpRequest& req) const;

  // Whether the request has the API key, if one is needed.
  bool Authorized(const HttpRequest& req) const;

  // Reported via the aster_build_info metric.
  void set_version(std::string version) { version_ = std::move(version); }

 private:
  CollectionStore* catalog_;
  std::string expected_api_key_;
  std::string version_ = "unknown";
};

// HTTP/1.1 server with persistent connections. Each open connection occupies
// one worker thread; workers are started on demand, up to max_connections, and
// reused. Connections beyond that wait for a worker, and idle ones are then
// closed early to make room.
class HttpServer {
 public:
  struct Options {
    std::string host = "127.0.0.1";
    uint16_t port = 8080;
    size_t max_connections = 256;
    // A connection without a request for this long is closed.
    int idle_timeout_ms = 60'000;
  };

  HttpServer(Options options, ApiHandler handler);
  ~HttpServer();

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  Status Listen();
  // Accepts connections until Stop(), then lets requests in progress finish
  // and joins the workers.
  void Serve();
  void Stop();

  uint16_t port() const { return bound_port_; }

 private:
  void Dispatch(int fd);
  void Work();
  void HandleClient(int fd);
  bool WaitForRequest(int fd) const;
  bool Receive(int fd, std::chrono::steady_clock::time_point begin,
               size_t bytes, std::string* in) const;
  bool Crowded() const;

  Options options_;
  ApiHandler handler_;
  int listen_fd_ = -1;
  uint16_t bound_port_ = 0;
  std::atomic<bool> stop_{false};

  mutable std::mutex mu_;
  std::condition_variable work_ready_;
  std::deque<int> waiting_;  // accepted, no worker yet
  std::set<int> open_;       // owned by a worker
  std::vector<std::thread> workers_;
  size_t idle_workers_ = 0;
};

}  // namespace aster
