#pragma once

// Thrift sockets that take TLS and plaintext clients on one port. Used by
// ThriftServer when TLS is on; not compiled where Thrift has no TLS
// (ASTER_NO_THRIFT_TLS).

#include <memory>
#include <utility>

#include <thrift/transport/TSSLSocket.h>
#include <thrift/transport/TServerSocket.h>

namespace aster {
namespace rpc {

// The server's end of a connection that may turn out to be TLS. It finds out on
// the first read, in the connection's own thread: the one that accepts
// connections must not wait for what a client sends.
class MaybeTLSSocket : public ::apache::thrift::transport::TSocket {
 public:
  using Factory = ::apache::thrift::transport::TSSLSocketFactory;

  MaybeTLSSocket(THRIFT_SOCKET client, std::shared_ptr<THRIFT_SOCKET> interrupt,
                 std::shared_ptr<Factory> factory, bool require_tls)
      : TSocket(client, interrupt),
        interrupt_(std::move(interrupt)),
        factory_(std::move(factory)),
        require_tls_(require_tls) {}

  bool isOpen() const override {
    return tls_ != nullptr ? tls_->isOpen() : TSocket::isOpen();
  }
  bool peek() override {
    if (!Decide()) return false;
    return tls_ != nullptr ? tls_->peek() : TSocket::peek();
  }
  void close() override {
    if (tls_ != nullptr) tls_->close();
    TSocket::close();
  }
  uint32_t read(uint8_t* buf, uint32_t len) override {
    if (!Decide()) return 0;
    return tls_ != nullptr ? tls_->read(buf, len) : TSocket::read(buf, len);
  }
  void write(const uint8_t* buf, uint32_t len) override {
    if (tls_ != nullptr) {
      tls_->write(buf, len);
    } else {
      TSocket::write(buf, len);
    }
  }
  void flush() override {
    if (tls_ != nullptr) tls_->flush();
  }

 private:
  // Looks at the first byte, without consuming it, and hands the connection
  // to a TLS socket if it begins a handshake. False if the client has gone.
  bool Decide() {
    if (decided_) return true;
    if (!TSocket::peek()) return false;
    unsigned char first = 0;
    if (::recv(getSocketFD(), &first, 1, MSG_PEEK) != 1) return false;
    decided_ = true;
    // A TLS handshake record. As the length of a frame it would be over the
    // limit of 16 MiB.
    if (first == 0x16) {
      const THRIFT_SOCKET fd = socket_;
      socket_ = THRIFT_INVALID_SOCKET;  // not setSocketFD(), which closes it
      tls_ = interrupt_ != nullptr ? factory_->createSocket(fd, interrupt_)
                                   : factory_->createSocket(fd);
    } else if (require_tls_) {
      throw ::apache::thrift::transport::TTransportException(
          ::apache::thrift::transport::TTransportException::NOT_OPEN,
          "TLS required");
    }
    return true;
  }

  std::shared_ptr<THRIFT_SOCKET> interrupt_;
  std::shared_ptr<Factory> factory_;
  const bool require_tls_;
  bool decided_ = false;
  std::shared_ptr<::apache::thrift::transport::TSSLSocket> tls_;
};

// Accepts TLS and, unless `require_tls`, plaintext on the same port.
class MaybeTLSServerSocket : public ::apache::thrift::transport::TServerSocket {
 public:
  MaybeTLSServerSocket(THRIFT_SOCKET sock,
                       ::apache::thrift::transport::SocketType socket_type,
                       std::shared_ptr<MaybeTLSSocket::Factory> tls_factory,
                       bool require_tls)
      : TServerSocket(sock, socket_type),
        tls_factory_(std::move(tls_factory)),
        require_tls_(require_tls) {
    tls_factory_->server(true);
  }

 protected:
  std::shared_ptr<::apache::thrift::transport::TSocket> createSocket(
      THRIFT_SOCKET client) override {
    return std::make_shared<MaybeTLSSocket>(
        client, interruptableChildren_ ? pChildInterruptSockReader_ : nullptr,
        tls_factory_, require_tls_);
  }

 private:
  std::shared_ptr<MaybeTLSSocket::Factory> tls_factory_;
  const bool require_tls_;
};

}  // namespace rpc
}  // namespace aster
