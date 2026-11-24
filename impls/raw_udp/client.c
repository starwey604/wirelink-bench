/* SPDX-License-Identifier: Apache-2.0 */
/* raw_udp host side. */
#include "envelope.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>

static int fd = -1;
static uint8_t rx[ENV_SIZE + 8 + WLB_MAX_PAYLOAD + 64];
static uint8_t tx[ENV_SIZE + WLB_MAX_PAYLOAD];

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  size_t length;
  if (call->kind == WLB_RPC) {
    env_put(tx, ENV_REQ, METHOD_ADD, call->seq);
    put_le32(tx + ENV_SIZE, (uint32_t)call->a);
    put_le32(tx + ENV_SIZE + 4, (uint32_t)call->b);
    length = ENV_SIZE + 8;
  } else {
    env_put(tx, ENV_REQ, METHOD_ECHO, call->seq);
    memcpy(tx + ENV_SIZE, call->data, call->length);
    length = ENV_SIZE + call->length;
  }
  if (send(fd, tx, length, 0) >= 0) return WLB_SUBMIT_OK;
  return errno == EAGAIN || errno == ENOBUFS ? WLB_SUBMIT_WOULD_BLOCK : WLB_SUBMIT_ERROR;
}

static void handle(size_t n) {
  if (n < ENV_SIZE) return;
  const uint32_t seq = get_le32(rx + 4);
  if (rx[0] == ENV_MSG && rx[1] == METHOD_SAMPLE && n >= ENV_SIZE + 8) {
    wlb_on_sample(seq, get_le64(rx + ENV_SIZE), rx + ENV_SIZE + 8, n - ENV_SIZE - 8);
    return;
  }
  if (rx[0] != ENV_RESP) return;
  const int slot = wlb_slot_of(seq);
  if (slot < 0) return;
  if (rx[1] == METHOD_ADD && n == ENV_SIZE + 4)
    wlb_complete_add((uint32_t)slot, seq, (int32_t)get_le32(rx + ENV_SIZE));
  else if (rx[1] == METHOD_ECHO)
    wlb_complete_echo((uint32_t)slot, seq, rx + ENV_SIZE, n - ENV_SIZE);
  else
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
  if (!wlb_parse_args(argc, argv, "raw_udp", &args)) return 2;
  if ((fd = wlb_udp_open(&args)) < 0) return 1;
  if (args.kind == WLB_TELEMETRY) return wlb_run_subscriber(&args, client_poll, NULL);
  const wlb_client_ops_t ops = {submit, client_poll};
  return wlb_run_client(&args, &ops, NULL);
}
