/* SPDX-License-Identifier: Apache-2.0 */
/* nanopb host side. */
#include "bench.pb.h"
#include "envelope.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <pb_decode.h>
#include <pb_encode.h>
#include <string.h>
#include <sys/socket.h>

static int fd = -1;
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
  if (send(fd, tx, ENV_SIZE + out.bytes_written, 0) >= 0) return WLB_SUBMIT_OK;
  return errno == EAGAIN || errno == ENOBUFS ? WLB_SUBMIT_WOULD_BLOCK : WLB_SUBMIT_ERROR;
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

static int client_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  for (long n = wlb_udp_recv(fd, rx, sizeof rx, timeout_ms); n != 0;
       n = wlb_udp_recv(fd, rx, sizeof rx, 0)) {
    if (n < 0) return -1;
    handle((size_t)n);
  }
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "nanopb", &args)) return 2;
  if ((fd = wlb_udp_open(&args)) < 0) return 1;
  if (args.kind == WLB_TELEMETRY) return wlb_run_subscriber(&args, client_poll, NULL);
  const wlb_client_ops_t ops = {submit, client_poll};
  return wlb_run_client(&args, &ops, NULL);
}
