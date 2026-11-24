/* SPDX-License-Identifier: Apache-2.0 */
/* raw_udp device side: memcpy-only floor (no codec, no framing, no state). */
#include "envelope.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>

static int fd = -1;
static uint8_t rx[ENV_SIZE + WLB_MAX_PAYLOAD + 64];
static uint8_t tx[ENV_SIZE + 8 + WLB_MAX_PAYLOAD];

static void handle(size_t n) {
  if (n < ENV_SIZE || rx[0] != ENV_REQ) return;
  const uint32_t seq = get_le32(rx + 4);
  size_t length;
  if (rx[1] == METHOD_ADD && n == ENV_SIZE + 8) {
    env_put(tx, ENV_RESP, METHOD_ADD, seq);
    put_le32(tx + ENV_SIZE, get_le32(rx + ENV_SIZE) + get_le32(rx + ENV_SIZE + 4));
    length = ENV_SIZE + 4;
  } else if (rx[1] == METHOD_ECHO) {
    env_put(tx, ENV_RESP, METHOD_ECHO, seq);
    memcpy(tx + ENV_SIZE, rx + ENV_SIZE, n - ENV_SIZE);
    length = n;
  } else {
    return;
  }
  wlb_note_event();
  (void)send(fd, tx, length, 0);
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
  env_put(tx, ENV_MSG, METHOD_SAMPLE, seq);
  put_le64(tx + ENV_SIZE, t_ns);
  memcpy(tx + ENV_SIZE + 8, data, length);
  if (send(fd, tx, ENV_SIZE + 8 + length, 0) >= 0) return WLB_SUBMIT_OK;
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
  if (!wlb_parse_args(argc, argv, "raw_udp", &args)) return 2;
  if ((fd = wlb_udp_open(&args)) < 0) return 1;
  return args.kind == WLB_TELEMETRY ? wlb_run_publisher(&args, publish, publish_poll, NULL)
                                    : wlb_run_server(&args, serve_poll, NULL);
}
