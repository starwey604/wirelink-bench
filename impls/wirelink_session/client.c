/* SPDX-License-Identifier: Apache-2.0 */
/* Wirelink host side: generated `client` node; one call per harness slot,
 * the slot/seq pair travels in the `_ex` user pointer. */
#include "bench_session.h"
#include "udp_client.h"

#include "session_poll.h"

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "wirelink_session", &args)) return 2;
  call_timeout_ms = args.timeout_ms;
  wl_udp_t *udp = NULL;
  const wl_udp_config_t config = {.bind_address = args.host, .bind_port = args.local_port,
                                  .peer_address = args.host, .peer_port = args.peer_port};
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return 1;
  if (client_bind(&node, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return 1;
  }
  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, poll_node, NULL);
  } else if (wait_session(&node.node, WL_SESSION_ACTIVE, args.timeout_ms) < 0) {
    status = 1;
  } else {
    const wlb_client_ops_t ops = {submit, poll_node};
    status = wlb_run_client(&args, &ops, NULL);
  }
  close_session(&node.node, 20);
  wlb_wl_close(&node.node);
  wl_udp_close(udp);
  return status;
}
