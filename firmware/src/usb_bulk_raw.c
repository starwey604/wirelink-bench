/* SPDX-License-Identifier: Apache-2.0 */
#include "usb_bulk_raw.h"

#include <errno.h>
#include <string.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>

#define RAW_USB_OUT_EP 0x01U
#define RAW_USB_IN_EP 0x81U
#define RAW_USB_FS_MPS 64U
#define RAW_USB_HS_MPS 512U

struct raw_bulk_desc {
  struct usb_if_descriptor interface;
  struct usb_ep_descriptor fs_out;
  struct usb_ep_descriptor fs_in;
  struct usb_ep_descriptor hs_out;
  struct usb_ep_descriptor hs_in;
  struct usb_desc_header terminator;
};

struct raw_bulk_priv {
  struct raw_bulk_desc *desc;
  const struct usb_desc_header **fs_desc;
  const struct usb_desc_header **hs_desc;
};

/* 2 RX headers + 1 TX header; buffers are static 32-byte aligned arrays. */
NET_BUF_POOL_FIXED_DEFINE(wlb_raw_bulk_pool, 3, 0, sizeof(struct udc_buf_info), NULL);

static uint8_t g_rx_slots[WLB_USB_BULK_RX_SLOTS][WLB_USB_BULK_MAX_FRAME] __aligned(32);
static size_t g_rx_lens[WLB_USB_BULK_RX_SLOTS];
static uint8_t g_rx_head;
static uint8_t g_rx_tail;
static uint8_t g_rx_ready_cnt;
static uint8_t g_rx_in_udc_slot;
static bool g_rx_active;
static bool g_rx_need_rearm;

static uint8_t g_tx_buf[WLB_USB_BULK_MAX_FRAME] __aligned(32);
static atomic_t g_tx_active = ATOMIC_INIT(0);
static atomic_t g_enabled = ATOMIC_INIT(0);

static uint32_t g_rx_pauses;
static uint32_t g_io_errors;
static uint32_t g_tx_busy;
static uint64_t g_wire_rx_bytes;
static uint64_t g_wire_tx_bytes;

static struct k_spinlock g_lock;
static K_SEM_DEFINE(g_wake, 0, 1);

static struct usbd_class_data *raw_class_data(void);

static struct usb_ep_descriptor *raw_out_desc(struct usbd_class_data *c_data) {
  struct raw_bulk_priv *p = usbd_class_get_private(c_data);
  struct usbd_context *ctx = usbd_class_get_ctx(c_data);
  if (USBD_SUPPORTS_HIGH_SPEED && usbd_bus_speed(ctx) == USBD_SPEED_HS) {
    return &p->desc->hs_out;
  }
  return &p->desc->fs_out;
}

static struct usb_ep_descriptor *raw_in_desc(struct usbd_class_data *c_data) {
  struct raw_bulk_priv *p = usbd_class_get_private(c_data);
  struct usbd_context *ctx = usbd_class_get_ctx(c_data);
  if (USBD_SUPPORTS_HIGH_SPEED && usbd_bus_speed(ctx) == USBD_SPEED_HS) {
    return &p->desc->hs_in;
  }
  return &p->desc->fs_in;
}

static void raw_queue_out_locked(struct usbd_class_data *c_data, k_spinlock_key_t *key) {
  if (atomic_get(&g_enabled) == 0 || g_rx_active) return;
  if (g_rx_ready_cnt >= WLB_USB_BULK_RX_SLOTS) {
    g_rx_need_rearm = true;
    ++g_rx_pauses;
    return;
  }
  const uint8_t slot = g_rx_head;
  g_rx_in_udc_slot = slot;
  g_rx_active = true;
  g_rx_need_rearm = false;
  k_spin_unlock(&g_lock, *key);

  struct usbd_context *ctx = usbd_class_get_ctx(c_data);
  struct net_buf *buf =
      net_buf_alloc_with_data(&wlb_raw_bulk_pool, g_rx_slots[slot], WLB_USB_BULK_MAX_FRAME, K_NO_WAIT);
  if (buf == NULL) {
    *key = k_spin_lock(&g_lock);
    g_rx_active = false;
    g_rx_need_rearm = true;
    ++g_io_errors;
    return;
  }
  net_buf_reset(buf);
  struct udc_buf_info *info = udc_get_buf_info(buf);
  info->ep = raw_out_desc(c_data)->bEndpointAddress;
  const int err = usbd_ep_enqueue(c_data, buf);
  *key = k_spin_lock(&g_lock);
  if (err != 0) {
    g_rx_active = false;
    g_rx_need_rearm = true;
    ++g_io_errors;
    k_spin_unlock(&g_lock, *key);
    usbd_ep_buf_free(ctx, buf);
    *key = k_spin_lock(&g_lock);
  }
}

static int raw_request(struct usbd_class_data *c_data, struct net_buf *buf, int error) {
  struct usbd_context *ctx = usbd_class_get_ctx(c_data);
  const uint8_t ep = udc_get_buf_info(buf)->ep;
  const size_t len = buf->len;
  const uint8_t out_ep = raw_out_desc(c_data)->bEndpointAddress;
  const uint8_t in_ep = raw_in_desc(c_data)->bEndpointAddress;

  usbd_ep_buf_free(ctx, buf);

  if (ep == in_ep) {
    if (error != 0) {
      k_spinlock_key_t key = k_spin_lock(&g_lock);
      ++g_io_errors;
      k_spin_unlock(&g_lock, key);
    }
    atomic_set(&g_tx_active, 0);
    k_sem_give(&g_wake);
    return 0;
  }

  if (ep != out_ep) return -EINVAL;

  k_spinlock_key_t key = k_spin_lock(&g_lock);
  g_rx_active = false;
  if (error == 0 && len > 0U && len < WLB_USB_BULK_MAX_FRAME &&
      g_rx_ready_cnt < WLB_USB_BULK_RX_SLOTS) {
    g_rx_lens[g_rx_in_udc_slot] = len;
    g_rx_head = (uint8_t)((g_rx_in_udc_slot + 1U) % WLB_USB_BULK_RX_SLOTS);
    ++g_rx_ready_cnt;
    g_wire_rx_bytes += (uint64_t)len;
    k_sem_give(&g_wake);
  } else if (error != -ECONNABORTED) {
    ++g_io_errors;
  }
  if (atomic_get(&g_enabled) != 0) {
    raw_queue_out_locked(c_data, &key);
  }
  k_spin_unlock(&g_lock, key);
  return 0;
}

static void raw_enable(struct usbd_class_data *c_data) {
  atomic_set(&g_enabled, 1);
  k_spinlock_key_t key = k_spin_lock(&g_lock);
  raw_queue_out_locked(c_data, &key);
  k_spin_unlock(&g_lock, key);
  k_sem_give(&g_wake);
}

static void raw_disable(struct usbd_class_data *c_data) {
  (void)c_data;
  atomic_set(&g_enabled, 0);
  k_sem_give(&g_wake);
}

static int raw_init(struct usbd_class_data *c_data) {
  (void)c_data;
  return 0;
}

static const void *raw_get_desc(struct usbd_class_data *c_data, enum usbd_speed speed) {
  struct raw_bulk_priv *p = usbd_class_get_private(c_data);
  if (USBD_SUPPORTS_HIGH_SPEED && speed == USBD_SPEED_HS) return p->hs_desc;
  return p->fs_desc;
}

static struct usbd_class_api raw_api = {
    .request = raw_request,
    .get_desc = raw_get_desc,
    .enable = raw_enable,
    .disable = raw_disable,
    .init = raw_init,
};

static struct raw_bulk_desc raw_desc = {
    .interface =
        {
            .bLength = sizeof(struct usb_if_descriptor),
            .bDescriptorType = USB_DESC_INTERFACE,
            .bInterfaceNumber = 0U,
            .bAlternateSetting = 0U,
            .bNumEndpoints = 2U,
            .bInterfaceClass = USB_BCC_VENDOR,
            .bInterfaceSubClass = 0x57U,
            .bInterfaceProtocol = 0x4CU,
            .iInterface = 0U,
        },
    .fs_out =
        {
            .bLength = sizeof(struct usb_ep_descriptor),
            .bDescriptorType = USB_DESC_ENDPOINT,
            .bEndpointAddress = RAW_USB_OUT_EP,
            .bmAttributes = USB_EP_TYPE_BULK,
            .wMaxPacketSize = sys_cpu_to_le16(RAW_USB_FS_MPS),
            .bInterval = 0U,
        },
    .fs_in =
        {
            .bLength = sizeof(struct usb_ep_descriptor),
            .bDescriptorType = USB_DESC_ENDPOINT,
            .bEndpointAddress = RAW_USB_IN_EP,
            .bmAttributes = USB_EP_TYPE_BULK,
            .wMaxPacketSize = sys_cpu_to_le16(RAW_USB_FS_MPS),
            .bInterval = 0U,
        },
    .hs_out =
        {
            .bLength = sizeof(struct usb_ep_descriptor),
            .bDescriptorType = USB_DESC_ENDPOINT,
            .bEndpointAddress = RAW_USB_OUT_EP,
            .bmAttributes = USB_EP_TYPE_BULK,
            .wMaxPacketSize = sys_cpu_to_le16(RAW_USB_HS_MPS),
            .bInterval = 0U,
        },
    .hs_in =
        {
            .bLength = sizeof(struct usb_ep_descriptor),
            .bDescriptorType = USB_DESC_ENDPOINT,
            .bEndpointAddress = RAW_USB_IN_EP,
            .bmAttributes = USB_EP_TYPE_BULK,
            .wMaxPacketSize = sys_cpu_to_le16(RAW_USB_HS_MPS),
            .bInterval = 0U,
        },
    .terminator = {.bLength = 0U, .bDescriptorType = 0U},
};

static const struct usb_desc_header *raw_fs_desc[] = {
    (struct usb_desc_header *)&raw_desc.interface,
    (struct usb_desc_header *)&raw_desc.fs_out,
    (struct usb_desc_header *)&raw_desc.fs_in,
    (struct usb_desc_header *)&raw_desc.terminator,
};

static const struct usb_desc_header *raw_hs_desc[] = {
    (struct usb_desc_header *)&raw_desc.interface,
    (struct usb_desc_header *)&raw_desc.hs_out,
    (struct usb_desc_header *)&raw_desc.hs_in,
    (struct usb_desc_header *)&raw_desc.terminator,
};

static struct raw_bulk_priv raw_priv = {
    .desc = &raw_desc,
    .fs_desc = raw_fs_desc,
    .hs_desc = raw_hs_desc,
};

USBD_DEFINE_CLASS(wlb_raw_bulk_0, &raw_api, &raw_priv, NULL);

static struct usbd_class_data *raw_class_data(void) { return &wlb_raw_bulk_0; }

void wlb_usb_bulk_raw_open(void) {
  k_spinlock_key_t key = k_spin_lock(&g_lock);
  g_rx_ready_cnt = 0U;
  g_rx_tail = g_rx_head;
  g_rx_pauses = 0U;
  g_io_errors = 0U;
  g_tx_busy = 0U;
  g_wire_rx_bytes = 0ULL;
  g_wire_tx_bytes = 0ULL;
  if (g_rx_need_rearm && !g_rx_active && atomic_get(&g_enabled) != 0) {
    raw_queue_out_locked(raw_class_data(), &key);
  }
  k_spin_unlock(&g_lock, key);
  k_sem_reset(&g_wake);
}

void wlb_usb_bulk_raw_close(void) {
  for (int i = 0; i < 200 && atomic_get(&g_tx_active) != 0; ++i) {
    (void)k_sem_take(&g_wake, K_MSEC(1));
  }
}

void wlb_usb_bulk_raw_service(void) {
  k_spinlock_key_t key = k_spin_lock(&g_lock);
  if (g_rx_need_rearm && !g_rx_active && g_rx_ready_cnt < WLB_USB_BULK_RX_SLOTS &&
      atomic_get(&g_enabled) != 0) {
    raw_queue_out_locked(raw_class_data(), &key);
  }
  k_spin_unlock(&g_lock, key);
}

const uint8_t *wlb_usb_bulk_raw_rx_peek(size_t *out_len) {
  k_spinlock_key_t key = k_spin_lock(&g_lock);
  if (g_rx_ready_cnt == 0U) {
    k_spin_unlock(&g_lock, key);
    return NULL;
  }
  const uint8_t slot = g_rx_tail;
  *out_len = g_rx_lens[slot];
  k_spin_unlock(&g_lock, key);
  return g_rx_slots[slot];
}

void wlb_usb_bulk_raw_rx_consume(void) {
  k_spinlock_key_t key = k_spin_lock(&g_lock);
  if (g_rx_ready_cnt > 0U) {
    g_rx_tail = (uint8_t)((g_rx_tail + 1U) % WLB_USB_BULK_RX_SLOTS);
    --g_rx_ready_cnt;
  }
  if (g_rx_need_rearm && !g_rx_active && g_rx_ready_cnt < WLB_USB_BULK_RX_SLOTS &&
      atomic_get(&g_enabled) != 0) {
    raw_queue_out_locked(raw_class_data(), &key);
  }
  k_spin_unlock(&g_lock, key);
}

bool wlb_usb_bulk_raw_tx_busy(void) { return atomic_get(&g_tx_active) != 0; }

uint8_t *wlb_usb_bulk_raw_tx_buf(void) { return g_tx_buf; }

int wlb_usb_bulk_raw_tx_send(size_t len) {
  if (len == 0U || len >= WLB_USB_BULK_MAX_FRAME) return -EINVAL;
  if (atomic_get(&g_enabled) == 0) {
    ++g_tx_busy;
    return -EAGAIN;
  }
  if (atomic_cas(&g_tx_active, 0, 1) == 0) {
    ++g_tx_busy;
    return -EBUSY;
  }
  struct usbd_class_data *c_data = raw_class_data();
  struct usbd_context *ctx = usbd_class_get_ctx(c_data);
  struct net_buf *buf =
      net_buf_alloc_with_data(&wlb_raw_bulk_pool, g_tx_buf, len, K_NO_WAIT);
  if (buf == NULL) {
    atomic_set(&g_tx_active, 0);
    ++g_tx_busy;
    return -ENOMEM;
  }
  struct usb_ep_descriptor *in_desc = raw_in_desc(c_data);
  struct udc_buf_info *info = udc_get_buf_info(buf);
  info->ep = in_desc->bEndpointAddress;
  const size_t mps = sys_le16_to_cpu(in_desc->wMaxPacketSize);
  if (mps > 0U && (len % mps) == 0U) {
    udc_ep_buf_set_zlp(buf);
  }
  const int err = usbd_ep_enqueue(c_data, buf);
  if (err != 0) {
    atomic_set(&g_tx_active, 0);
    usbd_ep_buf_free(ctx, buf);
    if (err == -ENOMEM || err == -EBUSY) {
      ++g_tx_busy;
      return -EAGAIN;
    }
    ++g_io_errors;
    return err;
  }
  g_wire_tx_bytes += (uint64_t)len;
  return 0;
}

int wlb_usb_bulk_raw_wait(int timeout_ms) {
  return k_sem_take(&g_wake, timeout_ms > 0 ? K_MSEC(timeout_ms) : K_NO_WAIT);
}

void wlb_usb_bulk_raw_stats(wlb_usb_bulk_raw_stats_t *out) {
  k_spinlock_key_t key = k_spin_lock(&g_lock);
  *out = (wlb_usb_bulk_raw_stats_t){
      .rx_pauses = g_rx_pauses,
      .io_errors = g_io_errors,
      .tx_busy = g_tx_busy,
      .wire_rx_bytes = g_wire_rx_bytes,
      .wire_tx_bytes = g_wire_tx_bytes,
      .enabled = atomic_get(&g_enabled) != 0,
  };
  k_spin_unlock(&g_lock, key);
}
