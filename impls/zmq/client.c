/* SPDX-License-Identifier: Apache-2.0 */
/* ZeroMQ + nanopb host side: DEALER (RPC/Echo) and SUB (Telemetry). */
#include "bench.pb.h"
#include "envelope.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <pb_decode.h>
#include <pb_encode.h>
#include <stdio.h>
#include <string.h>
#include <zmq.h>

static void *ctx_zmq = NULL;
static void *sock = NULL;
static uint8_t rx[ENV_SIZE + WLB_MAX_PAYLOAD + 64];
static uint8_t tx[ENV_SIZE + WLB_MAX_PAYLOAD + 64];

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  pb_ostream_t out = pb_ostream_from_buffer(tx + ENV_SIZE, sizeof tx - ENV_SIZE);
  if (call->kind == WLB_RPC) {
    const AddRequest request = {.a = call->a, .b = call->b};
    env_put(tx, ENV_REQ, METHOD_ADD, call->seq);
    if (!pb_encode(&out, AddRequest_fields, &request)) return WLB_SUBMIT_ERROR;
  } else {
    static EchoRequest request;
    memcpy(request.data.bytes, call->data, call->length);
    request.data.size = (pb_size_t)call->length;
    env_put(tx, ENV_REQ, METHOD_ECHO, call->seq);
    if (!pb_encode(&out, EchoRequest_fields, &request)) return WLB_SUBMIT_ERROR;
  }
  if (zmq_send(sock, tx, ENV_SIZE + out.bytes_written, ZMQ_DONTWAIT) >= 0) return WLB_SUBMIT_OK;
  if (errno == EAGAIN) return WLB_SUBMIT_WOULD_BLOCK;
  return WLB_SUBMIT_ERROR;
}

static void handle(size_t n) {
  if (n < ENV_SIZE) return;
  const uint32_t seq = get_le32(rx + 4);
  pb_istream_t in = pb_istream_from_buffer(rx + ENV_SIZE, n - ENV_SIZE);
  if (rx[0] == ENV_MSG && rx[1] == METHOD_SAMPLE) {
    static Sample sample;
    if (pb_decode(&in, Sample_fields, &sample))
      wlb_on_sample(sample.seq, sample.t_ns, sample.data.bytes, sample.data.size);
    return;
  }
  if (rx[0] != ENV_RESP) return;
  const int slot = wlb_slot_of(seq);
  if (slot < 0) return;
  if (rx[1] == METHOD_ADD) {
    AddResponse response = AddResponse_init_zero;
    if (pb_decode(&in, AddResponse_fields, &response)) {
      wlb_complete_add((uint32_t)slot, seq, response.sum);
      return;
    }
  } else if (rx[1] == METHOD_ECHO) {
    static EchoResponse response;
    if (pb_decode(&in, EchoResponse_fields, &response)) {
      wlb_complete_echo((uint32_t)slot, seq, response.data.bytes, response.data.size);
      return;
    }
  }
  wlb_complete_fail((uint32_t)slot, seq);
}

static int drain_socket(void) {
  int handled = 0;
  for (;;) {
    const int n = zmq_recv(sock, rx, sizeof rx, ZMQ_DONTWAIT);
    if (n >= 0) {
      handle((size_t)n);
      ++handled;
      continue;
    }
    if (errno == EAGAIN || errno == EINTR) return handled;
    return -1;
  }
}

static int client_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  const int n = drain_socket();
  if (n != 0) return n < 0 ? -1 : 0;
  if (timeout_ms <= 0 || !wlb_running()) return 0;
  zmq_pollitem_t item = {.socket = sock, .events = ZMQ_POLLIN};
  const int rc = zmq_poll(&item, 1, timeout_ms);
  if (rc < 0) return (errno == EINTR) ? 0 : -1;
  if (rc > 0 && (item.revents & ZMQ_POLLIN)) return drain_socket() < 0 ? -1 : 0;
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "zmq", &args)) return 2;
  ctx_zmq = zmq_ctx_new();
  if (!ctx_zmq) return 1;

  char endpoint[96];
  int status = 1;
  if (args.kind == WLB_TELEMETRY) {
    sock = zmq_socket(ctx_zmq, ZMQ_SUB);
    if (!sock) goto out;
    int linger = 0, hwm = 0;
    zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof linger);
    zmq_setsockopt(sock, ZMQ_RCVHWM, &hwm, sizeof hwm);
    zmq_setsockopt(sock, ZMQ_SUBSCRIBE, "", 0);
    snprintf(endpoint, sizeof endpoint, "tcp://%s:%u", args.host, args.local_port);
    if (zmq_bind(sock, endpoint) != 0) goto out;
    status = wlb_run_subscriber(&args, client_poll, NULL);
  } else {
    sock = zmq_socket(ctx_zmq, ZMQ_DEALER);
    if (!sock) goto out;
    int linger = 0, hwm = 0;
    zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof linger);
    zmq_setsockopt(sock, ZMQ_SNDHWM, &hwm, sizeof hwm);
    zmq_setsockopt(sock, ZMQ_RCVHWM, &hwm, sizeof hwm);
    snprintf(endpoint, sizeof endpoint, "tcp://%s:%u", args.host, args.peer_port);
    if (zmq_connect(sock, endpoint) != 0) goto out;
    const wlb_client_ops_t ops = {submit, client_poll};
    status = wlb_run_client(&args, &ops, NULL);
  }

out:
  if (sock) zmq_close(sock);
  if (ctx_zmq) zmq_ctx_term(ctx_zmq);
  return status;
}
