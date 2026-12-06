/* SPDX-License-Identifier: Apache-2.0 */
/* zenoh-pico host side: client TCP session issuing querier_get (RPC/Echo)
 * or subscribing on wlb/sample (Telemetry), bridging read-thread callbacks to
 * the single-threaded harness via mutex+condvar rings. */
#include "common.h"

#include <stdatomic.h>

/* ---- RPC completion ring ------------------------------------------------- */
#define ZP_RPC_RING_CAP 128U

typedef struct {
  uint8_t kind;
  bool ok;
  uint32_t slot;
  uint32_t seq;
  int32_t sum;
  uint32_t len;
  uint8_t data[WLB_MAX_PAYLOAD];
} rpc_item_t;

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  uint32_t head, tail, count;
  rpc_item_t items[ZP_RPC_RING_CAP];
} rpc_ring_t;

typedef struct {
  uint32_t slot;
  uint32_t seq;
  uint8_t kind;
  _Atomic bool in_use;
  _Atomic uint8_t done;
} call_slot_ctx_t;

static rpc_ring_t g_rpc_ring;
/* Reply delivery releases the harness slot. The query closure may live
 * longer (until Zenoh receives FINAL), so lease its context separately. */
static call_slot_ctx_t g_contexts[ZP_RPC_RING_CAP];
static z_owned_querier_t g_q_add, g_q_echo;

static void rpc_push(const rpc_item_t *item) {
  pthread_mutex_lock(&g_rpc_ring.mu);
  if (g_rpc_ring.count < ZP_RPC_RING_CAP) {
    g_rpc_ring.items[g_rpc_ring.tail] = *item;
    g_rpc_ring.tail = (g_rpc_ring.tail + 1U) % ZP_RPC_RING_CAP;
    ++g_rpc_ring.count;
    pthread_cond_signal(&g_rpc_ring.cv);
  }
  pthread_mutex_unlock(&g_rpc_ring.mu);
}

static void on_reply(z_loaned_reply_t *reply, void *arg) {
  call_slot_ctx_t *sc = arg;
  if (atomic_exchange_explicit(&sc->done, 1U, memory_order_relaxed) != 0U) return;

  rpc_item_t item = {.kind = sc->kind, .slot = sc->slot, .seq = sc->seq, .ok = false};
  if (z_reply_is_ok(reply)) {
    const z_loaned_sample_t *sample = z_reply_ok(reply);
    size_t len = 0;
    if (sc->kind == WLB_RPC) {
      uint8_t raw[4];
      if (wlb_zp_copy_bytes(z_sample_payload(sample), raw, sizeof raw, &len) && len == sizeof raw) {
        item.sum = wlb_zp_get_i32(raw);
        item.ok = true;
      }
    } else {
      if (wlb_zp_copy_bytes(z_sample_payload(sample), item.data, sizeof item.data, &len)) {
        item.len = (uint32_t)len;
        item.ok = true;
      }
    }
  }
  rpc_push(&item);
}

static void on_reply_drop(void *arg) {
  call_slot_ctx_t *sc = arg;
  if (atomic_exchange_explicit(&sc->done, 1U, memory_order_relaxed) == 0U) {
    const rpc_item_t item = {.kind = sc->kind, .slot = sc->slot, .seq = sc->seq, .ok = false};
    rpc_push(&item);
  }
  atomic_store_explicit(&sc->in_use, false, memory_order_release);
}

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  call_slot_ctx_t *sc = NULL;
  for (size_t i = 0; i < ZP_RPC_RING_CAP; ++i) {
    if (!atomic_load_explicit(&g_contexts[i].in_use, memory_order_acquire)) {
      sc = &g_contexts[i];
      break;
    }
  }
  if (!sc) return WLB_SUBMIT_WOULD_BLOCK;
  sc->slot = call->slot;
  sc->seq = call->seq;
  sc->kind = (uint8_t)call->kind;
  atomic_store_explicit(&sc->done, 0U, memory_order_relaxed);

  z_owned_bytes_t req_bytes;
  if (call->kind == WLB_RPC) {
    uint8_t buf[8];
    wlb_zp_put_i32(buf, call->a);
    wlb_zp_put_i32(buf + 4, call->b);
    if (z_bytes_copy_from_buf(&req_bytes, buf, sizeof buf) != Z_OK) return WLB_SUBMIT_WOULD_BLOCK;
  } else {
    if (z_bytes_copy_from_buf(&req_bytes, call->data, call->length) != Z_OK)
      return WLB_SUBMIT_WOULD_BLOCK;
  }

  z_querier_get_options_t opts;
  z_querier_get_options_default(&opts);
  opts.payload = z_move(req_bytes);

  atomic_store_explicit(&sc->in_use, true, memory_order_relaxed);
  z_owned_closure_reply_t cb;
  z_closure(&cb, on_reply, on_reply_drop, sc);

  const z_loaned_querier_t *q = call->kind == WLB_RPC ? z_loan(g_q_add) : z_loan(g_q_echo);
  const z_result_t res = z_querier_get(q, NULL, z_move(cb), &opts);
  if (res == Z_OK) return WLB_SUBMIT_OK;
  if (res == _Z_ERR_SYSTEM_OUT_OF_MEMORY) return WLB_SUBMIT_WOULD_BLOCK;
  return WLB_SUBMIT_ERROR;
}

static int rpc_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  pthread_mutex_lock(&g_rpc_ring.mu);
  if (g_rpc_ring.count == 0U && timeout_ms > 0 && wlb_running()) {
    const struct timespec ts = wlb_zp_deadline_ms(timeout_ms);
    pthread_cond_timedwait(&g_rpc_ring.cv, &g_rpc_ring.mu, &ts);
  }
  while (g_rpc_ring.count > 0U) {
    const rpc_item_t item = g_rpc_ring.items[g_rpc_ring.head];
    g_rpc_ring.head = (g_rpc_ring.head + 1U) % ZP_RPC_RING_CAP;
    --g_rpc_ring.count;
    pthread_mutex_unlock(&g_rpc_ring.mu);
    if (!item.ok)
      wlb_complete_fail(item.slot, item.seq);
    else if (item.kind == WLB_RPC)
      wlb_complete_add(item.slot, item.seq, item.sum);
    else
      wlb_complete_echo(item.slot, item.seq, item.data, item.len);
    pthread_mutex_lock(&g_rpc_ring.mu);
  }
  pthread_mutex_unlock(&g_rpc_ring.mu);
  return 0;
}

/* ---- Telemetry sample ring with blocking backpressure --------------------- */
#define ZP_SAMPLE_RING_CAP 256U

typedef struct {
  uint32_t seq;
  uint64_t t_ns;
  uint32_t len;
  uint8_t data[WLB_MAX_PAYLOAD];
} sample_item_t;

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv_not_empty;
  pthread_cond_t cv_not_full;
  bool closed;
  uint32_t head, tail, count;
  sample_item_t items[ZP_SAMPLE_RING_CAP];
} sample_ring_t;

static sample_ring_t g_sample_ring;

static void on_sample_msg(z_loaned_sample_t *sample, void *arg) {
  (void)arg;
  uint8_t raw[12 + WLB_MAX_PAYLOAD];
  size_t len = 0;
  if (!wlb_zp_copy_bytes(z_sample_payload(sample), raw, sizeof raw, &len) || len < 12U) return;

  pthread_mutex_lock(&g_sample_ring.mu);
  while (g_sample_ring.count == ZP_SAMPLE_RING_CAP && !g_sample_ring.closed)
    pthread_cond_wait(&g_sample_ring.cv_not_full, &g_sample_ring.mu);
  if (g_sample_ring.closed) {
    pthread_mutex_unlock(&g_sample_ring.mu);
    return;
  }
  sample_item_t *slot = &g_sample_ring.items[g_sample_ring.tail];
  slot->seq = get_le32(raw);
  slot->t_ns = get_le64(raw + 4);
  slot->len = (uint32_t)(len - 12U);
  if (slot->len > 0) memcpy(slot->data, raw + 12, slot->len);
  g_sample_ring.tail = (g_sample_ring.tail + 1U) % ZP_SAMPLE_RING_CAP;
  ++g_sample_ring.count;
  pthread_cond_signal(&g_sample_ring.cv_not_empty);
  pthread_mutex_unlock(&g_sample_ring.mu);
}

typedef struct {
  char locator[96];
  bool connected;
  z_owned_session_t session;
  z_owned_subscriber_t sub;
} sub_ctx_t;

static int sample_poll(void *ctx, int timeout_ms) {
  sub_ctx_t *sc = ctx;
  if (!sc->connected) {
    if (!wlb_zp_open(&sc->session, sc->locator, NULL)) return -1;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, WLB_ZP_KE_SAMPLE);
    z_owned_closure_sample_t cb;
    z_closure(&cb, on_sample_msg, NULL, NULL);
    if (z_declare_subscriber(z_loan(sc->session), &sc->sub, z_loan(ke), z_move(cb), NULL) !=
        Z_OK) {
      z_drop(z_move(sc->session));
      return -1;
    }
    sc->connected = true;
  }
  pthread_mutex_lock(&g_sample_ring.mu);
  if (g_sample_ring.count == 0U && timeout_ms > 0 && wlb_running()) {
    const struct timespec ts = wlb_zp_deadline_ms(timeout_ms);
    pthread_cond_timedwait(&g_sample_ring.cv_not_empty, &g_sample_ring.mu, &ts);
  }
  while (g_sample_ring.count > 0U) {
    const sample_item_t item = g_sample_ring.items[g_sample_ring.head];
    g_sample_ring.head = (g_sample_ring.head + 1U) % ZP_SAMPLE_RING_CAP;
    --g_sample_ring.count;
    pthread_cond_signal(&g_sample_ring.cv_not_full);
    pthread_mutex_unlock(&g_sample_ring.mu);
    wlb_on_sample(item.seq, item.t_ns, item.data, item.len);
    pthread_mutex_lock(&g_sample_ring.mu);
  }
  pthread_mutex_unlock(&g_sample_ring.mu);
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "zenoh_pico", &args)) return 2;

  char locator[96];
  z_owned_session_t session;
  int status = 1;

  if (args.kind == WLB_TELEMETRY) {
    pthread_mutex_init(&g_sample_ring.mu, NULL);
    wlb_zp_cond_init_monotonic(&g_sample_ring.cv_not_empty);
    pthread_cond_init(&g_sample_ring.cv_not_full, NULL);
    g_sample_ring.closed = false;
    g_sample_ring.head = 0U;
    g_sample_ring.tail = 0U;
    g_sample_ring.count = 0U;

    sub_ctx_t sctx = {.connected = false};
    snprintf(sctx.locator, sizeof sctx.locator, "tcp/%s:%u", args.host, args.peer_port);
    status = wlb_run_subscriber(&args, sample_poll, &sctx);

    pthread_mutex_lock(&g_sample_ring.mu);
    g_sample_ring.closed = true;
    pthread_cond_broadcast(&g_sample_ring.cv_not_full);
    pthread_mutex_unlock(&g_sample_ring.mu);

    if (sctx.connected) {
      z_drop(z_move(sctx.sub));
      z_drop(z_move(sctx.session));
    }
    pthread_cond_destroy(&g_sample_ring.cv_not_full);
    pthread_cond_destroy(&g_sample_ring.cv_not_empty);
    pthread_mutex_destroy(&g_sample_ring.mu);
    return status;
  }

  wlb_install_signals();
  pthread_mutex_init(&g_rpc_ring.mu, NULL);
  wlb_zp_cond_init_monotonic(&g_rpc_ring.cv);

  snprintf(locator, sizeof locator, "tcp/%s:%u", args.host, args.peer_port);
  if (!wlb_zp_open(&session, locator, NULL)) return 1;

  z_view_keyexpr_t ke_add, ke_echo;
  z_view_keyexpr_from_str_unchecked(&ke_add, WLB_ZP_KE_ADD);
  z_view_keyexpr_from_str_unchecked(&ke_echo, WLB_ZP_KE_ECHO);

  z_querier_options_t qopts;
  z_querier_options_default(&qopts);
  qopts.timeout_ms = args.timeout_ms;
  if (z_declare_querier(z_loan(session), &g_q_add, z_loan(ke_add), &qopts) != Z_OK) {
    z_drop(z_move(session));
    return 1;
  }
  if (z_declare_querier(z_loan(session), &g_q_echo, z_loan(ke_echo), &qopts) != Z_OK) {
    z_drop(z_move(g_q_add));
    z_drop(z_move(session));
    return 1;
  }

  bool matched = false;
  for (int i = 0; i < 5000; ++i) {
    z_matching_status_t ma = {0}, me = {0};
    if (z_querier_get_matching_status(z_loan(g_q_add), &ma) == Z_OK &&
        z_querier_get_matching_status(z_loan(g_q_echo), &me) == Z_OK &&
        ma.matching && me.matching) {
      matched = true;
      break;
    }
    z_sleep_ms(1);
  }
  if (matched) {
    const wlb_client_ops_t ops = {submit, rpc_poll};
    status = wlb_run_client(&args, &ops, NULL);
  }
  z_drop(z_move(g_q_echo));
  z_drop(z_move(g_q_add));
  z_drop(z_move(session));
  pthread_cond_destroy(&g_rpc_ring.cv);
  pthread_mutex_destroy(&g_rpc_ring.mu);
  return status;
}
