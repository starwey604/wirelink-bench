/* SPDX-License-Identifier: Apache-2.0 */
#include "envelope.h"
#include "tty_host.h"
#include "wlb/wlb.h"

#include <csp/csp.h>
#include <csp/interfaces/csp_if_kiss.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

enum {
  WLB_CSP_SERVER_ADDR = 1,
  WLB_CSP_CLIENT_ADDR = 2,
  WLB_CSP_PORT_ADD = 10,
  WLB_CSP_PORT_ECHO = 11,
  WLB_CSP_PORT_SAMPLE = 12,
  WLB_CSP_PORT_REPLY = 13,
};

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

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  csp_packet_t *pkt = csp_buffer_get(0);
  if (pkt == NULL) return WLB_SUBMIT_WOULD_BLOCK;
  if (call->kind == WLB_RPC) {
    put_le32(pkt->data, call->seq);
    put_le32(pkt->data + 4, (uint32_t)call->a);
    put_le32(pkt->data + 8, (uint32_t)call->b);
    pkt->length = 12U;
    csp_sendto(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, WLB_CSP_PORT_ADD, WLB_CSP_PORT_REPLY,
               CSP_O_NONE, pkt);
    return WLB_SUBMIT_OK;
  }
  if (call->length > WLB_MAX_PAYLOAD) {
    csp_buffer_free(pkt);
    return WLB_SUBMIT_ERROR;
  }
  put_le32(pkt->data, call->seq);
  if (call->length > 0U) memcpy(pkt->data + 4, call->data, call->length);
  pkt->length = (uint16_t)(4U + call->length);
  csp_sendto(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, WLB_CSP_PORT_ECHO, WLB_CSP_PORT_REPLY,
             CSP_O_NONE, pkt);
  return WLB_SUBMIT_OK;
}

static void handle_packet(csp_packet_t *pkt) {
  if (pkt->id.dport == WLB_CSP_PORT_SAMPLE) {
    if (pkt->length >= 12U) {
      const uint32_t seq = get_le32(pkt->data);
      const uint64_t t_ns = get_le64(pkt->data + 4);
      wlb_on_sample(seq, t_ns, pkt->data + 12, (size_t)(pkt->length - 12U));
    }
    csp_buffer_free(pkt);
    return;
  }
  if (pkt->length >= 4U) {
    const uint32_t seq = get_le32(pkt->data);
    const int slot = wlb_slot_of(seq);
    if (slot >= 0) {
      if (pkt->id.sport == WLB_CSP_PORT_ADD && pkt->length == 8U) {
        wlb_complete_add((uint32_t)slot, seq, (int32_t)get_le32(pkt->data + 4));
      } else if (pkt->id.sport == WLB_CSP_PORT_ECHO) {
        wlb_complete_echo((uint32_t)slot, seq, pkt->data + 4, (size_t)(pkt->length - 4U));
      } else {
        wlb_complete_fail((uint32_t)slot, seq);
      }
    }
  }
  csp_buffer_free(pkt);
}

static int client_poll(void *ctx, int timeout_ms) {
  csp_socket_t *sock = ctx;
  csp_packet_t *pkt = csp_recvfrom(sock, timeout_ms > 0 ? (uint32_t)timeout_ms : 0U);
  while (pkt != NULL) {
    handle_packet(pkt);
    pkt = csp_recvfrom(sock, 0U);
  }
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "libcsp_cdc", &args)) return 2;
  g_fd = wlb_tty_open(args.device);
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

  const uint8_t port = args.kind == WLB_MIXED ? CSP_ANY :
      (args.kind == WLB_TELEMETRY ? WLB_CSP_PORT_SAMPLE : WLB_CSP_PORT_REPLY);
  csp_socket_t sock = {.opts = CSP_SO_CONN_LESS};
  if (csp_bind(&sock, port) != CSP_ERR_NONE || csp_listen(&sock, 0) != CSP_ERR_NONE) {
    wlb_tty_close(g_fd);
    return 1;
  }

  pthread_t rt_tid, rx_tid;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  (void)pthread_create(&rt_tid, &attr, router_thread, NULL);
  pthread_attr_destroy(&attr);
  if (pthread_create(&rx_tid, NULL, rx_thread, NULL) != 0) {
    wlb_tty_close(g_fd);
    return 1;
  }

  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, client_poll, &sock);
  } else {
    const wlb_client_ops_t ops = {submit, client_poll};
    status = wlb_run_client(&args, &ops, &sock);
  }

  atomic_store(&g_stop, true);
  (void)pthread_join(rx_tid, NULL);
  csp_socket_close(&sock);
  wlb_tty_close(g_fd);
  return status;
}
