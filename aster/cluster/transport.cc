// A frame is [u32 size of the rest][u8 tag][payload]. The tag is the operation
// of a request, and the status code of an answer. All sockets are non-blocking;
// waiting is done in short slices, so that a shutdown or a node that goes down
// is noticed.

#include "aster/cluster/transport.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <system_error>
#include <utility>

#include "aster/cluster/membership.h"
#include "aster/cluster/wire.h"
#include "aster/server/catalog.h"

namespace aster::cluster {
namespace {

constexpr uint32_t kMagic = 0x4E545341;  // "ASTN"
// Changes when nodes of different releases could misunderstand each other.
constexpr uint32_t kProtocol = 3;
constexpr uint8_t kSession = 0;
constexpr uint8_t kConfirm = 1;
// Sizes in bytes. Before the key is checked, only little is accepted.
constexpr uint32_t kMaxHello = 4096;
constexpr uint32_t kMaxFrame = 256u << 20;
constexpr auto kHelloTime = std::chrono::seconds(5);
// How soon a wait notices that it should end.
constexpr auto kSlice = std::chrono::milliseconds(100);
// Same hour of skew the cluster already allows for row timestamps.
constexpr uint64_t kGreetingSkew = 3600;

uint64_t UnixSeconds() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

bool GreetingTimeOk(uint64_t time) {
  if (time == 0) return false;
  const uint64_t now = UnixSeconds();
  if (time > now) return time - now <= kGreetingSkew;
  return now - time <= kGreetingSkew;
}
constexpr size_t kMaxConnections = 1024;
// For each other node.
constexpr size_t kMaxWorkers = 32;
constexpr size_t kMaxIdle = 32;
constexpr size_t kMaxQueued = 4096;
constexpr size_t kMaxQueuedBytes = size_t{128} << 20;

bool SameKey(std::string_view a, std::string_view b) {
  // Takes as long for a wrong key as for the right one.
  unsigned char diff = a.size() == b.size() ? 0 : 1;
  for (size_t i = 0; i < a.size(); ++i) {
    const char other = b.empty() ? '\0' : b[i % b.size()];
    diff = static_cast<unsigned char>(diff | (a[i] ^ other));
  }
  return diff == 0;
}

// Waits until the socket is ready, `deadline` or `abort`.
template <typename Abort>
bool Wait(int fd, short events, Clock::time_point deadline,
          const Abort& abort) {
  for (;;) {
    if (abort()) return false;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - Clock::now());
    if (left.count() <= 0) return false;
    pollfd p{fd, events, 0};
    const int n =
        ::poll(&p, 1, static_cast<int>(std::min(left, kSlice).count()) + 1);
    if (n > 0) return true;
    if (n < 0 && errno != EINTR) return false;
  }
}

template <typename Abort>
bool SendAll(int fd, std::string_view bytes, Clock::time_point deadline,
             const Abort& abort) {
  while (!bytes.empty()) {
    const ssize_t n = ::send(fd, bytes.data(), bytes.size(), 0);
    if (n > 0) {
      bytes.remove_prefix(static_cast<size_t>(n));
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!Wait(fd, POLLOUT, deadline, abort)) return false;
    } else if (n == 0 || errno != EINTR) {
      return false;
    }
  }
  return true;
}

// `*any` tells whether something came at all.
template <typename Abort>
bool ReceiveAll(int fd, size_t size, Clock::time_point deadline,
                const Abort& abort, std::string* out, bool* any = nullptr) {
  out->clear();
  while (out->size() < size) {
    // Grows with what comes, not with what was announced.
    const size_t have = out->size();
    const size_t step = std::min<size_t>(size - have, 256 * 1024);
    out->resize(have + step);
    const ssize_t n = ::recv(fd, out->data() + have, step, 0);
    out->resize(have + static_cast<size_t>(std::max<ssize_t>(n, 0)));
    if (n > 0) {
      if (any != nullptr) *any = true;
      continue;
    }
    if (n == 0) return false;
    if (errno == EINTR) continue;
    if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
    if (!Wait(fd, POLLIN, deadline, abort)) return false;
  }
  return true;
}

template <typename Abort>
bool SendFrame(int fd, uint8_t tag, std::string_view payload,
               Clock::time_point deadline, const Abort& abort) {
  Writer head;
  head.U32(static_cast<uint32_t>(payload.size() + 1));
  head.U8(tag);
  if (payload.size() < 64 * 1024) {  // one packet for small ones
    return SendAll(fd, head.str() + std::string(payload), deadline, abort);
  }
  return SendAll(fd, head.str(), deadline, abort) &&
         SendAll(fd, payload, deadline, abort);
}

template <typename Abort>
bool ReceiveFrame(int fd, uint32_t max, Clock::time_point deadline,
                  const Abort& abort, uint8_t* tag, std::string* payload,
                  bool* any = nullptr) {
  std::string head;
  if (!ReceiveAll(fd, 5, deadline, abort, &head, any)) return false;
  Reader in(head);
  const uint32_t size = in.U32();
  *tag = in.U8();
  if (size < 1 || size > max) return false;
  return ReceiveAll(fd, size - 1, deadline, abort, payload);
}

void Configure(int fd) {
  const int yes = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
  ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes));
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  ::fcntl(fd, F_SETFD, FD_CLOEXEC);
}

constexpr Clock::time_point kForever = Clock::time_point::max();
// The tag of Reply::stale, apart from all status codes.
constexpr uint8_t kStale = 0xFF;

}  // namespace

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

InternodeServer::InternodeServer(Options options, Handler handler)
    : options_(std::move(options)), handler_(std::move(handler)) {}

InternodeServer::~InternodeServer() { Stop(); }

Status InternodeServer::Start() {
  std::signal(SIGPIPE, SIG_IGN);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(options_.port);
  if (::inet_pton(AF_INET, options_.host.c_str(), &address.sin_addr) != 1) {
    return Status::InvalidArgument("bad cluster host");
  }
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) return Status::IoError("socket failed");
  const int yes = 1;
  ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  socklen_t size = sizeof(address);
  if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), size) != 0 ||
      ::listen(listen_fd_, 512) != 0 ||
      ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &size) !=
          0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return Status::IoError("cannot listen on cluster port " +
                           std::to_string(options_.port));
  }
  Configure(listen_fd_);
  port_ = ntohs(address.sin_port);
  acceptor_ = std::thread([this] { AcceptLoop(); });
  return Status::Ok();
}

void InternodeServer::Stop() {
  stop_.store(true);
  if (acceptor_.joinable()) acceptor_.join();
  // Nothing adds connections any more.
  for (Connection& connection : connections_) connection.thread.join();
  connections_.clear();
  if (listen_fd_ >= 0) ::close(listen_fd_);
  listen_fd_ = -1;
}

void InternodeServer::AcceptLoop() {
  while (!stop_.load()) {
    pollfd p{listen_fd_, POLLIN, 0};
    const int ready = ::poll(&p, 1, static_cast<int>(kSlice.count()));
    // Threads that ended are joined without the lock, which they take last.
    std::list<Connection> finished;
    {
      std::lock_guard lock(mu_);
      for (auto it = connections_.begin(); it != connections_.end();) {
        const auto next = std::next(it);
        if (it->done) finished.splice(finished.end(), connections_, it);
        it = next;
      }
    }
    for (Connection& connection : finished) connection.thread.join();
    if (ready <= 0) continue;
    const int fd = ::accept(listen_fd_, nullptr, nullptr);
    if (fd < 0) {
      if (errno == EMFILE || errno == ENFILE)
        std::this_thread::sleep_for(kSlice);
      continue;
    }
    std::lock_guard lock(mu_);
    if (connections_.size() >= kMaxConnections) {
      ::close(fd);
      continue;
    }
    Configure(fd);
    connections_.emplace_back();
    Connection& connection = connections_.back();
    try {
      connection.thread = std::thread([this, fd, &connection] {
        Serve(fd);
        ::close(fd);
        std::lock_guard done_lock(mu_);
        connection.done = true;
      });
    } catch (const std::system_error&) {  // out of threads
      ::close(fd);
      connections_.pop_back();
    }
  }
}

// Asks the node at `address` whether it sent `nonce` to this one.
bool ConfirmNonce(const std::string& address, const std::string& key,
                  const std::string& self, const std::string& target,
                  const std::string& nonce, Clock::time_point deadline,
                  const std::function<bool()>& stopped) {
  const auto parsed = ParseAddress(address);
  if (!parsed.ok()) return false;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  if (::getaddrinfo(parsed.value().host.c_str(),
                    std::to_string(parsed.value().port).c_str(), &hints,
                    &found) != 0) {
    return false;
  }
  const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(
      found, &::freeaddrinfo);
  for (const addrinfo* a = found; a != nullptr; a = a->ai_next) {
    const int fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd < 0) continue;
    Configure(fd);
    int error = 0;
    socklen_t size = sizeof(error);
    const bool connected =
        ::connect(fd, a->ai_addr, a->ai_addrlen) == 0 ||
        (errno == EINPROGRESS && Wait(fd, POLLOUT, deadline, stopped) &&
         ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 &&
         error == 0);
    if (!connected) {
      ::close(fd);
      continue;
    }
    Writer hello;
    hello.U8(kConfirm);
    hello.U32(kMagic);
    hello.U32(kProtocol);
    hello.Bytes(key);
    hello.Bytes(target);
    hello.Bytes(self);
    hello.Bytes(nonce);
    uint8_t refused = 1;
    std::string message;
    const bool ok =
        SendFrame(fd, 0, hello.str(), deadline, stopped) &&
        ReceiveFrame(fd, kMaxHello, deadline, stopped, &refused, &message) &&
        refused == 0;
    ::close(fd);
    return ok;
  }
  return false;
}

void InternodeServer::Serve(int fd) {
  const auto stopped = [this] { return stop_.load(); };
  uint8_t tag = 0;
  std::string payload;
  // The greeting: [kind][magic][protocol][key][id of this node, or this
  // node's address when the id is not known yet][id of the other] and, for a
  // session, the nonce, the time, the address, the public key and the
  // signature. Answered with tag 0, or 1 and the reason. A confirmation is
  // answered and the connection ends.
  const auto hello_by = Clock::now() + kHelloTime;
  if (!ReceiveFrame(fd, kMaxHello, hello_by, stopped, &tag, &payload)) return;
  Reader hello(payload);
  const uint8_t kind = hello.U8();
  const uint32_t magic = hello.U32();
  const uint32_t protocol = hello.U32();
  const std::string_view key = hello.Bytes();
  const std::string_view target = hello.Bytes();
  const std::string from(hello.Bytes());
  Greeting greeting;
  greeting.target = std::string(target);
  greeting.from = from;
  if (kind == kSession) {
    greeting.nonce = std::string(hello.Bytes());
    greeting.time = hello.U64();
    greeting.address = std::string(hello.Bytes());
    greeting.public_key = std::string(hello.Bytes());
    greeting.signature = std::string(hello.Bytes());
  } else if (kind == kConfirm) {
    greeting.nonce = std::string(hello.Bytes());
  }
  std::string error;
  bool confirmed = false;
  if (magic != kMagic || !SameKey(key, options_.key)) {
    error = "wrong cluster key";
  } else if (protocol != kProtocol) {
    error = "incompatible release";
  } else if (kind != kSession && kind != kConfirm) {
    error = "invalid greeting";
  } else if (!hello.Done() || !Catalog::ValidateName(from).ok()) {
    error = "invalid node id";
  } else if (target != options_.node_id &&
             (options_.address.empty() || target != options_.address)) {
    // An empty target, or one that names another node, could be replayed
    // to every node. A seed greeting names this node's address instead.
    error = "this address belongs to node " + options_.node_id;
  } else if (kind == kConfirm) {
    if (options_.identity == nullptr ||
        !options_.identity->Confirm(greeting.nonce, from)) {
      error = "the greeting was not confirmed";
    }
    (void)SendFrame(fd, error.empty() ? 0 : 1, error, hello_by, stopped);
    return;
  } else if (from == options_.node_id) {
    error = "a node cannot greet as this node";
  } else if (options_.identity != nullptr) {
    if (greeting.nonce.size() != kNodeNonceBytes ||
        !NodeIdentity::Verify(greeting.public_key,
                              GreetingMessage(kProtocol, greeting),
                              greeting.signature)) {
      error = "the greeting is not from that node";
    } else if (!GreetingTimeOk(greeting.time)) {
      error = "the greeting time is not accepted";
    } else if (options_.admit) {
      std::string confirm;
      error = options_.admit(greeting, &confirm);
      if (error.empty() && !confirm.empty()) {
        if (!ConfirmNonce(confirm, options_.key, options_.node_id, from,
                          greeting.nonce, hello_by, stopped)) {
          error = "node " + from + " did not confirm the greeting";
        } else {
          confirmed = true;
        }
      }
    }
    const bool keep = options_.member && options_.member(from);
    if (error.empty() &&
        !options_.identity->AcceptNonce(greeting.nonce, keep)) {
      error = "the greeting was replayed";
    }
  }
  if (!SendFrame(fd, error.empty() ? 0 : 1, error, hello_by, stopped) ||
      !error.empty()) {
    return;
  }
  if (options_.admitted) options_.admitted(greeting, confirmed);
  // The cluster may become known after the greeting. A connection that
  // named a member then has to carry that member's stored key.
  const auto still_bound = [&] {
    return !options_.bound || options_.bound(from, greeting.public_key);
  };
  if (!still_bound()) return;
  while (ReceiveFrame(fd, kMaxFrame, kForever, stopped, &tag, &payload)) {
    if (!still_bound()) return;
    Reply reply;
    try {
      reply = handler_(tag, payload, from);
    } catch (const std::exception& e) {
      reply.status = Status::Internal(e.what());
    }
    const auto send_by = Clock::now() + std::chrono::seconds(60);
    const uint8_t code =
        reply.stale ? kStale : static_cast<uint8_t>(reply.status.code());
    // The other node sees that the connection ends, and reports no answer.
    if (reply.body.size() >= kMaxFrame) return;
    if (!SendFrame(fd, code,
                   reply.status.ok() ? reply.body : reply.status.message(),
                   send_by, stopped)) {
      return;
    }
  }
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

Peer::Peer(Options options) : options_(std::move(options)) {
  std::signal(SIGPIPE, SIG_IGN);
}

Peer::~Peer() { Stop(); }

void Peer::Stop() {
  stop_.store(true);
  // Taking the lock once makes sure that no worker is between its look at stop_
  // and its wait, where it would miss the signal.
  {
    std::lock_guard lock(mu_);
  }
  work_ready_.notify_all();
  for (std::thread& worker : workers_) worker.join();
  workers_.clear();
  for (Request& request : queue_) {
    request.done({Status::Unavailable("shutting down"), false, {}});
  }
  queue_.clear();
  for (int fd : idle_) ::close(fd);
  idle_.clear();
}

Result<int> Peer::Connect(Clock::time_point deadline) {
  deadline = std::min(deadline, Clock::now() + kHelloTime);
  const auto fail = [&](const std::string& why) {
    return Status::Unavailable("node " + Name() + ": " + why);
  };
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  if (::getaddrinfo(options_.host.c_str(),
                    std::to_string(options_.port).c_str(), &hints,
                    &found) != 0) {
    return fail("unknown host " + options_.host);
  }
  const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(
      found, &::freeaddrinfo);
  const auto stopped = [this] { return stop_.load(); };
  for (const addrinfo* a = found; a != nullptr; a = a->ai_next) {
    const int fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd < 0) continue;
    Configure(fd);
    int error = 0;
    socklen_t size = sizeof(error);
    // A non-blocking connect is over when the socket can be written to;
    // SO_ERROR says how it went.
    const bool connected =
        ::connect(fd, a->ai_addr, a->ai_addrlen) == 0 ||
        (errno == EINPROGRESS && Wait(fd, POLLOUT, deadline, stopped) &&
         ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 &&
         error == 0);
    if (!connected) {
      ::close(fd);
      continue;
    }
    Writer hello;
    hello.U8(kSession);
    hello.U32(kMagic);
    hello.U32(kProtocol);
    hello.Bytes(options_.key);
    // A seed is dialled before its id is known. The greeting then names the
    // address that was dialled, so another node cannot accept a replay.
    const std::string target = options_.id.empty() ? address() : options_.id;
    hello.Bytes(target);
    hello.Bytes(options_.self);
    Greeting greeting;
    greeting.target = target;
    greeting.from = options_.self;
    greeting.address = options_.address;
    if (options_.identity != nullptr) {
      greeting.nonce = options_.identity->FreshNonce();
      if (greeting.nonce.empty()) {
        ::close(fd);
        return fail("cannot read random bytes");
      }
      greeting.time = UnixSeconds();
      greeting.public_key = options_.identity->public_key();
      greeting.signature =
          options_.identity->Sign(GreetingMessage(kProtocol, greeting));
      options_.identity->Remember(greeting.nonce, greeting.target);
    }
    hello.Bytes(greeting.nonce);
    hello.U64(greeting.time);
    hello.Bytes(greeting.address);
    hello.Bytes(greeting.public_key);
    hello.Bytes(greeting.signature);
    uint8_t refused = 1;
    std::string message;
    if (SendFrame(fd, 0, hello.str(), deadline, stopped) &&
        ReceiveFrame(fd, kMaxHello, deadline, stopped, &refused, &message) &&
        refused == 0) {
      return fd;
    }
    ::close(fd);
    return fail(message.empty() ? "no answer" : message);
  }
  return fail("cannot connect");
}

bool Peer::Exchange(int fd, uint8_t op, std::string_view payload,
                    Clock::time_point deadline, bool even_if_down, Reply* reply,
                    bool* closed) {
  const auto aborted = [&] { return Aborted(even_if_down); };
  bool any = false;
  uint8_t code = 0;
  std::string body;
  if (SendFrame(fd, op, payload, deadline, aborted) &&
      ReceiveFrame(fd, kMaxFrame, deadline, aborted, &code, &body, &any)) {
    if (code == kStale) {
      *reply = {Status::Ok(), true, std::move(body)};
    } else if (code == 0) {
      *reply = {Status::Ok(), false, std::move(body)};
    } else if (code <= static_cast<uint8_t>(StatusCode::kAborted)) {
      *reply = {Status(static_cast<StatusCode>(code), body), false, {}};
    } else {
      *reply = {Status::Internal("malformed answer"), false, {}};
    }
    return true;
  }
  *closed = !any && !aborted() && Clock::now() < deadline;
  return false;
}

Reply Peer::Call(uint8_t op, std::string_view payload,
                 Clock::time_point deadline, bool even_if_down) {
  if (payload.size() >= kMaxFrame) {
    return {Status::InvalidArgument("request too large"), false, {}};
  }
  for (;;) {
    if (Aborted(even_if_down)) {
      return {Status::Unavailable("node " + Name() + " is down"), false, {}};
    }
    int fd = -1;
    {
      std::lock_guard lock(mu_);
      if (!idle_.empty()) {
        fd = idle_.back();
        idle_.pop_back();
      }
    }
    const bool reused = fd >= 0;
    if (!reused) {
      auto connected = Connect(deadline);
      if (!connected.ok()) return {connected.status(), false, {}};
      fd = connected.value();
    }
    Reply reply;
    bool closed = false;
    if (Exchange(fd, op, payload, deadline, even_if_down, &reply, &closed)) {
      std::lock_guard lock(mu_);
      if (idle_.size() < kMaxIdle && !stop_.load()) {
        idle_.push_back(fd);
      } else {
        ::close(fd);
      }
      return reply;
    }
    ::close(fd);
    // An old connection may have ended with an earlier life of the node. All
    // requests may be repeated.
    if (reused && closed) continue;
    return {
        Status::Unavailable("node " + Name() + " did not answer"), false, {}};
  }
}

void Peer::Send(uint8_t op, std::shared_ptr<const std::string> payload,
                Clock::time_point deadline, Callback done, bool even_if_down) {
  Status refused;
  {
    // Under the lock, so that Stop() sees every thread that this starts.
    std::lock_guard lock(mu_);
    if (Aborted(even_if_down)) {
      refused = Status::Unavailable("node " + Name() + " is down");
    } else if (queue_.size() >= kMaxQueued ||
               (!queue_.empty() &&
                queued_bytes_ + payload->size() > kMaxQueuedBytes)) {
      refused = Status::Unavailable("node " + Name() + " is overloaded");
    } else {
      // One more thread if those that wait have enough to do already.
      if (idle_workers_ <= queue_.size() && workers_.size() < kMaxWorkers) {
        try {
          workers_.emplace_back([this] { Work(); });
        } catch (const std::system_error&) {
          if (workers_.empty()) refused = Status::Unavailable("out of threads");
        }
      }
      if (refused.ok()) {
        queued_bytes_ += payload->size();
        queue_.push_back(
            {op, std::move(payload), deadline, std::move(done), even_if_down});
        work_ready_.notify_one();
        return;
      }
    }
  }
  done({std::move(refused), false, {}});
}

void Peer::Work() {
  std::unique_lock lock(mu_);
  for (;;) {
    ++idle_workers_;
    work_ready_.wait(lock, [&] { return stop_.load() || !queue_.empty(); });
    --idle_workers_;
    if (stop_.load()) return;
    Request request = std::move(queue_.front());
    queue_.pop_front();
    queued_bytes_ -= request.payload->size();
    lock.unlock();
    Reply reply =
        Clock::now() < request.deadline
            ? Call(request.op, *request.payload, request.deadline,
                   request.even_if_down)
            : Reply{Status::Unavailable("node " + Name() + " is overloaded"),
                    false,
                    {}};
    request.done(std::move(reply));
    // Lets go of the payload and the callback while the lock is free.
    request = {};
    lock.lock();
  }
}

}  // namespace aster::cluster
