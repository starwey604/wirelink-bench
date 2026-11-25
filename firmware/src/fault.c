/* SPDX-License-Identifier: Apache-2.0 */
#include "fault.h"
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* S8 runs at 200 Hz with <=64 application bytes. Timestamps from different
 * boards are never subtracted. Zero is reserved for absent observations. */
static const wlb_fw_case_t *cfg;
static uint32_t started;
static uint32_t stamps[WLB_FAULT_MAX_FRAMES];
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
static uint8_t damaged[WLB_FAULT_MAX_FRAMES];
static uint32_t current, bytes, injected, until;
static uint8_t edited[256] __aligned(4);
#endif

void wlb_fault_reset(const wlb_fw_case_t *c) {
  cfg = wlb_fault_kind(c->kind) ? c : NULL;
  if (!cfg) return;
  started = k_cycle_get_32();
  memset(stamps, 0, sizeof(stamps));
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  memset(damaged, 0, sizeof(damaged));
  bytes = injected = current = 0;
  until = cfg->fault_stride;
#endif
}

bool wlb_fault_active(void) { return cfg != NULL; }

static uint32_t stamp(void) {
  return 1U + k_cyc_to_us_floor32(k_cycle_get_32() - started);
}

#if defined(CONFIG_WLB_FW_ROLE_SERVER)
void wlb_fault_select(uint32_t seq) { current = seq; }

/* Apply the same byte clock to complete frames and fragmented KISS writes.
 * Injection starts after warmup and ends before a clean recovery tail. */
bool wlb_fault_chunk(const uint8_t **data, size_t *len) {
  if (!cfg) return true;
  if (!stamps[current]) stamps[current] = stamp();
  if (current < cfg->warmup || current + WLB_FAULT_TAIL >= cfg->warmup + cfg->count)
    return true;
  const size_t n = *len;
  if (n > sizeof(edited) - 3U) return false;
  bytes += n;
  if (until > n) { until -= n; return true; }
  size_t at = 0, out = 0;
  while (at < n) {
    uint8_t b = (*data)[at++];
    if (--until == 0U) {
      until = cfg->fault_stride;
      damaged[current] = 1;
      ++injected;
      if (cfg->kind == WLB_DROP) continue;
      if (cfg->kind == WLB_INSERT) edited[out++] = 0xa7;
      else b ^= (uint8_t)(1U << ((injected - 1U) & 7U));
    }
    edited[out++] = b;
  }
  *data = edited;
  *len = out;
  return true;
}
#else
void wlb_fault_received(uint32_t seq) {
  if (cfg && seq < cfg->count + cfg->warmup && !stamps[seq]) stamps[seq] = stamp();
}
#endif

void wlb_fault_report(void) {
  if (!cfg) return;
#if defined(CONFIG_WLB_FW_ROLE_SERVER)
  printk(",\"injected\":%u,\"exposed_bytes\":%u,\"damaged_seq\":[", injected, bytes);
  bool first = true;
  for (uint32_t i = 0; i < cfg->count + cfg->warmup; ++i) {
    if (damaged[i]) { printk("%s%u", first ? "" : ",", i); first = false; }
  }
  printk("],\"tx_us\":[");
#else
  printk(",\"valid_rx_us\":[");
#endif
  for (uint32_t i = 0; i < cfg->count + cfg->warmup; ++i)
    printk("%s%u", i ? "," : "", stamps[i]);
  printk("]");
}
