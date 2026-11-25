/* SPDX-License-Identifier: Apache-2.0 */
/* ZeroMQ + nanopb device side: ROUTER (RPC/Echo) and XPUB (Telemetry). */
#include "bench.pb.h"
#include "envelope.h"
#include "wlb/wlb.h"

#include <errno.h>
#include <pb_decode.h>
#include <pb_encode.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <zmq.h>

static void *ctx_zmq = NULL;
static void *sock = NULL;
static uint8_t rx[ENV_SIZE + WLB_MAX_PAYLOAD + 64];
static uint8_t tx[ENV_SIZE + WLB_MAX_PAYLOAD + 64];

static size_t encode_reply(uint8_t method, uint32_t seq, const pb_msgdesc_t *fields,
                           const void *message) {
  env_put(tx, ENV_RESP, method, seq);
  pb_ostream_t out = pb_ostream_from_buffer(tx + ENV_SIZE, sizeof tx - ENV_SIZE);
  if (!pb_encode(&out, fields, message)) return 0;
  return ENV_SIZE + out.bytes_written;
}

static size_t handle_request(size_t n) {
  if (n < ENV_SIZE || rx[0] != ENV_REQ) return 0;
  const uint32_t seq = get_le32(rx + 4);
  pb_istream_t in = pb_istream_from_buffer(rx + ENV_SIZE, n - ENV_SIZE);
  if (rx[1] == METHOD_ADD) {
    AddRequest request = AddRequest_init_zero;
    if (!pb_decode(&in, AddRequest_fields, &request)) return 0;
    const AddResponse response = {.sum = request.a + request.b};
    wlb_note_event();
    return encode_reply(METHOD_ADD, seq, AddResponse_fields, &response);
  }
  if (rx[1] == METHOD_ECHO) {
    static EchoRequest request;
    static EchoResponse response;
    if (!pb_decode(&in, EchoRequest_fields, &request)) return 0;
    memcpy(response.data.bytes, request.data.bytes, request.data.size);
    response.data.size = request.data.size;
    wlb_note_event();
    return encode_reply(METHOD_ECHO, seq, EchoResponse_fields, &response);
  }
  return 0;
}

static int drain_router(void) {
  int handled = 0;
  for (;;) {
    zmq_msg_t id;
    zmq_msg_init(&id);
    const int id_len = zmq_msg_recv(&id, sock, ZMQ_DONTWAIT);
    if (id_len < 0) {
      zmq_msg_close(&id);
      if (errno == EAGAIN) return handled;
      if (errno == EINTR) return handled;
      return -1;
    }
    int more = zmq_msg_more(&id);
    size_t body_len = 0;
    bool have_body = false;
    while (more) {
      zmq_msg_t part;
      zmq_msg_init(&part);
      int n = zmq_msg_recv(&part, sock, 0);
      while (n < 0 && errno == EINTR) n = zmq_msg_recv(&part, sock, 0);
      if (n < 0) {
        zmq_msg_close(&part);
        zmq_msg_close(&id);
        return -1;
      }
      more = zmq_msg_more(&part);
      if (!more && (size_t)n <= sizeof rx) {
        memcpy(rx, zmq_msg_data(&part), (size_t)n);
        body_len = (size_t)n;
        have_body = true;
      }
      zmq_msg_close(&part);
    }
    if (have_body) {
      const size_t reply_len = handle_request(body_len);
      if (reply_len > 0) {
        while (zmq_msg_send(&id, sock, ZMQ_SNDMORE) < 0) {
          if (errno != EINTR) {
            zmq_msg_close(&id);
            return -1;
          }
        }
        while (zmq_send(sock, tx, reply_len, 0) < 0) {
          if (errno != EINTR) {
            zmq_msg_close(&id);
            return -1;
          }
        }
        ++handled;
      }
    }
    zmq_msg_close(&id);
  }
}

static int serve_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  const int n = drain_router();
  if (n != 0) return n < 0 ? -1 : 0;
  if (timeout_ms <= 0 || !wlb_running()) return 0;
  zmq_pollitem_t item = {.socket = sock, .events = ZMQ_POLLIN};
  const int rc = zmq_poll(&item, 1, timeout_ms);
  if (rc < 0) return (errno == EINTR) ? 0 : -1;
  if (rc > 0 && (item.revents & ZMQ_POLLIN)) return drain_router() < 0 ? -1 : 0;
  return 0;
}

static bool wait_subscriber_ready(int timeout_ms) {
  const uint64_t deadline = wlb_now_ns() + (uint64_t)timeout_ms * 1000000ULL;
  while (wlb_running()) {
    uint8_t msg[64];
    const int n = zmq_recv(sock, msg, sizeof msg, ZMQ_DONTWAIT);
    if (n >= 1 && msg[0] == 1) return true;
    if (n < 0 && errno != EAGAIN && errno != EINTR) return false;
    const uint64_t now = wlb_now_ns();
    if (now >= deadline) return false;
    int rem_ms = (int)((deadline - now) / 1000000ULL);
    if (rem_ms <= 0) rem_ms = 1;
    zmq_pollitem_t item = {.socket = sock, .events = ZMQ_POLLIN};
    const int rc = zmq_poll(&item, 1, rem_ms);
    if (rc < 0 && errno != EINTR) return false;
  }
  return false;
}

static int publish(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)ctx;
  static Sample sample;
  sample.seq = seq;
  sample.t_ns = t_ns;
  memcpy(sample.data.bytes, data, length);
  sample.data.size = (pb_size_t)length;
  env_put(tx, ENV_MSG, METHOD_SAMPLE, seq);
  pb_ostream_t out = pb_ostream_from_buffer(tx + ENV_SIZE, sizeof tx - ENV_SIZE);
  if (!pb_encode(&out, Sample_fields, &sample)) return WLB_SUBMIT_ERROR;
  if (zmq_send(sock, tx, ENV_SIZE + out.bytes_written, ZMQ_DONTWAIT) >= 0) return WLB_SUBMIT_OK;
  if (errno == EAGAIN) return WLB_SUBMIT_WOULD_BLOCK;
  return WLB_SUBMIT_ERROR;
}

static int publish_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  if (timeout_ms > 0 && wlb_running()) usleep(1000);
  return 0;
}

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "zmq", &args)) return 2;
  ctx_zmq = zmq_ctx_new();
  if (!ctx_zmq) return 1;

  char endpoint[96];
  int status = 1;
  if (args.kind == WLB_TELEMETRY) {
    sock = zmq_socket(ctx_zmq, ZMQ_XPUB);
    if (!sock) goto out;
    int linger = 1000, nodrop = 1, sndhwm = 4096;
    zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof linger);
    zmq_setsockopt(sock, ZMQ_XPUB_NODROP, &nodrop, sizeof nodrop);
    zmq_setsockopt(sock, ZMQ_SNDHWM, &sndhwm, sizeof sndhwm);
    snprintf(endpoint, sizeof endpoint, "tcp://%s:%u", args.host, args.peer_port);
    if (zmq_connect(sock, endpoint) != 0) goto out;
    wlb_install_signals();
    if (!wait_subscriber_ready(5000)) goto out;
    status = wlb_run_publisher(&args, publish, publish_poll, NULL);
  } else {
    sock = zmq_socket(ctx_zmq, ZMQ_ROUTER);
    if (!sock) goto out;
    int linger = 0, hwm = 0;
    zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof linger);
    zmq_setsockopt(sock, ZMQ_SNDHWM, &hwm, sizeof hwm);
    zmq_setsockopt(sock, ZMQ_RCVHWM, &hwm, sizeof hwm);
    snprintf(endpoint, sizeof endpoint, "tcp://%s:%u", args.host, args.local_port);
    if (zmq_bind(sock, endpoint) != 0) {
      perror("zmq_bind");
      goto out;
    }
    status = wlb_run_server(&args, serve_poll, NULL);
  }

out:
  if (sock) zmq_close(sock);
  if (ctx_zmq) zmq_ctx_term(ctx_zmq);
  return status;
}
