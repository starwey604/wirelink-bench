/* SPDX-License-Identifier: Apache-2.0 */
#include "bench.h"
#include "wirelink/astrial/packet_usb.hpp"

extern "C" {
#include "wl_poll.h"
#include "wlb/wlb.h"
}

#include <cstring>

static client_node_t g_node;
static uint32_t g_call_timeout_ms;
alignas(512) static uint8_t g_usb_rx[WL_PACKET_RX_SLOTS][2560];

extern "C" void client_on_sample(client_node_t *self, const sample_t *message) {
  (void)self;
  wlb_on_sample(message->seq, message->t_ns, message->data.data, message->data.length);
}

static void *tag_of(const wlb_call_t *call) {
  return reinterpret_cast<void *>((static_cast<uintptr_t>(call->seq) << 8) | call->slot);
}

static void on_add(void *user, wl_rpc_result_t result, const add_response_t *response) {
  const uintptr_t tag = reinterpret_cast<uintptr_t>(user);
  if (result.outcome == WL_RPC_SUCCESS && response != nullptr) {
    wlb_complete_add(static_cast<uint32_t>(tag & 0xFFU), static_cast<uint32_t>(tag >> 8),
                     response->sum);
  } else {
    wlb_complete_fail(static_cast<uint32_t>(tag & 0xFFU), static_cast<uint32_t>(tag >> 8));
  }
}

static void on_echo(void *user, wl_rpc_result_t result, const echo_response_t *response) {
  const uintptr_t tag = reinterpret_cast<uintptr_t>(user);
  if (result.outcome == WL_RPC_SUCCESS && response != nullptr) {
    wlb_complete_echo(static_cast<uint32_t>(tag & 0xFFU), static_cast<uint32_t>(tag >> 8),
                      response->data.data, response->data.length);
  } else {
    wlb_complete_fail(static_cast<uint32_t>(tag & 0xFFU), static_cast<uint32_t>(tag >> 8));
  }
}

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  if (call->kind == WLB_RPC) {
    const add_request_t req = {.a = call->a, .b = call->b};
    return wlb_wl_submit_result(client_call_add_ex(&g_node, &req, wlb_now_ms(), g_call_timeout_ms,
                                                   on_add, tag_of(call), nullptr));
  }
  static echo_request_t req;
  if (call->length > sizeof(req.data.data)) return WLB_SUBMIT_ERROR;
  if (call->length > 0U) std::memcpy(req.data.data, call->data, call->length);
  req.data.length = call->length;
  return wlb_wl_submit_result(client_call_echo_ex(&g_node, &req, wlb_now_ms(), g_call_timeout_ms,
                                                  on_echo, tag_of(call), nullptr));
}

static int poll_node(void *ctx, int timeout_ms) {
  (void)ctx;
  return wlb_wl_poll(&g_node.node, timeout_ms);
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "wirelink_usb_bulk", &args)) return 2;
  g_call_timeout_ms = args.timeout_ms;

  wirelink::astrial::PacketUsbConfig cfg;
  cfg.usb.device.vendor_id = args.usb_vid;
  cfg.usb.device.product_id = args.usb_pid;
  cfg.rx = {&g_usb_rx[0][0], sizeof(g_usb_rx), sizeof(g_usb_rx[0])};
  wirelink::astrial::PacketUsbAdapter usb(cfg);

  const uint32_t instance = static_cast<uint32_t>(wlb_now_ns() | 1ULL);
  if (client_bind_instance(&g_node, instance, usb.transport()) != WL_OK) {
    return 1;
  }

  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, poll_node, nullptr);
  } else {
    const wlb_client_ops_t ops = {submit, poll_node};
    status = wlb_run_client(&args, &ops, nullptr);
  }
  wlb_wl_close(&g_node.node);
  usb.stop();
  return status;
}
