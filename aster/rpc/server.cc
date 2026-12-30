// Listen() does all the setup and reports what is wrong with it; Serve() only
// runs the Thrift server that it made.

#include "aster/rpc/server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <csignal>

#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>

#include <thrift/protocol/TBinaryProtocol.h>
#include <thrift/server/TThreadedServer.h>
#include <thrift/transport/TBufferTransports.h>
#include <thrift/transport/TServerSocket.h>
#include <thrift/transport/TTransportException.h>

#ifndef ASTER_NO_THRIFT_TLS
#include <thrift/transport/TSSLSocket.h>
#include "aster/rpc/tls_maybe_server_socket.h"
#endif

#include "Aster.h"

namespace aster {
namespace rpc {

namespace atp = ::apache::thrift::protocol;
namespace ats = ::apache::thrift::server;
namespace att = ::apache::thrift::transport;
namespace atc = ::apache::thrift::concurrency;

#ifndef ASTER_NO_THRIFT_TLS
namespace {

// Thrift would otherwise initialize OpenSSL with the first socket factory and
// clean it up with the last. Done by hand, it stays initialized for later
// servers in the same process.
void InitializeOpenSSLForProcessLifetime() {
  static std::once_flag initialized;
  std::call_once(initialized, [] {
    att::TSSLSocketFactory::setManualOpenSSLInitialization(true);
    att::initializeOpenSSL();
  });
}

}  // namespace
#endif

ThriftServer::ThriftServer(Options options,
                           std::shared_ptr<AsterHandler> handler)
    : options_(std::move(options)), handler_(std::move(handler)) {}

Status ThriftServer::Listen() {
  if (!handler_) {
    return Status::InvalidArgument("ThriftServer requires a handler");
  }
  // A peer closing mid-write must surface as EPIPE, not kill the process.
  std::signal(SIGPIPE, SIG_IGN);

  // Bind ourselves (supports port 0) then hand the fd to Thrift so
  // TServerFramework::serve() can call listen() without rebinding.
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return Status::IoError("socket failed");
  int yes = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(options_.port);
  if (::inet_pton(AF_INET, options_.host.c_str(), &addr.sin_addr) != 1) {
    ::close(fd);
    return Status::InvalidArgument("bad host");
  }
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    ::close(fd);
    return Status::IoError("bind failed");
  }
  if (::listen(fd, 64) < 0) {
    ::close(fd);
    return Status::IoError("listen failed");
  }

  sockaddr_in bound{};
  socklen_t len = sizeof(bound);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
    bound_port_ = ntohs(bound.sin_port);
  } else {
    bound_port_ = options_.port;
  }
  if (bound_port_ == 0) {
    ::close(fd);
    return Status::IoError("thrift listen: invalid bound port");
  }

  try {
    if (options_.tls) {
#ifndef ASTER_NO_THRIFT_TLS
      if (options_.tls_cert_file.empty() || options_.tls_key_file.empty()) {
        ::close(fd);
        return Status::InvalidArgument(
            "thrift listen: --tls requires --tls-cert and --tls-key");
      }

      InitializeOpenSSLForProcessLifetime();
      auto tls_factory =
          std::make_shared<att::TSSLSocketFactory>(att::SSLProtocol::LATEST);
      // Server-side handshake.
      tls_factory->server(true);
      tls_factory->loadCertificate(options_.tls_cert_file.c_str(), "PEM");
      tls_factory->loadPrivateKey(options_.tls_key_file.c_str(), "PEM");
      if (!options_.tls_ca_file.empty()) {
        // Client auth / verification trust store.
        tls_factory->loadTrustedCertificates(options_.tls_ca_file.c_str(),
                                             nullptr);
      }
      // In insecure mode we do not require or verify client certificates.
      tls_factory->authenticate(!options_.tls_insecure);

      server_socket_ = std::make_shared<MaybeTLSServerSocket>(
          fd, att::SocketType::INET, tls_factory,
          /*require_tls=*/!options_.tls_insecure);
#else
      ::close(fd);
      return Status::InvalidArgument(
          "thrift listen: TLS is not available in static musl builds");
#endif
    } else {
      server_socket_ =
          std::make_shared<att::TServerSocket>(fd, att::SocketType::INET);
    }
    auto transport_factory = std::make_shared<att::TFramedTransportFactory>();
    auto protocol_factory = std::make_shared<atp::TBinaryProtocolFactory>();
    auto processor = std::make_shared<AsterProcessor>(handler_);
    // Joinable, so serve() returns only after every client thread has left the
    // server. Detached threads could still be using it when it is destroyed.
    auto thread_factory =
        std::make_shared<atc::ThreadFactory>(/*detached=*/false);

    server_ = std::make_shared<ats::TThreadedServer>(
        processor, server_socket_, transport_factory, protocol_factory,
        thread_factory);
    return Status::Ok();
  } catch (const att::TTransportException& ex) {
    ::close(fd);
    return Status::IoError(std::string("thrift setup failed: ") + ex.what());
  } catch (const std::exception& ex) {
    ::close(fd);
    return Status::IoError(std::string("thrift setup failed: ") + ex.what());
  }
}

void ThriftServer::Serve() {
  if (!server_) return;
  server_->serve();
}

void ThriftServer::Stop() {
  if (server_) {
    server_->stop();
  }
}

}  // namespace rpc
}  // namespace aster
