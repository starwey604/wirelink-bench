/* SPDX-License-Identifier: Apache-2.0 */
/* Wirelink device side: generated `server` node on the Wirelink UDP transport,
 * driven exactly like the tutorials (step / wait). */
#include "bench.h"
#include "udp_server.h"

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "wirelink", &args)) return 2;
  wl_udp_t *udp = NULL;
  const wl_udp_config_t config = {.bind_address = args.host, .bind_port = args.local_port,
                                  .peer_address = args.host, .peer_port = args.peer_port};
  if (wl_udp_open(&udp, &config, NULL) != WL_OK) return 1;
  if (server_bind(&node, wl_udp_transport(udp)) != WL_OK) {
    wl_udp_close(udp);
    return 1;
  }
  const int status = args.kind == WLB_TELEMETRY
                         ? wlb_run_publisher(&args, publish, poll_node, NULL)
                         : wlb_run_server(&args, poll_node, NULL);
  wlb_wl_close(&node.node);
  wl_udp_close(udp);
  return status;
}
