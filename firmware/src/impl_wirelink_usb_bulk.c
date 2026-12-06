/* SPDX-License-Identifier: Apache-2.0 */
#ifdef CONFIG_WLB_FW_IMPL_WIRELINK_USB_BULK_SESSION
#include "bench_session.h"
#define WLB_IMPL "wirelink_usb_bulk_session"
#else
#include "bench.h"
#define WLB_IMPL "wirelink_usb_bulk"
#endif
#include "fault.h"
#include <wirelink/zephyr.h>

#include <string.h>

static server_node_t g_node;
WL_ZEPHYR_TRANSPORT_DT_DEFINE(g_transport, DT_NODELABEL(wirelink_usb));

static uint32_t g_corrupt_frames;
static bool g_step_io_error;
static uint32_t g_tx_busy;

int wlb_fw_usb_pre_init(void) {
  return server_bind(&g_node, wl_zephyr_transport_dt(g_transport));
}

static int map_submit_result(wl_err_t error) {
  if (error == WL_OK) return WLB_SUBMIT_OK;
  if (error == WL_ERR_WOULD_BLOCK || error == WL_ERR_BUSY) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  return WLB_SUBMIT_ERROR;
}

int32_t server_on_add(server_node_t *self, const add_request_t *request, add_response_t *response) {
  (void)self;
  response->sum = request->a + request->b;
  wlb_note_event();
  return 0;
}

int32_t server_on_echo(server_node_t *self, const echo_request_t *request,
                       echo_response_t *response) {
  (void)self;
  memcpy(response->data.data, request->data.data, request->data.length);
  response->data.length = request->data.length;
  wlb_note_event();
  return 0;
}

#ifdef CONFIG_WLB_FW_IMPL_WIRELINK_USB_BULK_SESSION
void server_on_session_close(server_node_t *self, uint32_t peer_session,
                             wl_session_close_reason_t reason) {
  (void)self;
  (void)peer_session;
  (void)reason;
}
#endif

static int wl_usb_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)uart;
  (void)baud;
  const uint32_t start = wlb_now_ms();
  (void)wl_zephyr_node_poll(&g_node.node, 0U);
  for (;;) {
    wl_zephyr_usb_bulk_stats_t st;
    wl_zephyr_usb_bulk_get_stats(&g_transport.adapter, &st);
    if (st.enabled && st.rx_fault == WL_ZEPHYR_USB_RX_FAULT_NONE) break;
    if (wlb_now_ms() - start >= 2000U) return -1;
    (void)wl_zephyr_node_poll(&g_node.node, 10U);
  }
#ifdef CONFIG_WLB_FW_IMPL_WIRELINK_USB_BULK_SESSION
  if (kind == WLB_TELEMETRY) {
    const uint32_t wait_start = wlb_now_ms();
    while (wl_node_session_state(&g_node.node) != WL_SESSION_ACTIVE) {
      if (wlb_now_ms() - wait_start >= wlb_timeout_ms()) return -1;
      (void)wl_zephyr_node_poll(&g_node.node, 1U);
    }
  }
#else
  (void)kind;
#endif
  wl_zephyr_usb_bulk_reset_stats(&g_transport.adapter);
  g_corrupt_frames = 0U;
  g_step_io_error = false;
  g_tx_busy = 0U;
  return 0;
}

static void wl_usb_close(void) {
  /* Drain the last case's TX lease; the USB node stays bound until reboot. */
  for (int i = 0; i < 200 && wl_packet_tx_active(&g_node.node.port); ++i) {
    (void)wl_zephyr_node_poll(&g_node.node, 1U);
  }
  (void)wl_zephyr_node_poll(&g_node.node, 0U);
}

static int wl_usb_submit(const wlb_fw_call_t *call) {
  (void)call;
  return WLB_SUBMIT_ERROR;
}

static int wl_usb_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  static sample_t msg;
  msg.seq = seq;
  msg.t_ns = t_ns;
  if (!sample_set_data(&msg, data, length)) return WLB_SUBMIT_ERROR;
  return map_submit_result(server_send_sample(&g_node, &msg));
}

static int wl_usb_poll(int timeout_ms) {
  const wl_err_t err = wl_zephyr_node_poll(&g_node.node, timeout_ms > 0 ? (uint32_t)timeout_ms : 0U);
  if (wl_err_is_recoverable_frame(err)) {
    if (err != WL_ERR_WOULD_BLOCK) ++g_corrupt_frames;
    return 0;
  }
  if (err == WL_ERR_IO) g_step_io_error = true;
  return err == WL_OK ? 0 : -1;
}

static void wl_usb_extra(wlb_fw_extra_stats_t *out) {
  wl_zephyr_usb_bulk_stats_t st = {0};
  wl_zephyr_usb_bulk_get_stats(&g_transport.adapter, &st);
  *out = (wlb_fw_extra_stats_t){
      .rx_pauses = st.rx_pauses,
      .io_errors = (st.errors ? st.errors : (uint32_t)g_step_io_error) + g_corrupt_frames,
      .frame_rejects = g_corrupt_frames,
      .tx_busy = g_tx_busy,
      .wire_rx_bytes = st.rx_bytes,
      .wire_tx_bytes = st.tx_bytes,
  };
}

const wlb_fw_impl_t wlb_fw_impl = {
    .name = WLB_IMPL,
    .transport = "usb_bulk",
    .open = wl_usb_open,
    .close = wl_usb_close,
    .submit = wl_usb_submit,
    .publish = wl_usb_publish,
    .poll = wl_usb_poll,
    .get_extra_stats = wl_usb_extra,
};
