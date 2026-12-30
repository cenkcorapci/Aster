#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "aster/core/status.h"

namespace aster {

// Minimal in-process S3-compatible HTTP server for unit/integration tests.
// Supports path-style PutObject / GetObject (incl. Range) / HeadObject /
// DeleteObject / ListObjectsV2 and a subset of multipart upload. Objects are
// kept in memory, credentials are not checked, and lists are never truncated.
class FakeS3Server {
 public:
  struct Options {
    std::string host = "127.0.0.1";
    uint16_t port = 0;  // ephemeral
    std::string bucket = "aster-test";
    size_t max_list_keys = 1000;  // in one answer to a listing
  };

  FakeS3Server() : FakeS3Server(Options{}) {}
  explicit FakeS3Server(Options options);
  ~FakeS3Server();

  FakeS3Server(const FakeS3Server&) = delete;
  FakeS3Server& operator=(const FakeS3Server&) = delete;

  // Start() returns when the port is bound; port() and endpoint() are valid
  // from then on. Stop() waits for the request in progress.
  Status Start();
  void Stop();

  uint16_t port() const { return bound_port_; }
  const std::string& bucket() const { return options_.bucket; }
  std::string endpoint() const;

  // Test helpers (thread-safe).
  size_t ObjectCount() const;
  bool HasObject(const std::string& key) const;

 private:
  struct MultipartUpload {
    std::string key;
    std::map<int, std::string> parts;  // partNumber → body
  };

  void ServeLoop();
  void HandleClient(int fd);

  Options options_;
  int listen_fd_ = -1;
  uint16_t bound_port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  mutable std::mutex mu_;
  std::map<std::string, std::string> objects_;
  std::map<std::string, MultipartUpload> uploads_;  // uploadId → state
  uint64_t next_upload_id_ = 1;
};

}  // namespace aster
