/* SPDX-License-Identifier: Apache-2.0 */
#include "bench.pb.h"
#include "envelope.h"
#include "fault.h"

#include <pb_decode.h>
#include <pb_encode.h>
#include <string.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#define NP_MAX_BODY (WLB_FW_MAX_PAYLOAD + 32U)
#define NP_MAX_RAW (ENV_SIZE + NP_MAX_BODY + 2U)
#define NP_MAX_COBS (NP_MAX_RAW + (NP_MAX_RAW / 254U) + 2U)
#define NP_RX_RING_SIZE CONFIG_WLB_FW_RX_FIFO_SIZE

static const struct device *g_uart;
static struct k_sem g_wake;

static uint8_t g_rx_ring[NP_RX_RING_SIZE];
static volatile size_t g_rx_head;
static volatile size_t g_rx_tail;

static uint8_t g_raw_tx[NP_MAX_RAW];
static uint8_t g_tx_buf[NP_MAX_COBS + 1U];
static size_t g_tx_len;
static size_t g_tx_off;
static atomic_t g_tx_active = ATOMIC_INIT(0);

static uint8_t g_rx_cobs[NP_MAX_COBS];
static uint8_t g_rx_raw[NP_MAX_RAW];

static uint32_t g_io_errors, g_rejects;
static uint32_t g_tx_busy;
static uint64_t g_wire_rx_bytes;
static uint64_t g_wire_tx_bytes;

static uint16_t crc16_ccitt(const uint8_t *data, size_t len) {
  uint16_t crc = 0xFFFFU;
  for (size_t i = 0U; i < len; ++i) {
    crc ^= (uint16_t)data[i] << 8;
    for (int b = 0; b < 8; ++b) {
      crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
    }
  }
  return crc;
}

static size_t cobs_encode(const uint8_t *src, size_t len, uint8_t *dst) {
  size_t read_idx = 0U;
  size_t write_idx = 1U;
  size_t code_idx = 0U;
  uint8_t code = 1U;
  while (read_idx < len) {
    if (src[read_idx] == 0U) {
      dst[code_idx] = code;
      code = 1U;
      code_idx = write_idx++;
      ++read_idx;
    } else {
      dst[write_idx++] = src[read_idx++];
      if (++code == 0xFFU) {
        dst[code_idx] = code;
        code = 1U;
        code_idx = write_idx++;
      }
    }
  }
  dst[code_idx] = code;
  return write_idx;
}

static size_t cobs_decode(const uint8_t *src, size_t len, uint8_t *dst, size_t dst_cap) {
  if (len == 0U) return 0U;
  size_t read_idx = 0U;
  size_t write_idx = 0U;
  while (read_idx < len) {
    const uint8_t code = src[read_idx++];
    if (code == 0U) return 0U;
    if (read_idx + (size_t)(code - 1U) > len) return 0U;
    for (uint8_t i = 1U; i < code; ++i) {
      if (write_idx >= dst_cap) return 0U;
      dst[write_idx++] = src[read_idx++];
    }
    if (code < 0xFFU && read_idx < len) {
      if (write_idx >= dst_cap) return 0U;
      dst[write_idx++] = 0U;
    }
  }
  return write_idx;
}

static size_t ring_used(void) {
  const size_t h = g_rx_head;
  const size_t t = g_rx_tail;
  return h >= t ? (h - t) : (NP_RX_RING_SIZE - t + h);
}

static size_t ring_free(void) { return (NP_RX_RING_SIZE - 1U) - ring_used(); }

static uint8_t ring_peek(size_t offset) {
  return g_rx_ring[(g_rx_tail + offset) % NP_RX_RING_SIZE];
}

static void ring_copy_out(uint8_t *dst, size_t offset, size_t n) {
  const size_t start = (g_rx_tail + offset) % NP_RX_RING_SIZE;
  const size_t first = (NP_RX_RING_SIZE - start) < n ? (NP_RX_RING_SIZE - start) : n;
  memcpy(dst, g_rx_ring + start, first);
  if (n > first) memcpy(dst + first, g_rx_ring, n - first);
}

static void ring_drop(size_t n) { g_rx_tail = (g_rx_tail + n) % NP_RX_RING_SIZE; }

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
        const size_t first =
            (NP_RX_RING_SIZE - h) < (size_t)n ? (NP_RX_RING_SIZE - h) : (size_t)n;
        memcpy(g_rx_ring + h, tmp, first);
        if ((size_t)n > first) memcpy(g_rx_ring, tmp + first, (size_t)n - first);
        g_rx_head = (h + (size_t)n) % NP_RX_RING_SIZE;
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

static bool tx_send_raw(size_t body_len) {
  const uint16_t crc = crc16_ccitt(g_raw_tx, body_len);
  g_raw_tx[body_len] = (uint8_t)(crc & 0xFFU);
  g_raw_tx[body_len + 1U] = (uint8_t)(crc >> 8);
  const size_t enc_len = cobs_encode(g_raw_tx, body_len + 2U, g_tx_buf);
  g_tx_buf[enc_len] = 0x00U;
  g_tx_len = enc_len + 1U;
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

static int np_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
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

static void np_close(void) {
  if (g_uart == NULL) return;
  for (int i = 0; i < 200 && atomic_get(&g_tx_active) != 0; ++i) k_msleep(1);
  uart_irq_tx_disable(g_uart);
  uart_irq_rx_disable(g_uart);
  uart_irq_callback_user_data_set(g_uart, NULL, NULL);
  g_uart = NULL;
}

static int np_submit(const wlb_fw_call_t *call) {
  if (atomic_get(&g_tx_active) != 0) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  pb_ostream_t out = pb_ostream_from_buffer(g_raw_tx + ENV_SIZE, sizeof(g_raw_tx) - ENV_SIZE - 2U);
  if (call->kind == WLB_RPC) {
    const AddRequest req = {.a = call->a, .b = call->b};
    env_put(g_raw_tx, ENV_REQ, METHOD_ADD, call->seq);
    if (!pb_encode(&out, AddRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  } else {
    static EchoRequest req;
    if (call->length > sizeof(req.data.bytes)) return WLB_SUBMIT_ERROR;
    if (call->length > 0U) memcpy(req.data.bytes, call->data, call->length);
    req.data.size = (pb_size_t)call->length;
    env_put(g_raw_tx, ENV_REQ, METHOD_ECHO, call->seq);
    if (!pb_encode(&out, EchoRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  }
  return tx_send_raw(ENV_SIZE + out.bytes_written) ? WLB_SUBMIT_OK : WLB_SUBMIT_ERROR;
}

static int np_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  if (atomic_get(&g_tx_active) != 0) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  static Sample sample;
  if (length > sizeof(sample.data.bytes)) return WLB_SUBMIT_ERROR;
  sample.seq = seq;
  sample.t_ns = t_ns;
  if (length > 0U) memcpy(sample.data.bytes, data, length);
  sample.data.size = (pb_size_t)length;
  env_put(g_raw_tx, ENV_MSG, METHOD_SAMPLE, seq);
  pb_ostream_t out = pb_ostream_from_buffer(g_raw_tx + ENV_SIZE, sizeof(g_raw_tx) - ENV_SIZE - 2U);
  if (!pb_encode(&out, Sample_fields, &sample)) return WLB_SUBMIT_ERROR;
  return tx_send_raw(ENV_SIZE + out.bytes_written) ? WLB_SUBMIT_OK : WLB_SUBMIT_ERROR;
}

static void handle_frame(const uint8_t *buf, size_t len) {
  const uint8_t kind = buf[0];
  const uint8_t method = buf[1];
  const uint32_t seq = get_le32(buf + 4);
  pb_istream_t in = pb_istream_from_buffer(buf + ENV_SIZE, len - ENV_SIZE);

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  if (kind != ENV_REQ) return;
  if (method == METHOD_ADD) {
    AddRequest req = AddRequest_init_zero;
    if (!pb_decode(&in, AddRequest_fields, &req)) {
      ++g_io_errors;
      return;
    }
    const AddResponse resp = {.sum = req.a + req.b};
    env_put(g_raw_tx, ENV_RESP, METHOD_ADD, seq);
    pb_ostream_t out =
        pb_ostream_from_buffer(g_raw_tx + ENV_SIZE, sizeof(g_raw_tx) - ENV_SIZE - 2U);
    if (!pb_encode(&out, AddResponse_fields, &resp)) {
      ++g_io_errors;
      return;
    }
    tx_send_raw(ENV_SIZE + out.bytes_written);
    wlb_note_event();
  } else if (method == METHOD_ECHO) {
    static EchoRequest req;
    static EchoResponse resp;
    if (!pb_decode(&in, EchoRequest_fields, &req)) {
      ++g_io_errors;
      return;
    }
    if (req.data.size > 0U) memcpy(resp.data.bytes, req.data.bytes, req.data.size);
    resp.data.size = req.data.size;
    env_put(g_raw_tx, ENV_RESP, METHOD_ECHO, seq);
    pb_ostream_t out =
        pb_ostream_from_buffer(g_raw_tx + ENV_SIZE, sizeof(g_raw_tx) - ENV_SIZE - 2U);
    if (!pb_encode(&out, EchoResponse_fields, &resp)) {
      ++g_io_errors;
      return;
    }
    tx_send_raw(ENV_SIZE + out.bytes_written);
    wlb_note_event();
  }
#else
  if (kind == ENV_MSG && method == METHOD_SAMPLE) {
    static Sample sample;
    if (pb_decode(&in, Sample_fields, &sample)) {
      wlb_on_sample(sample.seq, sample.t_ns, sample.data.bytes, sample.data.size);
    } else {
      ++g_io_errors;
    }
    return;
  }
  if (kind != ENV_RESP) return;
  const int slot = wlb_slot_of(seq);
  if (slot < 0) return;
  if (method == METHOD_ADD) {
    AddResponse resp = AddResponse_init_zero;
    if (pb_decode(&in, AddResponse_fields, &resp)) {
      wlb_complete_add((uint32_t)slot, seq, resp.sum);
      return;
    }
  } else if (method == METHOD_ECHO) {
    static EchoResponse resp;
    if (pb_decode(&in, EchoResponse_fields, &resp)) {
      wlb_complete_echo((uint32_t)slot, seq, resp.data.bytes, resp.data.size);
      return;
    }
  }
  wlb_complete_fail((uint32_t)slot, seq);
#endif
}

static int np_poll(int timeout_ms) {
  bool progressed = false;
  for (;;) {
    const size_t used = ring_used();
    if (used == 0U) break;
    size_t delim = used;
    for (size_t i = 0U; i < used; ++i) {
      if (ring_peek(i) == 0x00U) {
        delim = i;
        break;
      }
    }
    if (delim == used) {
      if (used >= NP_MAX_COBS) {
        ring_drop(used);
        ++g_rejects;
      }
      break;
    }
    if (delim == 0U) {
      ring_drop(1U);
      continue;
    }
    if (delim > NP_MAX_COBS) {
      ring_drop(delim + 1U);
      ++g_rejects;
      continue;
    }
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
    if (atomic_get(&g_tx_active) != 0) break;
#endif
    ring_copy_out(g_rx_cobs, 0U, delim);
    ring_drop(delim + 1U);
    const size_t raw_len = cobs_decode(g_rx_cobs, delim, g_rx_raw, sizeof(g_rx_raw));
    if (raw_len < ENV_SIZE + 2U) {
      ++g_rejects;
      continue;
    }
    const size_t body_len = raw_len - 2U;
    const uint16_t rx_crc =
        (uint16_t)g_rx_raw[body_len] | ((uint16_t)g_rx_raw[body_len + 1U] << 8);
    if (rx_crc != crc16_ccitt(g_rx_raw, body_len)) {
      ++g_rejects;
      continue;
    }
    progressed = true;
    handle_frame(g_rx_raw, body_len);
  }
  if (!progressed && timeout_ms > 0) {
    if (k_sem_take(&g_wake, K_MSEC(timeout_ms)) == 0) return np_poll(0);
  }
  return 0;
}

static void np_extra(wlb_fw_extra_stats_t *out) {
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
    .name = "nanopb_cdc",
    .transport = "usb_cdc",
#else
    .name = "nanopb_cobs",
    .transport = "uart_irq",
#endif
    .open = np_open,
    .close = np_close,
    .submit = np_submit,
    .publish = np_publish,
    .poll = np_poll,
    .get_extra_stats = np_extra,
};
