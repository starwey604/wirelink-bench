/* SPDX-License-Identifier: Apache-2.0 */
#include "fw_harness.h"

static int empty_open(const struct device *uart, uint32_t baud, wlb_kind_t kind) {
  (void)uart;
  (void)baud;
  (void)kind;
  return 0;
}
static void empty_close(void) {}
static int empty_submit(const wlb_fw_call_t *call) {
  (void)call;
  return WLB_SUBMIT_ERROR;
}
static int empty_publish(uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)seq;
  (void)t_ns;
  (void)data;
  (void)length;
  return WLB_SUBMIT_ERROR;
}
static int empty_poll(int timeout_ms) {
  (void)timeout_ms;
  return 0;
}
static void empty_extra(wlb_fw_extra_stats_t *out) { *out = (wlb_fw_extra_stats_t){0}; }

const wlb_fw_impl_t wlb_fw_impl = {
#if defined(CONFIG_WLB_FW_IMPL_EMPTY_USB)
    .name = "empty_usb",
    .transport = "usb_bulk",
#else
    .name = "empty",
    .transport = "none",
#endif
    .open = empty_open,
    .close = empty_close,
    .submit = empty_submit,
    .publish = empty_publish,
    .poll = empty_poll,
    .get_extra_stats = empty_extra,
};
