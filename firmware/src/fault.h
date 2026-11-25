/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_FW_FAULT_H_
#define WLB_FW_FAULT_H_
#include "fw_harness.h"

#ifdef __cplusplus
extern "C" {
#endif
#define WLB_FAULT_MAX_FRAMES 192U
#define WLB_FAULT_TAIL 16U
static inline bool wlb_fault_kind(wlb_kind_t k) {
  return k == WLB_FLIP || k == WLB_DROP || k == WLB_INSERT;
}
static inline uint64_t wlb_fault_tag(uint32_t seq) {
  return UINT64_C(0x574c420000000000) | seq;
}
void wlb_fault_reset(const wlb_fw_case_t *c);
bool wlb_fault_active(void);
void wlb_fault_select(uint32_t seq);
bool wlb_fault_chunk(const uint8_t **data, size_t *len);
void wlb_fault_received(uint32_t seq);
void wlb_fault_report(void);
#ifdef __cplusplus
}
#endif
#endif
