/* SPDX-License-Identifier: Apache-2.0 */
#include "wlb/wlb.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ---- common -------------------------------------------------------------- */
static volatile sig_atomic_t g_running = 1;
static uint64_t g_events;

static void on_signal(int number) {
  (void)number;
  g_running = 0;
}

void wlb_install_signals(void) {
  struct sigaction action;
  memset(&action, 0, sizeof action);
  action.sa_handler = on_signal;
  sigaction(SIGINT, &action, NULL);
  sigaction(SIGTERM, &action, NULL);
}

bool wlb_running(void) { return g_running != 0; }
uint64_t wlb_events(void) { return g_events; }
void wlb_note_event(void) { ++g_events; }

void wlb_ready(void) {
  puts("READY");
  fflush(stdout);
}

uint64_t wlb_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint32_t wlb_now_ms(void) { return (uint32_t)(wlb_now_ns() / 1000000ULL); }

static void sleep_until_ns(uint64_t deadline) {
  struct timespec ts = {.tv_sec = (time_t)(deadline / 1000000000ULL),
                        .tv_nsec = (long)(deadline % 1000000000ULL)};
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR && g_running) {
  }
}

static uint8_t pattern(uint32_t seq, size_t index) {
  return (uint8_t)((seq * 131U) ^ (uint32_t)(index * 7U) ^ (uint32_t)(index >> 8));
}

void wlb_fill(uint8_t *data, size_t length, uint32_t seq) {
  for (size_t i = 0; i < length; ++i) data[i] = pattern(seq, i);
}

bool wlb_check(const uint8_t *data, size_t length, uint32_t seq) {
  for (size_t i = 0; i < length; ++i)
    if (data[i] != pattern(seq, i)) return false;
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
    case WLB_MIXED: return "mixed";
    default: return "telemetry";
  }
}

static bool parse_u32_base(const char *text, uint32_t *out, int base) {
  char *end;
  errno = 0;
  unsigned long value = strtoul(text, &end, base);
  if (errno || end == text || *end || value > UINT32_MAX) return false;
  *out = (uint32_t)value;
  return true;
}

static bool parse_u32(const char *text, uint32_t *out) { return parse_u32_base(text, out, 10); }

bool wlb_parse_args(int argc, char **argv, const char *impl, wlb_args_t *out) {
  *out = (wlb_args_t){.impl = impl, .kind = WLB_RPC, .size = 16, .window = 1, .count = 10000,
                      .warmup = 1000, .rate_hz = 0, .host = "127.0.0.1", .local_port = 47001,
                      .peer_port = 47002, .timeout_ms = 2000, .device = NULL, .usb_vid = 0x2fe3U,
                      .usb_pid = 0x574cU, .inter_arrival = false};
  for (int i = 1; i < argc; ++i) {
    const char *key = argv[i];
    if (!strcmp(key, "--inter-arrival")) {
      out->inter_arrival = true;
      continue;
    }
    const char *value = i + 1 < argc ? argv[i + 1] : NULL;
    uint32_t number = 0;
    if (value == NULL) goto usage;
    ++i;
    if (!strcmp(key, "--scenario")) {
      if (!strcmp(value, "rpc")) out->kind = WLB_RPC;
      else if (!strcmp(value, "echo")) out->kind = WLB_ECHO;
      else if (!strcmp(value, "telemetry")) out->kind = WLB_TELEMETRY;
      else if (!strcmp(value, "mixed")) out->kind = WLB_MIXED;
      else goto usage;
      continue;
    }
    if (!strcmp(key, "--host")) {
      out->host = value;
      continue;
    }
    if (!strcmp(key, "--device")) {
      out->device = value;
      continue;
    }
    if (!strcmp(key, "--usb-vid")) {
      if (!parse_u32_base(value, &number, 0) || number > 0xFFFFU) goto usage;
      out->usb_vid = (uint16_t)number;
      continue;
    }
    if (!strcmp(key, "--usb-pid")) {
      if (!parse_u32_base(value, &number, 0) || number > 0xFFFFU) goto usage;
      out->usb_pid = (uint16_t)number;
      continue;
    }
    if (!parse_u32(value, &number)) goto usage;
    if (!strcmp(key, "--size")) out->size = number;
    else if (!strcmp(key, "--window")) out->window = number;
    else if (!strcmp(key, "--count")) out->count = number;
    else if (!strcmp(key, "--warmup")) out->warmup = number;
    else if (!strcmp(key, "--rate")) out->rate_hz = number;
    else if (!strcmp(key, "--timeout-ms")) out->timeout_ms = number;
    else if (!strcmp(key, "--local") && number && number <= 65535) out->local_port = (uint16_t)number;
    else if (!strcmp(key, "--peer") && number && number <= 65535) out->peer_port = (uint16_t)number;
    else goto usage;
  }
  if (out->size > WLB_MAX_PAYLOAD || out->window == 0 || out->window > WLB_MAX_WINDOW ||
      out->count == 0)
    goto usage;
  return true;
usage:
  fprintf(stderr,
          "usage: %s [--scenario rpc|echo|telemetry|mixed] [--size N<=%u] [--window 1..%u] "
          "[--count N] [--warmup N] [--rate HZ] [--host IPV4] [--local PORT] [--peer PORT] "
          "[--timeout-ms N] [--device PATH] [--usb-vid HEX] [--usb-pid HEX] [--inter-arrival]\n",
          argv[0], WLB_MAX_PAYLOAD, WLB_MAX_WINDOW);
  return false;
}

/* ---- statistics & reports --------------------------------------------- */
typedef struct {
  uint64_t *ns;
  size_t n, cap;
} recorder_t;

static bool rec_init(recorder_t *rec, size_t cap) {
  rec->ns = malloc((cap ? cap : 1) * sizeof *rec->ns);
  rec->n = 0;
  rec->cap = cap;
  return rec->ns != NULL;
}

static void rec_add(recorder_t *rec, uint64_t value) {
  if (rec->n < rec->cap) rec->ns[rec->n++] = value;
}

static int cmp_u64(const void *a, const void *b) {
  const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static double pct(const recorder_t *rec, double q) {
  if (!rec->n) return 0.0;
  size_t index = (size_t)(q * (double)rec->n + 0.999999);
  if (index) --index;
  if (index >= rec->n) index = rec->n - 1;
  return (double)rec->ns[index] / 1000.0;
}

static void print_latency(recorder_t *rec) {
  qsort(rec->ns, rec->n, sizeof *rec->ns, cmp_u64);
  double sum = 0.0;
  for (size_t i = 0; i < rec->n; ++i) sum += (double)rec->ns[i];
  printf(",\"lat_us\":{\"n\":%zu,\"min\":%.3f,\"p50\":%.3f,\"p90\":%.3f,\"p99\":%.3f,"
         "\"p999\":%.3f,\"max\":%.3f,\"mean\":%.3f}",
         rec->n, rec->n ? (double)rec->ns[0] / 1000.0 : 0.0, pct(rec, 0.50), pct(rec, 0.90),
         pct(rec, 0.99), pct(rec, 0.999), rec->n ? (double)rec->ns[rec->n - 1] / 1000.0 : 0.0,
         rec->n ? sum / (double)rec->n / 1000.0 : 0.0);
}

typedef struct {
  double user, sys;
} cpu_t;

static cpu_t cpu_now(void) {
  struct rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return (cpu_t){(double)usage.ru_utime.tv_sec + (double)usage.ru_utime.tv_usec / 1e6,
                 (double)usage.ru_stime.tv_sec + (double)usage.ru_stime.tv_usec / 1e6};
}

static void print_head(const char *role, const wlb_args_t *args) {
  printf("{\"role\":\"%s\",\"impl\":\"%s\",\"scenario\":\"%s\",\"size\":%" PRIu32
         ",\"window\":%" PRIu32 ",\"count\":%" PRIu32 ",\"warmup\":%" PRIu32 ",\"rate_hz\":%" PRIu32,
         role, args->impl, kind_name(args->kind), args->size, args->window, args->count,
         args->warmup, args->rate_hz);
}

static void print_cpu(cpu_t begin, cpu_t end, uint64_t ops) {
  const double user = end.user - begin.user, sys = end.sys - begin.sys;
  printf(",\"cpu_user_s\":%.6f,\"cpu_sys_s\":%.6f,\"cpu_us_per_op\":%.4f", user, sys,
         ops ? (user + sys) * 1e6 / (double)ops : 0.0);
}

/* ---- RPC client ----------------------------------------------------------- */
typedef struct {
  bool busy;
  uint32_t seq;
  uint64_t t0;
} slot_t;

static struct {
  const wlb_args_t *args;
  slot_t slots[WLB_MAX_WINDOW];
  uint32_t inflight, max_inflight;
  uint32_t samples, corrupt, next_sample;
  uint64_t done, failed, timeouts, would_block, measure_begin_ns, last_ns;
  cpu_t cpu_begin;
  recorder_t rec;
} C;

static bool slot_valid(uint32_t slot, uint32_t seq) {
  return C.args && slot < C.args->window && C.slots[slot].busy && C.slots[slot].seq == seq;
}

static void slot_finish(uint32_t slot, bool ok, bool timeout) {
  const uint64_t now = wlb_now_ns();
  slot_t *s = &C.slots[slot];
  s->busy = false;
  --C.inflight;
  ++C.done;
  ++g_events;
  C.last_ns = now;
  if (timeout) ++C.timeouts;
  else if (!ok) ++C.failed;
  else if (C.done > C.args->warmup) rec_add(&C.rec, now - s->t0);
  if (C.done == C.args->warmup) {
    C.measure_begin_ns = now;
    C.cpu_begin = cpu_now();
  }
}

int wlb_slot_of(uint32_t seq) {
  if (!C.args) return -1;
  for (uint32_t i = 0; i < C.args->window; ++i)
    if (C.slots[i].busy && C.slots[i].seq == seq) return (int)i;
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
  slot_finish(slot, length == C.args->size && wlb_check(data, length, seq), false);
}

void wlb_complete_fail(uint32_t slot, uint32_t seq) {
  if (slot_valid(slot, seq)) slot_finish(slot, false, false);
}

int wlb_run_client(const wlb_args_t *args, const wlb_client_ops_t *ops, void *ctx) {
  static uint8_t payload[WLB_MAX_PAYLOAD];
  memset(&C, 0, sizeof C);
  C.args = args;
  if (!rec_init(&C.rec, args->count)) return 1;
  wlb_install_signals();
  const uint64_t total = (uint64_t)args->warmup + args->count;
  const uint64_t timeout_ns = (uint64_t)args->timeout_ms * 1000000ULL;
  uint64_t issued = 0;
  int status = 0;
  C.measure_begin_ns = wlb_now_ns();
  C.cpu_begin = cpu_now();
  while (C.done < total && g_running) {
    while (C.inflight < args->window && issued < total) {
      uint32_t slot = 0;
      while (C.slots[slot].busy) ++slot;
      const uint32_t seq = (uint32_t)issued;
      wlb_call_t call = {.kind = args->kind == WLB_MIXED ? WLB_RPC : args->kind, .slot = slot, .seq = seq};
      if (call.kind == WLB_RPC) {
        wlb_add_operands(seq, &call.a, &call.b);
      } else {
        wlb_fill(payload, args->size, seq);
        call.data = payload;
        call.length = args->size;
      }
      slot_t *s = &C.slots[slot];
      s->busy = true;
      s->seq = seq;
      ++C.inflight;
      s->t0 = wlb_now_ns();
      const int result = ops->submit(ctx, &call);
      if (result != WLB_SUBMIT_OK) {
        if (s->busy && s->seq == seq) {
          s->busy = false;
          --C.inflight;
        }
        if (result == WLB_SUBMIT_WOULD_BLOCK) {
          ++C.would_block;
          break;
        }
        fprintf(stderr, "%s: submit failed\n", args->impl);
        status = 1;
        goto out;
      }
      ++issued;
      if (C.inflight > C.max_inflight) C.max_inflight = C.inflight;
    }
    if (C.done >= total) break;
    if (ops->poll(ctx, 1) < 0) {
      fprintf(stderr, "%s: poll failed\n", args->impl);
      status = 1;
      goto out;
    }
    const uint64_t now = wlb_now_ns();
    for (uint32_t i = 0; i < args->window; ++i)
      if (C.slots[i].busy && now - C.slots[i].t0 > timeout_ns) slot_finish(i, false, true);
    if (C.timeouts + C.failed >= 3ULL) {
      status = 1;
      goto out;
    }
  }
out:;
  const cpu_t cpu_end = cpu_now();
  const uint64_t measured = C.done > args->warmup ? C.done - args->warmup : 0;
  const double elapsed =
      (C.last_ns > C.measure_begin_ns) ? (double)(C.last_ns - C.measure_begin_ns) / 1e9 : 0.0;
  if (C.done < total) status = 1;
  if (args->kind == WLB_MIXED) {
    const uint64_t drain_end = wlb_now_ns() + 100000000ULL;
    while (g_running && wlb_now_ns() < drain_end) {
      if (ops->poll(ctx, 1) < 0) {
        status = 1;
        break;
      }
    }
    if (C.corrupt) status = 1;
  }
  print_head("client", args);
  if (args->kind == WLB_MIXED)
    printf(",\"samples_received\":%" PRIu32 ",\"corrupt\":%" PRIu32, C.samples, C.corrupt);
  printf(",\"completed\":%" PRIu64 ",\"failed\":%" PRIu64 ",\"timeouts\":%" PRIu64
         ",\"would_block\":%" PRIu64 ",\"max_inflight\":%" PRIu32
         ",\"elapsed_s\":%.6f,\"ops_per_s\":%.1f",
         C.done, C.failed, C.timeouts, C.would_block, C.max_inflight, elapsed,
         elapsed > 0 ? (double)measured / elapsed : 0.0);
  print_latency(&C.rec);
  print_cpu(C.cpu_begin, cpu_end, measured);
  printf(",\"ok\":%s}\n", status == 0 && !C.failed && !C.timeouts ? "true" : "false");
  fflush(stdout);
  free(C.rec.ns);
  return status;
}

/* ---- server ---------------------------------------------------------------- */
int wlb_run_server(const wlb_args_t *args, wlb_poll_fn poll_fn, void *ctx) {
  wlb_install_signals();
  const cpu_t begin = cpu_now();
  wlb_ready();
  int status = 0;
  while (g_running) {
    if (poll_fn(ctx, 100) < 0) {
      status = 1;
      break;
    }
  }
  print_head("server", args);
  printf(",\"events\":%" PRIu64, g_events);
  print_cpu(begin, cpu_now(), g_events);
  printf(",\"ok\":%s}\n", status ? "false" : "true");
  fflush(stdout);
  return status;
}

/* ---- telemetry ------------------------------------------------------------ */
int wlb_run_publisher(const wlb_args_t *args, wlb_publish_fn publish, wlb_poll_fn poll_fn,
                      void *ctx) {
  static uint8_t data[WLB_MAX_PAYLOAD];
  wlb_install_signals();
  const uint64_t total = (uint64_t)args->warmup + args->count;
  const uint64_t period = args->rate_hz ? 1000000000ULL / args->rate_hz : 0;
  uint64_t sent = 0, would_block = 0;
  int status = 0;
  const cpu_t begin = cpu_now();
  const uint64_t start = wlb_now_ns();
  for (uint64_t seq = 0; seq < total && g_running; ++seq) {
    if (period) {
      if (poll_fn(ctx, 0) < 0) goto fail;
      sleep_until_ns(start + seq * period);
    }
    wlb_fill(data, args->size, (uint32_t)seq);
    const uint64_t t = wlb_now_ns();
    int result;
    while ((result = publish(ctx, (uint32_t)seq, t, data, args->size)) == WLB_SUBMIT_WOULD_BLOCK) {
      ++would_block;
      if (poll_fn(ctx, 1) < 0) goto fail;
    }
    if (result != WLB_SUBMIT_OK) goto fail;
    ++sent;
    if (poll_fn(ctx, 0) < 0) goto fail;
  }
  goto done;
fail:
  status = 1;
done:;
  const uint64_t end = wlb_now_ns();
  const cpu_t cpu_end = cpu_now();
  for (uint64_t drain_end = wlb_now_ns() + 200000000ULL; wlb_now_ns() < drain_end;)
    if (poll_fn(ctx, 5) < 0) break;
  const double elapsed = (double)(end - start) / 1e9;
  print_head("publisher", args);
  printf(",\"sent\":%" PRIu64 ",\"would_block\":%" PRIu64 ",\"elapsed_s\":%.6f,\"send_rate\":%.1f",
         sent, would_block, elapsed, elapsed > 0 ? (double)sent / elapsed : 0.0);
  print_cpu(begin, cpu_end, sent);
  printf(",\"ok\":%s}\n", status ? "false" : "true");
  fflush(stdout);
  return status;
}

static struct {
  const wlb_args_t *args;
  uint8_t *seen;
  uint64_t total, received, dup, ooo, corrupt, first_ns, last_ns, prev_ns;
  uint32_t max_seq;
  bool any;
  recorder_t rec;
} S;

void wlb_on_sample(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  const uint64_t now = wlb_now_ns();
  ++g_events;
  if (C.args && C.args->kind == WLB_MIXED) {
    if (seq < C.next_sample || length != C.args->size || !wlb_check(data, length, seq)) {
      ++C.corrupt;
    } else {
      C.next_sample = seq + 1U;
      ++C.samples;
    }
    return;
  }
  if (!S.args || seq >= S.total) {
    ++S.corrupt;
    return;
  }
  if (length != S.args->size || !wlb_check(data, length, seq)) ++S.corrupt;
  if (S.seen[seq]) {
    ++S.dup;
    return;
  }
  S.seen[seq] = 1;
  ++S.received;
  if (S.any && seq < S.max_seq) ++S.ooo;
  if (!S.any || seq > S.max_seq) S.max_seq = seq;
  if (!S.any) {
    S.first_ns = now;
  } else if (seq >= S.args->warmup && S.args->inter_arrival) {
    rec_add(&S.rec, now - S.prev_ns);
  }
  if (!S.args->inter_arrival && seq >= S.args->warmup) rec_add(&S.rec, now - t_ns);
  S.prev_ns = now;
  S.any = true;
  S.last_ns = now;
}

int wlb_run_subscriber(const wlb_args_t *args, wlb_poll_fn poll_fn, void *ctx) {
  memset(&S, 0, sizeof S);
  S.args = args;
  S.total = (uint64_t)args->warmup + args->count;
  S.seen = calloc(S.total, 1);
  if (!S.seen || !rec_init(&S.rec, args->count)) return 1;
  wlb_install_signals();
  const cpu_t begin = cpu_now();
  const uint64_t start = wlb_now_ns();
  int status = 0;
  wlb_ready();
  while (g_running && S.received < S.total) {
    if (poll_fn(ctx, 5) < 0) {
      status = 1;
      break;
    }
    const uint64_t now = wlb_now_ns();
    if (S.any && now - S.last_ns > 500000000ULL) break;            /* idle tail */
    if (!S.any && now - start > 15000000000ULL) break;             /* never started */
  }
  const cpu_t cpu_end = cpu_now();
  const double span = (double)(S.last_ns - S.first_ns) / 1e9;
  const uint64_t rate_n =
      args->inter_arrival ? (S.received > 1 ? S.received - 1 : S.received) : S.received;
  print_head("subscriber", args);
  printf(",\"lat_kind\":\"%s\",\"expected\":%" PRIu64 ",\"received\":%" PRIu64 ",\"lost\":%" PRIu64
         ",\"dup\":%" PRIu64 ",\"ooo\":%" PRIu64 ",\"corrupt\":%" PRIu64 ",\"recv_rate\":%.1f",
         args->inter_arrival ? "inter_arrival" : "one_way", S.total, S.received,
         S.total - S.received, S.dup, S.ooo, S.corrupt, span > 0 ? (double)rate_n / span : 0.0);
  print_latency(&S.rec);
  print_cpu(begin, cpu_end, S.received);
  printf(",\"ok\":%s}\n", status == 0 && !S.corrupt ? "true" : "false");
  fflush(stdout);
  free(S.seen);
  free(S.rec.ns);
  return status;
}

/* ---- UDP helpers ----------------------------------------------------------- */
int wlb_udp_open(const wlb_args_t *args) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(args->local_port)};
  struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(args->peer_port)};
  if (inet_pton(AF_INET, args->host, &local.sin_addr) != 1 ||
      inet_pton(AF_INET, args->host, &peer.sin_addr) != 1 ||
      bind(fd, (struct sockaddr *)&local, sizeof local) != 0 ||
      connect(fd, (struct sockaddr *)&peer, sizeof peer) != 0 ||
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

long wlb_udp_recv(int fd, uint8_t *buf, size_t cap, int timeout_ms) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    const ssize_t n = recv(fd, buf, cap, 0);
    if (n >= 0) return (long)n;
    if (errno == ECONNREFUSED || errno == EINTR) continue; /* peer not up yet */
    if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    if (attempt || timeout_ms <= 0) return 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (poll(&p, 1, timeout_ms) <= 0) return 0;
  }
  return 0;
}
