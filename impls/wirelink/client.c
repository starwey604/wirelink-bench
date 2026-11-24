/* SPDX-License-Identifier: Apache-2.0 */
/* Wirelink host side: generated `client` node; one call per harness slot,
 * the slot/seq pair travels in the `_ex` user pointer. */
#include "bench.h"
#include "wlb/wlb.h"
#include "wl_poll.h"

#include <string.h>
#include <wirelink/udp.h>

static client_node_t node;
static uint32_t call_timeout_ms;

void client_on_sample(client_node_t *self, const sample_t *message) {
  (void)self;
  wlb_on_sample(message->seq, message->t_ns, message->data.data, message->data.length);
}

static void *tag_of(const wlb_call_t *call) {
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

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  if (call->kind == WLB_RPC) {
    const add_request_t request = {.a = call->a, .b = call->b};
    return wlb_wl_submit_result(client_call_add_ex(&node, &request, wlb_now_ms(), call_timeout_ms,
                                                   on_add, tag_of(call), NULL));
  }
  static echo_request_t request;
  memcpy(request.data.data, call->data, call->length);
  request.data.length = call->length;
  return wlb_wl_submit_result(client_call_echo_ex(&node, &request, wlb_now_ms(), call_timeout_ms,
                                                  on_echo, tag_of(call), NULL));
}

static int poll_node(void *ctx, int timeout_ms) {
  (void)ctx;
  return wlb_wl_poll(&node.node, timeout_ms);
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "wirelink", &args)) return 2;
  call_timeout_ms = args.timeout_ms;
  wl_udp_t *udp = NULL;
  const wl_udp_config_t config = {.bind_address = args.host, .bind_port = args.local_port,
                                  .peer_address = args.host, .peer_port = args.peer_port};
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return 1;
  if (client_bind(&node, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return 1;
  }
  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, poll_node, NULL);
  } else {
    const wlb_client_ops_t ops = {submit, poll_node};
    status = wlb_run_client(&args, &ops, NULL);
  }
  wlb_wl_close(&node.node);
  wl_udp_close(udp);
  return status;
}
