/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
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
