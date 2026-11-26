/* SPDX-License-Identifier: Apache-2.0 */
#include "fault.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/console/console.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

#if defined(CONFIG_WLB_FW_IMPL_WIRELINK_USB_BULK)
#include "wirelink/zephyr/usb_bulk.h"

wl_err_t wlb_fw_usb_pre_init(void);
#elif defined(CONFIG_WLB_FW_TRANSPORT_USB)
#include <sample_usbd.h>
#include <zephyr/usb/usbd.h>

static void usb_msg_cb(struct usbd_context *context, const struct usbd_msg *message) {
  if (usbd_can_detect_vbus(context) && message->type == USBD_MSG_VBUS_READY) {
    (void)usbd_enable(context);
  }
  if (usbd_can_detect_vbus(context) && message->type == USBD_MSG_VBUS_REMOVED) {
    (void)usbd_disable(context);
  }
}
#endif

#if !defined(CONFIG_WLB_FW_IMPL_EMPTY) && !defined(CONFIG_WLB_FW_IMPL_EMPTY_USB)

#if DT_HAS_ALIAS(bench_uart)
static const struct device *const g_bench_uart = DEVICE_DT_GET(DT_ALIAS(bench_uart));
#else
static const struct device *const g_bench_uart = NULL;
#endif

static atomic_t g_stop_requested = ATOMIC_INIT(0);
static uint64_t g_events;
static uint32_t g_case_timeout_ms = 2000U;

uint32_t wlb_now_ms(void) { return k_uptime_get_32(); }
uint32_t wlb_timeout_ms(void) { return g_case_timeout_ms; }
bool wlb_stop_requested(void) { return atomic_get(&g_stop_requested) != 0; }
uint64_t wlb_events(void) { return g_events; }
void wlb_note_event(void) { ++g_events; }

static uint64_t now_ns(void) {
  return (uint64_t)k_ticks_to_ns_floor64(k_uptime_ticks());
}

static uint8_t pattern(uint32_t seq, size_t index) {
  return (uint8_t)((seq * 131U) ^ (uint32_t)(index * 7U) ^ (uint32_t)(index >> 8));
}

void wlb_fill(uint8_t *data, size_t length, uint32_t seq) {
  for (size_t i = 0U; i < length; ++i) data[i] = pattern(seq, i);
}

bool wlb_check(const uint8_t *data, size_t length, uint32_t seq) {
  for (size_t i = 0U; i < length; ++i) {
    if (data[i] != pattern(seq, i)) return false;
  }
  return true;
}

void wlb_add_operands(uint32_t seq, int32_t *a, int32_t *b) {
  *a = (int32_t)(seq & 0x00FFFFFFU);
  *b = (int32_t)(seq % 1000U) - 500;
}

static const char *kind_name(wlb_kind_t kind) {
  switch (kind) {
    case WLB_RPC: return "rpc";
    case WLB_ECHO: return "echo";
    case WLB_FLIP: return "flip";
    case WLB_DROP: return "drop";
    case WLB_INSERT: return "insert";
    case WLB_MIXED: return "mixed";
    default: return "telemetry";
  }
}

static void print_us_as_s(uint64_t us) {
  printk("%" PRIu64 ".%06u", us / 1000000ULL, (unsigned)(us % 1000000ULL));
}

static void print_u64_div_1e4(uint64_t scaled) {
  printk("%" PRIu64 ".%04u", scaled / 10000ULL, (unsigned)(scaled % 10000ULL));
}

static void print_rate(uint64_t ops, uint64_t elapsed_ns) {
  if (elapsed_ns == 0ULL) {
    printk("0.0");
    return;
  }
  uint64_t rate_x10 = (ops * 10000000000ULL) / elapsed_ns;
  printk("%" PRIu64 ".%01u", rate_x10 / 10ULL, (unsigned)(rate_x10 % 10ULL));
}

#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
/* ---- Cycle latency recorder & CPU stats ---------------------------------- */
static uint32_t g_lat_cyc[WLB_FW_MAX_LAT_SAMPLES];
static size_t g_lat_n;

static void rec_reset(void) { g_lat_n = 0U; }

static void rec_add_cyc(uint32_t cycles) {
  if (g_lat_n < WLB_FW_MAX_LAT_SAMPLES) g_lat_cyc[g_lat_n++] = cycles;
}

static void sift_down(uint32_t *a, size_t n, size_t root) {
  for (;;) {
    size_t child = root * 2U + 1U;
    if (child >= n) break;
    if (child + 1U < n && a[child + 1U] > a[child]) ++child;
    if (a[root] >= a[child]) break;
    uint32_t tmp = a[root];
    a[root] = a[child];
    a[child] = tmp;
    root = child;
  }
}

static void sort_u32(uint32_t *a, size_t n) {
  if (n < 2U) return;
  for (size_t i = n / 2U; i > 0U; --i) sift_down(a, n, i - 1U);
  for (size_t end = n - 1U; end > 0U; --end) {
    uint32_t tmp = a[0];
    a[0] = a[end];
    a[end] = tmp;
    sift_down(a, end, 0U);
  }
}

static uint64_t pct_ns(double q) {
  if (g_lat_n == 0U) return 0ULL;
  size_t index = (size_t)(q * (double)g_lat_n + 0.999999);
  if (index > 0U) --index;
  if (index >= g_lat_n) index = g_lat_n - 1U;
  return (uint64_t)k_cyc_to_ns_floor64(g_lat_cyc[index]);
}

static void print_ns_as_us(uint64_t ns) {
  printk("%" PRIu64 ".%03u", ns / 1000ULL, (unsigned)(ns % 1000ULL));
}

static void print_latency(const char *lat_kind) {
  sort_u32(g_lat_cyc, g_lat_n);
  uint64_t sum_cyc = 0ULL;
  for (size_t i = 0U; i < g_lat_n; ++i) sum_cyc += g_lat_cyc[i];
  const uint64_t min_ns = g_lat_n ? (uint64_t)k_cyc_to_ns_floor64(g_lat_cyc[0]) : 0ULL;
  const uint64_t max_ns = g_lat_n ? (uint64_t)k_cyc_to_ns_floor64(g_lat_cyc[g_lat_n - 1U]) : 0ULL;
  const uint64_t mean_ns = g_lat_n ? (uint64_t)k_cyc_to_ns_floor64(sum_cyc / g_lat_n) : 0ULL;
  printk(",\"lat_kind\":\"%s\",\"lat_us\":{\"n\":%zu,\"min\":", lat_kind, g_lat_n);
  print_ns_as_us(min_ns);
  printk(",\"p50\":");
  print_ns_as_us(pct_ns(0.50));
  printk(",\"p90\":");
  print_ns_as_us(pct_ns(0.90));
  printk(",\"p99\":");
  print_ns_as_us(pct_ns(0.99));
  printk(",\"p999\":");
  print_ns_as_us(pct_ns(0.999));
  printk(",\"max\":");
  print_ns_as_us(max_ns);
  printk(",\"mean\":");
  print_ns_as_us(mean_ns);
  printk("}");
}
#endif /* !CONFIG_WLB_FW_ROLE_SERVER */

static void print_head(const char *role, const wlb_fw_case_t *c) {
  printk("{\"role\":\"%s\",\"impl\":\"%s\",\"transport\":\"%s\",\"baud\":%" PRIu32
         ",\"scenario\":\"%s\",\"size\":%" PRIu32 ",\"window\":%" PRIu32 ",\"count\":%" PRIu32
         ",\"warmup\":%" PRIu32 ",\"rate_hz\":%" PRIu32,
         role, wlb_fw_impl.name, wlb_fw_impl.transport, c->baud, kind_name(c->kind), c->size,
         c->window, c->count, c->warmup, c->rate_hz);
}

static void print_cpu(const k_thread_runtime_stats_t *begin, const k_thread_runtime_stats_t *end,
                      uint64_t ops) {
  const uint64_t active_cyc = end->total_cycles - begin->total_cycles;
  const uint64_t total_cyc = end->execution_cycles - begin->execution_cycles;
  const uint64_t active_us = (uint64_t)k_cyc_to_us_floor64(active_cyc);
  const uint64_t active_ns = (uint64_t)k_cyc_to_ns_floor64(active_cyc);
  const uint64_t us_per_op_x1e4 = ops ? (active_ns * 10ULL) / ops : 0ULL;
  const uint64_t pct_x10 = total_cyc ? (active_cyc * 1000ULL) / total_cyc : 0ULL;
  printk(",\"cpu_active_s\":");
  print_us_as_s(active_us);
  printk(",\"cpu_pct\":%" PRIu64 ".%01u,\"cpu_us_per_op\":", pct_x10 / 10ULL,
         (unsigned)(pct_x10 % 10ULL));
  print_u64_div_1e4(us_per_op_x1e4);
}

static void print_extra(void) {
  wlb_fw_extra_stats_t st = {0};
  wlb_fw_impl.get_extra_stats(&st);
  if (wlb_fault_active()) printk(",\"frame_rejects\":%u,\"read_timeouts\":%u",
                                 st.frame_rejects, st.read_timeouts);
  printk(",\"rx_pauses\":%" PRIu32 ",\"io_errors\":%" PRIu32 ",\"tx_busy\":%" PRIu32
         ",\"wire_rx_bytes\":%" PRIu64 ",\"wire_tx_bytes\":%" PRIu64,
         st.rx_pauses, st.io_errors, st.tx_busy, st.wire_rx_bytes, st.wire_tx_bytes);
}

/* ---- RPC client ---------------------------------------------------------- */
typedef struct {
  bool busy;
  uint32_t seq;
  uint32_t t0_cyc;
  uint64_t t0_ns;
} slot_t;

static struct {
  const wlb_fw_case_t *cfg;
  slot_t slots[WLB_FW_MAX_WINDOW];
  uint32_t inflight, max_inflight;
  uint32_t samples, corrupt, next_sample;
  uint64_t done, failed, timeouts, would_block, measure_begin_ns, last_ns;
  k_thread_runtime_stats_t cpu_begin;
} C;

static bool slot_valid(uint32_t slot, uint32_t seq) {
  return C.cfg && slot < C.cfg->window && C.slots[slot].busy && C.slots[slot].seq == seq;
}

static void slot_finish(uint32_t slot, bool ok, bool timeout) {
  const uint32_t cyc = k_cycle_get_32();
  (void)cyc;
  const uint64_t now = now_ns();
  slot_t *s = &C.slots[slot];
  s->busy = false;
  --C.inflight;
  ++C.done;
  ++g_events;
  C.last_ns = now;
  if (timeout) ++C.timeouts;
  else if (!ok) ++C.failed;
#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
  else if (C.done > C.cfg->warmup) rec_add_cyc(cyc - s->t0_cyc);
#else
  (void)cyc;
#endif
  if (C.done == C.cfg->warmup) {
    C.measure_begin_ns = now;
    (void)k_thread_runtime_stats_all_get(&C.cpu_begin);
  }
}

int wlb_slot_of(uint32_t seq) {
  if (!C.cfg) return -1;
  for (uint32_t i = 0U; i < C.cfg->window; ++i) {
    if (C.slots[i].busy && C.slots[i].seq == seq) return (int)i;
  }
  return -1;
}

void wlb_complete_add(uint32_t slot, uint32_t seq, int32_t sum) {
  if (!slot_valid(slot, seq)) return;
  int32_t a, b;
  wlb_add_operands(seq, &a, &b);
  slot_finish(slot, sum == a + b, false);
}

void wlb_complete_echo(uint32_t slot, uint32_t seq, const uint8_t *data, size_t length) {
  if (!slot_valid(slot, seq)) return;
  slot_finish(slot, length == C.cfg->size && wlb_check(data, length, seq), false);
}

void wlb_complete_fail(uint32_t slot, uint32_t seq) {
  if (slot_valid(slot, seq)) slot_finish(slot, false, false);
}

#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
static int run_client(const wlb_fw_case_t *c) {
  static uint8_t payload[WLB_FW_MAX_PAYLOAD];
  memset(&C, 0, sizeof(C));
  rec_reset();
  C.cfg = c;
  const uint64_t total = (uint64_t)c->warmup + c->count;
  const uint64_t timeout_ns = (uint64_t)c->timeout_ms * 1000000ULL;
  uint64_t issued = 0ULL;
  int status = 0;
  C.measure_begin_ns = now_ns();
  C.last_ns = C.measure_begin_ns;
  (void)k_thread_runtime_stats_all_get(&C.cpu_begin);
  while (C.done < total && atomic_get(&g_stop_requested) == 0) {
    while (C.inflight < c->window && issued < total) {
      uint32_t slot = 0U;
      while (C.slots[slot].busy) ++slot;
      const uint32_t seq = (uint32_t)issued;
      wlb_fw_call_t call = {.kind = c->kind == WLB_MIXED ? WLB_RPC : c->kind, .slot = slot, .seq = seq};
      if (call.kind == WLB_RPC) {
        wlb_add_operands(seq, &call.a, &call.b);
      } else {
        wlb_fill(payload, c->size, seq);
        call.data = payload;
        call.length = c->size;
      }
      slot_t *s = &C.slots[slot];
      s->busy = true;
      s->seq = seq;
      ++C.inflight;
      s->t0_cyc = k_cycle_get_32();
      s->t0_ns = now_ns();
      const int result = wlb_fw_impl.submit(&call);
      if (result != WLB_SUBMIT_OK) {
        if (s->busy && s->seq == seq) {
          s->busy = false;
          --C.inflight;
        }
        if (result == WLB_SUBMIT_WOULD_BLOCK) {
          ++C.would_block;
          break;
        }
        status = 1;
        goto out;
      }
      ++issued;
      if (C.inflight > C.max_inflight) C.max_inflight = C.inflight;
    }
    if (C.done >= total) break;
    if (wlb_fw_impl.poll(1) < 0) {
      status = 1;
      goto out;
    }
    const uint64_t now = now_ns();
    for (uint32_t i = 0U; i < c->window; ++i) {
      if (C.slots[i].busy && now - C.slots[i].t0_ns > timeout_ns) slot_finish(i, false, true);
    }
    if (C.timeouts + C.failed >= 3ULL) {
      status = 1;
      goto out;
    }
  }
out:;
  k_thread_runtime_stats_t cpu_end;
  (void)k_thread_runtime_stats_all_get(&cpu_end);
  const uint64_t measured = C.done > c->warmup ? C.done - c->warmup : 0ULL;
  const uint64_t elapsed_ns = C.last_ns > C.measure_begin_ns ? C.last_ns - C.measure_begin_ns : 0ULL;
  if (C.done < total) status = 1;
  if (c->kind == WLB_MIXED) {
    /* Last Add stops the publisher. Drain already accepted telemetry without
     * including the drain or console handshake in the foreground RTT. */
    uint32_t end = wlb_now_ms() + 100U;
    while ((int32_t)(end - wlb_now_ms()) > 0) {
      if (wlb_fw_impl.poll(1) < 0) { status = 1; break; }
    }
    if (C.corrupt) status = 1;
  }
  print_head("client", c);
  if (c->kind == WLB_MIXED)
    printk(",\"samples_received\":%u,\"corrupt\":%u", C.samples, C.corrupt);
  printk(",\"completed\":%" PRIu64 ",\"failed\":%" PRIu64 ",\"timeouts\":%" PRIu64
         ",\"would_block\":%" PRIu64 ",\"max_inflight\":%" PRIu32 ",\"elapsed_s\":",
         C.done, C.failed, C.timeouts, C.would_block, C.max_inflight);
  print_us_as_s(elapsed_ns / 1000ULL);
  printk(",\"ops_per_s\":");
  print_rate(measured, elapsed_ns);
  print_latency("rtt");
  print_cpu(&C.cpu_begin, &cpu_end, measured);
  print_extra();
  printk(",\"ok\":%s}\n", (status == 0 && C.failed == 0ULL && C.timeouts == 0ULL) ? "true" : "false");
  C.cfg = NULL;
  return status;
}

/* ---- Server -------------------------------------------------------------- */
#else /* CONFIG_WLB_FW_ROLE_SERVER */
static uint8_t sample_payload[WLB_FW_MAX_PAYLOAD];

static int run_server(const wlb_fw_case_t *c) {
  k_thread_runtime_stats_t cpu_begin, cpu_end;
  (void)k_thread_runtime_stats_all_get(&cpu_begin);
  const uint64_t events_begin = g_events;
  printk("READY\n");
  int status = 0;
  uint32_t sent = 0, skipped = 0;
  uint64_t next = 0, start = 0, finish = 0;
  const uint64_t period = c->kind == WLB_MIXED && c->rate_hz ? 1000000000ULL / c->rate_hz : 0;
  while (atomic_get(&g_stop_requested) == 0) {
    if (wlb_fw_impl.poll(c->kind == WLB_MIXED ? 1 : 20) < 0) {
      status = 1;
      break;
    }
    const uint64_t served_now = g_events - events_begin;
    if (!period || !served_now || finish) continue;
    const uint64_t now = now_ns();
    if (!start) start = next = now;
    if (served_now >= (uint64_t)c->warmup + c->count) {
      finish = now;
      continue;
    }
    if (now < next) continue;
    const uint32_t missed = (uint32_t)((now - next) / period);
    skipped += missed;
    next += missed * period;
    wlb_fill(sample_payload, c->size, sent);
    int result = wlb_fw_impl.publish(sent, now, sample_payload, c->size);
    if (result == WLB_SUBMIT_ERROR) { status = 1; break; }
    if (result == WLB_SUBMIT_OK) { ++sent; next += period; }
  }
  (void)k_thread_runtime_stats_all_get(&cpu_end);
  const uint64_t served = g_events - events_begin;
  print_head("server", c);
  if (c->kind == WLB_MIXED) {
    printk(",\"samples_sent\":%u,\"missed_slots\":%u,\"sample_rate\":", sent, skipped);
    print_rate(sent, finish > start ? finish - start : 0);
    if (served != (uint64_t)c->warmup + c->count || (period && !sent)) status = 1;
  }
  printk(",\"events\":%" PRIu64, served);
  print_cpu(&cpu_begin, &cpu_end, served);
  print_extra();
  printk(",\"ok\":%s}\n", status == 0 ? "true" : "false");
  return status;
}

/* ---- Telemetry ----------------------------------------------------------- */
static int run_publisher(const wlb_fw_case_t *c) {
  uint8_t *data = sample_payload;
  const uint64_t total = (uint64_t)c->warmup + c->count;
  const uint64_t period_ns = c->rate_hz ? 1000000000ULL / c->rate_hz : 0ULL;
  uint64_t sent = 0ULL, would_block = 0ULL;
  int status = 0;
  k_thread_runtime_stats_t cpu_begin, cpu_end;
  (void)k_thread_runtime_stats_all_get(&cpu_begin);
  const uint64_t start_ns = now_ns();
  for (uint64_t seq = 0ULL; seq < total && atomic_get(&g_stop_requested) == 0; ++seq) {
    if (period_ns != 0ULL) {
      const uint64_t target_ns = start_ns + seq * period_ns;
      while (atomic_get(&g_stop_requested) == 0) {
        const uint64_t cur = now_ns();
        if (cur >= target_ns) break;
        const uint64_t rem_us = (target_ns - cur) / 1000ULL;
        if (rem_us >= 1000ULL) {
          if (wlb_fw_impl.poll((int)(rem_us / 1000ULL)) < 0) goto fail;
        } else {
          if (wlb_fw_impl.poll(0) < 0) goto fail;
          if (rem_us > 50ULL) k_usleep((int32_t)(rem_us - 20ULL));
        }
      }
      if (atomic_get(&g_stop_requested) != 0) break;
    }
    wlb_fill(data, c->size, (uint32_t)seq);
    if (wlb_fault_kind(c->kind)) wlb_fault_select((uint32_t)seq);
    const uint64_t t = wlb_fault_kind(c->kind) ? wlb_fault_tag((uint32_t)seq) : now_ns();
    int result;
    while ((result = wlb_fw_impl.publish((uint32_t)seq, t, data, c->size)) == WLB_SUBMIT_WOULD_BLOCK) {
      if (atomic_get(&g_stop_requested) != 0) break;
      ++would_block;
      if (wlb_fw_impl.poll(1) < 0) goto fail;
    }
    if (atomic_get(&g_stop_requested) != 0) break;
    if (result != WLB_SUBMIT_OK) goto fail;
    ++sent;
    if (wlb_fw_impl.poll(0) < 0) goto fail;
  }
  goto done;
fail:
  status = 1;
done:;
  const uint64_t end_ns = now_ns();
  (void)k_thread_runtime_stats_all_get(&cpu_end);
  for (uint64_t drain_end = now_ns() + 200000000ULL; now_ns() < drain_end;) {
    if (wlb_fw_impl.poll(5) < 0) break;
  }
  const uint64_t elapsed_ns = end_ns > start_ns ? end_ns - start_ns : 0ULL;
  print_head("publisher", c);
  wlb_fault_report();
  printk(",\"sent\":%" PRIu64 ",\"would_block\":%" PRIu64 ",\"elapsed_s\":", sent, would_block);
  print_us_as_s(elapsed_ns / 1000ULL);
  printk(",\"send_rate\":");
  print_rate(sent, elapsed_ns);
  print_cpu(&cpu_begin, &cpu_end, sent);
  print_extra();
  printk(",\"ok\":%s}\n", status == 0 ? "true" : "false");
  return status;
}
#endif /* CONFIG_WLB_FW_ROLE_SERVER */

static struct {
  const wlb_fw_case_t *cfg;
  uint8_t seen[WLB_FW_MAX_SEEN_BITS / 8U];
  uint64_t total, received, dup, ooo, corrupt, first_ns, last_ns;
  uint32_t max_seq, prev_cyc;
  bool any;
  k_thread_runtime_stats_t cpu_begin;
} S;

void wlb_on_sample(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)t_ns;
#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
  if (C.cfg && C.cfg->kind == WLB_MIXED) {
    ++g_events;
    if (seq < C.next_sample || length != C.cfg->size || !wlb_check(data, length, seq)) {
      ++C.corrupt;
    } else {
      C.next_sample = seq + 1U;
      ++C.samples;
    }
    return;
  }
#endif
  const uint32_t cyc = k_cycle_get_32();
  (void)cyc;
  const uint64_t now = now_ns();
  ++g_events;
  if (!S.cfg || seq >= S.total) {
    ++S.corrupt;
    return;
  }
  bool valid = length == S.cfg->size && wlb_check(data, length, seq) &&
      (!wlb_fault_kind(S.cfg->kind) || t_ns == wlb_fault_tag(seq));
  if (!valid) ++S.corrupt;
#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
  else if (wlb_fault_kind(S.cfg->kind)) wlb_fault_received(seq);
#endif
  const uint8_t bit = (uint8_t)(1U << (seq & 7U));
  if (S.seen[seq >> 3] & bit) {
    ++S.dup;
    return;
  }
  S.seen[seq >> 3] |= bit;
  ++S.received;
  if (S.any && seq < S.max_seq) ++S.ooo;
  if (!S.any || seq > S.max_seq) S.max_seq = seq;
  if (!S.any) {
    S.first_ns = now;
#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
  } else if (seq >= S.cfg->warmup) {
    rec_add_cyc(cyc - S.prev_cyc);
#endif
  }
  S.prev_cyc = cyc;
  S.any = true;
  S.last_ns = now;
  if (S.received == S.cfg->warmup) {
    (void)k_thread_runtime_stats_all_get(&S.cpu_begin);
  }
}

#if !defined(CONFIG_WLB_FW_ROLE_SERVER)
static int run_subscriber(const wlb_fw_case_t *c) {
  memset(&S, 0, sizeof(S));
  rec_reset();
  S.cfg = c;
  S.total = (uint64_t)c->warmup + c->count;
  if (S.total > WLB_FW_MAX_SEEN_BITS) return 1;
  (void)k_thread_runtime_stats_all_get(&S.cpu_begin);
  const uint64_t start_ns = now_ns();
  int status = 0;
  bool expired = false;
  printk("READY\n");
  while (atomic_get(&g_stop_requested) == 0 && S.received < S.total) {
    if (wlb_fw_impl.poll(5) < 0) {
      status = 1;
      break;
    }
    const uint64_t now = now_ns();
    if (wlb_fault_kind(c->kind)) {
      /* Persistent loss of sync is an observation, not permission to stop
       * listening before the clean tail has been sent. */
      if (now - start_ns > S.total * 1000000000ULL / c->rate_hz + 750000000ULL) {
        expired = true;
        break;
      }
    } else if (S.any && now - S.last_ns > 500000000ULL) break;
    if (!S.any && now - start_ns > 15000000000ULL) break;
  }
  k_thread_runtime_stats_t cpu_end;
  (void)k_thread_runtime_stats_all_get(&cpu_end);
  const uint64_t span_ns = (S.any && S.last_ns > S.first_ns) ? S.last_ns - S.first_ns : 0ULL;
  const uint64_t cpu_ops = S.received > c->warmup ? S.received - c->warmup : S.received;
  print_head("subscriber", c);
  if (wlb_fault_active()) printk(",\"receive_deadline\":%u", expired ? 1U : 0U);
  wlb_fault_report();
  printk(",\"expected\":%" PRIu64 ",\"received\":%" PRIu64 ",\"lost\":%" PRIu64
         ",\"dup\":%" PRIu64 ",\"ooo\":%" PRIu64 ",\"corrupt\":%" PRIu64 ",\"recv_rate\":",
         S.total, S.received, S.total - S.received, S.dup, S.ooo, S.corrupt);
  print_rate(S.received > 1ULL ? S.received - 1ULL : S.received, span_ns);
  print_latency("inter_arrival");
  print_cpu(&S.cpu_begin, &cpu_end, cpu_ops);
  print_extra();
  printk(",\"ok\":%s}\n", (status == 0 && S.corrupt == 0ULL) ? "true" : "false");
  return status;
}
#endif /* !CONFIG_WLB_FW_ROLE_SERVER */

/* ---- Console command thread ---------------------------------------------- */
typedef struct {
  bool is_baud;
  uint32_t baud;
  wlb_fw_case_t run;
} wlb_fw_cmd_t;

K_MSGQ_DEFINE(g_cmd_q, sizeof(wlb_fw_cmd_t), 1, 4);
K_THREAD_STACK_DEFINE(g_console_stack, 1536);
static struct k_thread g_console_thread;
static uint32_t g_current_baud;

static bool next_tok(char **cursor, const char **out) {
  char *s = *cursor;
  while (*s == ' ' || *s == '\t' || *s == '\r') ++s;
  if (*s == '\0') return false;
  *out = s;
  while (*s != '\0' && *s != ' ' && *s != '\t' && *s != '\r') ++s;
  if (*s != '\0') *s++ = '\0';
  *cursor = s;
  return true;
}

static bool parse_u32_str(const char *s, uint32_t *out) {
  char *end = NULL;
  errno = 0;
  unsigned long val = strtoul(s, &end, 10);
  if (errno != 0 || end == s || *end != '\0' || val > UINT32_MAX) return false;
  *out = (uint32_t)val;
  return true;
}

static bool parse_run_line(char *line, wlb_fw_case_t *out) {
  const char *tok = NULL;
  char *p = line;
  if (!next_tok(&p, &tok) || strcmp(tok, "RUN") != 0) return false;
  if (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->baud) || out->baud == 0U) return false;
  if (!next_tok(&p, &tok)) return false;
  if (strcmp(tok, "rpc") == 0) out->kind = WLB_RPC;
  else if (strcmp(tok, "mixed") == 0) out->kind = WLB_MIXED;
  else if (strcmp(tok, "flip") == 0) out->kind = WLB_FLIP;
  else if (strcmp(tok, "drop") == 0) out->kind = WLB_DROP;
  else if (strcmp(tok, "insert") == 0) out->kind = WLB_INSERT;
  else if (strcmp(tok, "echo") == 0) out->kind = WLB_ECHO;
  else if (strcmp(tok, "telemetry") == 0) out->kind = WLB_TELEMETRY;
  else return false;
  if (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->size)) return false;
  if (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->window)) return false;
  if (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->count)) return false;
  if (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->warmup)) return false;
  if (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->rate_hz)) return false;
  if (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->timeout_ms)) return false;
  if (wlb_fault_kind(out->kind) &&
      (!next_tok(&p, &tok) || !parse_u32_str(tok, &out->fault_stride) ||
       out->fault_stride < 125U || out->size > 64U || !out->rate_hz ||
       out->count <= WLB_FAULT_TAIL ||
       (uint64_t)out->count + out->warmup > WLB_FAULT_MAX_FRAMES)) return false;
  if (out->size > WLB_FW_MAX_PAYLOAD || out->window == 0U || out->window > WLB_FW_MAX_WINDOW ||
      out->count == 0U || (uint64_t)out->warmup + out->count > WLB_FW_MAX_SEEN_BITS) {
    return false;
  }
  return true;
}

static void console_thread_fn(void *a, void *b, void *c) {
  ARG_UNUSED(a);
  ARG_UNUSED(b);
  ARG_UNUSED(c);
  for (;;) {
    char *line = console_getline();
    if (line == NULL) continue;
    size_t len = strlen(line);
    while (len > 0U && (line[len - 1U] == '\r' || line[len - 1U] == '\n' || line[len - 1U] == ' ')) {
      line[--len] = '\0';
    }
    if (len == 0U) continue;
    if (strcmp(line, "PING") == 0) {
      printk("WLB_PONG\n");
    } else if (strcmp(line, "STOP") == 0) {
      atomic_set(&g_stop_requested, 1);
    } else if (strncmp(line, "BAUD", 4) == 0) {
      char *p = line + 4;
      const char *tok = NULL;
      wlb_fw_cmd_t qcmd = {.is_baud = true};
      if (!next_tok(&p, &tok) || !parse_u32_str(tok, &qcmd.baud) || qcmd.baud == 0U) {
        printk("WLB_ERR bad_baud\n");
      } else {
        atomic_set(&g_stop_requested, 0);
        if (k_msgq_put(&g_cmd_q, &qcmd, K_NO_WAIT) != 0) printk("WLB_ERR busy\n");
      }
    } else if (strncmp(line, "RUN", 3) == 0) {
      wlb_fw_cmd_t qcmd = {.is_baud = false};
      if (!parse_run_line(line, &qcmd.run)) {
        printk("WLB_ERR bad_args\n");
      } else {
        qcmd.baud = qcmd.run.baud;
        atomic_set(&g_stop_requested, 0);
        if (k_msgq_put(&g_cmd_q, &qcmd, K_NO_WAIT) != 0) printk("WLB_ERR busy\n");
      }
    } else {
      printk("WLB_ERR unknown\n");
    }
  }
}

#if !defined(CONFIG_WLB_FW_USB_BULK)
static void drain_uart_rx(const struct device *uart) {
  unsigned char ch;
  while (uart_poll_in(uart, &ch) == 0) {
  }
}
#endif

#if !defined(CONFIG_WLB_FW_TRANSPORT_USB)
static void clear_uart_pending(const struct device *uart) {
  drain_uart_rx(uart);
  uart_irq_err_enable(uart);
  k_busy_wait(50);
  uart_irq_err_disable(uart);
  (void)uart_err_check(uart);
  drain_uart_rx(uart);
}
#endif

#endif /* !CONFIG_WLB_FW_IMPL_EMPTY && !CONFIG_WLB_FW_IMPL_EMPTY_USB */

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
#define WLB_ROLE_STR "server"
#else
#define WLB_ROLE_STR "client"
#endif

int main(void) {
#if defined(CONFIG_WLB_FW_IMPL_WIRELINK_USB_BULK)
  if (wlb_fw_usb_pre_init() != WL_OK || wl_zephyr_usb_bulk_device_enable() != WL_OK) {
    printk("WLB_FATAL usb_init\n");
    return 1;
  }
#elif defined(CONFIG_WLB_FW_TRANSPORT_USB)
  struct usbd_context *wlb_usbd = sample_usbd_init_device(usb_msg_cb);
  int usb_err = 0;
  if (wlb_usbd != NULL && !usbd_can_detect_vbus(wlb_usbd)) {
    usb_err = usbd_enable(wlb_usbd);
  }
  if (wlb_usbd == NULL || (usb_err != 0 && usb_err != -EALREADY)) {
    printk("WLB_FATAL usb_init\n");
    return 1;
  }
#endif
  k_msleep(200);
#if defined(CONFIG_WLB_FW_IMPL_EMPTY) || defined(CONFIG_WLB_FW_IMPL_EMPTY_USB)
  printk("WLB_READY role=%s impl=%s transport=%s\n", WLB_ROLE_STR, wlb_fw_impl.name,
         wlb_fw_impl.transport);
  for (;;) {
    k_sleep(K_SECONDS(1));
  }
#else
#if !defined(CONFIG_WLB_FW_USB_BULK)
  if (g_bench_uart == NULL || !device_is_ready(g_bench_uart)) {
    printk("WLB_FATAL bench_uart_unavailable\n");
    return 1;
  }
#endif
  console_getline_init();
  k_thread_create(&g_console_thread, g_console_stack, K_THREAD_STACK_SIZEOF(g_console_stack),
                  console_thread_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
  k_msleep(20);
  printk("WLB_READY role=%s impl=%s transport=%s\n", WLB_ROLE_STR, wlb_fw_impl.name,
         wlb_fw_impl.transport);
  for (;;) {
    wlb_fw_cmd_t qcmd;
    if (k_msgq_get(&g_cmd_q, &qcmd, K_FOREVER) != 0) continue;
    atomic_set(&g_stop_requested, 0);
#if defined(CONFIG_WLB_FW_TRANSPORT_USB)
    if (qcmd.is_baud) {
      g_current_baud = qcmd.baud;
      printk("WLB_BAUD_OK %" PRIu32 "\n", qcmd.baud);
      continue;
    }
    const wlb_fw_case_t cmd = qcmd.run;
    g_case_timeout_ms = cmd.timeout_ms;
#if !defined(CONFIG_WLB_FW_USB_BULK)
    drain_uart_rx(g_bench_uart);
#endif
#else
    if (qcmd.is_baud || g_current_baud != qcmd.baud) {
      const struct uart_config ucfg = {
          .baudrate = qcmd.baud,
          .parity = UART_CFG_PARITY_NONE,
          .stop_bits = UART_CFG_STOP_BITS_1,
          .data_bits = UART_CFG_DATA_BITS_8,
          .flow_ctrl = UART_CFG_FLOW_CTRL_NONE,
      };
      if (uart_configure(g_bench_uart, &ucfg) != 0) {
        printk("WLB_ERR uart_configure\n");
        if (!qcmd.is_baud) printk("WLB_IDLE\n");
        continue;
      }
      g_current_baud = qcmd.baud;
      k_msleep(5);
      clear_uart_pending(g_bench_uart);
      if (qcmd.is_baud) {
        printk("WLB_BAUD_OK %" PRIu32 "\n", qcmd.baud);
        continue;
      }
    }
    const wlb_fw_case_t cmd = qcmd.run;
    g_case_timeout_ms = cmd.timeout_ms;
    clear_uart_pending(g_bench_uart);
#endif
    wlb_fault_reset(&cmd);
    wlb_kind_t transport_kind = wlb_fault_kind(cmd.kind) ? WLB_TELEMETRY : cmd.kind;
    if (wlb_fw_impl.open(g_bench_uart, cmd.baud, transport_kind) != 0) {
      printk("WLB_ERR impl_open\n");
      printk("WLB_IDLE\n");
      continue;
    }
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
    if (transport_kind == WLB_TELEMETRY) (void)run_publisher(&cmd);
    else (void)run_server(&cmd);
#else
    if (transport_kind == WLB_TELEMETRY) (void)run_subscriber(&cmd);
    else (void)run_client(&cmd);
#endif
    wlb_fw_impl.close();
    printk("WLB_IDLE\n");
  }
#endif
  return 0;
}
