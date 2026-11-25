/* SPDX-License-Identifier: Apache-2.0 */
/* eRPC device side: TCP server (RPC/Echo) and TCP client (oneway Telemetry). */
#include "bench_client.hpp"
#include "bench_server.hpp"
#include "common.hpp"

#include "erpc_client_manager.h"

#include <cstring>

using namespace erpc;
using namespace erpcShim;

namespace {

class BenchRpcHandler final : public BenchRpc_interface {
 public:
  int32_t Add(int32_t a, int32_t b) override {
    wlb_note_event();
    return a + b;
  }

  binary_t *Echo(const binary_t *data) override {
    auto *res = static_cast<binary_t *>(erpc_malloc(sizeof(binary_t)));
    res->dataLength = data->dataLength;
    res->data = static_cast<uint8_t *>(erpc_malloc(res->dataLength > 0 ? res->dataLength : 1U));
    if (res->dataLength > 0) std::memcpy(res->data, data->data, res->dataLength);
    wlb_note_event();
    return res;
  }
};

BenchTelemetry_client *g_tel_client = nullptr;
bool g_erpc_error = false;

void on_client_error(erpc_status_t err, uint32_t function_id) {
  (void)function_id;
  if (err != kErpcStatus_Success) g_erpc_error = true;
}

int publish(void *ctx, uint32_t seq, uint64_t t_ns, const uint8_t *data, size_t length) {
  (void)ctx;
  if (length > WLB_MAX_PAYLOAD) return WLB_SUBMIT_ERROR;
  binary_t bin = {.data = const_cast<uint8_t *>(data), .dataLength = static_cast<uint32_t>(length)};
  g_erpc_error = false;
  g_tel_client->Sample(seq, t_ns, &bin);
  return g_erpc_error ? WLB_SUBMIT_ERROR : WLB_SUBMIT_OK;
}

int publish_poll(void *ctx, int timeout_ms) {
  (void)ctx;
  (void)timeout_ms;
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  wlb_args_t args;
  if (!wlb_parse_args(argc, argv, "erpc", &args)) return 2;

  WlbMessageBufferFactory msg_factory;
  BasicCodecFactory codec_factory;
  Crc16 crc16;

  if (args.kind == WLB_TELEMETRY) {
    WlbTcpTransport transport(args.host, args.peer_port, false);
    transport.setCrc16(&crc16);
    wlb_install_signals();
    if (!wlb_erpc_connect_retry(transport)) return 1;

    ClientManager manager;
    manager.setMessageBufferFactory(&msg_factory);
    manager.setCodecFactory(&codec_factory);
    manager.setTransport(&transport);
    manager.setErrorHandler(on_client_error);

    BenchTelemetry_client tel_client(&manager);
    g_tel_client = &tel_client;
    const int status = wlb_run_publisher(&args, publish, publish_poll, nullptr);
    transport.close(false);
    return status;
  }

  WlbTcpTransport transport(args.host, args.local_port, true);
  transport.setCrc16(&crc16);
  if (transport.open() != kErpcStatus_Success) return 1;

  SimpleServer server;
  server.setTransport(&transport);
  server.setCodecFactory(&codec_factory);
  server.setMessageBufferFactory(&msg_factory);

  BenchRpcHandler handler;
  BenchRpc_service service(&handler);
  server.addService(&service);

  wlb_erpc_server_ctx_t ctx = {&transport, &server};
  const int status = wlb_run_server(&args, wlb_erpc_serve_poll, &ctx);
  server.stop();
  transport.close(true);
  return status;
}
