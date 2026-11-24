/* SPDX-License-Identifier: Apache-2.0 */
/* 8-byte hand-rolled datagram envelope shared by the raw_udp floor and the
 * nanopb implementation: what a typical "protobuf over UDP/UART" stack does.
 *   [0] kind  [1] method  [2..3] reserved  [4..7] seq (LE)  [8..] body */
#ifndef WLB_ENVELOPE_H_
#define WLB_ENVELOPE_H_
#include <stdint.h>

#define ENV_SIZE 8U
enum { ENV_REQ = 1, ENV_RESP = 2, ENV_MSG = 3 };
enum { METHOD_ADD = 1, METHOD_ECHO = 2, METHOD_SAMPLE = 3 };

static inline void put_le32(uint8_t *b, uint32_t v) {
  b[0] = (uint8_t)v;
  b[1] = (uint8_t)(v >> 8);
  b[2] = (uint8_t)(v >> 16);
  b[3] = (uint8_t)(v >> 24);
}

static inline uint32_t get_le32(const uint8_t *b) {
  return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static inline void put_le64(uint8_t *b, uint64_t v) {
  put_le32(b, (uint32_t)v);
  put_le32(b + 4, (uint32_t)(v >> 32));
}

static inline uint64_t get_le64(const uint8_t *b) {
  return (uint64_t)get_le32(b) | (uint64_t)get_le32(b + 4) << 32;
}

static inline void env_put(uint8_t *b, uint8_t kind, uint8_t method, uint32_t seq) {
  b[0] = kind;
  b[1] = method;
  b[2] = 0;
  b[3] = 0;
  put_le32(b + 4, seq);
}

#endif
