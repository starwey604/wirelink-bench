/* SPDX-License-Identifier: Apache-2.0 */
#include "bench_client.hpp"
#include "bench_server.hpp"
#include "common.hpp"
#include "tty_host.h"

#include "erpc_client_manager.h"
#include "erpc_framed_transport.hpp"

#include <cstring>

using namespace erpc;
using namespace erpcShim;

namespace {

constexpr size_t kRxRingCap = 16384U;

class WlbTtyTransport final : public FramedTransport {
 public:
  explicit WlbTtyTransport(int fd, uint32_t timeout_ms) : m_fd(fd), m_timeout_ms(timeout_ms) {}

  bool fill(int timeout_ms) {
    if (ring_free() == 0U) return ring_used() > 0U;
    uint8_t tmp[512];
    const size_t space = ring_free();
    const size_t want = space < sizeof(tmp) ? space : sizeof(tmp);
    const long n = wlb_tty_read(m_fd, tmp, want, timeout_ms);
    if (n < 0) {
      m_closed = true;
      return false;
    }
    if (n > 0) ring_push(tmp, static_cast<size_t>(n));
    return n > 0;
  }

  bool hasMessage() override {
    if (ring_used() < reserveHeaderSize()) {
      (void)fill(0);
    }
    return ring_used() >= reserveHeaderSize();
  }

  bool waitReadable(int timeout_ms) {
    if (hasMessage()) return true;
    if (timeout_ms <= 0) return false;
    (void)fill(timeout_ms);
    return hasMessage();
  }

  bool closed() const { return m_closed; }

 protected:
  erpc_status_t underlyingReceive(uint8_t *data, uint32_t size) override {
    const uint64_t deadline = wlb_now_ns() + static_cast<uint64_t>(m_timeout_ms) * 1000000ULL;
    uint32_t got = 0U;
    while (got < size) {
      if (!wlb_running()) return kErpcStatus_ReceiveFailed;
      const size_t avail = ring_used();
      if (avail > 0U) {
        const size_t want = static_cast<size_t>(size - got);
        const size_t take = avail < want ? avail : want;
        ring_pop(data + got, take);
        got += static_cast<uint32_t>(take);
        continue;
      }
      const uint64_t now = wlb_now_ns();
      if (now >= deadline) return kErpcStatus_ReceiveFailed;
      int rem_ms = static_cast<int>((deadline - now) / 1000000ULL);
      if (rem_ms < 1) rem_ms = 1;
      if (rem_ms > 20) rem_ms = 20;
      if (!fill(rem_ms) && m_closed) return kErpcStatus_ReceiveFailed;
    }
    return kErpcStatus_Success;
  }

  erpc_status_t underlyingSend(const uint8_t *data, uint32_t size) override {
    return wlb_tty_write_all(m_fd, data, size, static_cast<int>(m_timeout_ms)) == 0
               ? kErpcStatus_Success
               : kErpcStatus_SendFailed;
  }

 private:
  size_t ring_used() const {
    return m_head >= m_tail ? (m_head - m_tail) : (kRxRingCap - m_tail + m_head);
  }
  size_t ring_free() const { return (kRxRingCap - 1U) - ring_used(); }
  void ring_push(const uint8_t *src, size_t n) {
    const size_t first = (kRxRingCap - m_head) < n ? (kRxRingCap - m_head) : n;
    std::memcpy(m_ring + m_head, src, first);
    if (n > first) std::memcpy(m_ring, src + first, n - first);
    m_head = (m_head + n) % kRxRingCap;
  }
  void ring_pop(uint8_t *dst, size_t n) {
    const size_t first = (kRxRingCap - m_tail) < n ? (kRxRingCap - m_tail) : n;
    std::memcpy(dst, m_ring + m_tail, first);
    if (n > first) std::memcpy(dst + first, m_ring, n - first);
    m_tail = (m_tail + n) % kRxRingCap;
  }

  int m_fd;
  uint32_t m_timeout_ms;
  bool m_closed = false;
  uint8_t m_ring[kRxRingCap]{};
  size_t m_head = 0U;
  size_t m_tail = 0U;
};

class OwnerClientManager final : public ClientManager {
 public:
  void performRequest(RequestContext &request) override {
    if (!request.getCodec()->isStatusOk()) return;
    if (m_server != nullptr) performNestedClientRequest(request);
    else performClientRequest(request);
  }
};

class BenchTelemetryHandler final : public BenchTelemetry_interface {
 public:
  void Sample(uint32_t seq, uint64_t t_ns, const binary_t *data) override {
    wlb_on_sample(seq, t_ns, data->data, data->dataLength);
  }
};

BenchRpc_client *g_rpc_client = nullptr;
bool g_erpc_error = false;
WlbTtyTransport *g_transport = nullptr;
SimpleServer *g_server = nullptr;

void on_client_error(erpc_status_t err, uint32_t function_id) {
  (void)function_id;
  if (err != kErpcStatus_Success) g_erpc_error = true;
}

int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  g_erpc_error = false;
  if (call->kind == WLB_RPC) {
    const int32_t sum = g_rpc_client->Add(call->a, call->b);
    if (g_erpc_error) {
      wlb_complete_fail(call->slot, call->seq);
      return WLB_SUBMIT_ERROR;
    }
    wlb_complete_add(call->slot, call->seq, sum);
    return WLB_SUBMIT_OK;
  }
  binary_t req = {.data = const_cast<uint8_t *>(call->data),
                  .dataLength = static_cast<uint32_t>(call->length)};
  binary_t *resp = g_rpc_client->Echo(&req);
  if (g_erpc_error || resp == nullptr) {
    if (resp != nullptr) {
      erpc_free(resp->data);
      erpc_free(resp);
    }
    wlb_complete_fail(call->slot, call->seq);
    return WLB_SUBMIT_ERROR;
  }
  wlb_complete_echo(call->slot, call->seq, resp->data, resp->dataLength);
  erpc_free(resp->data);
  erpc_free(resp);
  return WLB_SUBMIT_OK;
}

int cdc_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  if (g_server == nullptr || g_transport == nullptr) return 0;
  if (!g_transport->hasMessage()) {
    (void)g_transport->waitReadable(timeout_ms);
  }
  while (wlb_running() && g_transport->hasMessage()) {
    const erpc_status_t err = g_server->poll();
    if (err != kErpcStatus_Success) {
      return g_transport->closed() ? -1 : 0;
    }
  }
  return g_transport->closed() ? -1 : 0;
}

}  // namespace

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "erpc_cdc", &args)) return 2;
  const int fd = wlb_tty_open(args.device);
  if (fd < 0) return 1;

  WlbMessageBufferFactory msg_factory;
  BasicCodecFactory codec_factory;
  Crc16 crc16;
  WlbTtyTransport transport(fd, args.timeout_ms > 0U ? args.timeout_ms : 2000U);
  transport.setCrc16(&crc16);
  g_transport = &transport;

  SimpleServer server;
  BenchTelemetryHandler tel_handler;
  BenchTelemetry_service tel_service(&tel_handler);
  if (args.kind == WLB_TELEMETRY || args.kind == WLB_MIXED) {
    server.setTransport(&transport);
    server.setCodecFactory(&codec_factory);
    server.setMessageBufferFactory(&msg_factory);
    server.addService(&tel_service);
    g_server = &server;
  }

  OwnerClientManager manager;
  BenchRpc_client rpc_client(&manager);
  if (args.kind != WLB_TELEMETRY) {
    manager.setMessageBufferFactory(&msg_factory);
    manager.setCodecFactory(&codec_factory);
    manager.setTransport(&transport);
    manager.setErrorHandler(on_client_error);
    if (args.kind == WLB_MIXED) manager.setServer(&server);
    g_rpc_client = &rpc_client;
  }

  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, cdc_poll, nullptr);
  } else {
    const wlb_client_ops_t ops = {submit, cdc_poll};
    status = wlb_run_client(&args, &ops, nullptr);
  }

  if (g_server != nullptr) server.stop();
  g_server = nullptr;
  g_transport = nullptr;
  g_rpc_client = nullptr;
  wlb_tty_close(fd);
  return status;
}
