/* SPDX-License-Identifier: Apache-2.0 */
#include "envelope.h"
#include "fault.h"
#include "usb_bulk_raw.h"

#include <string.h>
#include <zephyr/kernel.h>

#define RAW_MAX_BODY (ENV_SIZE + 8U + WLB_FW_MAX_PAYLOAD)

static uint32_t g_rejects;
static uint32_t g_tx_busy;

static int raw_bulk_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)uart;
  (void)baud;
  (void)kind;
  g_rejects = 0U;
  g_tx_busy = 0U;
  wlb_usb_bulk_raw_open();
  return 0;
}

static void raw_bulk_close(void) { wlb_usb_bulk_raw_close(); }

static int raw_bulk_submit(const wlb_fw_call_t *call) {
  if (wlb_usb_bulk_raw_tx_busy()) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  uint8_t *body = wlb_usb_bulk_raw_tx_buf();
  size_t len = 0U;
  if (call->kind == WLB_RPC) {
    env_put(body, ENV_REQ, METHOD_ADD, call->seq);
    put_le32(body + ENV_SIZE, (uint32_t)call->a);
    put_le32(body + ENV_SIZE + 4U, (uint32_t)call->b);
    len = ENV_SIZE + 8U;
  } else {
    env_put(body, ENV_REQ, METHOD_ECHO, call->seq);
    if (call->length > WLB_FW_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
    if (call->length > 0U) memcpy(body + ENV_SIZE, call->data, call->length);
    len = ENV_SIZE + call->length;
  }
  const int rc = wlb_usb_bulk_raw_tx_send(len);
  if (rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM) return WLB_SUBMIT_WOULD_BLOCK;
  return rc == 0 ? WLB_SUBMIT_OK : WLB_SUBMIT_ERROR;
}

static int raw_bulk_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  if (wlb_usb_bulk_raw_tx_busy()) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  if (length > WLB_FW_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  uint8_t *body = wlb_usb_bulk_raw_tx_buf();
  env_put(body, ENV_MSG, METHOD_SAMPLE, seq);
  put_le64(body + ENV_SIZE, t_ns);
  if (length > 0U) memcpy(body + ENV_SIZE + 8U, data, length);
  const int rc = wlb_usb_bulk_raw_tx_send(ENV_SIZE + 8U + length);
  if (rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM) return WLB_SUBMIT_WOULD_BLOCK;
  return rc == 0 ? WLB_SUBMIT_OK : WLB_SUBMIT_ERROR;
}

static int raw_bulk_poll(int timeout_ms) {
  bool progressed = false;
  wlb_usb_bulk_raw_service();
  for (;;) {
    size_t len = 0U;
    const uint8_t *pkt = wlb_usb_bulk_raw_rx_peek(&len);
    if (pkt == NULL) break;
    if (len < ENV_SIZE || len > RAW_MAX_BODY) {
      wlb_usb_bulk_raw_rx_consume();
      ++g_rejects;
      continue;
    }
    const uint8_t kind = pkt[0];
    const uint8_t method = pkt[1];
    if (kind == ENV_REQ && wlb_usb_bulk_raw_tx_busy()) {
      break;
    }
    const uint32_t seq = get_le32(pkt + 4);
    progressed = true;
    if (kind == ENV_REQ && method == METHOD_ADD && len == ENV_SIZE + 8U) {
      const int32_t a = (int32_t)get_le32(pkt + ENV_SIZE);
      const int32_t b = (int32_t)get_le32(pkt + ENV_SIZE + 4U);
      wlb_usb_bulk_raw_rx_consume();
      uint8_t *tx_body = wlb_usb_bulk_raw_tx_buf();
      env_put(tx_body, ENV_RESP, METHOD_ADD, seq);
      put_le32(tx_body + ENV_SIZE, (uint32_t)(a + b));
      (void)wlb_usb_bulk_raw_tx_send(ENV_SIZE + 4U);
      wlb_note_event();
    } else if (kind == ENV_REQ && method == METHOD_ECHO) {
      const size_t dlen = len - ENV_SIZE;
      uint8_t *tx_body = wlb_usb_bulk_raw_tx_buf();
      env_put(tx_body, ENV_RESP, METHOD_ECHO, seq);
      if (dlen > 0U) memcpy(tx_body + ENV_SIZE, pkt + ENV_SIZE, dlen);
      wlb_usb_bulk_raw_rx_consume();
      (void)wlb_usb_bulk_raw_tx_send(ENV_SIZE + dlen);
      wlb_note_event();
    } else if (kind == ENV_RESP && method == METHOD_ADD && len == ENV_SIZE + 4U) {
      const int32_t sum = (int32_t)get_le32(pkt + ENV_SIZE);
      wlb_usb_bulk_raw_rx_consume();
      const int slot = wlb_slot_of(seq);
      if (slot >= 0) wlb_complete_add((uint32_t)slot, seq, sum);
    } else if (kind == ENV_RESP && method == METHOD_ECHO) {
      static uint8_t echo_tmp[WLB_FW_MAX_PAYLOAD];
      const size_t dlen = len - ENV_SIZE;
      if (dlen <= WLB_FW_MAX_PAYLOAD) {
        if (dlen > 0U) memcpy(echo_tmp, pkt + ENV_SIZE, dlen);
        wlb_usb_bulk_raw_rx_consume();
        const int slot = wlb_slot_of(seq);
        if (slot >= 0) wlb_complete_echo((uint32_t)slot, seq, echo_tmp, dlen);
      } else {
        wlb_usb_bulk_raw_rx_consume();
        ++g_rejects;
      }
    } else if (kind == ENV_MSG && method == METHOD_SAMPLE && len >= ENV_SIZE + 8U) {
      static uint8_t sample_tmp[WLB_FW_MAX_PAYLOAD];
      const uint64_t t_ns = get_le64(pkt + ENV_SIZE);
      const size_t dlen = len - ENV_SIZE - 8U;
      if (dlen <= WLB_FW_MAX_PAYLOAD) {
        if (dlen > 0U) memcpy(sample_tmp, pkt + ENV_SIZE + 8U, dlen);
        wlb_usb_bulk_raw_rx_consume();
        wlb_on_sample(seq, t_ns, sample_tmp, dlen);
      } else {
        wlb_usb_bulk_raw_rx_consume();
        ++g_rejects;
      }
    } else {
      wlb_usb_bulk_raw_rx_consume();
      ++g_rejects;
    }
  }
  if (!progressed && timeout_ms > 0) {
    if (wlb_usb_bulk_raw_wait(timeout_ms) == 0) return raw_bulk_poll(0);
  }
  return 0;
}

static void raw_bulk_extra(wlb_fw_extra_stats_t *out) {
  wlb_usb_bulk_raw_stats_t st;
  wlb_usb_bulk_raw_stats(&st);
  *out = (wlb_fw_extra_stats_t){
      .rx_pauses = st.rx_pauses,
      .io_errors = st.io_errors + g_rejects,
      .frame_rejects = g_rejects,
      .tx_busy = st.tx_busy + g_tx_busy,
      .wire_rx_bytes = st.wire_rx_bytes,
      .wire_tx_bytes = st.wire_tx_bytes,
  };
}

const wlb_fw_impl_t wlb_fw_impl = {
    .name = "raw_usb_bulk",
    .transport = "usb_bulk",
    .open = raw_bulk_open,
    .close = raw_bulk_close,
    .submit = raw_bulk_submit,
    .publish = raw_bulk_publish,
    .poll = raw_bulk_poll,
    .get_extra_stats = raw_bulk_extra,
};
