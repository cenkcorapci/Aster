#pragma once

// Requests between nodes: TCP, one request at a time per connection. A
// connection begins with the shared key, the ids of both ends, and a greeting
// signed by the sender. A member whose key is already known is accepted from
// that signature. A member whose key is new must confirm the nonce at the
// address that member bound. Not encrypted. ClusterCatalog has one
// InternodeServer and a Peer for every other node; what the requests mean is
// its business.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "aster/cluster/identity.h"
#include "aster/core/status.h"

namespace aster::cluster {

using Clock = std::chrono::steady_clock;

struct Reply {
  Status status;
  // The receiver knows a later record of the collection, which is the body.
  bool stale = false;
  std::string body;

  // With an error, only `status` counts.
  bool ok() const { return status.ok() && !stale; }
};

// Must not wait for other nodes: these may be waiting for this one. `from` is
// the id that the sender gave in its greeting.
using Handler = std::function<Reply(uint8_t op, std::string_view payload,
                                    const std::string& from)>;

// Answers other nodes. The handler is called from many threads at once, one for
// each connection.
class InternodeServer {
 public:
  struct Options {
    std::string host = "0.0.0.0";
    uint16_t port = 0;
    std::string node_id;
    // Advertised address. A seed greeting names this instead of the node id.
    std::string address;
    std::string key;
    // Absent on a bare server, which then checks only the key and the ids.
    NodeIdentity* identity = nullptr;
    // Empty if the greeting may be accepted. `confirm` is the address that
    // must confirm the nonce, or empty if confirmation is not required.
    // Called on the connection thread, and must not wait for other nodes.
    std::function<std::string(const Greeting& greeting, std::string* confirm)>
        admit;
    // After the greeting was accepted. `confirmed` is true when the member
    // confirmed the nonce. May write the sender's public key.
    std::function<void(const Greeting& greeting, bool confirmed)> admitted;
    // True if `from` is a member of the cluster this node knows.
    std::function<bool(const std::string& from)> member;
    // False if this connection must end: the id is a member, and the key
    // on the greeting is not the key stored for that member.
    std::function<bool(const std::string& from, std::string_view public_key)>
        bound;
  };

  InternodeServer(Options options, Handler handler);
  ~InternodeServer();
  InternodeServer(const InternodeServer&) = delete;
  InternodeServer& operator=(const InternodeServer&) = delete;

  // The host must be an IPv4 address. Port 0 takes any free one; see port().
  Status Start();
  // Ends all connections and waits for the requests in progress.
  void Stop();
  uint16_t port() const { return port_; }

 private:
  struct Connection {
    int fd = -1;
    std::thread thread;
    bool done = false;
  };
  void AcceptLoop();
  void Serve(int fd);

  const Options options_;
  const Handler handler_;
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread acceptor_;
  std::mutex mu_;
  std::list<Connection> connections_;
};

// Another node, as this one reaches it. Thread-safe.
class Peer {
 public:
  struct Options {
    std::string self;  // this node's id
    std::string id;    // empty: whoever is at the address
    std::string host;
    uint16_t port = 0;
    std::string key;
    // This node's advertised address, signed into the greeting.
    std::string address;
    // Absent only when the other end does not check greetings.
    NodeIdentity* identity = nullptr;
  };
  using Callback = std::function<void(Reply)>;

  explicit Peer(Options options);
  // Fails what is still under way; every callback has returned then. Never
  // on one of its own threads, that is, never in a callback.
  ~Peer();
  // The same, ahead of the destructor. Nothing can be sent afterwards.
  void Stop();
  Peer(const Peer&) = delete;
  Peer& operator=(const Peer&) = delete;

  const std::string& id() const { return options_.id; }
  std::string address() const {
    const bool ipv6 = options_.host.find(':') != std::string::npos;
    const std::string host = ipv6 ? "[" + options_.host + "]" : options_.host;
    return host + ":" + std::to_string(options_.port);
  }

  // Whether the gossip thread found it up, and not long ago: that thread may
  // hang itself. Requests to a node that is down fail at once, except with
  // `even_if_down`.
  bool up() const { return Clock::now().time_since_epoch() < up_until_.load(); }
  void set_up(bool up) {
    up_until_.store(up ? (Clock::now() + kUpTime).time_since_epoch()
                       : Clock::duration::zero());
    if (up) slow_.store(false);
  }
  // It let a request wait. Others are asked first until the next gossip round.
  bool slow() const { return slow_.load(); }
  void set_slow() { slow_.store(true); }
  // What its release can do, as its gossip says.
  uint32_t level() const { return level_.load(); }
  void set_level(uint32_t level) { level_.store(level); }

  // Waits for the answer. kUnavailable if there is none by the deadline; the
  // request may have been carried out nevertheless.
  Reply Call(uint8_t op, std::string_view payload, Clock::time_point deadline,
             bool even_if_down = false);
  // Returns at once; `done` gets the answer on another thread, or on this one
  // if the request cannot be sent.
  void Send(uint8_t op, std::shared_ptr<const std::string> payload,
            Clock::time_point deadline, Callback done,
            bool even_if_down = false);

 private:
  struct Request {
    uint8_t op;
    std::shared_ptr<const std::string> payload;
    Clock::time_point deadline;
    Callback done;
    bool even_if_down = false;
  };
  // For messages: the id, or the address of a seed.
  std::string Name() const { return options_.id.empty() ? address() : id(); }

  // A socket after the greeting. The caller closes it.
  Result<int> Connect(Clock::time_point deadline);
  // False: no answer. `*closed` tells whether the connection ended without a
  // byte of one, as an idle one does when the other node was restarted.
  bool Exchange(int fd, uint8_t op, std::string_view payload,
                Clock::time_point deadline, bool even_if_down, Reply* reply,
                bool* closed);
  bool Aborted(bool even_if_down) const {
    return stop_.load() || (!even_if_down && !up());
  }
  // A worker thread: sends what is queued.
  void Work();

  const Options options_;
  // Longer than the pause between two gossip rounds (topology.cc).
  static constexpr auto kUpTime = std::chrono::seconds(4);
  std::atomic<Clock::duration> up_until_{Clock::duration::zero()};
  std::atomic<bool> slow_{false};
  std::atomic<uint32_t> level_{0};
  std::atomic<bool> stop_{false};

  std::mutex mu_;
  std::condition_variable work_ready_;
  // The rest needs mu_.
  std::vector<int> idle_;  // connections
  std::deque<Request> queue_;
  size_t queued_bytes_ = 0;
  size_t idle_workers_ = 0;
  std::vector<std::thread> workers_;
};

}  // namespace aster::cluster
