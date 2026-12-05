#pragma once
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <sys/epoll.h>
#include <memory>
#include <stdexcept>
#include <string>

namespace tcp {
using TLSContext = std::shared_ptr<SSL_CTX>;
inline TLSContext tls_context(const std::string &cert, const std::string &key) {
  if (cert.empty()) return {};
  ERR_clear_error();
  TLSContext context(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
  if (!context || !SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) ||
      SSL_CTX_use_certificate_chain_file(context.get(), cert.c_str()) != 1 ||
      SSL_CTX_use_PrivateKey_file(context.get(), key.c_str(), SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_check_private_key(context.get()) != 1)
    throw std::runtime_error("Cannot load TLS certificate/key (or key mismatch)");
  SSL_CTX_set_options(context.get(), SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
  SSL_CTX_set_mode(context.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  return context;
}
class TLS {
  std::unique_ptr<SSL, decltype(&SSL_free)> ssl;
  size_t retry_size = 0;
  int classify(int result, uint32_t &want) {
    int error = SSL_get_error(ssl.get(), result);
    if (error == SSL_ERROR_WANT_READ) { want = EPOLLIN; return -2; }
    if (error == SSL_ERROR_WANT_WRITE) { want = EPOLLOUT; return -2; }
    if (error == SSL_ERROR_ZERO_RETURN) return 0;
    return -1;
  }
public:
  bool ready = false;
  uint32_t handshake_want = EPOLLIN, read_want = EPOLLIN, write_want = EPOLLOUT, shutdown_want = 0;
  TLS(SSL_CTX *context, int fd) : ssl(SSL_new(context), SSL_free) {
    if (!ssl || SSL_set_fd(ssl.get(), fd) != 1) throw std::runtime_error("SSL initialization failed");
    SSL_set_accept_state(ssl.get());
  }
  int handshake() {
    ERR_clear_error();
    int rc = SSL_accept(ssl.get());
    if (rc == 1) { ready = true; return 1; }
    return classify(rc, handshake_want) == -2 ? 0 : -1;
  }
  ssize_t read(char *data, size_t size) {
    ERR_clear_error();
    size_t n = 0;
    int rc = SSL_read_ex(ssl.get(), data, size, &n);
    if (rc == 1) { read_want = EPOLLIN; return static_cast<ssize_t>(n); }
    return classify(rc, read_want);
  }
  ssize_t write(const char *data, size_t size) {
    // A WANT retry must use the same plaintext and length, even when the
    // upstream has since appended more bytes to the output buffer.
    if (!retry_size) retry_size = size;
    ERR_clear_error();
    size_t n = 0;
    int rc = SSL_write_ex(ssl.get(), data, retry_size, &n);
    if (rc == 1) { retry_size = 0; write_want = EPOLLOUT; return static_cast<ssize_t>(n); }
    return classify(rc, write_want);
  }
  int shutdown() {
    ERR_clear_error();
    int rc = SSL_shutdown(ssl.get());
    if (rc >= 0) { shutdown_want = 0; return 1; } // close_notify has been sent.
    return classify(rc, shutdown_want) == -2 ? 0 : -1;
  }
  bool pending() const { return SSL_pending(ssl.get()) > 0; }
};
} // namespace tcp
