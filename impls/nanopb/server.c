/* SPDX-License-Identifier: Apache-2.0 */
/* nanopb device side: protobuf bodies in the shared hand-rolled envelope. */
#include "bench.pb.h"
#include "envelope.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <pb_decode.h>
#include <pb_encode.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>

static int fd = -1;
static uint8_t rx[ENV_SIZE + WLB_MAX_PAYLOAD + 64];
static uint8_t tx[ENV_SIZE + WLB_MAX_PAYLOAD + 64];

static bool reply(uint8_t method, uint32_t seq, const pb_msgdesc_t *fields, const void *message) {
  env_put(tx, ENV_RESP, method, seq);
  pb_ostream_t out = pb_ostream_from_buffer(tx + ENV_SIZE, sizeof tx - ENV_SIZE);
  if (!pb_encode(&out, fields, message)) return false;
  (void)send(fd, tx, ENV_SIZE + out.bytes_written, 0);
  return true;
}

static void handle(size_t n) {
  if (n < ENV_SIZE || rx[0] != ENV_REQ) return;
  const uint32_t seq = get_le32(rx + 4);
  pb_istream_t in = pb_istream_from_buffer(rx + ENV_SIZE, n - ENV_SIZE);
  if (rx[1] == METHOD_ADD) {
    AddRequest request = AddRequest_init_zero;
    if (!pb_decode(&in, AddRequest_fields, &request)) return;
    const AddResponse response = {.sum = request.a + request.b};
    reply(METHOD_ADD, seq, AddResponse_fields, &response);
  } else if (rx[1] == METHOD_ECHO) {
    static EchoRequest request;
    static EchoResponse response;
    if (!pb_decode(&in, EchoRequest_fields, &request)) return;
    memcpy(response.data.bytes, request.data.bytes, request.data.size);
    response.data.size = request.data.size;
    reply(METHOD_ECHO, seq, EchoResponse_fields, &response);
  } else {
    return;
  }
  wlb_note_event();
}

static int serve_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  for (long n = wlb_udp_recv(fd, rx, sizeof rx, timeout_ms); n != 0;
       n = wlb_udp_recv(fd, rx, sizeof rx, 0)) {
    if (n < 0) return -1;
    handle((size_t)n);
  }
  return 0;
}

static int publish(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)ctx;
  static Sample sample;
  sample.seq = seq;
  sample.t_ns = t_ns;
  memcpy(sample.data.bytes, data, length);
  sample.data.size = (pb_size_t)length;
  env_put(tx, ENV_MSG, METHOD_SAMPLE, seq);
  pb_ostream_t out = pb_ostream_from_buffer(tx + ENV_SIZE, sizeof tx - ENV_SIZE);
  if (!pb_encode(&out, Sample_fields, &sample)) return WLB_SUBMIT_ERROR;
  if (send(fd, tx, ENV_SIZE + out.bytes_written, 0) >= 0) return WLB_SUBMIT_OK;
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS || errno == ECONNREFUSED)
    return WLB_SUBMIT_WOULD_BLOCK;
  return WLB_SUBMIT_ERROR;
}

static int publish_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  if (timeout_ms > 0) {
    struct pollfd p = {.fd = fd, .events = POLLOUT};
    (void)poll(&p, 1, timeout_ms);
  }
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "nanopb", &args)) return 2;
  if ((fd = wlb_udp_open(&args)) < 0) return 1;
  return args.kind == WLB_TELEMETRY ? wlb_run_publisher(&args, publish, publish_poll, NULL)
                                    : wlb_run_server(&args, serve_poll, NULL);
}
