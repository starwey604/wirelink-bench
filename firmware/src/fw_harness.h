/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_FW_HARNESS_H_
#define WLB_FW_HARNESS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WLB_FW_MAX_PAYLOAD 2000U
#define WLB_FW_MAX_WINDOW 64U
#define WLB_FW_MAX_LAT_SAMPLES 4096U
#define WLB_FW_MAX_SEEN_BITS 8192U

typedef enum { WLB_RPC = 0, WLB_ECHO = 1, WLB_TELEMETRY = 2, WLB_MIXED = 3, WLB_FLIP, WLB_DROP, WLB_INSERT } wlb_kind_t;

typedef struct {
  uint32_t baud;
  wlb_kind_t kind;
  uint32_t size;
  uint32_t window;
  uint32_t count;
  uint32_t warmup;
  uint32_t rate_hz;
  uint32_t timeout_ms, fault_stride;
} wlb_fw_case_t;

typedef struct {
  wlb_kind_t kind;
  uint32_t slot;
  uint32_t seq;
  int32_t a, b;
  const uint8_t *data;
  size_t length;
} wlb_fw_call_t;

typedef struct {
  uint32_t rx_pauses;
  uint32_t io_errors, frame_rejects, read_timeouts;
  uint32_t tx_busy;
  uint64_t wire_rx_bytes;
  uint64_t wire_tx_bytes;
} wlb_fw_extra_stats_t;

enum { WLB_SUBMIT_OK = 0, WLB_SUBMIT_WOULD_BLOCK = 1, WLB_SUBMIT_ERROR = -1 };

typedef struct {
  const char *name;
  const char *transport;
  int (*open)(const struct device *uart, uint32_t baud, wlb_kind_t kind);
  void (*close)(void);
  int (*submit)(const wlb_fw_call_t *call);
  int (*publish)(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length);
  int (*poll)(int timeout_ms);
  void (*get_extra_stats)(wlb_fw_extra_stats_t *out);
} wlb_fw_impl_t;

extern const wlb_fw_impl_t wlb_fw_impl;

uint32_t wlb_now_ms(void);
uint32_t wlb_timeout_ms(void);
bool wlb_stop_requested(void);
void wlb_fill(uint8_t *data, size_t length, uint32_t seq);
bool wlb_check(const uint8_t *data, size_t length, uint32_t seq);
void wlb_add_operands(uint32_t seq, int32_t *a, int32_t *b);

uint64_t wlb_events(void);
void wlb_note_event(void);

void wlb_complete_add(uint32_t slot, uint32_t seq, int32_t sum);
void wlb_complete_echo(uint32_t slot, uint32_t seq, const uint8_t *data, size_t length);
void wlb_complete_fail(uint32_t slot, uint32_t seq);
int wlb_slot_of(uint32_t seq);

void wlb_on_sample(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* WLB_FW_HARNESS_H_ */
