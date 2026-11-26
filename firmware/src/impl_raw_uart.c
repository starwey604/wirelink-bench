/* SPDX-License-Identifier: Apache-2.0 */
#include "envelope.h"
#include "fault.h"

#include <string.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#define RAW_HDR_SIZE 4U
#define RAW_MAX_BODY (ENV_SIZE + 8U + WLB_FW_MAX_PAYLOAD)
#define RAW_RX_RING_SIZE CONFIG_WLB_FW_RX_FIFO_SIZE

static const struct device *g_uart;
static struct k_sem g_wake;

static uint8_t g_rx_ring[RAW_RX_RING_SIZE];
static volatile size_t g_rx_head;
static volatile size_t g_rx_tail;

static uint8_t g_tx_buf[RAW_HDR_SIZE + RAW_MAX_BODY];
static size_t g_tx_len;
static size_t g_tx_off;
static atomic_t g_tx_active = ATOMIC_INIT(0);

static uint32_t g_io_errors, g_rejects;
static uint32_t g_tx_busy;
static uint64_t g_wire_rx_bytes;
static uint64_t g_wire_tx_bytes;

static size_t ring_used(void) {
  const size_t h = g_rx_head;
  const size_t t = g_rx_tail;
  return h >= t ? (h - t) : (RAW_RX_RING_SIZE - t + h);
}

static size_t ring_free(void) { return (RAW_RX_RING_SIZE - 1U) - ring_used(); }

static uint8_t ring_peek(size_t offset) {
  return g_rx_ring[(g_rx_tail + offset) % RAW_RX_RING_SIZE];
}

static void ring_copy_out(uint8_t *dst, size_t offset, size_t n) {
  const size_t start = (g_rx_tail + offset) % RAW_RX_RING_SIZE;
  const size_t first = (RAW_RX_RING_SIZE - start) < n ? (RAW_RX_RING_SIZE - start) : n;
  memcpy(dst, g_rx_ring + start, first);
  if (n > first) memcpy(dst + first, g_rx_ring, n - first);
}

static void ring_drop(size_t n) {
  g_rx_tail = (g_rx_tail + n) % RAW_RX_RING_SIZE;
}

static void uart_isr(const struct device *dev, void *user_data) {
  (void)user_data;
  bool wake = false;
  for (;;) {
    uart_irq_update(dev);
    if (!uart_irq_is_pending(dev)) break;
    if (uart_irq_rx_ready(dev)) {
      uint8_t tmp[64];
      int n;
      while ((n = uart_fifo_read(dev, tmp, (int)sizeof(tmp))) > 0) {
        g_wire_rx_bytes += (uint64_t)n;
        const size_t avail = ring_free();
        if ((size_t)n > avail) {
          ++g_io_errors;
          n = (int)avail;
        }
        const size_t h = g_rx_head;
        const size_t first = (RAW_RX_RING_SIZE - h) < (size_t)n ? (RAW_RX_RING_SIZE - h) : (size_t)n;
        memcpy(g_rx_ring + h, tmp, first);
        if ((size_t)n > first) memcpy(g_rx_ring, tmp + first, (size_t)n - first);
        g_rx_head = (h + (size_t)n) % RAW_RX_RING_SIZE;
        wake = true;
      }
    }
    if (uart_irq_tx_ready(dev)) {
      if (atomic_get(&g_tx_active) != 0 && g_tx_off < g_tx_len) {
        const size_t rem = g_tx_len - g_tx_off;
        const int sent = uart_fifo_fill(dev, g_tx_buf + g_tx_off, (int)rem);
        if (sent > 0) {
          g_tx_off += (size_t)sent;
          g_wire_tx_bytes += (uint64_t)sent;
        }
        if (g_tx_off >= g_tx_len) {
          uart_irq_tx_disable(dev);
          atomic_set(&g_tx_active, 0);
          wake = true;
        }
      } else {
        uart_irq_tx_disable(dev);
        atomic_set(&g_tx_active, 0);
      }
    }
  }
  if (wake) k_sem_give(&g_wake);
}

static bool tx_start_frame(size_t body_len) {
  if (atomic_get(&g_tx_active) != 0) {
    ++g_tx_busy;
    return false;
  }
  g_tx_buf[0] = 0xAAU;
  g_tx_buf[1] = 0x55U;
  g_tx_buf[2] = (uint8_t)(body_len & 0xFFU);
  g_tx_buf[3] = (uint8_t)((body_len >> 8) & 0xFFU);
  g_tx_len = RAW_HDR_SIZE + body_len;
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  if (wlb_fault_active()) {
    const uint8_t *p = g_tx_buf;
    if (!wlb_fault_chunk(&p, &g_tx_len) || g_tx_len > sizeof(g_tx_buf)) return false;
    if (p != g_tx_buf) memcpy(g_tx_buf, p, g_tx_len);
  }
#endif
  g_tx_off = 0U;
  atomic_set(&g_tx_active, 1);
  uart_irq_tx_enable(g_uart);
  return true;
}

static int raw_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)baud;
  (void)kind;
  g_uart = uart;
  g_rx_head = 0U;
  g_rx_tail = 0U;
  g_tx_len = 0U;
  g_tx_off = 0U;
  atomic_set(&g_tx_active, 0);
  g_io_errors = g_rejects = 0U;
  g_tx_busy = 0U;
  g_wire_rx_bytes = 0ULL;
  g_wire_tx_bytes = 0ULL;
  k_sem_init(&g_wake, 0, 1);
  uart_irq_callback_user_data_set(uart, uart_isr, NULL);
  uart_irq_rx_enable(uart);
  return 0;
}

static void raw_close(void) {
  if (g_uart == NULL) return;
  for (int i = 0; i < 200 && atomic_get(&g_tx_active) != 0; ++i) k_msleep(1);
  uart_irq_tx_disable(g_uart);
  uart_irq_rx_disable(g_uart);
  uart_irq_callback_user_data_set(g_uart, NULL, NULL);
  g_uart = NULL;
}

static int raw_submit(const wlb_fw_call_t *call) {
  if (atomic_get(&g_tx_active) != 0) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  uint8_t *body = g_tx_buf + RAW_HDR_SIZE;
  size_t body_len = 0U;
  if (call->kind == WLB_RPC) {
    env_put(body, ENV_REQ, METHOD_ADD, call->seq);
    put_le32(body + ENV_SIZE, (uint32_t)call->a);
    put_le32(body + ENV_SIZE + 4U, (uint32_t)call->b);
    body_len = ENV_SIZE + 8U;
  } else {
    env_put(body, ENV_REQ, METHOD_ECHO, call->seq);
    memcpy(body + ENV_SIZE, call->data, call->length);
    body_len = ENV_SIZE + call->length;
  }
  return tx_start_frame(body_len) ? WLB_SUBMIT_OK : WLB_SUBMIT_WOULD_BLOCK;
}

static int raw_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  if (atomic_get(&g_tx_active) != 0) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  uint8_t *body = g_tx_buf + RAW_HDR_SIZE;
  env_put(body, ENV_MSG, METHOD_SAMPLE, seq);
  put_le64(body + ENV_SIZE, t_ns);
  memcpy(body + ENV_SIZE + 8U, data, length);
  return tx_start_frame(ENV_SIZE + 8U + length) ? WLB_SUBMIT_OK : WLB_SUBMIT_WOULD_BLOCK;
}

static int raw_poll(int timeout_ms) {
  static uint8_t rx_pkt[RAW_MAX_BODY];
  bool progressed = false;
  for (;;) {
    while (ring_used() >= RAW_HDR_SIZE && (ring_peek(0) != 0xAAU || ring_peek(1) != 0x55U)) {
      ring_drop(1);
      ++g_rejects;
    }
    const size_t used = ring_used();
    if (used < RAW_HDR_SIZE) break;
    const size_t body_len = (size_t)ring_peek(2) | ((size_t)ring_peek(3) << 8);
    if (body_len < ENV_SIZE || body_len > RAW_MAX_BODY) {
      ring_drop(1);
      ++g_rejects;
      continue;
    }
    if (used < RAW_HDR_SIZE + body_len) break;
    /* Defer consuming a server request while TX is busy so replies never drop. */
    if (ring_peek(RAW_HDR_SIZE) == ENV_REQ && atomic_get(&g_tx_active) != 0) break;
    ring_copy_out(rx_pkt, RAW_HDR_SIZE, body_len);
    ring_drop(RAW_HDR_SIZE + body_len);
    const uint8_t kind = rx_pkt[0];
    const uint8_t method = rx_pkt[1];
    const uint32_t seq = get_le32(rx_pkt + 4);
    progressed = true;
    if (kind == ENV_REQ && method == METHOD_ADD && body_len == ENV_SIZE + 8U) {
      const int32_t a = (int32_t)get_le32(rx_pkt + ENV_SIZE);
      const int32_t b = (int32_t)get_le32(rx_pkt + ENV_SIZE + 4U);
      uint8_t *tx_body = g_tx_buf + RAW_HDR_SIZE;
      env_put(tx_body, ENV_RESP, METHOD_ADD, seq);
      put_le32(tx_body + ENV_SIZE, (uint32_t)(a + b));
      (void)tx_start_frame(ENV_SIZE + 4U);
      wlb_note_event();
    } else if (kind == ENV_REQ && method == METHOD_ECHO) {
      const size_t dlen = body_len - ENV_SIZE;
      uint8_t *tx_body = g_tx_buf + RAW_HDR_SIZE;
      env_put(tx_body, ENV_RESP, METHOD_ECHO, seq);
      memcpy(tx_body + ENV_SIZE, rx_pkt + ENV_SIZE, dlen);
      (void)tx_start_frame(ENV_SIZE + dlen);
      wlb_note_event();
    } else if (kind == ENV_RESP && method == METHOD_ADD && body_len == ENV_SIZE + 4U) {
      const int slot = wlb_slot_of(seq);
      if (slot >= 0) wlb_complete_add((uint32_t)slot, seq, (int32_t)get_le32(rx_pkt + ENV_SIZE));
    } else if (kind == ENV_RESP && method == METHOD_ECHO) {
      const int slot = wlb_slot_of(seq);
      if (slot >= 0) wlb_complete_echo((uint32_t)slot, seq, rx_pkt + ENV_SIZE, body_len - ENV_SIZE);
    } else if (kind == ENV_MSG && method == METHOD_SAMPLE && body_len >= ENV_SIZE + 8U) {
      const uint64_t t_ns = get_le64(rx_pkt + ENV_SIZE);
      wlb_on_sample(seq, t_ns, rx_pkt + ENV_SIZE + 8U, body_len - ENV_SIZE - 8U);
    }
  }
  if (!progressed && timeout_ms > 0) {
    if (k_sem_take(&g_wake, K_MSEC(timeout_ms)) == 0) return raw_poll(0);
  }
  return 0;
}

static void raw_extra(wlb_fw_extra_stats_t *out) {
  *out = (wlb_fw_extra_stats_t){
      .rx_pauses = 0U,
      .io_errors = g_io_errors + (wlb_fault_active() ? 0U : g_rejects),
      .frame_rejects = g_rejects,
      .tx_busy = g_tx_busy,
      .wire_rx_bytes = g_wire_rx_bytes,
      .wire_tx_bytes = g_wire_tx_bytes,
  };
}

const wlb_fw_impl_t wlb_fw_impl = {
#if defined(CONFIG_WLB_FW_USB_CDC)
    .name = "raw_cdc",
    .transport = "usb_cdc",
#else
    .name = "raw_uart",
    .transport = "uart_irq",
#endif
    .open = raw_open,
    .close = raw_close,
    .submit = raw_submit,
    .publish = raw_publish,
    .poll = raw_poll,
    .get_extra_stats = raw_extra,
};
