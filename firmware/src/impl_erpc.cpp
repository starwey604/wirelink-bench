/* SPDX-License-Identifier: Apache-2.0 */
#include "bench_client.hpp"
#include "bench_server.hpp"
#include "fault.h"

#include "erpc_basic_codec.hpp"
#include "erpc_client_manager.h"
#include "erpc_crc16.hpp"
#include "erpc_framed_transport.hpp"
#include "erpc_message_buffer.hpp"
#include "erpc_port.h"
#include "erpc_simple_server.hpp"

#include <cstring>
#include <optional>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

namespace {

constexpr size_t kErpcRxRingSize = 8192U;
constexpr size_t kErpcTxRingSize = 4096U;

const struct device *g_uart = nullptr;
struct k_sem g_rx_sem;
struct k_sem g_tx_space_sem;

uint8_t g_rx_ring[kErpcRxRingSize];
volatile size_t g_rx_head;
volatile size_t g_rx_tail;

uint8_t g_tx_ring[kErpcTxRingSize];
volatile size_t g_tx_head;
volatile size_t g_tx_tail;

atomic_t g_active = ATOMIC_INIT(0);
atomic_t g_tx_irq_on = ATOMIC_INIT(0);


uint32_t g_io_errors = 0U, g_rejects = 0U, g_read_timeouts = 0U;
uint32_t g_tx_busy = 0U;
uint64_t g_wire_rx_bytes = 0ULL;
uint64_t g_wire_tx_bytes = 0ULL;
bool g_erpc_error = false;

size_t rx_ring_used() {
  const size_t h = g_rx_head;
  const size_t t = g_rx_tail;
  return h >= t ? (h - t) : (kErpcRxRingSize - t + h);
}

size_t rx_ring_free() { return (kErpcRxRingSize - 1U) - rx_ring_used(); }

size_t tx_ring_used() {
  const size_t h = g_tx_head;
  const size_t t = g_tx_tail;
  return h >= t ? (h - t) : (kErpcTxRingSize - t + h);
}

size_t tx_ring_free() { return (kErpcTxRingSize - 1U) - tx_ring_used(); }

void uart_isr(const struct device *dev, void *user_data) {
  (void)user_data;
  bool give_rx = false;
  bool give_tx = false;
  for (;;) {
    uart_irq_update(dev);
    if (!uart_irq_is_pending(dev)) break;
    if (uart_irq_rx_ready(dev)) {
      uint8_t tmp[64];
      int n;
      while ((n = uart_fifo_read(dev, tmp, static_cast<int>(sizeof(tmp)))) > 0) {
        g_wire_rx_bytes += static_cast<uint64_t>(n);
        const size_t avail = rx_ring_free();
        if (static_cast<size_t>(n) > avail) {
          ++g_io_errors;
          n = static_cast<int>(avail);
        }
        if (n > 0) {
          const size_t h = g_rx_head;
          const size_t first =
              (kErpcRxRingSize - h) < static_cast<size_t>(n) ? (kErpcRxRingSize - h)
                                                             : static_cast<size_t>(n);
          std::memcpy(g_rx_ring + h, tmp, first);
          if (static_cast<size_t>(n) > first) {
            std::memcpy(g_rx_ring, tmp + first, static_cast<size_t>(n) - first);
          }
          g_rx_head = (h + static_cast<size_t>(n)) % kErpcRxRingSize;
          give_rx = true;
        }
      }
    }
    if (uart_irq_tx_ready(dev)) {
      const size_t used = tx_ring_used();
      if (used > 0U && atomic_get(&g_active) != 0) {
        const size_t t = g_tx_tail;
        const size_t contig = (kErpcTxRingSize - t) < used ? (kErpcTxRingSize - t) : used;
        const int sent = uart_fifo_fill(dev, g_tx_ring + t, static_cast<int>(contig));
        if (sent > 0) {
          g_tx_tail = (t + static_cast<size_t>(sent)) % kErpcTxRingSize;
          give_tx = true;
        }
      }
      if (tx_ring_used() == 0U || atomic_get(&g_active) == 0) {
        uart_irq_tx_disable(dev);
        atomic_set(&g_tx_irq_on, 0);
        if (tx_ring_used() > 0U && atomic_get(&g_active) != 0) {
          atomic_set(&g_tx_irq_on, 1);
          uart_irq_tx_enable(dev);
        }
      }
    }
  }
  if (give_rx) k_sem_give(&g_rx_sem);
  if (give_tx) k_sem_give(&g_tx_space_sem);
}

class WlbMessageBufferFactory final : public erpc::MessageBufferFactory {
 public:
  erpc::MessageBuffer create() override {
    auto *buf = static_cast<uint8_t *>(erpc_malloc(ERPC_DEFAULT_BUFFER_SIZE));
    return erpc::MessageBuffer(buf, buf != nullptr ? ERPC_DEFAULT_BUFFER_SIZE : 0U);
  }

  void dispose(erpc::MessageBuffer *buf) override {
    if (buf != nullptr && buf->get() != nullptr) {
      erpc_free(buf->get());
    }
  }
};

class WlbZephyrUartTransport final : public erpc::FramedTransport {
 public:
  bool hasMessage() override { return rx_ring_used() >= reserveHeaderSize(); }

  bool waitReadable(int timeout_ms) {
    if (hasMessage()) return true;
    if (timeout_ms <= 0) return false;
    (void)k_sem_take(&g_rx_sem, K_MSEC(timeout_ms));
    return hasMessage();
  }

 protected:
  erpc_status_t underlyingReceive(uint8_t *data, uint32_t size) override {
    const uint32_t timeout_ms = wlb_timeout_ms();
    const uint32_t deadline = wlb_now_ms() + (timeout_ms > 0U ? timeout_ms : 2000U);
    uint32_t got = 0U;
    while (got < size) {
      if (wlb_stop_requested() || atomic_get(&g_active) == 0) {
        return kErpcStatus_ReceiveFailed;
      }
      const size_t avail = rx_ring_used();
      if (avail > 0U) {
        const size_t want = static_cast<size_t>(size - got);
        const size_t take = avail < want ? avail : want;
        const size_t t = g_rx_tail;
        const size_t first = (kErpcRxRingSize - t) < take ? (kErpcRxRingSize - t) : take;
        std::memcpy(data + got, g_rx_ring + t, first);
        if (take > first) {
          std::memcpy(data + got + first, g_rx_ring, take - first);
        }
        g_rx_tail = (t + take) % kErpcRxRingSize;
        got += static_cast<uint32_t>(take);
        continue;
      }
      const uint32_t now = wlb_now_ms();
      if (static_cast<int32_t>(now - deadline) >= 0) {
        ++g_read_timeouts;
        return kErpcStatus_ReceiveFailed;
      }
      (void)k_sem_take(&g_rx_sem, K_MSEC(10));
    }
    return kErpcStatus_Success;
  }

  erpc_status_t underlyingSend(const uint8_t *data, uint32_t size) override {
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
    if (wlb_fault_active()) {
      size_t n = size;
      if (!wlb_fault_chunk(&data, &n)) return kErpcStatus_SendFailed;
      size = static_cast<uint32_t>(n);
    }
#endif
    uint32_t sent = 0U;
    while (sent < size) {
      if (g_uart == nullptr || atomic_get(&g_active) == 0 || wlb_stop_requested()) {
        return kErpcStatus_SendFailed;
      }
      const size_t avail = tx_ring_free();
      if (avail == 0U) {
        (void)k_sem_take(&g_tx_space_sem, K_MSEC(10));
        continue;
      }
      const size_t want = static_cast<size_t>(size - sent);
      const size_t chunk = avail < want ? avail : want;
      const size_t h = g_tx_head;
      const size_t first = (kErpcTxRingSize - h) < chunk ? (kErpcTxRingSize - h) : chunk;
      std::memcpy(g_tx_ring + h, data + sent, first);
      if (chunk > first) {
        std::memcpy(g_tx_ring, data + sent + first, chunk - first);
      }
      g_tx_head = (h + chunk) % kErpcTxRingSize;
      g_wire_tx_bytes += static_cast<uint64_t>(chunk);
      sent += static_cast<uint32_t>(chunk);
      if (atomic_get(&g_tx_irq_on) == 0) {
        atomic_set(&g_tx_irq_on, 1);
        uart_irq_tx_enable(g_uart);
      }
    }
    return kErpcStatus_Success;
  }
};

void on_client_error(erpc_status_t err, uint32_t function_id) {
  (void)function_id;
  if (err != kErpcStatus_Success) {
    g_erpc_error = true;
    ++g_io_errors;
  }
}

WlbMessageBufferFactory g_msg_factory;
erpc::BasicCodecFactory g_codec_factory;
erpc::Crc16 g_crc16;
std::optional<WlbZephyrUartTransport> g_transport;
std::optional<erpc::SimpleServer> g_server;
/* One owner for both services. When the client is also serving Sample,
 * let eRPC dispatch incoming one-way calls while waiting for the Add reply. */
class OwnerClientManager final : public erpc::ClientManager {
 public:
  void performRequest(erpc::RequestContext &request) override {
    if (!request.getCodec()->isStatusOk()) return;
    if (m_server != nullptr) performNestedClientRequest(request);
    else performClientRequest(request);
  }
};
std::optional<OwnerClientManager> g_client_mgr;

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
class BenchRpcHandler final : public erpcShim::BenchRpc_interface {
 public:
  int32_t Add(int32_t a, int32_t b) override {
    wlb_note_event();
    return a + b;
  }

  binary_t *Echo(const binary_t *data) override {
    auto *res = static_cast<binary_t *>(erpc_malloc(sizeof(binary_t)));
    if (res == nullptr) return nullptr;
    res->dataLength = data->dataLength;
    res->data = static_cast<uint8_t *>(erpc_malloc(res->dataLength > 0 ? res->dataLength : 1U));
    if (res->data == nullptr) {
      erpc_free(res);
      return nullptr;
    }
    if (res->dataLength > 0) std::memcpy(res->data, data->data, res->dataLength);
    wlb_note_event();
    return res;
  }
};

BenchRpcHandler g_rpc_handler;
std::optional<erpcShim::BenchRpc_service> g_rpc_service;
std::optional<erpcShim::BenchTelemetry_client> g_tel_client;

#else /* CONFIG_WLB_FW_ROLE_CLIENT */
class BenchTelemetryHandler final : public erpcShim::BenchTelemetry_interface {
 public:
  void Sample(uint32_t seq, uint64_t t_ns, const binary_t *data) override {
    wlb_on_sample(seq, t_ns, data->data, data->dataLength);
  }
};

BenchTelemetryHandler g_tel_handler;
std::optional<erpcShim::BenchTelemetry_service> g_tel_service;
std::optional<erpcShim::BenchRpc_client> g_rpc_client;
#endif

int erpc_fw_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)baud;
  g_uart = uart;
  g_rx_head = 0U;
  g_rx_tail = 0U;
  g_tx_head = 0U;
  g_tx_tail = 0U;
  atomic_set(&g_tx_irq_on, 0);
  g_io_errors = g_rejects = g_read_timeouts = 0U;
  g_tx_busy = 0U;
  g_wire_rx_bytes = 0ULL;
  g_wire_tx_bytes = 0ULL;
  g_erpc_error = false;
  k_sem_init(&g_rx_sem, 0, 1);
  k_sem_init(&g_tx_space_sem, 0, 1);

  g_transport.emplace();
  g_transport->setCrc16(&g_crc16);

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  if (kind == WLB_TELEMETRY || kind == WLB_MIXED) {
    g_client_mgr.emplace();
    g_client_mgr->setMessageBufferFactory(&g_msg_factory);
    g_client_mgr->setCodecFactory(&g_codec_factory);
    g_client_mgr->setTransport(&(*g_transport));
    g_client_mgr->setErrorHandler(on_client_error);
    g_tel_client.emplace(&(*g_client_mgr));
  }
  if (kind != WLB_TELEMETRY) {
    g_server.emplace();
    g_server->setTransport(&(*g_transport));
    g_server->setCodecFactory(&g_codec_factory);
    g_server->setMessageBufferFactory(&g_msg_factory);
    g_rpc_service.emplace(&g_rpc_handler);
    g_server->addService(&(*g_rpc_service));
  }
#else
  if (kind == WLB_TELEMETRY || kind == WLB_MIXED) {
    g_server.emplace();
    g_server->setTransport(&(*g_transport));
    g_server->setCodecFactory(&g_codec_factory);
    g_server->setMessageBufferFactory(&g_msg_factory);
    g_tel_service.emplace(&g_tel_handler);
    g_server->addService(&(*g_tel_service));
  }
  if (kind != WLB_TELEMETRY) {
    g_client_mgr.emplace();
    g_client_mgr->setMessageBufferFactory(&g_msg_factory);
    g_client_mgr->setCodecFactory(&g_codec_factory);
    g_client_mgr->setTransport(&(*g_transport));
    g_client_mgr->setErrorHandler(on_client_error);
    if (kind == WLB_MIXED) g_client_mgr->setServer(&*g_server);
    g_rpc_client.emplace(&(*g_client_mgr));
  }
#endif

  atomic_set(&g_active, 1);
  uart_irq_callback_user_data_set(uart, uart_isr, nullptr);
  uart_irq_rx_enable(uart);
  return 0;
}

void erpc_fw_close() {
  if (g_uart == nullptr) return;
  for (int i = 0; i < 200 && tx_ring_used() > 0U; ++i) k_msleep(1);
  atomic_set(&g_active, 0);
  uart_irq_tx_disable(g_uart);
  uart_irq_rx_disable(g_uart);
  uart_irq_callback_user_data_set(g_uart, nullptr, nullptr);
  atomic_set(&g_tx_irq_on, 0);
  k_sem_give(&g_rx_sem);
  k_sem_give(&g_tx_space_sem);

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  g_tel_client.reset();
  g_rpc_service.reset();
#else
  g_rpc_client.reset();
  g_tel_service.reset();
#endif
  if (g_server.has_value()) g_server->stop();
  g_server.reset();
  g_client_mgr.reset();
  g_transport.reset();
  g_uart = nullptr;
}

int erpc_fw_submit(const wlb_fw_call_t *call) {
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  (void)call;
  return WLB_SUBMIT_ERROR;
#else
  if (!g_rpc_client.has_value()) return WLB_SUBMIT_ERROR;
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
  binary_t req = {
      .data = const_cast<uint8_t *>(call->data),
      .dataLength = static_cast<uint32_t>(call->length),
  };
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
#endif
}

int erpc_fw_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
  (void)seq;
  (void)t_ns;
  (void)data;
  (void)length;
  return WLB_SUBMIT_ERROR;
#else
  if (!g_tel_client.has_value() || length > WLB_FW_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  binary_t bin = {
      .data = const_cast<uint8_t *>(data),
      .dataLength = static_cast<uint32_t>(length),
  };
  g_erpc_error = false;
  g_tel_client->Sample(seq, t_ns, &bin);
  return g_erpc_error ? WLB_SUBMIT_ERROR : WLB_SUBMIT_OK;
#endif
}

int erpc_fw_poll(int timeout_ms) {
  if (!g_server.has_value() || !g_transport.has_value()) {
    if (timeout_ms > 0) k_msleep(timeout_ms);
    return 0;
  }
  if (!g_transport->hasMessage()) {
    (void)g_transport->waitReadable(timeout_ms);
  }
  while (!wlb_stop_requested() && g_transport->hasMessage()) {
    if (g_server->poll() != kErpcStatus_Success) {
      ++g_rejects;
      break;
    }
  }
  return 0;
}

void erpc_fw_extra(wlb_fw_extra_stats_t *out) {
  *out = {
      .rx_pauses = 0U,
      .io_errors = g_io_errors + (wlb_fault_active() ? 0U : g_rejects),
      .frame_rejects = g_rejects,
      .read_timeouts = g_read_timeouts,
      .tx_busy = g_tx_busy,
      .wire_rx_bytes = g_wire_rx_bytes,
      .wire_tx_bytes = g_wire_tx_bytes,
  };
}

}  // namespace

extern "C" const wlb_fw_impl_t wlb_fw_impl = {
#if defined(CONFIG_WLB_FW_USB_CDC)
    .name = "erpc_cdc",
    .transport = "usb_cdc",
#else
    .name = "erpc",
    .transport = "uart_irq",
#endif
    .open = erpc_fw_open,
    .close = erpc_fw_close,
    .submit = erpc_fw_submit,
    .publish = erpc_fw_publish,
    .poll = erpc_fw_poll,
    .get_extra_stats = erpc_fw_extra,
};
