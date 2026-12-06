/* SPDX-License-Identifier: Apache-2.0 */
#include "csp_bench.h"
#include "csp_cdc_link.h"
#include "tty_host.h"
#include "wlb/wlb.h"

#include <csp/csp.h>
#include <csp/interfaces/csp_if_kiss.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>


static int g_fd = -1;
static atomic_bool g_stop = false;
static csp_iface_t g_iface;
static csp_kiss_interface_data_t g_kiss_data;
static uint8_t g_kiss_tx_buf[4608];
static size_t g_kiss_tx_len;
static bool g_kiss_in_frame;

static int kiss_cdc_tx(void *driver_data, const uint8_t *data, size_t len) {
  (void)driver_data;
  if (g_fd < 0 || len == 0U) return CSP_ERR_TX;
  if (g_kiss_tx_len + len > sizeof(g_kiss_tx_buf)) {
    if (wlb_tty_write_all(g_fd, g_kiss_tx_buf, g_kiss_tx_len, 2000) != 0) {
      g_kiss_tx_len = 0U;
      g_kiss_in_frame = false;
      return CSP_ERR_TX;
    }
    g_kiss_tx_len = 0U;
  }
  memcpy(g_kiss_tx_buf + g_kiss_tx_len, data, len);
  g_kiss_tx_len += len;
  if (len == 2U && data[0] == 0xC0U) {
    g_kiss_in_frame = true;
  } else if (g_kiss_in_frame && len == 1U && data[0] == 0xC0U) {
    const int rc = wlb_tty_write_all(g_fd, g_kiss_tx_buf, g_kiss_tx_len, 2000);
    g_kiss_tx_len = 0U;
    g_kiss_in_frame = false;
    if (rc != 0) return CSP_ERR_TX;
  }
  return CSP_ERR_NONE;
}

static void *router_thread(void *arg) {
  (void)arg;
  while (!atomic_load(&g_stop) && wlb_running()) {
    (void)csp_route_work();
  }
  return NULL;
}

static void *rx_thread(void *arg) {
  (void)arg;
  uint8_t buf[512];
  while (!atomic_load(&g_stop) && wlb_running()) {
    const long n = wlb_tty_read(g_fd, buf, sizeof(buf), 20);
    if (n < 0) break;
    if (n > 0) csp_kiss_rx(&g_iface, buf, (size_t)n, NULL);
  }
  return NULL;
}

static pthread_t router_tid, rx_tid;

int csp_cdc_open(const char *device) {
  g_fd = wlb_tty_open(device);
  if (g_fd < 0) return 1;

  csp_conf.dedup = CSP_DEDUP_OFF;
  csp_init();

  memset(&g_kiss_data, 0, sizeof(g_kiss_data));
  g_kiss_data.tx_func = kiss_cdc_tx;

  memset(&g_iface, 0, sizeof(g_iface));
  g_iface.name = CSP_IF_KISS_DEFAULT_NAME;
  g_iface.addr = WLB_CSP_CLIENT_ADDR;
  g_iface.netmask = 8;
  g_iface.is_default = 1;
  g_iface.driver_data = &g_iface;
  g_iface.interface_data = &g_kiss_data;
  csp_kiss_add_interface(&g_iface);
  csp_iflist_check_dfl();

  if (pthread_create(&router_tid, NULL, router_thread, NULL) != 0) {
    wlb_tty_close(g_fd);
    return 1;
  }
  if (pthread_create(&rx_tid, NULL, rx_thread, NULL) != 0) {
    atomic_store(&g_stop, true);
    pthread_join(router_tid, NULL);
    wlb_tty_close(g_fd);
    return 1;
  }
  return 0;
}

void csp_cdc_close(void) {
  atomic_store(&g_stop, true);
  pthread_join(rx_tid, NULL);
  pthread_join(router_tid, NULL);
  wlb_tty_close(g_fd);
}
