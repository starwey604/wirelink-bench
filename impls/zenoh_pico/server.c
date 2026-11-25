/* SPDX-License-Identifier: Apache-2.0 */
/* zenoh-pico device side: peer TCP session serving queryables (RPC/Echo)
 * or publishing on wlb/sample (Telemetry). */
#include "common.h"

#include <poll.h>
#include <stdatomic.h>
#include <sys/socket.h>

/* Workaround for zenoh-pico 1.10.2 peer TCP bug: accepted peer sockets are
 * set O_NONBLOCK (accept.c:129), while _z_tcp_posix_write calls send() once
 * without retrying EAGAIN or short writes (link.c:219 abandons the remaining
 * bytes and corrupts the TCP framing stream). Wait for POLLOUT and complete
 * the full frame send here so zenoh-pico stays unmodified under deps/. */
ssize_t __real_send(int fd, const void *buf, size_t len, int flags);
ssize_t __wrap_send(int fd, const void *buf, size_t len, int flags) {
  const uint8_t *p = buf;
  size_t sent = 0;
  while (sent < len) {
    const ssize_t n = __real_send(fd, p + sent, len - sent, flags);
    if (n > 0) {
      sent += (size_t)n;
      if (sent == len) return (ssize_t)sent;
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!wlb_running()) {
        errno = EAGAIN;
        return sent > 0 ? (ssize_t)sent : -1;
      }
      struct pollfd pfd = {.fd = fd, .events = POLLOUT};
      (void)poll(&pfd, 1, 50);
      continue;
    }
    return sent > 0 ? (ssize_t)sent : n;
  }
  return (ssize_t)sent;
}

static _Atomic uint64_t g_pending_events = 0;

static void on_add_query(z_loaned_query_t *query, void *ctx) {
  (void)ctx;
  uint8_t req[8];
  size_t len = 0;
  const z_loaned_bytes_t *payload = z_query_payload(query);
  if (payload == NULL || !wlb_zp_copy_bytes(payload, req, sizeof req, &len) || len != sizeof req)
    return;
  uint8_t rep[4];
  wlb_zp_put_i32(rep, wlb_zp_get_i32(req) + wlb_zp_get_i32(req + 4));
  z_owned_bytes_t rep_bytes;
  if (z_bytes_copy_from_buf(&rep_bytes, rep, sizeof rep) == Z_OK) {
    z_query_reply(query, z_query_keyexpr(query), z_move(rep_bytes), NULL);
    atomic_fetch_add_explicit(&g_pending_events, 1, memory_order_relaxed);
  }
}

static void on_echo_query(z_loaned_query_t *query, void *ctx) {
  (void)ctx;
  uint8_t buf[WLB_MAX_PAYLOAD];
  size_t len = 0;
  const z_loaned_bytes_t *payload = z_query_payload(query);
  if (payload == NULL || !wlb_zp_copy_bytes(payload, buf, sizeof buf, &len)) return;
  z_owned_bytes_t rep_bytes;
  if (z_bytes_copy_from_buf(&rep_bytes, buf, len) == Z_OK) {
    z_query_reply(query, z_query_keyexpr(query), z_move(rep_bytes), NULL);
    atomic_fetch_add_explicit(&g_pending_events, 1, memory_order_relaxed);
  }
}

static int serve_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  uint64_t n = atomic_exchange_explicit(&g_pending_events, 0, memory_order_relaxed);
  if (n == 0 && timeout_ms > 0 && wlb_running()) {
    const int step = timeout_ms > 10 ? 10 : timeout_ms;
    poll(NULL, 0, step);
    n = atomic_exchange_explicit(&g_pending_events, 0, memory_order_relaxed);
  }
  while (n-- > 0) wlb_note_event();
  return 0;
}

typedef struct {
  z_owned_publisher_t pub;
} pub_ctx_t;

static int publish(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  pub_ctx_t *pc = ctx;
  uint8_t buf[12 + WLB_MAX_PAYLOAD];
  if (length > WLB_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  put_le32(buf, seq);
  put_le64(buf + 4, t_ns);
  if (length > 0) memcpy(buf + 12, data, length);
  z_owned_bytes_t payload;
  if (z_bytes_copy_from_buf(&payload, buf, 12U + length) != Z_OK) return WLB_SUBMIT_WOULD_BLOCK;
  const z_result_t res = z_publisher_put(z_loan(pc->pub), z_move(payload), NULL);
  if (res == Z_OK) return WLB_SUBMIT_OK;
  if (res == _Z_ERR_SYSTEM_OUT_OF_MEMORY) return WLB_SUBMIT_WOULD_BLOCK;
  return WLB_SUBMIT_ERROR;
}

static int publish_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  if (timeout_ms > 0 && wlb_running()) usleep(1000);
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "zenoh_pico", &args)) return 2;

  char locator[96];
  z_owned_session_t session;
  int status = 1;

  if (args.kind == WLB_TELEMETRY) {
    wlb_install_signals();
    snprintf(locator, sizeof locator, "tcp/%s:%u", args.host, args.local_port);
    if (!wlb_zp_open(&session, NULL, locator)) return 1;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, WLB_ZP_KE_SAMPLE);
    pub_ctx_t pc;
    z_publisher_options_t popts;
    z_publisher_options_default(&popts);
    popts.congestion_control = Z_CONGESTION_CONTROL_BLOCK;
    popts.is_express = true;
    if (z_declare_publisher(z_loan(session), &pc.pub, z_loan(ke), &popts) != Z_OK) {
      z_drop(z_move(session));
      return 1;
    }
    bool matched = false;
    for (int i = 0; i < 5000 && wlb_running(); ++i) {
      z_matching_status_t ms = {0};
      if (z_publisher_get_matching_status(z_loan(pc.pub), &ms) == Z_OK && ms.matching) {
        matched = true;
        break;
      }
      z_sleep_ms(1);
    }
    if (matched) status = wlb_run_publisher(&args, publish, publish_poll, &pc);
    z_drop(z_move(pc.pub));
    z_drop(z_move(session));
    return status;
  }

  snprintf(locator, sizeof locator, "tcp/%s:%u", args.host, args.local_port);
  if (!wlb_zp_open(&session, NULL, locator)) return 1;

  z_view_keyexpr_t ke_add, ke_echo;
  z_view_keyexpr_from_str_unchecked(&ke_add, WLB_ZP_KE_ADD);
  z_view_keyexpr_from_str_unchecked(&ke_echo, WLB_ZP_KE_ECHO);

  z_owned_closure_query_t cb_add, cb_echo;
  z_closure(&cb_add, on_add_query, NULL, NULL);
  z_closure(&cb_echo, on_echo_query, NULL, NULL);

  z_owned_queryable_t q_add, q_echo;
  if (z_declare_queryable(z_loan(session), &q_add, z_loan(ke_add), z_move(cb_add), NULL) != Z_OK) {
    z_drop(z_move(session));
    return 1;
  }
  if (z_declare_queryable(z_loan(session), &q_echo, z_loan(ke_echo), z_move(cb_echo), NULL) != Z_OK) {
    z_drop(z_move(q_add));
    z_drop(z_move(session));
    return 1;
  }

  status = wlb_run_server(&args, serve_poll, NULL);
  z_drop(z_move(q_echo));
  z_drop(z_move(q_add));
  z_drop(z_move(session));
  return status;
}
