/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WLB_USB_BULK_HOST_H_
#define WLB_USB_BULK_HOST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WLB_HOST_USB_MAX_FRAME 2560U

typedef void (*wlb_usb_bulk_rx_cb)(void *user, const uint8_t *data, size_t len);

typedef struct wlb_usb_bulk_host wlb_usb_bulk_host_t;

wlb_usb_bulk_host_t *wlb_usb_bulk_host_open(uint16_t vid, uint16_t pid,
                                            wlb_usb_bulk_rx_cb rx_cb, void *user);
void wlb_usb_bulk_host_close(wlb_usb_bulk_host_t *dev);
bool wlb_usb_bulk_host_tx_busy(const wlb_usb_bulk_host_t *dev);
int wlb_usb_bulk_host_send_async(wlb_usb_bulk_host_t *dev, const uint8_t *data, size_t len);
int wlb_usb_bulk_host_poll(wlb_usb_bulk_host_t *dev, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* WLB_USB_BULK_HOST_H_ */
