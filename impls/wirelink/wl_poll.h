/* SPDX-License-Identifier: Apache-2.0 */
/* Owner-loop glue shared by both Wirelink roles. */
#ifndef WLB_WL_POLL_H_
#define WLB_WL_POLL_H_
#include "wlb/wlb.h"

#include <time.h>
#include <wirelink/node.h>

static inline int wlb_wl_submit_result(wl_err_t error) {
  if (error == WL_OK) return WLB_SUBMIT_OK;
  if (error == WL_ERR_WOULD_BLOCK || error == WL_ERR_BUSY) return WLB_SUBMIT_WOULD_BLOCK;
  return WLB_SUBMIT_ERROR;
}

static inline wl_time_ms_t wlb_wl_clock_now(void *user_data) {
  (void)user_data;
  return wlb_now_ms();
}

/* The default owner loop: wl_node_poll waits (returning at once when the node
 * is already runnable, e.g. a call was just submitted) and then steps once. */
static inline int wlb_wl_poll(wl_node_t *node, int timeout_ms) {
  const wl_clock_t clock = {wlb_wl_clock_now, NULL};
  return wl_node_poll(node, clock, timeout_ms > 0 ? (uint32_t)timeout_ms : 0U) == WL_OK ? 0 : -1;
}

static inline void wlb_wl_close(wl_node_t *node) {
  const struct timespec pause = {0, 1000000L};
  for (int attempt = 0; attempt < 2000; ++attempt) {
    const wl_err_t error = wl_node_close(node, wlb_now_ms());
    if (error == WL_OK && wl_node_quiescent(node)) return;
    if (error != WL_OK && error != WL_ERR_WOULD_BLOCK && error != WL_ERR_BUSY) return;
    nanosleep(&pause, NULL);
  }
}

#endif
