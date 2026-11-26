/* SPDX-License-Identifier: Apache-2.0 */
#include "bench.pb.h"
#include "envelope.h"
#include "tty_host.h"
#include "wlb/wlb.h"

#include <pb_decode.h>
#include <pb_encode.h>
#include <string.h>

#define NP_MAX_BODY (WLB_MAX_PAYLOAD + 32U)
#define NP_MAX_RAW (ENV_SIZE + NP_MAX_BODY + 2U)
#define NP_MAX_COBS (NP_MAX_RAW + (NP_MAX_RAW / 254U) + 2U)
#define RX_BUF_CAP 16384U

static int g_fd = -1;
static uint8_t g_rx[RX_BUF_CAP];
static size_t g_rx_len;
static uint8_t g_raw_tx[NP_MAX_RAW];
static uint8_t g_tx[NP_MAX_COBS + 1U];
static uint8_t g_rx_raw[NP_MAX_RAW];

static uint16_t crc16_ccitt(const uint8_t *data, size_t len) {
  uint16_t crc = 0xFFFFU;
  for (size_t i = 0U; i < len; ++i) {
    crc ^= (uint16_t)data[i] << 8;
    for (int b = 0; b < 8; ++b) {
      crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
    }
  }
  return crc;
}

static size_t cobs_encode(const uint8_t *src, size_t len, uint8_t *dst) {
  size_t read_idx = 0U, write_idx = 1U, code_idx = 0U;
  uint8_t code = 1U;
  while (read_idx < len) {
    if (src[read_idx] == 0U) {
      dst[code_idx] = code;
      code = 1U;
      code_idx = write_idx++;
      ++read_idx;
    } else {
      dst[write_idx++] = src[read_idx++];
      if (++code == 0xFFU) {
        dst[code_idx] = code;
        code = 1U;
        code_idx = write_idx++;
      }
    }
  }
  dst[code_idx] = code;
  return write_idx;
}

static size_t cobs_decode(const uint8_t *src, size_t len, uint8_t *dst, size_t dst_cap) {
  if (len == 0U) return 0U;
  size_t read_idx = 0U, write_idx = 0U;
  while (read_idx < len) {
    const uint8_t code = src[read_idx++];
    if (code == 0U || read_idx + (size_t)(code - 1U) > len) return 0U;
    for (uint8_t i = 1U; i < code; ++i) {
      if (write_idx >= dst_cap) return 0U;
      dst[write_idx++] = src[read_idx++];
    }
    if (code < 0xFFU && read_idx < len) {
      if (write_idx >= dst_cap) return 0U;
      dst[write_idx++] = 0U;
    }
  }
  return write_idx;
}

static int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  pb_ostream_t out = pb_ostream_from_buffer(g_raw_tx + ENV_SIZE, sizeof(g_raw_tx) - ENV_SIZE - 2U);
  if (call->kind == WLB_RPC) {
    const AddRequest req = {.a = call->a, .b = call->b};
    env_put(g_raw_tx, ENV_REQ, METHOD_ADD, call->seq);
    if (!pb_encode(&out, AddRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  } else {
    static EchoRequest req;
    if (call->length > sizeof(req.data.bytes)) return WLB_SUBMIT_ERROR;
    if (call->length > 0U) memcpy(req.data.bytes, call->data, call->length);
    req.data.size = (pb_size_t)call->length;
    env_put(g_raw_tx, ENV_REQ, METHOD_ECHO, call->seq);
    if (!pb_encode(&out, EchoRequest_fields, &req)) return WLB_SUBMIT_ERROR;
  }
  const size_t body_len = ENV_SIZE + out.bytes_written;
  const uint16_t crc = crc16_ccitt(g_raw_tx, body_len);
  g_raw_tx[body_len] = (uint8_t)(crc & 0xFFU);
  g_raw_tx[body_len + 1U] = (uint8_t)(crc >> 8);
  const size_t enc_len = cobs_encode(g_raw_tx, body_len + 2U, g_tx);
  g_tx[enc_len] = 0x00U;
  return wlb_tty_write_all(g_fd, g_tx, enc_len + 1U, 2000) == 0 ? WLB_SUBMIT_OK
                                                                  : WLB_SUBMIT_ERROR;
}

static void handle_frame(const uint8_t *buf, size_t len) {
  const uint8_t kind = buf[0];
  const uint8_t method = buf[1];
  const uint32_t seq = get_le32(buf + 4);
  pb_istream_t in = pb_istream_from_buffer(buf + ENV_SIZE, len - ENV_SIZE);
  if (kind == ENV_MSG && method == METHOD_SAMPLE) {
    static Sample sample;
    if (pb_decode(&in, Sample_fields, &sample)) {
      wlb_on_sample(sample.seq, sample.t_ns, sample.data.bytes, sample.data.size);
    }
    return;
  }
  if (kind != ENV_RESP) return;
  const int slot = wlb_slot_of(seq);
  if (slot < 0) return;
  if (method == METHOD_ADD) {
    AddResponse resp = AddResponse_init_zero;
    if (pb_decode(&in, AddResponse_fields, &resp)) {
      wlb_complete_add((uint32_t)slot, seq, resp.sum);
      return;
    }
  } else if (method == METHOD_ECHO) {
    static EchoResponse resp;
    if (pb_decode(&in, EchoResponse_fields, &resp)) {
      wlb_complete_echo((uint32_t)slot, seq, resp.data.bytes, resp.data.size);
      return;
    }
  }
  wlb_complete_fail((uint32_t)slot, seq);
}

static void drain_frames(void) {
  size_t off = 0U;
  while (off < g_rx_len) {
    uint8_t *delim = memchr(g_rx + off, 0x00, g_rx_len - off);
    if (delim == NULL) {
      if (g_rx_len - off >= NP_MAX_COBS) off = g_rx_len;
      break;
    }
    const size_t enc_len = (size_t)(delim - (g_rx + off));
    if (enc_len > 0U && enc_len <= NP_MAX_COBS) {
      const size_t raw_len = cobs_decode(g_rx + off, enc_len, g_rx_raw, sizeof(g_rx_raw));
      if (raw_len >= ENV_SIZE + 2U) {
        const size_t body_len = raw_len - 2U;
        const uint16_t rx_crc =
            (uint16_t)g_rx_raw[body_len] | ((uint16_t)g_rx_raw[body_len + 1U] << 8);
        if (rx_crc == crc16_ccitt(g_rx_raw, body_len)) {
          handle_frame(g_rx_raw, body_len);
        }
      }
    }
    off += enc_len + 1U;
  }
  if (off > 0U) {
    const size_t rem = g_rx_len - off;
    if (rem > 0U) memmove(g_rx, g_rx + off, rem);
    g_rx_len = rem;
  }
}

static int client_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  const uint64_t before = wlb_events();
  for (;;) {
    const size_t space = sizeof(g_rx) - g_rx_len;
    if (space == 0U) {
      g_rx_len = 0U;
      continue;
    }
    const long n = wlb_tty_read(g_fd, g_rx + g_rx_len, space,
                                (wlb_events() == before) ? timeout_ms : 0);
    if (n < 0) return -1;
    if (n == 0) break;
    g_rx_len += (size_t)n;
    drain_frames();
    timeout_ms = 0;
  }
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "nanopb_cdc", &args)) return 2;
  g_fd = wlb_tty_open(args.device);
  if (g_fd < 0) return 1;
  int status;
  if (args.kind == WLB_TELEMETRY) {
    status = wlb_run_subscriber(&args, client_poll, NULL);
  } else {
    const wlb_client_ops_t ops = {submit, client_poll};
    status = wlb_run_client(&args, &ops, NULL);
  }
  wlb_tty_close(g_fd);
  return status;
}
