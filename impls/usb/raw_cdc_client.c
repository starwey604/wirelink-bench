/* SPDX-License-Identifier: Apache-2.0 */
#include "envelope.h"
#include "tty_host.h"
#include "wlb/wlb.h"

#include <string.h>

#define RAW_HDR_SIZE 4U
#define RAW_MAX_BODY (ENV_SIZE + 8U + WLB_MAX_PAYLOAD)
#define RX_BUF_CAP 16384U

static int g_fd = -1;
static uint8_t g_rx[RX_BUF_CAP];
static size_t g_rx_len;
static uint8_t g_tx[RAW_HDR_SIZE + RAW_MAX_BODY];

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  uint8_t *body = g_tx + RAW_HDR_SIZE;
  size_t body_len = 0U;
  if (call->kind == WLB_RPC) {
    env_put(body, ENV_REQ, METHOD_ADD, call->seq);
    put_le32(body + ENV_SIZE, (uint32_t)call->a);
    put_le32(body + ENV_SIZE + 4U, (uint32_t)call->b);
    body_len = ENV_SIZE + 8U;
  } else {
    env_put(body, ENV_REQ, METHOD_ECHO, call->seq);
    if (call->length > WLB_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
    if (call->length > 0U) memcpy(body + ENV_SIZE, call->data, call->length);
    body_len = ENV_SIZE + call->length;
  }
  g_tx[0] = 0xAAU;
  g_tx[1] = 0x55U;
  g_tx[2] = (uint8_t)(body_len & 0xFFU);
  g_tx[3] = (uint8_t)((body_len >> 8) & 0xFFU);
  return wlb_tty_write_all(g_fd, g_tx, RAW_HDR_SIZE + body_len, 2000) == 0 ? WLB_SUBMIT_OK
                                                                            : WLB_SUBMIT_ERROR;
}

static void handle_frame(const uint8_t *pkt, size_t body_len) {
  const uint8_t kind = pkt[0];
  const uint8_t method = pkt[1];
  const uint32_t seq = get_le32(pkt + 4);
  if (kind == ENV_MSG && method == METHOD_SAMPLE && body_len >= ENV_SIZE + 8U) {
    const uint64_t t_ns = get_le64(pkt + ENV_SIZE);
    wlb_on_sample(seq, t_ns, pkt + ENV_SIZE + 8U, body_len - ENV_SIZE - 8U);
    return;
  }
  if (kind != ENV_RESP) return;
  const int slot = wlb_slot_of(seq);
  if (slot < 0) return;
  if (method == METHOD_ADD && body_len == ENV_SIZE + 4U) {
    wlb_complete_add((uint32_t)slot, seq, (int32_t)get_le32(pkt + ENV_SIZE));
  } else if (method == METHOD_ECHO) {
    wlb_complete_echo((uint32_t)slot, seq, pkt + ENV_SIZE, body_len - ENV_SIZE);
  } else {
    wlb_complete_fail((uint32_t)slot, seq);
  }
}

static void drain_frames(void) {
  size_t off = 0U;
  while (off + RAW_HDR_SIZE <= g_rx_len) {
    while (off + RAW_HDR_SIZE <= g_rx_len && (g_rx[off] != 0xAAU || g_rx[off + 1U] != 0x55U)) {
      ++off;
    }
    if (off + RAW_HDR_SIZE > g_rx_len) break;
    const size_t body_len = (size_t)g_rx[off + 2U] | ((size_t)g_rx[off + 3U] << 8);
    if (body_len < ENV_SIZE || body_len > RAW_MAX_BODY) {
      ++off;
      continue;
    }
    if (off + RAW_HDR_SIZE + body_len > g_rx_len) break;
    handle_frame(g_rx + off + RAW_HDR_SIZE, body_len);
    off += RAW_HDR_SIZE + body_len;
  }
  if (off > 0U) {
    const size_t rem = g_rx_len - off;
    if (rem > 0U) memmove(g_rx, g_rx + off, rem);
    g_rx_len = rem;
  }
}

static int client_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  const uint64_t before = wlb_events();
  for (;;) {
    const size_t space = sizeof(g_rx) - g_rx_len;
    if (space == 0U) {
      g_rx_len = 0U;
      continue;
    }
    const long n = wlb_tty_read(g_fd, g_rx + g_rx_len, space,
                                (wlb_events() == before) ? timeout_ms : 0);
    if (n < 0) return -1;
    if (n == 0) break;
    g_rx_len += (size_t)n;
    drain_frames();
    timeout_ms = 0;
  }
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "raw_cdc", &args)) return 2;
  g_fd = wlb_tty_open(args.device);
  if (g_fd < 0) return 1;
  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, client_poll, NULL);
  } else {
    const wlb_client_ops_t ops = {submit, client_poll};
    status = wlb_run_client(&args, &ops, NULL);
  }
  wlb_tty_close(g_fd);
  return status;
}
