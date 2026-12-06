/* SPDX-License-Identifier: Apache-2.0 */
#include "../libcsp/common.h"
#include "csp_rdp_server.h"
#include <sched.h>

static csp_conn_t *conn;

static int serve_poll(void *ctx, int timeout_ms) {
  if (!conn) conn = csp_accept(ctx, timeout_ms);
  if (conn) {
    for (csp_packet_t *pkt = csp_read(conn, timeout_ms); pkt; pkt = csp_read(conn, 0)) {
      if (rdp_reply(conn, pkt, WLB_MAX_PAYLOAD)) wlb_note_event();
    }
    if (!csp_conn_is_active(conn)) {
      csp_close(conn);
      conn = NULL;
    }
  }
  return 0;
}

static int publish(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  if (length > WLB_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  csp_packet_t *pkt = csp_buffer_get(0);
  if (!pkt) return WLB_SUBMIT_WOULD_BLOCK;
  put_le32(pkt->data, seq);
  put_le64(pkt->data + 4, t_ns);
  memcpy(pkt->data + 12, data, length);
  pkt->length = (uint16_t)(12 + length);
  csp_send(ctx, pkt);
  return WLB_SUBMIT_OK;
}

static int publish_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  if (timeout_ms > 0) usleep(1000);
  else sched_yield();
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "libcsp_rdp", &args)) return 2;
  if (!wlb_csp_init(WLB_CSP_SERVER_ADDR, &args)) return 1;
  csp_rdp_set_opt(24, 2000, 500, 0, 50, 2);
  int status;
  if (args.kind == WLB_TELEMETRY) {
    conn = csp_connect(CSP_PRIO_NORM, WLB_CSP_CLIENT_ADDR, WLB_CSP_PORT_SAMPLE, 2000,
                       CSP_O_RDP | CSP_O_CRC32);
    if (!conn) return 1;
    status = wlb_run_publisher(&args, publish, publish_poll, conn);
  } else {
    csp_socket_t sock = {.opts = CSP_SO_RDPREQ | CSP_SO_CRC32REQ};
    if (csp_bind(&sock, CSP_ANY) != CSP_ERR_NONE || csp_listen(&sock, 1) != CSP_ERR_NONE) return 1;
    status = wlb_run_server(&args, serve_poll, &sock);
    csp_socket_close(&sock);
  }
  csp_close(conn);
  return status;
}
