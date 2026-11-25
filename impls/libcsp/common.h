/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_LIBCSP_COMMON_H_
#define WLB_LIBCSP_COMMON_H_

#include "envelope.h"
#include "wlb/wlb.h"

#include <arpa/inet.h>
#include <csp/csp.h>
#include <csp/interfaces/csp_if_udp.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
  WLB_CSP_SERVER_ADDR = 1,
  WLB_CSP_CLIENT_ADDR = 2,
  WLB_CSP_PORT_ADD = 10,
  WLB_CSP_PORT_ECHO = 11,
  WLB_CSP_PORT_SAMPLE = 12,
  WLB_CSP_PORT_REPLY = 13,
};

static inline void wlb_csp_put_i32(uint8_t *b, int32_t v) { put_le32(b, (uint32_t)v); }
static inline int32_t wlb_csp_get_i32(const uint8_t *b) { return (int32_t)get_le32(b); }

static void *wlb_csp_router_thread(void *arg) {
  (void)arg;
  while (wlb_running()) {
    csp_route_work();
  }
  return NULL;
}

static bool wlb_csp_init(uint16_t my_addr, const wlb_args_t *args) {
  static csp_iface_t iface;
  static csp_if_udp_conf_t udp_conf;
  static char host_buf[64];

  csp_conf.dedup = CSP_DEDUP_OFF;
  csp_init();

  memset(&iface, 0, sizeof iface);
  iface.addr = my_addr;
  iface.netmask = 8;
  iface.is_default = 1;

  memset(&udp_conf, 0, sizeof udp_conf);
  snprintf(host_buf, sizeof host_buf, "%s", args->host);
  udp_conf.host = host_buf;
  udp_conf.lport = (int)args->local_port;
  udp_conf.rport = (int)args->peer_port;

  csp_if_udp_init(&iface, &udp_conf);
  csp_iflist_check_dfl();

  /* csp_if_udp_init creates and binds its UDP socket asynchronously in a
   * detached thread. Wait until it is bound to local_port before signaling READY. */
  const volatile int *sock_ptr = &udp_conf.sockfd;
  bool bound = false;
  for (int i = 0; i < 4000; ++i) {
    const int s = *sock_ptr;
    if (s > 0) {
      struct sockaddr_in sin;
      socklen_t len = sizeof sin;
      if (getsockname(s, (struct sockaddr *)&sin, &len) == 0 &&
          ntohs(sin.sin_port) == args->local_port) {
        bound = true;
        break;
      }
    }
    usleep(500);
  }
  if (!bound) return false;

  pthread_t rt;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  const int rc = pthread_create(&rt, &attr, wlb_csp_router_thread, NULL);
  pthread_attr_destroy(&attr);
  return rc == 0;
}

#endif
