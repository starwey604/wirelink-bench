/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_ZENOH_PICO_COMMON_H_
#define WLB_ZENOH_PICO_COMMON_H_

#include "envelope.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zenoh-pico.h>

#define WLB_ZP_KE_ADD "wlb/add"
#define WLB_ZP_KE_ECHO "wlb/echo"
#define WLB_ZP_KE_SAMPLE "wlb/sample"

static inline void wlb_zp_put_i32(uint8_t *b, int32_t v) { put_le32(b, (uint32_t)v); }
static inline int32_t wlb_zp_get_i32(const uint8_t *b) { return (int32_t)get_le32(b); }

static inline bool wlb_zp_copy_bytes(const z_loaned_bytes_t *bytes, uint8_t *dst, size_t cap,
                                     size_t *out_len) {
  z_owned_slice_t slice;
  if (z_bytes_to_slice(bytes, &slice) != Z_OK) return false;
  const size_t len = z_slice_len(z_loan(slice));
  if (len > cap) {
    z_drop(z_move(slice));
    return false;
  }
  if (len > 0) memcpy(dst, z_slice_data(z_loan(slice)), len);
  *out_len = len;
  z_drop(z_move(slice));
  return true;
}

static inline bool wlb_zp_open(z_owned_session_t *session, const char *connect_locator,
                               const char *listen_locator) {
  const int max_tries = connect_locator != NULL ? 2000 : 1;
  for (int i = 0; i < max_tries && wlb_running(); ++i) {
    z_owned_config_t cfg;
    z_config_default(&cfg);
    if (listen_locator != NULL) {
      zp_config_insert(z_loan_mut(cfg), Z_CONFIG_MODE_KEY, Z_CONFIG_MODE_PEER);
      zp_config_insert(z_loan_mut(cfg), Z_CONFIG_LISTEN_KEY, listen_locator);
    } else {
      zp_config_insert(z_loan_mut(cfg), Z_CONFIG_MODE_KEY, Z_CONFIG_MODE_CLIENT);
      zp_config_insert(z_loan_mut(cfg), Z_CONFIG_CONNECT_KEY, connect_locator);
      zp_config_insert(z_loan_mut(cfg), Z_CONFIG_CONNECT_EXIT_ON_FAILURE_KEY, "true");
      zp_config_insert(z_loan_mut(cfg), Z_CONFIG_CONNECT_TIMEOUT_KEY, "0");
    }
    if (z_open(session, z_move(cfg), NULL) == Z_OK) return true;
    usleep(1000);
  }
  return false;
}

static inline int wlb_zp_cond_init_monotonic(pthread_cond_t *cv) {
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  const int rc = pthread_cond_init(cv, &attr);
  pthread_condattr_destroy(&attr);
  return rc;
}

static inline struct timespec wlb_zp_deadline_ms(int timeout_ms) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_sec += timeout_ms / 1000;
  ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ++ts.tv_sec;
    ts.tv_nsec -= 1000000000L;
  }
  return ts;
}

#endif
