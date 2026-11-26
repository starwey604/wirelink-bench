/* SPDX-License-Identifier: Apache-2.0 */
#include "usb_bulk_host.h"
#include "wlb/wlb.h"

#include <libusb-1.0/libusb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

struct wlb_usb_bulk_host {
  libusb_context *ctx;
  libusb_device_handle *handle;
  uint8_t iface_num;
  uint8_t ep_in;
  uint8_t ep_out;
  uint16_t mps_in;
  uint16_t mps_out;
  struct libusb_transfer *rx_xfer;
  struct libusb_transfer *tx_xfer;
  uint8_t rx_buf[WLB_HOST_USB_MAX_FRAME];
  uint8_t tx_buf[WLB_HOST_USB_MAX_FRAME];
  bool rx_active;
  bool tx_active;
  bool failed;
  bool closing;
  int completed_flag;
  wlb_usb_bulk_rx_cb rx_cb;
  void *user;
};

static bool find_bulk_endpoints(libusb_device *udev, uint8_t *out_iface, uint8_t *out_ep_in,
                                uint8_t *out_ep_out, uint16_t *out_mps_in, uint16_t *out_mps_out) {
  struct libusb_config_descriptor *cfg = NULL;
  if (libusb_get_active_config_descriptor(udev, &cfg) != 0 || cfg == NULL) return false;
  bool found = false;
  for (uint8_t i = 0; i < cfg->bNumInterfaces && !found; ++i) {
    const struct libusb_interface *iface = &cfg->interface[i];
    for (int a = 0; a < iface->num_altsetting && !found; ++a) {
      const struct libusb_interface_descriptor *alt = &iface->altsetting[a];
      if (alt->bInterfaceClass != LIBUSB_CLASS_VENDOR_SPEC) continue;
      uint8_t ein = 0, eout = 0;
      uint16_t min_mps = 0, mout_mps = 0;
      for (uint8_t e = 0; e < alt->bNumEndpoints; ++e) {
        const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
        if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK) continue;
        if ((ep->bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN && ein == 0) {
          ein = ep->bEndpointAddress;
          min_mps = ep->wMaxPacketSize;
        } else if ((ep->bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_OUT &&
                   eout == 0) {
          eout = ep->bEndpointAddress;
          mout_mps = ep->wMaxPacketSize;
        }
      }
      if (ein != 0 && eout != 0) {
        *out_iface = alt->bInterfaceNumber;
        *out_ep_in = ein;
        *out_ep_out = eout;
        *out_mps_in = min_mps;
        *out_mps_out = mout_mps;
        found = true;
      }
    }
  }
  libusb_free_config_descriptor(cfg);
  return found;
}

static void LIBUSB_CALL on_rx_complete(struct libusb_transfer *xfer) {
  wlb_usb_bulk_host_t *dev = (wlb_usb_bulk_host_t *)xfer->user_data;
  dev->completed_flag = 1;
  dev->rx_active = false;
  if (dev->closing) return;
  if (xfer->status == LIBUSB_TRANSFER_COMPLETED) {
    if (xfer->actual_length > 0 && xfer->actual_length < (int)WLB_HOST_USB_MAX_FRAME) {
      dev->rx_cb(dev->user, dev->rx_buf, (size_t)xfer->actual_length);
    } else if (xfer->actual_length >= (int)WLB_HOST_USB_MAX_FRAME) {
      fprintf(stderr, "usb_bulk_host: RX frame overflow (%d)\n", xfer->actual_length);
      dev->failed = true;
      return;
    }
    if (libusb_submit_transfer(dev->rx_xfer) == 0) {
      dev->rx_active = true;
    } else {
      dev->failed = true;
    }
  } else if (xfer->status != LIBUSB_TRANSFER_CANCELLED) {
    fprintf(stderr, "usb_bulk_host: RX transfer error status=%d\n", xfer->status);
    dev->failed = true;
  }
}

static void LIBUSB_CALL on_tx_complete(struct libusb_transfer *xfer) {
  wlb_usb_bulk_host_t *dev = (wlb_usb_bulk_host_t *)xfer->user_data;
  dev->completed_flag = 1;
  dev->tx_active = false;
  if (dev->closing) return;
  if (xfer->status != LIBUSB_TRANSFER_COMPLETED && xfer->status != LIBUSB_TRANSFER_CANCELLED) {
    fprintf(stderr, "usb_bulk_host: TX transfer error status=%d\n", xfer->status);
    dev->failed = true;
  }
}

wlb_usb_bulk_host_t *wlb_usb_bulk_host_open(uint16_t vid, uint16_t pid,
                                            wlb_usb_bulk_rx_cb rx_cb, void *user) {
  wlb_usb_bulk_host_t *dev = calloc(1, sizeof *dev);
  if (dev == NULL) return NULL;
  dev->rx_cb = rx_cb;
  dev->user = user;
  if (libusb_init(&dev->ctx) != 0) {
    free(dev);
    return NULL;
  }
  libusb_device **list = NULL;
  const ssize_t cnt = libusb_get_device_list(dev->ctx, &list);
  int open_err = LIBUSB_ERROR_NO_DEVICE;
  for (ssize_t i = 0; i < cnt; ++i) {
    struct libusb_device_descriptor desc;
    if (libusb_get_device_descriptor(list[i], &desc) == 0 &&
        desc.idVendor == vid && desc.idProduct == pid) {
      open_err = libusb_open(list[i], &dev->handle);
      if (open_err == 0) break;
    }
  }
  if (list != NULL) libusb_free_device_list(list, 1);
  if (dev->handle == NULL) {
    fprintf(stderr, "usb_bulk_host: cannot open %04x:%04x: %s\n", vid, pid,
            libusb_strerror((enum libusb_error)open_err));
    libusb_exit(dev->ctx);
    free(dev);
    return NULL;
  }
  if (!find_bulk_endpoints(libusb_get_device(dev->handle), &dev->iface_num, &dev->ep_in,
                           &dev->ep_out, &dev->mps_in, &dev->mps_out)) {
    fprintf(stderr, "usb_bulk_host: vendor bulk interface not found\n");
    libusb_close(dev->handle);
    libusb_exit(dev->ctx);
    free(dev);
    return NULL;
  }
  (void)libusb_set_auto_detach_kernel_driver(dev->handle, 1);
  if (libusb_claim_interface(dev->handle, dev->iface_num) != 0) {
    fprintf(stderr, "usb_bulk_host: cannot claim interface %u\n", dev->iface_num);
    libusb_close(dev->handle);
    libusb_exit(dev->ctx);
    free(dev);
    return NULL;
  }
  dev->rx_xfer = libusb_alloc_transfer(0);
  dev->tx_xfer = libusb_alloc_transfer(0);
  if (dev->rx_xfer == NULL || dev->tx_xfer == NULL) {
    wlb_usb_bulk_host_close(dev);
    return NULL;
  }
  libusb_fill_bulk_transfer(dev->rx_xfer, dev->handle, dev->ep_in, dev->rx_buf,
                            sizeof(dev->rx_buf), on_rx_complete, dev, 0);
  if (libusb_submit_transfer(dev->rx_xfer) != 0) {
    fprintf(stderr, "usb_bulk_host: failed to submit initial RX transfer\n");
    wlb_usb_bulk_host_close(dev);
    return NULL;
  }
  dev->rx_active = true;
  return dev;
}

void wlb_usb_bulk_host_close(wlb_usb_bulk_host_t *dev) {
  if (dev == NULL) return;
  dev->closing = true;
  if (dev->rx_active && dev->rx_xfer != NULL) (void)libusb_cancel_transfer(dev->rx_xfer);
  if (dev->tx_active && dev->tx_xfer != NULL) (void)libusb_cancel_transfer(dev->tx_xfer);
  const uint64_t deadline = wlb_now_ns() + 200000000ULL;
  while ((dev->rx_active || dev->tx_active) && wlb_now_ns() < deadline) {
    struct timeval tv = {0, 5000};
    (void)libusb_handle_events_timeout_completed(dev->ctx, &tv, NULL);
  }
  if (dev->rx_xfer != NULL && !dev->rx_active) libusb_free_transfer(dev->rx_xfer);
  if (dev->tx_xfer != NULL && !dev->tx_active) libusb_free_transfer(dev->tx_xfer);
  if (dev->handle != NULL) {
    (void)libusb_release_interface(dev->handle, dev->iface_num);
    libusb_close(dev->handle);
  }
  if (dev->ctx != NULL) libusb_exit(dev->ctx);
  free(dev);
}

bool wlb_usb_bulk_host_tx_busy(const wlb_usb_bulk_host_t *dev) {
  return dev == NULL || dev->tx_active;
}

int wlb_usb_bulk_host_send_async(wlb_usb_bulk_host_t *dev, const uint8_t *data, size_t len) {
  if (dev == NULL || dev->failed || len == 0U || len >= WLB_HOST_USB_MAX_FRAME) {
    return WLB_SUBMIT_ERROR;
  }
  if (dev->tx_active) return WLB_SUBMIT_WOULD_BLOCK;
  memcpy(dev->tx_buf, data, len);
  libusb_fill_bulk_transfer(dev->tx_xfer, dev->handle, dev->ep_out, dev->tx_buf, (int)len,
                            on_tx_complete, dev, 2000);
  dev->tx_xfer->flags = LIBUSB_TRANSFER_ADD_ZERO_PACKET;
  dev->tx_active = true;
  if (libusb_submit_transfer(dev->tx_xfer) != 0) {
    dev->tx_active = false;
    dev->failed = true;
    return WLB_SUBMIT_ERROR;
  }
  return WLB_SUBMIT_OK;
}

int wlb_usb_bulk_host_poll(wlb_usb_bulk_host_t *dev, int timeout_ms) {
  if (dev == NULL || dev->failed) return -1;
  dev->completed_flag = 0;
  struct timeval tv0 = {0, 0};
  if (libusb_handle_events_timeout_completed(dev->ctx, &tv0, NULL) != 0) return -1;
  if (dev->failed) return -1;
  if (!dev->completed_flag && timeout_ms > 0) {
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
    if (libusb_handle_events_timeout_completed(dev->ctx, &tv, &dev->completed_flag) != 0) {
      return -1;
    }
  }
  return dev->failed ? -1 : 0;
}
