/* SPDX-License-Identifier: Apache-2.0 */
#include "envelope.h"
#include "usb_bulk_host.h"
#include "wlb/wlb.h"

#include <string.h>

static wlb_usb_bulk_host_t *g_usb;
static uint8_t g_tx[ENV_SIZE + WLB_MAX_PAYLOAD + 16U];

static void on_rx(void *user, const uint8_t *buf, size_t len) {
  (void)user;
  if (len < ENV_SIZE) return;
  const uint8_t kind = buf[0];
  const uint8_t method = buf[1];
  const uint32_t seq = get_le32(buf + 4);
  if (kind == ENV_MSG && method == METHOD_SAMPLE && len >= ENV_SIZE + 8U) {
    const uint64_t t_ns = get_le64(buf + ENV_SIZE);
    wlb_on_sample(seq, t_ns, buf + ENV_SIZE + 8U, len - ENV_SIZE - 8U);
    return;
  }
  if (kind != ENV_RESP) return;
  const int slot = wlb_slot_of(seq);
  if (slot < 0) return;
  if (method == METHOD_ADD && len == ENV_SIZE + 4U) {
    wlb_complete_add((uint32_t)slot, seq, (int32_t)get_le32(buf + ENV_SIZE));
  } else if (method == METHOD_ECHO) {
    wlb_complete_echo((uint32_t)slot, seq, buf + ENV_SIZE, len - ENV_SIZE);
  } else {
    wlb_complete_fail((uint32_t)slot, seq);
  }
}

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  size_t len = 0U;
  if (call->kind == WLB_RPC) {
    env_put(g_tx, ENV_REQ, METHOD_ADD, call->seq);
    put_le32(g_tx + ENV_SIZE, (uint32_t)call->a);
    put_le32(g_tx + ENV_SIZE + 4U, (uint32_t)call->b);
    len = ENV_SIZE + 8U;
  } else {
    env_put(g_tx, ENV_REQ, METHOD_ECHO, call->seq);
    if (call->length > 0U) memcpy(g_tx + ENV_SIZE, call->data, call->length);
    len = ENV_SIZE + call->length;
  }
  return wlb_usb_bulk_host_send_async(g_usb, g_tx, len);
}

static int client_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  return wlb_usb_bulk_host_poll(g_usb, timeout_ms);
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "raw_usb_bulk", &args)) return 2;
  g_usb = wlb_usb_bulk_host_open(args.usb_vid, args.usb_pid, on_rx, NULL);
  if (g_usb == NULL) return 1;
  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, client_poll, NULL);
  } else {
    const wlb_client_ops_t ops = {submit, client_poll};
    status = wlb_run_client(&args, &ops, NULL);
  }
  wlb_usb_bulk_host_close(g_usb);
  return status;
}
