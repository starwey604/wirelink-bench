/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_ERPC_COMMON_HPP_
#define WLB_ERPC_COMMON_HPP_

extern "C" {
#include "wlb/wlb.h"
}

#include "erpc_basic_codec.hpp"
#include "erpc_crc16.hpp"
#include "erpc_message_buffer.hpp"
#include "erpc_port.h"
#include "erpc_simple_server.hpp"
#include "erpc_tcp_transport.hpp"

#include <errno.h>
#include <poll.h>
#include <unistd.h>

class WlbMessageBufferFactory final : public erpc::MessageBufferFactory {
 public:
  erpc::MessageBuffer create() override {
    auto *buf = static_cast<uint8_t *>(erpc_malloc(ERPC_DEFAULT_BUFFER_SIZE));
    return erpc::MessageBuffer(buf, ERPC_DEFAULT_BUFFER_SIZE);
  }

  void dispose(erpc::MessageBuffer *buf) override {
    if (buf != nullptr && buf->get() != nullptr) {
      erpc_free(buf->get());
    }
  }
};

class WlbTcpTransport final : public erpc::TCPTransport {
 public:
  WlbTcpTransport(const char *host, uint16_t port, bool is_server)
      : erpc::TCPTransport(host, port, is_server) {}

  int socket_fd() const { return m_socket; }
  bool has_connection() const { return m_socket > 0; }
};

struct wlb_erpc_server_ctx_t {
  WlbTcpTransport *transport;
  erpc::SimpleServer *server;
};

static inline int wlb_erpc_serve_poll(void *ctx, int timeout_ms) {
  auto *sc = static_cast<wlb_erpc_server_ctx_t *>(ctx);
  if (!sc->transport->has_connection()) {
    if (timeout_ms > 0 && wlb_running()) {
      ::poll(nullptr, 0, timeout_ms > 5 ? 5 : timeout_ms);
    }
    return 0;
  }
  struct pollfd p = {.fd = sc->transport->socket_fd(), .events = POLLIN, .revents = 0};
  const int rc = ::poll(&p, 1, timeout_ms);
  if (rc < 0) return errno == EINTR ? 0 : -1;
  if (rc == 0) return 0;

  while (wlb_running() && sc->transport->has_connection()) {
    struct pollfd dp = {.fd = sc->transport->socket_fd(), .events = POLLIN, .revents = 0};
    if (::poll(&dp, 1, 0) <= 0) break;
    const erpc_status_t err = sc->server->poll();
    if (err == kErpcStatus_Success) continue;
    if (err == kErpcStatus_ConnectionClosed || err == kErpcStatus_ReceiveFailed) {
      sc->transport->close(false);
      return 0;
    }
    return -1;
  }
  return 0;
}

static inline bool wlb_erpc_connect_retry(WlbTcpTransport &transport) {
  for (int i = 0; i < 400 && wlb_running(); ++i) {
    if (transport.open() == kErpcStatus_Success) return true;
    ::usleep(5000);
  }
  return false;
}

#endif
