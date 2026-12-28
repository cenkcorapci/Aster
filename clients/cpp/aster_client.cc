#include "aster_client.h"

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <utility>

#include "aster/server/json.h"

namespace aster::client {
namespace {

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;  // no SIGPIPE if the server is gone
#else
constexpr int kSendFlags = 0;
#endif

std::string Quote(const std::string& s) { return '"' + json::Escape(s) + '"'; }

std::string EscapePath(const std::string& segment) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const char c : segment) {
    const auto u = static_cast<unsigned char>(c);
    if ((u < 0x80 && std::isalnum(u)) || c == '-' || c == '.' || c == '_' ||
        c == '~') {
      out += c;
    } else {
      out += '%';
      out += kHex[u >> 4];
      out += kHex[u & 15];
    }
  }
  return out;
}

std::string VectorJson(std::span<const float> vector) {
  std::string out = "[";
  char buf[32];
  for (const float v : vector) {
    if (out.size() > 1) out += ',';
    // Nine digits identify every float.
    out.append(buf, static_cast<size_t>(std::snprintf(buf, sizeof(buf), "%.9g",
                                                      static_cast<double>(v))));
  }
  return out + ']';
}

std::string TagsJson(const std::vector<std::string>& tags) {
  std::string out = "[";
  for (const std::string& t : tags) {
    if (out.size() > 1) out += ',';
    out += Quote(t);
  }
  return out + ']';
}

std::string DocumentJson(const Document& d) {
  std::string out = "{\"id\":" + Quote(d.id) +
                    ",\"vector\":" + VectorJson(d.vector) +
                    ",\"tags\":" + TagsJson(d.tags);
  if (d.timestamp != 0) out += ",\"timestamp\":" + std::to_string(d.timestamp);
  return out + ",\"metadata\":" + Quote(d.metadata) + '}';
}

}  // namespace

// One keep-alive HTTP connection, reopened when needed.
class Connection {
 public:
  explicit Connection(ClientOptions options) : options_(std::move(options)) {}
  ~Connection() { Close(); }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // Returns the response body; throws Error for any other outcome than 2xx.
  std::string Call(const char* method, const std::string& path,
                   const std::string& body = {}) {
    std::string request = std::string(method) + ' ' + path +
                          " HTTP/1.1\r\nHost: " + options_.host +
                          "\r\nContent-Type: application/json"
                          "\r\nContent-Length: " + std::to_string(body.size());
    if (!options_.api_key.empty()) request += "\r\nX-API-Key: " + options_.api_key;
    request += "\r\n\r\n" + body;

    std::lock_guard lock(mu_);
    const bool reused = fd_ >= 0;
    if (!reused) Open();
    std::string in;
    // The server may have closed an idle connection. Nothing was answered
    // then, and every request here can safely be sent twice.
    if (!Exchange(request, &in)) {
      Close();
      if (!reused || !in.empty()) throw Error(0, "connection lost");
      Open();
      if (!Exchange(request, &in)) {
        Close();
        throw Error(0, "connection lost");
      }
    }
    if (!keep_alive_) Close();
    if (status_ >= 200 && status_ < 300) return in;
    throw Error(status_, json::GetString(in, "error").value_or(in));
  }

 private:
  void Close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  void Open() {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (::getaddrinfo(options_.host.c_str(),
                      std::to_string(options_.port).c_str(), &hints,
                      &found) != 0) {
      throw Error(0, "cannot resolve " + options_.host);
    }
    for (const addrinfo* a = found; a != nullptr && fd_ < 0; a = a->ai_next) {
      fd_ = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd_ < 0) continue;
      timeval timeout{};
      timeout.tv_sec = options_.timeout_ms / 1000;
      timeout.tv_usec = static_cast<int>(options_.timeout_ms % 1000) * 1000;
      ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      const int yes = 1;
      ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#if defined(SO_NOSIGPIPE)
      ::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
      if (::connect(fd_, a->ai_addr, a->ai_addrlen) != 0) Close();
    }
    ::freeaddrinfo(found);
    if (fd_ < 0) {
      throw Error(0, "cannot connect to " + options_.host + ':' +
                         std::to_string(options_.port));
    }
  }

  // Sends `request` and leaves the response body in *in. On failure *in holds
  // whatever arrived.
  bool Exchange(const std::string& request, std::string* in) {
    for (std::string_view rest = request; !rest.empty();) {
      const ssize_t n = ::send(fd_, rest.data(), rest.size(), kSendFlags);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      rest.remove_prefix(static_cast<size_t>(n));
    }
    size_t head_end;
    while ((head_end = in->find("\r\n\r\n")) == std::string::npos) {
      if (!Receive(in)) return false;
    }
    std::string head = in->substr(0, head_end);
    for (char& c : head) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const size_t length_at = head.find("\r\ncontent-length:");
    if (head.size() < 12 || length_at == std::string::npos) return false;
    status_ = std::atoi(head.c_str() + 9);
    keep_alive_ = head.find("\r\nconnection: close") == std::string::npos;
    const size_t length = std::strtoull(head.c_str() + length_at + 17, nullptr, 10);
    while (in->size() - head_end - 4 < length) {
      if (!Receive(in)) return false;
    }
    *in = in->substr(head_end + 4, length);
    return true;
  }

  bool Receive(std::string* in) {
    char buf[16 * 1024];
    ssize_t n;
    do {
      n = ::recv(fd_, buf, sizeof(buf), 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) return false;
    in->append(buf, static_cast<size_t>(n));
    return true;
  }

  const ClientOptions options_;
  std::mutex mu_;
  int fd_ = -1;
  int status_ = 0;
  bool keep_alive_ = true;
};

void Collection::Upsert(const Document& d) {
  connection_->Call("PUT", path_ + "/docs/" + EscapePath(d.id), DocumentJson(d));
}

void Collection::UpsertBatch(std::span<const Document> documents) {
  std::string body = "{\"docs\":[";
  for (size_t i = 0; i < documents.size(); ++i) {
    if (i > 0) body += ',';
    body += DocumentJson(documents[i]);
  }
  connection_->Call("POST", path_ + "/docs", body + "]}");
}

std::optional<Document> Collection::Get(const std::string& id) {
  std::string body;
  try {
    body = connection_->Call("GET", path_ + "/docs/" + EscapePath(id));
  } catch (const Error& e) {
    if (e.status() == 404) return std::nullopt;
    throw;
  }
  Document d;
  d.id = json::GetString(body, "id").value_or(id);
  d.vector = json::GetFloatArray(body, "vector").value_or(std::vector<float>{});
  d.tags = json::GetStringArray(body, "tags").value_or(std::vector<std::string>{});
  d.timestamp = json::GetInt(body, "timestamp").value_or(0);
  d.metadata = json::GetString(body, "metadata").value_or("");
  return d;
}

void Collection::Delete(const std::string& id) {
  connection_->Call("DELETE", path_ + "/docs/" + EscapePath(id));
}

std::vector<Hit> Collection::Search(std::span<const float> vector,
                                    const SearchOptions& options) {
  std::string body = "{\"vector\":" + VectorJson(vector) +
                     ",\"top_k\":" + std::to_string(options.top_k);
  if (options.ef_search != 0) {
    body += ",\"ef_search\":" + std::to_string(options.ef_search);
  }
  if (!options.tags.empty()) body += ",\"tags\":" + TagsJson(options.tags);
  const std::string answer =
      connection_->Call("POST", path_ + "/search", body + '}');
  const auto objects = json::GetObjectArray(answer, "hits");
  if (!objects) throw Error(0, "unexpected answer to a search");
  std::vector<Hit> hits;
  hits.reserve(objects->size());
  for (const std::string& o : *objects) {
    hits.push_back({json::GetString(o, "id").value_or(""),
                    json::GetNumber(o, "score").value_or(0.0)});
  }
  return hits;
}

void Collection::Flush() { connection_->Call("POST", path_ + "/flush"); }

void Collection::Drop() { connection_->Call("DELETE", path_); }

Client::Client(ClientOptions options)
    : connection_(std::make_shared<Connection>(std::move(options))) {}

void Client::Health() { connection_->Call("GET", "/health"); }

Collection Client::CreateCollection(const std::string& name, uint32_t dimension,
                                    const std::string& metric) {
  Collection collection = OpenCollection(name);
  connection_->Call("PUT", collection.path_,
                    "{\"dimension\":" + std::to_string(dimension) +
                        ",\"metric\":" + Quote(metric) + '}');
  return collection;
}

Collection Client::OpenCollection(const std::string& name) {
  return Collection(connection_, "/v1/collections/" + EscapePath(name));
}

}  // namespace aster::client
