/* SPDX-License-Identifier: Apache-2.0 */
#include "bench.pb.h"
#include "envelope.h"
#include "usb_bulk_host.h"
#include "wlb/wlb.h"

#include <pb_decode.h>
#include <pb_encode.h>
#include <string.h>

static wlb_usb_bulk_host_t *g_usb;
static uint8_t g_tx[ENV_SIZE + WLB_MAX_PAYLOAD + 64U];

static void on_rx(void *user, const uint8_t *buf, size_t len) {
  (void)user;
  if (len < ENV_SIZE) return;
  const uint8_t kind = buf[0];
  const uint8_t method = buf[1];
  const uint32_t seq = get_le32(buf + 4);
  pb_istream_t in = pb_istream_from_buffer(buf + ENV_SIZE, len - ENV_SIZE);
  if (kind == ENV_MSG && method == METHOD_SAMPLE) {
    static Sample sample;
    if (pb_decode(&in, Sample_fields, &sample)) {
      wlb_on_sample(sample.seq, sample.t_ns, sample.data.bytes, sample.data.size);
    }
    return;
  }
  if (kind != ENV_RESP) return;
  const int slot = wlb_slot_of(seq);
  if (slot < 0) return;
  if (method == METHOD_ADD) {
    AddResponse resp = AddResponse_init_zero;
    if (pb_decode(&in, AddResponse_fields, &resp)) {
      wlb_complete_add((uint32_t)slot, seq, resp.sum);
      return;
    }
  } else if (method == METHOD_ECHO) {
    static EchoResponse resp;
    if (pb_decode(&in, EchoResponse_fields, &resp)) {
      wlb_complete_echo((uint32_t)slot, seq, resp.data.bytes, resp.data.size);
      return;
    }
  }
  wlb_complete_fail((uint32_t)slot, seq);
}

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  pb_ostream_t out = pb_ostream_from_buffer(g_tx + ENV_SIZE, sizeof(g_tx) - ENV_SIZE);
  if (call->kind == WLB_RPC) {
    const AddRequest req = {.a = call->a, .b = call->b};
    env_put(g_tx, ENV_REQ, METHOD_ADD, call->seq);
    if (!pb_encode(&out, AddRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  } else {
    static EchoRequest req;
    if (call->length > sizeof(req.data.bytes)) return WLB_SUBMIT_ERROR;
    if (call->length > 0U) memcpy(req.data.bytes, call->data, call->length);
    req.data.size = (pb_size_t)call->length;
    env_put(g_tx, ENV_REQ, METHOD_ECHO, call->seq);
    if (!pb_encode(&out, EchoRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  }
  return wlb_usb_bulk_host_send_async(g_usb, g_tx, ENV_SIZE + out.bytes_written);
}

static int client_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  return wlb_usb_bulk_host_poll(g_usb, timeout_ms);
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "nanopb_usb_bulk", &args)) return 2;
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
