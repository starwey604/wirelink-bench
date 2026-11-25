/* SPDX-License-Identifier: Apache-2.0 */
#include "bench_uart.h"
#include "fault.h"

#include <string.h>
#include <zephyr/kernel.h>

#if defined(CONFIG_WLB_FW_IMPL_WIRELINK_DMA)
#include "wirelink/zephyr/uart_dma.h"
#define WL_IMPL_NAME "wirelink_dma"
#define WL_TRANSPORT_NAME "uart_dma"
static wl_zephyr_uart_dma_t g_adapter;
static uint8_t __aligned(4) g_dma_rx[2][CONFIG_WLB_FW_DMA_CHUNK_SIZE];
#else
#include "wirelink/zephyr/uart_irq.h"
#define WL_IMPL_NAME "wirelink_irq"
#define WL_TRANSPORT_NAME "uart_irq"
static wl_zephyr_uart_irq_t g_adapter;
#endif

static uint8_t g_rx_fifo[CONFIG_WLB_FW_RX_FIFO_SIZE];
static uint32_t g_instance_seq;
static uint32_t g_corrupt_frames;
static bool g_step_io_error;
static uint32_t g_tx_busy;

static int map_submit_result(wl_err_t error) {
  if (error == WL_OK) return WLB_SUBMIT_OK;
  if (error == WL_ERR_WOULD_BLOCK || error == WL_ERR_BUSY) {
    ++g_tx_busy;
    return WLB_SUBMIT_WOULD_BLOCK;
  }
  return WLB_SUBMIT_ERROR;
}

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
static server_node_t g_node;
static wl_packet_sink_fn physical_submit;

/* The packet port admits one physical TX lease. The edited buffer is static
 * and remains untouched until that lease is returned (also for DMA). */
static wl_packet_submit_t fault_submit(void *user, const uint8_t *bytes, size_t n,
                                        wl_packet_token_t token) {
  if (!wlb_fault_chunk(&bytes, &n)) return WL_PACKET_FAILED;
  wl_packet_submit_t r = physical_submit(user, bytes, n, token);
  /* A retry would advance the deterministic injection clock twice. */
  return r == WL_PACKET_BUSY ? WL_PACKET_FAILED : r;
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

static int wl_submit(const wlb_fw_call_t *call) {
  (void)call;
  return WLB_SUBMIT_ERROR;
}

static int wl_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  static sample_t msg;
  msg.seq = seq;
  msg.t_ns = t_ns;
  if (!sample_set_data(&msg, data, length)) return WLB_SUBMIT_ERROR;
  return map_submit_result(server_send_sample(&g_node, &msg));
}

#else /* CONFIG_WLB_FW_ROLE_CLIENT */
static client_node_t g_node;

void client_on_sample(client_node_t *self, const sample_t *message) {
  (void)self;
  wlb_on_sample(message->seq, message->t_ns, message->data.data, message->data.length);
}

static void *tag_of(const wlb_fw_call_t *call) {
  return (void *)(((uintptr_t)call->seq << 8) | call->slot);
}

static void on_add(void *user, wl_rpc_result_t result, const add_response_t *response) {
  const uintptr_t tag = (uintptr_t)user;
  if (result.outcome == WL_RPC_SUCCESS && response != NULL)
    wlb_complete_add((uint32_t)(tag & 0xFFU), (uint32_t)(tag >> 8), response->sum);
  else
    wlb_complete_fail((uint32_t)(tag & 0xFFU), (uint32_t)(tag >> 8));
}

static void on_echo(void *user, wl_rpc_result_t result, const echo_response_t *response) {
  const uintptr_t tag = (uintptr_t)user;
  if (result.outcome == WL_RPC_SUCCESS && response != NULL)
    wlb_complete_echo((uint32_t)(tag & 0xFFU), (uint32_t)(tag >> 8), response->data.data,
                      response->data.length);
  else
    wlb_complete_fail((uint32_t)(tag & 0xFFU), (uint32_t)(tag >> 8));
}

static int wl_submit(const wlb_fw_call_t *call) {
  const uint32_t now = wlb_now_ms();
  const uint32_t timeout_ms = wlb_timeout_ms();
  if (call->kind == WLB_RPC) {
    const add_request_t req = {.a = call->a, .b = call->b};
    return map_submit_result(
        client_call_add_ex(&g_node, &req, now, timeout_ms, on_add, tag_of(call), NULL));
  }
  static echo_request_t req;
  if (!echo_request_set_data(&req, call->data, call->length)) return WLB_SUBMIT_ERROR;
  return map_submit_result(
      client_call_echo_ex(&g_node, &req, now, timeout_ms, on_echo, tag_of(call), NULL));
}

static int wl_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)seq;
  (void)t_ns;
  (void)data;
  (void)length;
  return WLB_SUBMIT_ERROR;
}
#endif

static int wl_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)baud;
  (void)kind;
  g_corrupt_frames = 0U;
  g_step_io_error = false;
  g_tx_busy = 0U;
  ++g_instance_seq;
  if (g_instance_seq == 0U) ++g_instance_seq;

#if defined(CONFIG_WLB_FW_IMPL_WIRELINK_DMA)
  const wl_zephyr_uart_dma_config_t cfg = {
      .uart = uart,
      .fifo_storage = {g_rx_fifo, sizeof(g_rx_fifo)},
      .rx_buffers = {{g_dma_rx[0], sizeof(g_dma_rx[0])}, {g_dma_rx[1], sizeof(g_dma_rx[1])}},
      .timeout_us = CONFIG_WLB_FW_DMA_TIMEOUT_US,
      .tx_timeout_us = SYS_FOREVER_US,
      .wait_for_tx_idle = false,
  };
  wl_transport_t *transport = wl_zephyr_uart_dma_transport(&g_adapter, &cfg);
#else
  const wl_zephyr_uart_irq_config_t cfg = {
      .uart = uart,
      .fifo_storage = {g_rx_fifo, sizeof(g_rx_fifo)},
      .drain_check_ms = 1U,
      .tx_pipeline = true,
#ifdef WL_ZEPHYR_UART_IRQ_HAS_BATCH_RX_FRAMES
      .batch_rx_frames = true,
#endif
  };
  wl_transport_t *transport = wl_zephyr_uart_irq_transport(&g_adapter, &cfg);
#endif
  if (transport == NULL) return -1;

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  const wl_err_t err = server_bind_instance(&g_node, g_instance_seq, transport);
  if (err == WL_OK && wlb_fault_active()) {
    physical_submit = g_node.node.stream->config.physical_submit;
    g_node.node.stream->config.physical_submit = fault_submit;
  }
#else
  const wl_err_t err = client_bind_instance(&g_node, g_instance_seq, transport);
#endif
  return err == WL_OK ? 0 : -1;
}

static void wl_close(void) {
  for (int i = 0; i < 500; ++i) {
    const wl_err_t err = wl_node_close(&g_node.node, k_uptime_get_32());
    if (err == WL_OK && wl_node_quiescent(&g_node.node)) break;
    k_msleep(1);
  }
}

static int step_once(void) {
  wl_err_t err = wl_node_step(&g_node.node, k_uptime_get_32());
  if (err == WL_ERR_WOULD_BLOCK || err == WL_ERR_CORRUPT_PAYLOAD ||
      err == WL_ERR_BAD_FRAME || err == WL_ERR_COBS_DECODE || err == WL_ERR_CRC ||
      err == WL_ERR_FRAME_TOO_LONG || err == WL_ERR_IO) {
    if (err == WL_ERR_IO) {
      g_step_io_error = true;
      return -1;
    }
    if (err != WL_ERR_WOULD_BLOCK) ++g_corrupt_frames;
    err = WL_OK;
  }
  return err == WL_OK ? 0 : -1;
}

static int wl_poll(int timeout_ms) {
  const uint64_t before = wlb_events();
  if (step_once() < 0) return -1;
  if (wlb_events() == before && timeout_ms > 0) {
    const wl_err_t err = wl_node_wait(&g_node.node, k_uptime_get_32(), (uint32_t)timeout_ms);
    if (err != WL_OK && err != WL_ERR_WOULD_BLOCK) return -1;
    if (step_once() < 0) return -1;
  }
  return 0;
}

static void wl_extra(wlb_fw_extra_stats_t *out) {
#if defined(CONFIG_WLB_FW_IMPL_WIRELINK_DMA)
  wl_zephyr_uart_dma_stats_t st = {0};
  wl_zephyr_uart_dma_get_stats(&g_adapter, &st);
  *out = (wlb_fw_extra_stats_t){
      .rx_pauses = 0U,
      .io_errors = (st.errors ? st.errors : (uint32_t)g_step_io_error) +
                   (wlb_fault_active() ? 0U : g_corrupt_frames),
      .frame_rejects = g_corrupt_frames,
      .tx_busy = st.tx_busy + g_tx_busy,
      .wire_rx_bytes = st.published_bytes,
      .wire_tx_bytes = st.tx_submissions,
  };
#else
  wl_zephyr_uart_irq_stats_t st = {0};
  wl_zephyr_uart_irq_get_stats(&g_adapter, &st);
  *out = (wlb_fw_extra_stats_t){
      .rx_pauses = st.rx_pauses,
      .io_errors = (st.errors ? st.errors : (uint32_t)g_step_io_error) +
                   (wlb_fault_active() ? 0U : g_corrupt_frames),
      .frame_rejects = g_corrupt_frames,
      .tx_busy = g_tx_busy,
      .wire_rx_bytes = st.rx_bytes,
      .wire_tx_bytes = st.tx_bytes,
  };
#endif
}

const wlb_fw_impl_t wlb_fw_impl = {
    .name = WL_IMPL_NAME,
    .transport = WL_TRANSPORT_NAME,
    .open = wl_open,
    .close = wl_close,
    .submit = wl_submit,
    .publish = wl_publish,
    .poll = wl_poll,
    .get_extra_stats = wl_extra,
};
