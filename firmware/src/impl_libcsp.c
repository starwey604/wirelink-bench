/* SPDX-License-Identifier: Apache-2.0 */
#include "csp_bench.h"
#include "envelope.h"
#include "fault.h"

#include <csp/csp.h>
#include <csp/interfaces/csp_if_kiss.h>
#include <string.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#if defined(CONFIG_WLB_FW_IMPL_LIBCSP_RDP) || defined(CONFIG_WLB_FW_IMPL_LIBCSP_RDP_CDC)
#define WLB_CSP_RDP 1
#endif

#define CSP_RX_RING_SIZE 8192U
#define CSP_TX_RING_SIZE 8192U

static const struct device *g_uart;
static struct k_sem g_rx_sem;
static struct k_sem g_tx_space_sem;
static struct k_sem g_rx_idle_sem;

static uint8_t g_rx_ring[CSP_RX_RING_SIZE];
static volatile size_t g_rx_head;
static volatile size_t g_rx_tail;

static uint8_t g_tx_ring[CSP_TX_RING_SIZE];
static volatile size_t g_tx_head;
static volatile size_t g_tx_tail;

static atomic_t g_active = ATOMIC_INIT(0);
static atomic_t g_tx_irq_on = ATOMIC_INIT(0);
static atomic_t g_rx_in_kiss = ATOMIC_INIT(0);

static bool g_csp_initialized;
static csp_iface_t g_iface;
static csp_kiss_interface_data_t g_kiss_data;
static csp_socket_t g_sock;
static bool g_sock_open;
#ifdef WLB_CSP_RDP
#include "../../deps/libcsp/src/csp_conn.h"
static csp_conn_t *g_rpc_conn, *g_sample_conn;
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
#include "csp_rdp_server.h"
static bool g_mixed;
#else
static wlb_kind_t g_kind;
static uint32_t g_outstanding;
#endif
static void csp_close_fw(void);
#endif

static uint32_t g_io_errors;
static uint32_t g_tx_busy;
static uint64_t g_wire_rx_bytes;
static uint64_t g_wire_tx_bytes;
static uint32_t g_base_iface_errs, g_base_rejects;

K_THREAD_STACK_DEFINE(g_csp_router_stack, 2048);
K_THREAD_STACK_DEFINE(g_csp_rx_stack, 2048);
static struct k_thread g_csp_router_thread;
static struct k_thread g_csp_rx_thread;

static size_t rx_ring_used(void) {
  const size_t h = g_rx_head;
  const size_t t = g_rx_tail;
  return h >= t ? (h - t) : (CSP_RX_RING_SIZE - t + h);
}

static size_t rx_ring_free(void) { return (CSP_RX_RING_SIZE - 1U) - rx_ring_used(); }

static size_t tx_ring_used(void) {
  const size_t h = g_tx_head;
  const size_t t = g_tx_tail;
  return h >= t ? (h - t) : (CSP_TX_RING_SIZE - t + h);
}

static size_t tx_ring_free(void) { return (CSP_TX_RING_SIZE - 1U) - tx_ring_used(); }

static void uart_isr(const struct device *dev, void *user_data) {
  (void)user_data;
  bool give_rx = false;
  bool give_tx = false;
  for (;;) {
    uart_irq_update(dev);
    if (!uart_irq_is_pending(dev)) break;
    if (uart_irq_rx_ready(dev)) {
      uint8_t tmp[64];
      int n;
      while ((n = uart_fifo_read(dev, tmp, (int)sizeof(tmp))) > 0) {
        g_wire_rx_bytes += (uint64_t)n;
        const size_t avail = rx_ring_free();
        if ((size_t)n > avail) {
          ++g_io_errors;
          n = (int)avail;
        }
        if (n > 0) {
          const size_t h = g_rx_head;
          const size_t first =
              (CSP_RX_RING_SIZE - h) < (size_t)n ? (CSP_RX_RING_SIZE - h) : (size_t)n;
          memcpy(g_rx_ring + h, tmp, first);
          if ((size_t)n > first) memcpy(g_rx_ring, tmp + first, (size_t)n - first);
          g_rx_head = (h + (size_t)n) % CSP_RX_RING_SIZE;
          give_rx = true;
        }
      }
    }
    if (uart_irq_tx_ready(dev)) {
      const size_t used = tx_ring_used();
      if (used > 0U && atomic_get(&g_active) != 0) {
        const size_t t = g_tx_tail;
        const size_t contig = (CSP_TX_RING_SIZE - t) < used ? (CSP_TX_RING_SIZE - t) : used;
        const int sent = uart_fifo_fill(dev, g_tx_ring + t, (int)contig);
        if (sent > 0) {
          g_tx_tail = (t + (size_t)sent) % CSP_TX_RING_SIZE;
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

static int kiss_uart_tx(void *driver_data, const uint8_t *data, size_t data_length) {
  (void)driver_data;
  size_t off = 0U;
  while (off < data_length) {
    if (g_uart == NULL || atomic_get(&g_active) == 0) return CSP_ERR_TX;
    const size_t avail = tx_ring_free();
    if (avail == 0U) {
      if (k_sem_take(&g_tx_space_sem, K_MSEC(50)) != 0 && wlb_stop_requested()) {
        return CSP_ERR_TX;
      }
      continue;
    }
    const size_t chunk = (data_length - off) < avail ? (data_length - off) : avail;
    const size_t h = g_tx_head;
    const size_t first = (CSP_TX_RING_SIZE - h) < chunk ? (CSP_TX_RING_SIZE - h) : chunk;
    memcpy(g_tx_ring + h, data + off, first);
    if (chunk > first) memcpy(g_tx_ring, data + off + first, chunk - first);
    g_tx_head = (h + chunk) % CSP_TX_RING_SIZE;
    g_wire_tx_bytes += (uint64_t)chunk;
    off += chunk;
    if (atomic_get(&g_tx_irq_on) == 0) {
      atomic_set(&g_tx_irq_on, 1);
      uart_irq_tx_enable(g_uart);
    }
  }
  return CSP_ERR_NONE;
}

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
static int kiss_fault_tx(void *driver_data, const uint8_t *data, size_t length) {
  if (!wlb_fault_chunk(&data, &length)) return CSP_ERR_TX;
  return kiss_uart_tx(driver_data, data, length);
}
#endif

static void csp_router_thread_fn(void *a, void *b, void *c) {
  (void)a;
  (void)b;
  (void)c;
  for (;;) {
    (void)csp_route_work();
  }
}

static void csp_rx_thread_fn(void *a, void *b, void *c) {
  (void)a;
  (void)b;
  (void)c;
  static uint8_t chunk[256];
  for (;;) {
    k_sem_take(&g_rx_sem, K_FOREVER);
    while (atomic_get(&g_active) != 0) {
      const size_t used = rx_ring_used();
      if (used == 0U) break;
      const size_t n = used < sizeof(chunk) ? used : sizeof(chunk);
      const size_t t = g_rx_tail;
      const size_t first = (CSP_RX_RING_SIZE - t) < n ? (CSP_RX_RING_SIZE - t) : n;
      memcpy(chunk, g_rx_ring + t, first);
      if (n > first) memcpy(chunk + first, g_rx_ring, n - first);
      g_rx_tail = (t + n) % CSP_RX_RING_SIZE;
      atomic_set(&g_rx_in_kiss, 1);
      if (atomic_get(&g_active) != 0) {
        csp_kiss_rx(&g_iface, chunk, n, NULL);
      }
      atomic_set(&g_rx_in_kiss, 0);
      k_sem_give(&g_rx_idle_sem);
    }
  }
}

static void csp_init_once(void) {
  if (g_csp_initialized) return;
  k_sem_init(&g_rx_sem, 0, 1);
  k_sem_init(&g_tx_space_sem, 0, 1);
  k_sem_init(&g_rx_idle_sem, 0, 1);

  csp_conf.dedup = CSP_DEDUP_OFF;
  csp_init();
#ifdef WLB_CSP_RDP
  csp_rdp_set_opt(8, 5000, 1000, 0, 100, 2);
#endif

  memset(&g_kiss_data, 0, sizeof(g_kiss_data));
  g_kiss_data.tx_func = kiss_uart_tx;

  memset(&g_iface, 0, sizeof(g_iface));
  g_iface.name = CSP_IF_KISS_DEFAULT_NAME;
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  g_iface.addr = WLB_CSP_SERVER_ADDR;
#else
  g_iface.addr = WLB_CSP_CLIENT_ADDR;
#endif
  g_iface.netmask = 8;
  g_iface.is_default = 1;
  g_iface.driver_data = &g_iface;
  g_iface.interface_data = &g_kiss_data;

  csp_kiss_add_interface(&g_iface);
  csp_iflist_check_dfl();

  k_thread_create(&g_csp_router_thread, g_csp_router_stack,
                  K_THREAD_STACK_SIZEOF(g_csp_router_stack), csp_router_thread_fn, NULL, NULL, NULL,
                  K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
  k_thread_create(&g_csp_rx_thread, g_csp_rx_stack, K_THREAD_STACK_SIZEOF(g_csp_rx_stack),
                  csp_rx_thread_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(2), 0, K_NO_WAIT);
  g_csp_initialized = true;
}

static uint32_t iface_err_sum(void) {
  return g_iface.rx_error + g_iface.frame + g_iface.drop + g_iface.tx_error;
}

static int csp_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)baud;
  csp_init_once();
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  /* KISS invokes tx_func once per unescaped byte. Bind the fault editor at
   * the case boundary; clean streams go directly to the original writer. */
  g_kiss_data.tx_func = wlb_fault_active() ? kiss_fault_tx : kiss_uart_tx;
#endif

  g_uart = uart;
  g_rx_head = 0U;
  g_rx_tail = 0U;
  g_tx_head = 0U;
  g_tx_tail = 0U;
  atomic_set(&g_tx_irq_on, 0);
  g_io_errors = 0U;
  g_tx_busy = 0U;
  g_wire_rx_bytes = 0ULL;
  g_wire_tx_bytes = 0ULL;

  k_sem_reset(&g_rx_sem);
  k_sem_reset(&g_tx_space_sem);

  if (g_kiss_data.rx_packet != NULL) {
    csp_buffer_free(g_kiss_data.rx_packet);
    g_kiss_data.rx_packet = NULL;
  }
  g_kiss_data.rx_length = 0U;
  g_kiss_data.rx_mode = KISS_MODE_NOT_STARTED;
  g_kiss_data.rx_first = false;

  g_sock_open = false;
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  const int listen_port = kind == WLB_TELEMETRY ? -1 : CSP_ANY;
#elif defined(WLB_CSP_RDP)
  const int listen_port = kind == WLB_TELEMETRY ? WLB_CSP_PORT_SAMPLE : -1;
#else
  const int listen_port = kind == WLB_MIXED ? CSP_ANY :
      (kind == WLB_TELEMETRY ? WLB_CSP_PORT_SAMPLE : WLB_CSP_PORT_REPLY);
#endif
  if (listen_port >= 0) {
    memset(&g_sock, 0, sizeof(g_sock));
#ifdef WLB_CSP_RDP
    g_sock.opts = CSP_SO_RDPREQ;
#else
    g_sock.opts = CSP_SO_CONN_LESS;
#endif
    if (csp_bind(&g_sock, listen_port) != CSP_ERR_NONE || csp_listen(&g_sock, 0) != CSP_ERR_NONE) {
      return -1;
    }
    g_sock_open = true;
  }

  g_base_iface_errs = iface_err_sum();
  g_base_rejects = g_iface.frame + g_iface.rx_error;
  atomic_set(&g_active, 1);
  uart_irq_callback_user_data_set(uart, uart_isr, NULL);
  uart_irq_rx_enable(uart);
#ifdef WLB_CSP_RDP
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  g_mixed = kind == WLB_MIXED;
  if (kind == WLB_TELEMETRY) {
    g_sample_conn = csp_connect(CSP_PRIO_NORM, WLB_CSP_CLIENT_ADDR, WLB_CSP_PORT_SAMPLE,
                                2000, CSP_O_RDP);
    if (!g_sample_conn) {
      csp_close_fw();
      return -1;
    }
  }
#else
  g_kind = kind;
  g_outstanding = 0;
  if (kind != WLB_TELEMETRY) {
    const uint8_t port = kind == WLB_ECHO ? WLB_CSP_PORT_ECHO : WLB_CSP_PORT_ADD;
    g_rpc_conn = csp_connect(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, port, 2000, CSP_O_RDP);
    if (!g_rpc_conn) {
      csp_close_fw();
      return -1;
    }
  }
#endif
#endif
  return 0;
}

static void csp_close_fw(void) {
  if (g_uart == NULL) return;
#ifdef WLB_CSP_RDP
  if (g_sock_open) {
    csp_conn_t *pending;
    while ((pending = csp_accept(&g_sock, 0)) != NULL) csp_close(pending);
  }
  csp_close(g_sample_conn);
  g_sample_conn = NULL;
  csp_close(g_rpc_conn);
  g_rpc_conn = NULL;
#endif
  for (int i = 0; i < 200 && tx_ring_used() > 0U; ++i) k_msleep(1);
  atomic_set(&g_active, 0);
  uart_irq_tx_disable(g_uart);
  uart_irq_rx_disable(g_uart);
  uart_irq_callback_user_data_set(g_uart, NULL, NULL);
  atomic_set(&g_tx_irq_on, 0);
  k_sem_give(&g_rx_sem);
  k_sem_give(&g_tx_space_sem);
  for (int i = 0; i < 50 && atomic_get(&g_rx_in_kiss) != 0; ++i) {
    (void)k_sem_take(&g_rx_idle_sem, K_MSEC(1));
  }
  k_msleep(5);
  if (g_kiss_data.rx_packet != NULL) {
    csp_buffer_free(g_kiss_data.rx_packet);
    g_kiss_data.rx_packet = NULL;
  }
  if (g_sock_open) {
    csp_socket_close(&g_sock);
    g_sock_open = false;
  }
  g_uart = NULL;
#ifdef WLB_CSP_RDP
  /* Offline now: a missing peer RST must not leave RDP clones for the next case. */
  k_sched_lock();
  size_t count;
  const csp_conn_t *conns = csp_conn_get_array(&count);
  for (size_t i = 0; i < count; ++i) {
    csp_conn_close((csp_conn_t *)(uintptr_t)&conns[i], CSP_RDP_CLOSED_BY_ALL);
  }
  k_sched_unlock();
#endif
}

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
static int csp_submit(const wlb_fw_call_t *call) {
  (void)call;
  return WLB_SUBMIT_ERROR;
}

static int csp_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  if (length > WLB_FW_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  if (tx_ring_free() < length + 64U) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
#ifdef WLB_CSP_RDP
  if (g_mixed && !g_rpc_conn) return WLB_SUBMIT_ERROR;
  /* Leave buffers for RPC replies and RDP transmit clones. */
  if (csp_buffer_remaining() < 8) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
#endif
  csp_packet_t *pkt = csp_buffer_get(0);
  if (pkt == NULL) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  put_le32(pkt->data, seq);
  put_le64(pkt->data + 4, t_ns);
  if (length > 0U) memcpy(pkt->data + 12, data, length);
  pkt->length = (uint16_t)(12U + length);
#ifdef WLB_CSP_RDP
  csp_send(g_mixed ? g_rpc_conn : g_sample_conn, pkt);
#else
  csp_sendto(CSP_PRIO_NORM, WLB_CSP_CLIENT_ADDR, WLB_CSP_PORT_SAMPLE, WLB_CSP_PORT_SAMPLE,
             CSP_O_NONE, pkt);
#endif
  return WLB_SUBMIT_OK;
}

#ifdef WLB_CSP_RDP
static int serve_rdp(int timeout_ms) {
  if (!g_rpc_conn) {
    csp_conn_t *conn = csp_accept(&g_sock, timeout_ms);
    if (!conn) return 0;
    const int port = csp_conn_dport(conn);
    if (port == WLB_CSP_PORT_ADD || port == WLB_CSP_PORT_ECHO) g_rpc_conn = conn;
    else csp_close(conn);
    return 0;
  }
  /* Positive RDP reads wait for at least conn_timeout. In mixed mode the
   * same loop must also schedule Sample, even when no Add request arrives. */
  csp_packet_t *pkt = csp_read(g_rpc_conn, g_mixed ? 0 : timeout_ms);
  if (!pkt && g_mixed && timeout_ms > 0 && csp_conn_is_active(g_rpc_conn) && !wlb_stop_requested()) {
    k_usleep(200);
    pkt = csp_read(g_rpc_conn, 0);
  }
  for (; pkt; pkt = csp_read(g_rpc_conn, 0)) {
    if (rdp_reply(g_rpc_conn, pkt, WLB_FW_MAX_PAYLOAD)) wlb_note_event();
  }
  if (!csp_conn_is_active(g_rpc_conn)) {
    csp_close(g_rpc_conn);
    g_rpc_conn = NULL;
  }
  return 0;
}
#else
static void handle_server_pkt(csp_packet_t *req) {
  if (req->id.dport == WLB_CSP_PORT_ADD) {
    if (req->length != 12U) {
      csp_buffer_free(req);
      return;
    }
    const uint32_t seq = get_le32(req->data);
    const int32_t a = (int32_t)get_le32(req->data + 4);
    const int32_t b = (int32_t)get_le32(req->data + 8);
    csp_packet_t *rep = csp_buffer_get(0);
    if (rep == NULL) {
      csp_buffer_free(req);
      return;
    }
    put_le32(rep->data, seq);
    put_le32(rep->data + 4, (uint32_t)(a + b));
    rep->length = 8U;
    csp_sendto_reply(req, rep, CSP_O_NONE);
    csp_buffer_free(req);
    wlb_note_event();
    return;
  }
  if (req->id.dport == WLB_CSP_PORT_ECHO) {
    if (req->length < 4U || (size_t)(req->length - 4U) > WLB_FW_MAX_PAYLOAD) {
      csp_buffer_free(req);
      return;
    }
    csp_packet_t *rep = csp_buffer_get(0);
    if (rep == NULL) {
      csp_buffer_free(req);
      return;
    }
    memcpy(rep->data, req->data, req->length);
    rep->length = req->length;
    csp_sendto_reply(req, rep, CSP_O_NONE);
    csp_buffer_free(req);
    wlb_note_event();
    return;
  }
  csp_buffer_free(req);
}

#endif

static int csp_poll(int timeout_ms) {
  if (!g_sock_open) {
    if (timeout_ms > 0) {
      k_sem_reset(&g_tx_space_sem);
      if (tx_ring_used() > (CSP_TX_RING_SIZE / 2U)) {
        (void)k_sem_take(&g_tx_space_sem, K_MSEC(timeout_ms));
      } else {
        k_msleep(timeout_ms);
      }
    }
    return 0;
  }
#ifdef WLB_CSP_RDP
  return serve_rdp(timeout_ms);
#else
  csp_packet_t *pkt = csp_recvfrom(&g_sock, timeout_ms > 0 ? (uint32_t)timeout_ms : 0U);
  while (pkt != NULL) {
    handle_server_pkt(pkt);
    pkt = csp_recvfrom(&g_sock, 0U);
  }
  return 0;
#endif
}

#else /* CONFIG_WLB_FW_ROLE_CLIENT */
static int csp_submit(const wlb_fw_call_t *call) {
  if (call->length > WLB_FW_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  const size_t need = (call->kind == WLB_RPC) ? 64U : (call->length + 64U);
#ifdef WLB_CSP_RDP
  if (csp_buffer_remaining() < 8 || tx_ring_free() < need) {
#else
  if (tx_ring_free() < need) {
#endif
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  csp_packet_t *pkt = csp_buffer_get(0);
  if (pkt == NULL) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  put_le32(pkt->data, call->seq);
  if (call->kind == WLB_RPC) {
    put_le32(pkt->data + 4, (uint32_t)call->a);
    put_le32(pkt->data + 8, (uint32_t)call->b);
    pkt->length = 12U;
  } else {
    if (call->length > 0U) memcpy(pkt->data + 4, call->data, call->length);
    pkt->length = (uint16_t)(4U + call->length);
  }
#ifdef WLB_CSP_RDP
  csp_send(g_rpc_conn, pkt);
  ++g_outstanding;
#else
  const uint8_t port = call->kind == WLB_RPC ? WLB_CSP_PORT_ADD : WLB_CSP_PORT_ECHO;
  csp_sendto(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, port, WLB_CSP_PORT_REPLY, CSP_O_NONE, pkt);
#endif
  return WLB_SUBMIT_OK;
}

static int csp_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)seq;
  (void)t_ns;
  (void)data;
  (void)length;
  return WLB_SUBMIT_ERROR;
}

static void handle_client_pkt(csp_packet_t *pkt, bool sample, uint8_t rpc_port) {
  if (sample) {
    if (pkt->length >= 12U) {
      const uint32_t seq = get_le32(pkt->data);
      const uint64_t t_ns = get_le64(pkt->data + 4);
      wlb_on_sample(seq, t_ns, pkt->data + 12, (size_t)(pkt->length - 12U));
    }
    csp_buffer_free(pkt);
    return;
  }
  if (pkt->length >= 4U) {
    const uint32_t seq = get_le32(pkt->data);
    const int slot = wlb_slot_of(seq);
    if (slot >= 0) {
#ifdef WLB_CSP_RDP
      --g_outstanding;
#endif
      if (rpc_port == WLB_CSP_PORT_ADD && pkt->length == 8U)
        wlb_complete_add((uint32_t)slot, seq, (int32_t)get_le32(pkt->data + 4));
      else if (rpc_port == WLB_CSP_PORT_ECHO)
        wlb_complete_echo((uint32_t)slot, seq, pkt->data + 4, (size_t)(pkt->length - 4U));
      else
        wlb_complete_fail((uint32_t)slot, seq);
    }
  }
  csp_buffer_free(pkt);
}

#ifdef WLB_CSP_RDP
static bool read_rdp(csp_conn_t *conn, int wait_ms) {
  csp_packet_t *pkt = csp_read(conn, wait_ms);
  const bool received = pkt != NULL;
  for (; pkt; pkt = csp_read(conn, 0)) {
    /* Even an empty Sample has a 12-byte header; mixed Add replies are 8 bytes. */
    bool sample = g_kind == WLB_TELEMETRY || (g_kind == WLB_MIXED && pkt->length >= 12U);
    handle_client_pkt(pkt, sample, g_kind == WLB_ECHO ? WLB_CSP_PORT_ECHO : WLB_CSP_PORT_ADD);
  }
  return received;
}

static int csp_poll(int timeout_ms) {
  if (g_kind == WLB_TELEMETRY) {
    if (!g_sample_conn) g_sample_conn = csp_accept(&g_sock, timeout_ms);
    if (g_sample_conn) read_rdp(g_sample_conn, timeout_ms);
  } else if (g_kind == WLB_MIXED) {
    /* A positive RDP read would wait at least conn_timeout. */
    const int64_t deadline = k_uptime_ticks() + k_ms_to_ticks_ceil64(timeout_ms);
    while (!read_rdp(g_rpc_conn, 0) && timeout_ms > 0 && !wlb_stop_requested()) {
      const int64_t ticks_left = deadline - k_uptime_ticks();
      if (ticks_left <= 0) break;
      const int64_t left_us = k_ticks_to_us_floor64(ticks_left);
      k_usleep(left_us < 200 ? left_us : 200);
    }
  } else if (g_outstanding) {
    read_rdp(g_rpc_conn, timeout_ms);
  } else if (timeout_ms > 0) {
    k_msleep(1);
  }
  return 0;
}
#else
static int csp_poll(int timeout_ms) {
  if (!g_sock_open) return 0;
  csp_packet_t *pkt = csp_recvfrom(&g_sock, timeout_ms > 0 ? (uint32_t)timeout_ms : 0U);
  while (pkt != NULL) {
    handle_client_pkt(pkt, pkt->id.dport == WLB_CSP_PORT_SAMPLE, pkt->id.sport);
    pkt = csp_recvfrom(&g_sock, 0U);
  }
  return 0;
}
#endif /* WLB_CSP_RDP */
#endif /* CONFIG_WLB_FW_ROLE_SERVER */

static void csp_extra(wlb_fw_extra_stats_t *out) {
  const uint32_t cur_errs = g_csp_initialized ? iface_err_sum() : 0U;
  const uint32_t rejects = g_iface.frame + g_iface.rx_error - g_base_rejects;
  *out = (wlb_fw_extra_stats_t){
      .rx_pauses = 0U,
      .io_errors = g_io_errors + cur_errs - g_base_iface_errs - (wlb_fault_active() ? rejects : 0U),
      .frame_rejects = rejects,
      .tx_busy = g_tx_busy,
      .wire_rx_bytes = g_wire_rx_bytes,
      .wire_tx_bytes = g_wire_tx_bytes,
  };
}

const wlb_fw_impl_t wlb_fw_impl = {
#if defined(CONFIG_WLB_FW_IMPL_LIBCSP_RDP_CDC)
    .name = "libcsp_rdp_cdc",
    .transport = "usb_cdc",
#elif defined(CONFIG_WLB_FW_IMPL_LIBCSP_RDP)
    .name = "libcsp_rdp",
    .transport = "uart_irq",
#elif defined(CONFIG_WLB_FW_USB_CDC)
    .name = "libcsp_cdc",
    .transport = "usb_cdc",
#else
    .name = "libcsp",
    .transport = "uart_irq",
#endif
    .open = csp_open,
    .close = csp_close_fw,
    .submit = csp_submit,
    .publish = csp_publish,
    .poll = csp_poll,
    .get_extra_stats = csp_extra,
};
