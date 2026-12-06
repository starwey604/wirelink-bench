/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "csp_bench.h"
#include "envelope.h"
#include "wlb/wlb.h"

#include <csp/csp.h>
#include <string.h>
#include <unistd.h>

/* UDP and KISS differ only in link setup and whether CRC32 is supplied by KISS. */
typedef struct {
  csp_socket_t listener;
  csp_conn_t *rpc, *sample;
  uint32_t outstanding;
  wlb_kind_t kind;
} rdp_client_t;

static int submit(void *ctx, const wlb_call_t *call) {
  rdp_client_t *client = ctx;
  if (call->length > WLB_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  csp_packet_t *pkt = csp_buffer_get(0);
  if (!pkt) return WLB_SUBMIT_WOULD_BLOCK;
  put_le32(pkt->data, call->seq);
  if (call->kind == WLB_RPC) {
    put_le32(pkt->data + 4, (uint32_t)call->a);
    put_le32(pkt->data + 8, (uint32_t)call->b);
    pkt->length = 12;
  } else {
    memcpy(pkt->data + 4, call->data, call->length);
    pkt->length = (uint16_t)(4 + call->length);
  }
  csp_send(client->rpc, pkt);
  ++client->outstanding;
  return WLB_SUBMIT_OK;
}

static bool receive_samples(csp_conn_t *conn, uint32_t wait) {
  csp_packet_t *pkt = csp_read(conn, wait);
  const bool received = pkt != NULL;
  for (; pkt; pkt = csp_read(conn, 0)) {
    if (pkt->length >= 12)
      wlb_on_sample(get_le32(pkt->data), get_le64(pkt->data + 4), pkt->data + 12, pkt->length - 12U);
    csp_buffer_free(pkt);
  }
  return received;
}

static bool receive_replies(rdp_client_t *client, uint32_t wait) {
  csp_packet_t *pkt = csp_read(client->rpc, wait);
  const bool received = pkt != NULL;
  for (; pkt; pkt = csp_read(client->rpc, 0)) {
    if (pkt->length >= 4) {
      uint32_t seq = get_le32(pkt->data);
      int slot = wlb_slot_of(seq);
      if (slot >= 0) {
        --client->outstanding;
        if (client->kind == WLB_ECHO)
          wlb_complete_echo((uint32_t)slot, seq, pkt->data + 4, pkt->length - 4U);
        else if (pkt->length == 8)
          wlb_complete_add((uint32_t)slot, seq, (int32_t)get_le32(pkt->data + 4));
        else
          wlb_complete_fail((uint32_t)slot, seq);
      }
    }
    csp_buffer_free(pkt);
  }
  return received;
}

static int client_poll(void *ctx, int timeout_ms) {
  rdp_client_t *client = ctx;
  if (client->kind == WLB_TELEMETRY) {
    if (!client->sample) client->sample = csp_accept(&client->listener, timeout_ms);
    if (client->sample) receive_samples(client->sample, timeout_ms);
  } else if (client->kind == WLB_MIXED) {
    /* RDP rounds positive read timeouts up to conn_timeout. Check both
     * queues each pass so waiting for Add never prevents Sample ACKs. */
    const uint64_t deadline = wlb_now_ns() + (timeout_ms > 0 ? (uint64_t)timeout_ms * 1000000 : 0);
    for (;;) {
      const bool samples = receive_samples(client->sample, 0);
      if (receive_replies(client, 0) || samples) break;
      const uint64_t now = wlb_now_ns();
      if (now >= deadline) break;
      const uint64_t remaining_us = (deadline - now + 999) / 1000;
      usleep(remaining_us < 100 ? remaining_us : 100);
    }
  } else if (client->outstanding) {
    receive_replies(client, timeout_ms);
  } else if (timeout_ms > 0) {
    usleep(1000);
  }
  return 0;
}

static int run_rdp_client(const wlb_args_t *args, uint32_t opts) {
  rdp_client_t client = {.listener = {.opts = opts}, .kind = args->kind};
  int status = 1;
  if (args->kind == WLB_TELEMETRY) {
    if (csp_bind(&client.listener, WLB_CSP_PORT_SAMPLE) != CSP_ERR_NONE) return 1;
    if (csp_listen(&client.listener, 1) == CSP_ERR_NONE)
      status = wlb_run_subscriber(args, client_poll, &client);
    csp_socket_close(&client.listener);
  } else {
    uint8_t port = args->kind == WLB_ECHO ? WLB_CSP_PORT_ECHO : WLB_CSP_PORT_ADD;
    client.rpc = csp_connect(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, port, 2000, opts);
    if (!client.rpc) return 1;
    if (args->kind == WLB_MIXED)
      client.sample = csp_connect(CSP_PRIO_NORM, WLB_CSP_SERVER_ADDR, WLB_CSP_PORT_SAMPLE, 2000, opts);
    if (args->kind != WLB_MIXED || client.sample) {
      const wlb_client_ops_t ops = {submit, client_poll};
      status = wlb_run_client(args, &ops, &client);
    }
  }
  csp_close(client.sample);
  csp_close(client.rpc);
  return status;
}
