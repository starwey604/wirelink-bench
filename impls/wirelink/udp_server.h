/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "wlb/wlb.h"
#include "wl_poll.h"

#include <string.h>
#include <wirelink/udp.h>

static server_node_t node;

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

static int poll_node(void *ctx, int timeout_ms) {
  (void)ctx;
  return wlb_wl_poll(&node.node, timeout_ms);
}

static int publish(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)ctx;
  static sample_t sample;
  sample.seq = seq;
  sample.t_ns = t_ns;
  memcpy(sample.data.data, data, length);
  sample.data.length = length;
  return wlb_wl_submit_result(server_send_sample(&node, &sample));
}
