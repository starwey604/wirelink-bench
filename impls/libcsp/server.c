/* SPDX-License-Identifier: Apache-2.0 */
/* libcsp device side: connectionless CSP + CRC32 over csp_if_udp. */
#include "common.h"

#include <string.h>
#include <unistd.h>

static void handle_packet(csp_packet_t *req) {
  if (req->id.dport == WLB_CSP_PORT_ADD) {
    if (req->length != 12) {
      csp_buffer_free(req);
      return;
    }
    const uint32_t seq = get_le32(req->data);
    const int32_t a = wlb_csp_get_i32(req->data + 4);
    const int32_t b = wlb_csp_get_i32(req->data + 8);
    csp_packet_t *rep = csp_buffer_get(0);
    if (rep == NULL) {
      csp_buffer_free(req);
      return;
    }
    put_le32(rep->data, seq);
    wlb_csp_put_i32(rep->data + 4, a + b);
    rep->length = 8;
    csp_sendto_reply(req, rep, CSP_O_CRC32);
    csp_buffer_free(req);
    wlb_note_event();
    return;
  }
  if (req->id.dport == WLB_CSP_PORT_ECHO) {
    if (req->length < 4 || (size_t)(req->length - 4) > WLB_MAX_PAYLOAD) {
      csp_buffer_free(req);
      return;
    }
    csp_packet_t *rep = csp_buffer_get(0);
    if (rep == NULL) {
      csp_buffer_free(req);
      return;
    }
    memcpy(rep->data, req->data, req->length);
    rep->length = req->length;
    csp_sendto_reply(req, rep, CSP_O_CRC32);
    csp_buffer_free(req);
    wlb_note_event();
    return;
  }
  csp_buffer_free(req);
}

static int serve_poll(void *ctx, int timeout_ms) {
  csp_socket_t *sock = ctx;
  csp_packet_t *pkt = csp_recvfrom(sock, timeout_ms > 0 ? (uint32_t)timeout_ms : 0U);
  while (pkt != NULL) {
    handle_packet(pkt);
    pkt = csp_recvfrom(sock, 0);
  }
  return 0;
}

static int publish(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)ctx;
  if (length > WLB_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  csp_packet_t *pkt = csp_buffer_get(0);
  if (pkt == NULL) return WLB_SUBMIT_WOULD_BLOCK;
  put_le32(pkt->data, seq);
  put_le64(pkt->data + 4, t_ns);
  memcpy(pkt->data + 12, data, length);
  pkt->length = (uint16_t)(12U + length);
  csp_sendto(CSP_PRIO_NORM, WLB_CSP_CLIENT_ADDR, WLB_CSP_PORT_SAMPLE, WLB_CSP_PORT_SAMPLE,
             CSP_O_CRC32, pkt);
  return WLB_SUBMIT_OK;
}

static int publish_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  if (timeout_ms > 0) usleep(1000);
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "libcsp", &args)) return 2;
  if (!wlb_csp_init(WLB_CSP_SERVER_ADDR, &args)) return 1;
  if (args.kind == WLB_TELEMETRY) return wlb_run_publisher(&args, publish, publish_poll, NULL);

  csp_socket_t sock = {.opts = CSP_SO_CONN_LESS | CSP_SO_CRC32REQ};
  if (csp_bind(&sock, CSP_ANY) != CSP_ERR_NONE || csp_listen(&sock, 0) != CSP_ERR_NONE) return 1;
  const int status = wlb_run_server(&args, serve_poll, &sock);
  csp_socket_close(&sock);
  return status;
}
