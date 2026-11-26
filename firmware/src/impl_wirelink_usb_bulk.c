/* SPDX-License-Identifier: Apache-2.0 */
#include "bench.h"
#include "fault.h"
#include "wirelink/zephyr/usb_bulk.h"

#include <string.h>
#include <zephyr/kernel.h>

static server_node_t g_node __aligned(32);
static wl_zephyr_usb_bulk_t g_adapter;
static uint8_t g_rx[WL_PACKET_RX_SLOTS][2560] __aligned(512);
static K_SEM_DEFINE(g_wake, 0, 1);

static bool g_bound;
static uint32_t g_corrupt_frames;
static bool g_step_io_error;
static uint32_t g_tx_busy;

static void on_wake(void *user) {
  (void)user;
  k_sem_give(&g_wake);
}

void wlb_fw_usb_pre_init(void) {
  if (g_bound) return;
  const wl_zephyr_usb_bulk_config_t cfg = {
      .rx = {&g_rx[0][0], sizeof(g_rx), sizeof(g_rx[0])},
      .wake_consumer = on_wake,
  };
  g_bound =
      (server_bind_instance(&g_node, 1U, wl_zephyr_usb_bulk_transport(&g_adapter, &cfg)) == WL_OK);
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

static int step_once_at(uint32_t now) {
  wl_err_t err = wl_node_step(&g_node.node, now);
  if (err == WL_OK && wl_zephyr_usb_bulk_ready(&g_adapter)) {
    err = wl_zephyr_usb_bulk_service(&g_adapter);
  }
  if (err == WL_ERR_IO && wl_zephyr_usb_bulk_rx_fault(&g_adapter) != WL_ZEPHYR_USB_RX_FAULT_NONE) {
    (void)wl_zephyr_usb_bulk_recover(&g_adapter);
    g_step_io_error = true;
    return -1;
  }
  if (err == WL_ERR_WOULD_BLOCK || err == WL_ERR_CORRUPT_PAYLOAD || err == WL_ERR_BAD_FRAME ||
      err == WL_ERR_COBS_DECODE || err == WL_ERR_CRC || err == WL_ERR_FRAME_TOO_LONG ||
      err == WL_ERR_IO) {
    if (err == WL_ERR_IO) {
      g_step_io_error = true;
      return -1;
    }
    if (err != WL_ERR_WOULD_BLOCK) ++g_corrupt_frames;
    err = WL_OK;
  }
  return err == WL_OK ? 0 : -1;
}

static int wl_usb_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)uart;
  (void)baud;
  (void)kind;
  if (!g_bound) return -1;
  g_corrupt_frames = 0U;
  g_step_io_error = false;
  g_tx_busy = 0U;
  if (wl_zephyr_usb_bulk_rx_fault(&g_adapter) != WL_ZEPHYR_USB_RX_FAULT_NONE) {
    if (wl_zephyr_usb_bulk_recover(&g_adapter) != WL_OK) return -1;
    for (int i = 0; i < 200; ++i) {
      (void)wl_node_step(&g_node.node, k_uptime_get_32());
      wl_zephyr_usb_bulk_stats_t st;
      wl_zephyr_usb_bulk_get_stats(&g_adapter, &st);
      if (st.enabled && st.rx_fault == WL_ZEPHYR_USB_RX_FAULT_NONE) break;
      (void)k_sem_take(&g_wake, K_MSEC(10));
    }
  }
  (void)wl_node_step(&g_node.node, k_uptime_get_32());
  wl_zephyr_usb_bulk_reset_stats(&g_adapter);
  g_corrupt_frames = 0U;
  g_step_io_error = false;
  g_tx_busy = 0U;
  k_sem_reset(&g_wake);
  return 0;
}

static void wl_usb_close(void) {
  for (int i = 0; i < 200 && wl_packet_tx_active(&g_node.node.port); ++i) {
    (void)wl_node_step(&g_node.node, k_uptime_get_32());
    if (wl_packet_tx_active(&g_node.node.port)) {
      (void)k_sem_take(&g_wake, K_MSEC(1));
    }
  }
  (void)wl_node_step(&g_node.node, k_uptime_get_32());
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
  if (timeout_ms > 0) {
    (void)k_sem_take(&g_wake, K_NO_WAIT);
    uint32_t now = k_uptime_get_32();
    const wl_io_readiness_t ready = wl_node_readiness(&g_node.node, now);
    if (!ready.runnable) {
      uint32_t wait_ms = (uint32_t)timeout_ms;
      if (ready.next_deadline_ms < wait_ms) wait_ms = ready.next_deadline_ms;
      if (k_sem_take(&g_wake, K_MSEC(wait_ms)) != 0 && ready.next_deadline_ms > wait_ms) {
        return 0;
      }
      now = k_uptime_get_32();
    }
    return step_once_at(now);
  }
  return step_once_at(k_uptime_get_32());
}

static void wl_usb_extra(wlb_fw_extra_stats_t *out) {
  wl_zephyr_usb_bulk_stats_t st = {0};
  wl_zephyr_usb_bulk_get_stats(&g_adapter, &st);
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
    .name = "wirelink_usb_bulk",
    .transport = "usb_bulk",
    .open = wl_usb_open,
    .close = wl_usb_close,
    .submit = wl_usb_submit,
    .publish = wl_usb_publish,
    .poll = wl_usb_poll,
    .get_extra_stats = wl_usb_extra,
};
