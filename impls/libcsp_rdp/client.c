/* SPDX-License-Identifier: Apache-2.0 */
#include "../libcsp/common.h"
#include "client_loop.h"

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "libcsp_rdp", &args)) return 2;
  if (!wlb_csp_init(WLB_CSP_CLIENT_ADDR, &args)) return 1;
  csp_rdp_set_opt(24, 2000, 500, 0, 50, 2);
  return run_rdp_client(&args, CSP_O_RDP | CSP_O_CRC32);
}
