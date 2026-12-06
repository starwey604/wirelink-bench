/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "csp_bench.h"
#include "envelope.h"
#include <csp/csp.h>
#include <string.h>

/* Keep the same packet allocation and copy costs as the connectionless server. */
static inline bool rdp_reply(csp_conn_t *conn, csp_packet_t *req, size_t max_payload) {
  const int port = csp_conn_dport(conn);
  bool valid = (port == WLB_CSP_PORT_ADD && req->length == 12) ||
               (port == WLB_CSP_PORT_ECHO && req->length >= 4 && req->length - 4U <= max_payload);
  csp_packet_t *rep = valid ? csp_buffer_get(0) : NULL;
  if (rep) {
    if (port == WLB_CSP_PORT_ADD) {
      put_le32(rep->data, get_le32(req->data));
      put_le32(rep->data + 4, get_le32(req->data + 4) + get_le32(req->data + 8));
      rep->length = 8;
    } else {
      memcpy(rep->data, req->data, req->length);
      rep->length = req->length;
    }
    csp_send(conn, rep);
  }
  csp_buffer_free(req);
  return rep != NULL;
}
