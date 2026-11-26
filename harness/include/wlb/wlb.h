/* SPDX-License-Identifier: Apache-2.0 */
/* wirelink-bench harness: every library implements only its transport/codec
 * glue (submit/poll/publish callbacks). Window management, payload generation,
 * validation, timing, percentiles and the JSON report live here, so all
 * implementations are measured by exactly the same code. */
#ifndef WLB_H_
#define WLB_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WLB_MAX_PAYLOAD 2000U
#define WLB_MAX_WINDOW 64U

typedef enum { WLB_RPC, WLB_ECHO, WLB_TELEMETRY, WLB_MIXED } wlb_kind_t;

typedef struct {
  const char *impl;
  wlb_kind_t kind;
  uint32_t size;      /* echo / telemetry payload bytes */
  uint32_t window;    /* outstanding RPCs */
  uint32_t count;     /* measured operations / samples */
  uint32_t warmup;    /* unmeasured operations / samples before `count` */
  uint32_t rate_hz;   /* telemetry rate; 0 = as fast as possible */
  const char *host;
  uint16_t local_port;
  uint16_t peer_port;
  uint32_t timeout_ms; /* per-RPC deadline enforced by the harness */
  const char *device;  /* optional serial / CDC device path */
  uint16_t usb_vid;    /* optional USB vendor ID */
  uint16_t usb_pid;    /* optional USB product ID */
  bool inter_arrival;  /* use host inter-arrival intervals for subscriber latency */
} wlb_args_t;

/* Parses: --scenario rpc|echo|telemetry --size N --window N --count N
 * --warmup N --rate HZ --host IPV4 --local PORT --peer PORT --timeout-ms N */
bool wlb_parse_args(int argc, char **argv, const char *impl, wlb_args_t *out);

uint64_t wlb_now_ns(void);
uint32_t wlb_now_ms(void);
void wlb_install_signals(void);
bool wlb_running(void);
void wlb_ready(void); /* prints READY for the orchestrator */

/* Deterministic payloads. */
void wlb_fill(uint8_t *data, size_t length, uint32_t seq);
bool wlb_check(const uint8_t *data, size_t length, uint32_t seq);
void wlb_add_operands(uint32_t seq, int32_t *a, int32_t *b);

/* Monotonic counter of handled events (completions, samples, served calls).
 * A poll callback may skip blocking when it already made progress. */
uint64_t wlb_events(void);
void wlb_note_event(void);

/* ---- RPC client --------------------------------------------------------- */
typedef struct {
  wlb_kind_t kind; /* WLB_RPC (Add) or WLB_ECHO */
  uint32_t slot;
  uint32_t seq;
  int32_t a, b;
  const uint8_t *data;
  size_t length;
} wlb_call_t;

enum { WLB_SUBMIT_OK = 0, WLB_SUBMIT_WOULD_BLOCK = 1, WLB_SUBMIT_ERROR = -1 };

typedef struct {
  /* Start one call. Must not block. */
  int (*submit)(void *ctx, const wlb_call_t *call);
  /* Process I/O; block at most timeout_ms only if nothing was processed. */
  int (*poll)(void *ctx, int timeout_ms);
} wlb_client_ops_t;

/* Completion entry points for implementations (call from poll context). */
void wlb_complete_add(uint32_t slot, uint32_t seq, int32_t sum);
void wlb_complete_echo(uint32_t slot, uint32_t seq, const uint8_t *data, size_t length);
void wlb_complete_fail(uint32_t slot, uint32_t seq);
/* Datagram-style implementations carry only seq on the wire. */
int wlb_slot_of(uint32_t seq);

int wlb_run_client(const wlb_args_t *args, const wlb_client_ops_t *ops, void *ctx);

/* ---- Server / publisher / subscriber ----------------------------------- */
typedef int (*wlb_poll_fn)(void *ctx, int timeout_ms);
/* Publish one sample: WLB_SUBMIT_OK / WLB_SUBMIT_WOULD_BLOCK / WLB_SUBMIT_ERROR. */
typedef int (*wlb_publish_fn)(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data,
                              size_t length);

/* Serves until SIGINT/SIGTERM, then prints the server report. */
int wlb_run_server(const wlb_args_t *args, wlb_poll_fn poll, void *ctx);
int wlb_run_publisher(const wlb_args_t *args, wlb_publish_fn publish, wlb_poll_fn poll, void *ctx);
int wlb_run_subscriber(const wlb_args_t *args, wlb_poll_fn poll, void *ctx);
void wlb_on_sample(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length);

/* ---- Plain UDP helpers (for impls without their own transport) ---------- */
int wlb_udp_open(const wlb_args_t *args); /* bound + connected, nonblocking */
/* Waits up to timeout_ms if nothing is readable; returns bytes or 0 / -1. */
long wlb_udp_recv(int fd, uint8_t *buf, size_t cap, int timeout_ms);

#endif
