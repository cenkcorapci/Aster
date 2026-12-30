// One thread accepts connections (Serve) and hands them to workers (Work), each
// of which serves one connection until it ends (HandleClient). Limits on size
// and time keep a slow or hostile client from holding memory or a worker for
// long.

#include "aster/server/http_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <exception>
#include <string_view>
#include <system_error>
#include <utility>

#include "aster/server/json.h"

namespace aster {
namespace {

using api::JsonStatus;
using api::Lower;

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 16 * 1024 * 1024;  // 16 MiB JSON body cap
constexpr int kSocketTimeoutSec = 30;               // one send without progress
// A request must arrive within this time, plus that of its body at the lowest
// speed we put up with. Less when others wait for the connection's place.
constexpr std::chrono::seconds kRequestTime{30};
constexpr std::chrono::seconds kCrowdedRequestTime{3};
constexpr size_t kMinBytesPerSecond = 64 * 1024;

// accept() on a listening socket is not woken by shutdown() on Darwin.
// A short self-connect unblocks it without closing the descriptor out from
// under Serve(), which would race a concurrent accept().
void WakeListenSocket(const std::string& host, uint16_t port) {
  if (port == 0) return;
  std::string dest = host;
  if (dest.empty() || dest == "0.0.0.0") dest = "127.0.0.1";
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return;
  sockaddr_in addr{};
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

struct RequestHead {
  HttpRequest request;  // without the body
  size_t body_bytes = 0;
  bool keep_alive = true;
  bool expects_continue = false;
  bool has_transfer_encoding = false;
};

// Parses the request line and headers, without the final blank line. Returns 0,
// or the status to refuse the request with.
int ParseHead(std::string_view text, RequestHead* head) {
  const auto next_line = [&text] {
    const size_t end = text.find("\r\n");
    const std::string_view line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 2);
    return line;
  };

  HttpRequest& req = head->request;
  std::string_view line = next_line();
  const size_t method_end = line.find(' ');
  if (method_end == std::string_view::npos) return 400;
  req.method = line.substr(0, method_end);
  line.remove_prefix(method_end + 1);
  const size_t target_end = line.find(' ');
  const std::string_view target = line.substr(0, target_end);
  if (target.empty() || target.size() > 2048) return 400;
  const size_t q = target.find('?');
  req.path = target.substr(0, q);
  if (q != std::string_view::npos) req.query = target.substr(q + 1);
  head->keep_alive = target_end != std::string_view::npos &&
                     line.substr(target_end + 1) == "HTTP/1.1";

  bool saw_length = false;
  while (!text.empty()) {
    line = next_line();
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) return 400;
    const std::string key = Lower(line.substr(0, colon));
    // A proxy might read "Content-Length :" where we do not.
    if (key.empty() || key.find_first_of(" \t") != std::string::npos) {
      return 400;
    }
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
      val.remove_prefix(1);
    }
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) {
      val.remove_suffix(1);
    }
    if (key == "content-length") {
      if (val.empty() || val.size() > 10) return 400;
      size_t want = 0;
      for (char c : val) {
        if (c < '0' || c > '9') return 400;
        want = want * 10 + static_cast<size_t>(c - '0');
      }
      if (want > kMaxBodyBytes) return 413;
      // Two lengths would leave it open where the next request starts.
      if (saw_length && want != head->body_bytes) return 400;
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
      if (val.size() > 512) return 400;
      req.api_key = val;
    } else if (key == "x-aster-client" || key == "x-request-id") {
      if (val.size() > 256 || !json::IsUtf8(val)) return 400;
      (key == "x-request-id" ? req.request_id : req.client) = val;
    } else if (key == "authorization" && val.starts_with("Bearer ")) {
      if (val.size() > 512 + 7) return 400;
      req.api_key = val.substr(7);
    }
  }
  return 0;
}

const char* ReasonPhrase(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 201:
      return "Created";
    case 400:
      return "Bad Request";
    case 401:
      return "Unauthorized";
    case 404:
      return "Not Found";
    case 405:
      return "Method Not Allowed";
    case 408:
      return "Request Timeout";
    case 411:
      return "Length Required";
    case 413:
      return "Content Too Large";
    case 429:
      return "Too Many Requests";
    case 499:
      return "Query Stopped";
    case 503:
      return "Service Unavailable";
    default:
      return "Error";
  }
}

bool SendResponse(int fd, const HttpResponse& resp, bool keep_alive,
                  bool with_body = true) {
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
  if (with_body) out += resp.body;
  return SendAll(fd, out);
}

}  // namespace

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

  sockaddr_in addr{};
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
  sockaddr_in bound{};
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

// Appends what the socket has to *in. False on EOF or error, and when there is
// nothing until `begin` plus the time allowed for `bytes`.
bool HttpServer::Receive(int fd, std::chrono::steady_clock::time_point begin,
                         size_t bytes, std::string* in) const {
  constexpr int kSliceMs = 250;
  const std::chrono::seconds transfer(bytes / kMinBytesPerSecond);
  for (;;) {
    const auto allowed =
        transfer + (Crowded() ? kCrowdedRequestTime : kRequestTime);
    if (std::chrono::steady_clock::now() - begin > allowed) return false;
    pollfd p{fd, POLLIN, 0};
    const int ready = ::poll(&p, 1, kSliceMs);
    if (ready < 0 && errno != EINTR) return false;
    if (ready <= 0) continue;
    char buf[16 * 1024];
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    in->append(buf, static_cast<size_t>(n));
    return true;
  }
}

void HttpServer::HandleClient(int fd) {
  const int yes = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
  timeval timeout{};
  timeout.tv_sec = kSocketTimeoutSec;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  std::string in;  // received but not consumed; may hold pipelined requests
  // Answers a request that cannot be read further, so nor can later ones.
  const auto refuse = [&](int status, const char* message) {
    SendResponse(fd, JsonStatus(status, message), false);
    // Closing with unread input would reset the connection, answer and all.
    ::shutdown(fd, SHUT_WR);
    const auto begin = std::chrono::steady_clock::now();
    for (size_t read = 0; read < kMaxBodyBytes; read += in.size()) {
      in.clear();
      if (std::chrono::steady_clock::now() - begin > kCrowdedRequestTime ||
          !Receive(fd, begin, 0, &in)) {
        return;
      }
    }
  };
  // Each round reads one request, answers it and leaves in `in` what came
  // after it.
  while (!stop_.load()) {
    if (in.empty() && !WaitForRequest(fd)) return;

    const auto begin = std::chrono::steady_clock::now();
    size_t head_end;
    size_t scanned = 0;
    while ((head_end = in.find("\r\n\r\n", scanned)) == std::string::npos) {
      if (in.size() > kMaxHeaderBytes) return refuse(400, "headers too long");
      // The blank line may be cut in two by the end of what has arrived.
      scanned = in.size() < 3 ? 0 : in.size() - 3;
      if (!Receive(fd, begin, 0, &in)) return;
    }
    RequestHead head;
    if (const int status =
            ParseHead(std::string_view(in).substr(0, head_end), &head);
        status != 0) {
      return refuse(status,
                    status == 413 ? "body too large" : "malformed request");
    }
    if (head.has_transfer_encoding) {
      return refuse(411, "Content-Length required");
    }
    // Strangers do not get to fill the memory with a body.
    if (head.body_bytes > kMaxHeaderBytes &&
        !handler_.Authorized(head.request)) {
      return refuse(401, "unauthorized");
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
        if (!Receive(fd, begin, head.body_bytes, &in)) return;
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
    if (!SendResponse(fd, resp, keep, head.request.method != "HEAD") || !keep) {
      return;
    }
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
