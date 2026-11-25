/* SPDX-License-Identifier: Apache-2.0 */
/* libcsp host side: connectionless CSP + CRC32 over csp_if_udp. */
#include "common.h"

#include <string.h>

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  csp_packet_t *pkt = csp_buffer_get(0);
  if (pkt == NULL) return WLB_SUBMIT_WOULD_BLOCK;
  if (call->kind == WLB_RPC) {
    put_le32(pkt->data, call->seq);
    wlb_csp_put_i32(pkt->data + 4, call->a);
    wlb_csp_put_i32(pkt->data + 8, call->b);
    pkt->length = 12;
    csp_sendto(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, WLB_CSP_PORT_ADD, WLB_CSP_PORT_REPLY,
               CSP_O_CRC32, pkt);
    return WLB_SUBMIT_OK;
  }
  if (call->length > WLB_MAX_PAYLOAD) {
    csp_buffer_free(pkt);
    return WLB_SUBMIT_ERROR;
  }
  put_le32(pkt->data, call->seq);
  memcpy(pkt->data + 4, call->data, call->length);
  pkt->length = (uint16_t)(4U + call->length);
  csp_sendto(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, WLB_CSP_PORT_ECHO, WLB_CSP_PORT_REPLY,
             CSP_O_CRC32, pkt);
  return WLB_SUBMIT_OK;
}

static void handle_packet(csp_packet_t *pkt) {
  if (pkt->id.dport == WLB_CSP_PORT_SAMPLE) {
    if (pkt->length >= 12) {
      const uint32_t seq = get_le32(pkt->data);
      const uint64_t t_ns = get_le64(pkt->data + 4);
      wlb_on_sample(seq, t_ns, pkt->data + 12, pkt->length - 12U);
    }
    csp_buffer_free(pkt);
    return;
  }
  if (pkt->length >= 4) {
    const uint32_t seq = get_le32(pkt->data);
    const int slot = wlb_slot_of(seq);
    if (slot >= 0) {
      if (pkt->id.sport == WLB_CSP_PORT_ADD && pkt->length == 8)
        wlb_complete_add((uint32_t)slot, seq, wlb_csp_get_i32(pkt->data + 4));
      else if (pkt->id.sport == WLB_CSP_PORT_ECHO)
        wlb_complete_echo((uint32_t)slot, seq, pkt->data + 4, pkt->length - 4U);
      else
        wlb_complete_fail((uint32_t)slot, seq);
    }
  }
  csp_buffer_free(pkt);
}

static int client_poll(void *ctx, int timeout_ms) {
  csp_socket_t *sock = ctx;
  csp_packet_t *pkt = csp_recvfrom(sock, timeout_ms > 0 ? (uint32_t)timeout_ms : 0U);
  while (pkt != NULL) {
    handle_packet(pkt);
    pkt = csp_recvfrom(sock, 0);
  }
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "libcsp", &args)) return 2;
  if (!wlb_csp_init(WLB_CSP_CLIENT_ADDR, &args)) return 1;

  const uint8_t port = args.kind == WLB_TELEMETRY ? WLB_CSP_PORT_SAMPLE : WLB_CSP_PORT_REPLY;
  csp_socket_t sock = {.opts = CSP_SO_CONN_LESS | CSP_SO_CRC32REQ};
  if (csp_bind(&sock, port) != CSP_ERR_NONE || csp_listen(&sock, 0) != CSP_ERR_NONE) return 1;

  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, client_poll, &sock);
  } else {
    const wlb_client_ops_t ops = {submit, client_poll};
    status = wlb_run_client(&args, &ops, &sock);
  }
  csp_socket_close(&sock);
  return status;
}
