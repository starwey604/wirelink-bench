/* SPDX-License-Identifier: Apache-2.0 */
#include "bench.pb.h"
#include "envelope.h"
#include "fault.h"
#include "usb_bulk_raw.h"

#include <pb_decode.h>
#include <pb_encode.h>
#include <string.h>
#include <zephyr/kernel.h>

static uint32_t g_rejects;
static uint32_t g_tx_busy;

static int np_bulk_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)uart;
  (void)baud;
  (void)kind;
  g_rejects = 0U;
  g_tx_busy = 0U;
  wlb_usb_bulk_raw_open();
  return 0;
}

static void np_bulk_close(void) { wlb_usb_bulk_raw_close(); }

static int np_bulk_submit(const wlb_fw_call_t *call) {
  if (wlb_usb_bulk_raw_tx_busy()) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  uint8_t *tx = wlb_usb_bulk_raw_tx_buf();
  pb_ostream_t out = pb_ostream_from_buffer(tx + ENV_SIZE, WLB_USB_BULK_MAX_FRAME - 1U - ENV_SIZE);
  if (call->kind == WLB_RPC) {
    const AddRequest req = {.a = call->a, .b = call->b};
    env_put(tx, ENV_REQ, METHOD_ADD, call->seq);
    if (!pb_encode(&out, AddRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  } else {
    static EchoRequest req;
    if (call->length > sizeof(req.data.bytes)) return WLB_SUBMIT_ERROR;
    if (call->length > 0U) memcpy(req.data.bytes, call->data, call->length);
    req.data.size = (pb_size_t)call->length;
    env_put(tx, ENV_REQ, METHOD_ECHO, call->seq);
    if (!pb_encode(&out, EchoRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  }
  const int rc = wlb_usb_bulk_raw_tx_send(ENV_SIZE + out.bytes_written);
  if (rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM) return WLB_SUBMIT_WOULD_BLOCK;
  return rc == 0 ? WLB_SUBMIT_OK : WLB_SUBMIT_ERROR;
}

static int np_bulk_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  if (wlb_usb_bulk_raw_tx_busy()) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  static Sample sample;
  if (length > sizeof(sample.data.bytes)) return WLB_SUBMIT_ERROR;
  sample.seq = seq;
  sample.t_ns = t_ns;
  if (length > 0U) memcpy(sample.data.bytes, data, length);
  sample.data.size = (pb_size_t)length;
  uint8_t *tx = wlb_usb_bulk_raw_tx_buf();
  env_put(tx, ENV_MSG, METHOD_SAMPLE, seq);
  pb_ostream_t out = pb_ostream_from_buffer(tx + ENV_SIZE, WLB_USB_BULK_MAX_FRAME - 1U - ENV_SIZE);
  if (!pb_encode(&out, Sample_fields, &sample)) return WLB_SUBMIT_ERROR;
  const int rc = wlb_usb_bulk_raw_tx_send(ENV_SIZE + out.bytes_written);
  if (rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM) return WLB_SUBMIT_WOULD_BLOCK;
  return rc == 0 ? WLB_SUBMIT_OK : WLB_SUBMIT_ERROR;
}

static int np_bulk_poll(int timeout_ms) {
  bool progressed = false;
  wlb_usb_bulk_raw_service();
  for (;;) {
    size_t len = 0U;
    const uint8_t *pkt = wlb_usb_bulk_raw_rx_peek(&len);
    if (pkt == NULL) break;
    if (len < ENV_SIZE) {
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
    pb_istream_t in = pb_istream_from_buffer(pkt + ENV_SIZE, len - ENV_SIZE);
    progressed = true;

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
    if (kind == ENV_REQ && method == METHOD_ADD) {
      AddRequest req = AddRequest_init_zero;
      const bool ok = pb_decode(&in, AddRequest_fields, &req);
      wlb_usb_bulk_raw_rx_consume();
      if (!ok) {
        ++g_rejects;
        continue;
      }
      const AddResponse resp = {.sum = req.a + req.b};
      uint8_t *tx = wlb_usb_bulk_raw_tx_buf();
      env_put(tx, ENV_RESP, METHOD_ADD, seq);
      pb_ostream_t out =
          pb_ostream_from_buffer(tx + ENV_SIZE, WLB_USB_BULK_MAX_FRAME - 1U - ENV_SIZE);
      if (!pb_encode(&out, AddResponse_fields, &resp)) {
        ++g_rejects;
        continue;
      }
      (void)wlb_usb_bulk_raw_tx_send(ENV_SIZE + out.bytes_written);
      wlb_note_event();
    } else if (kind == ENV_REQ && method == METHOD_ECHO) {
      static EchoRequest req;
      static EchoResponse resp;
      const bool ok = pb_decode(&in, EchoRequest_fields, &req);
      wlb_usb_bulk_raw_rx_consume();
      if (!ok) {
        ++g_rejects;
        continue;
      }
      if (req.data.size > 0U) memcpy(resp.data.bytes, req.data.bytes, req.data.size);
      resp.data.size = req.data.size;
      uint8_t *tx = wlb_usb_bulk_raw_tx_buf();
      env_put(tx, ENV_RESP, METHOD_ECHO, seq);
      pb_ostream_t out =
          pb_ostream_from_buffer(tx + ENV_SIZE, WLB_USB_BULK_MAX_FRAME - 1U - ENV_SIZE);
      if (!pb_encode(&out, EchoResponse_fields, &resp)) {
        ++g_rejects;
        continue;
      }
      (void)wlb_usb_bulk_raw_tx_send(ENV_SIZE + out.bytes_written);
      wlb_note_event();
    } else {
      wlb_usb_bulk_raw_rx_consume();
      ++g_rejects;
    }
#else
    if (kind == ENV_MSG && method == METHOD_SAMPLE) {
      static Sample sample;
      const bool ok = pb_decode(&in, Sample_fields, &sample);
      wlb_usb_bulk_raw_rx_consume();
      if (ok) {
        wlb_on_sample(sample.seq, sample.t_ns, sample.data.bytes, sample.data.size);
      } else {
        ++g_rejects;
      }
    } else if (kind == ENV_RESP) {
      if (method == METHOD_ADD) {
        AddResponse resp = AddResponse_init_zero;
        const bool ok = pb_decode(&in, AddResponse_fields, &resp);
        wlb_usb_bulk_raw_rx_consume();
        const int slot = wlb_slot_of(seq);
        if (slot >= 0) {
          if (ok) wlb_complete_add((uint32_t)slot, seq, resp.sum);
          else wlb_complete_fail((uint32_t)slot, seq);
        }
      } else if (method == METHOD_ECHO) {
        static EchoResponse resp;
        const bool ok = pb_decode(&in, EchoResponse_fields, &resp);
        wlb_usb_bulk_raw_rx_consume();
        const int slot = wlb_slot_of(seq);
        if (slot >= 0) {
          if (ok) wlb_complete_echo((uint32_t)slot, seq, resp.data.bytes, resp.data.size);
          else wlb_complete_fail((uint32_t)slot, seq);
        }
      } else {
        wlb_usb_bulk_raw_rx_consume();
      }
    } else {
      wlb_usb_bulk_raw_rx_consume();
    }
#endif
  }
  if (!progressed && timeout_ms > 0) {
    if (wlb_usb_bulk_raw_wait(timeout_ms) == 0) return np_bulk_poll(0);
  }
  return 0;
}

static void np_bulk_extra(wlb_fw_extra_stats_t *out) {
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
    .name = "nanopb_usb_bulk",
    .transport = "usb_bulk",
    .open = np_bulk_open,
    .close = np_bulk_close,
    .submit = np_bulk_submit,
    .publish = np_bulk_publish,
    .poll = np_bulk_poll,
    .get_extra_stats = np_bulk_extra,
};
