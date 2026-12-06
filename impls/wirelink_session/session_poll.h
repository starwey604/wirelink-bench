/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "wl_poll.h"

static inline int wait_session(wl_node_t *node, uint8_t state, uint32_t budget_ms) {
  const uint32_t start = wlb_now_ms();
  while (wl_node_session_state(node) != state) {
    if (wlb_now_ms() - start >= budget_ms || wlb_wl_poll(node, 1) < 0) return -1;
  }
  return 0;
}

static inline void close_session(wl_node_t *node, uint32_t budget_ms) {
  if (wl_node_session_close(node) == WL_OK) (void)wait_session(node, WL_SESSION_IDLE, budget_ms);
}
