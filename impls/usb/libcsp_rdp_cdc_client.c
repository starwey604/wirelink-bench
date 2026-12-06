/* SPDX-License-Identifier: Apache-2.0 */
#include "csp_cdc_link.h"
#include "../libcsp_rdp/client_loop.h"

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "libcsp_rdp_cdc", &args)) return 2;
  if (csp_cdc_open(args.device)) return 1;
  csp_rdp_set_opt(8, 10000, 3000, 0, 100, 2);
  const int status = run_rdp_client(&args, CSP_O_RDP);
  csp_cdc_close();
  return status;
}
