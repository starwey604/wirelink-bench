/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_FW_USB_BULK_RAW_H_
#define WLB_FW_USB_BULK_RAW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WLB_USB_BULK_MAX_FRAME 2560U
#define WLB_USB_BULK_RX_SLOTS 2U

typedef struct {
  uint32_t rx_pauses;
  uint32_t io_errors;
  uint32_t tx_busy;
  uint64_t wire_rx_bytes;
  uint64_t wire_tx_bytes;
  bool enabled;
} wlb_usb_bulk_raw_stats_t;

void wlb_usb_bulk_raw_open(void);
void wlb_usb_bulk_raw_close(void);
void wlb_usb_bulk_raw_service(void);

const uint8_t *wlb_usb_bulk_raw_rx_peek(size_t *out_len);
void wlb_usb_bulk_raw_rx_consume(void);

bool wlb_usb_bulk_raw_tx_busy(void);
uint8_t *wlb_usb_bulk_raw_tx_buf(void);
int wlb_usb_bulk_raw_tx_send(size_t len);
int wlb_usb_bulk_raw_wait(int timeout_ms);
void wlb_usb_bulk_raw_stats(wlb_usb_bulk_raw_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* WLB_FW_USB_BULK_RAW_H_ */
