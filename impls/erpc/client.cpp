/* SPDX-License-Identifier: Apache-2.0 */
/* eRPC host side: synchronous TCP RPC client (RPC/Echo) and oneway server (Telemetry). */
#include "bench_client.hpp"
#include "bench_server.hpp"
#include "common.hpp"

#include "erpc_client_manager.h"

#include <cstring>

using namespace erpc;
using namespace erpcShim;

namespace {

BenchRpc_client *g_rpc_client = nullptr;
bool g_erpc_error = false;

void on_client_error(erpc_status_t err, uint32_t function_id) {
  (void)function_id;
  if (err != kErpcStatus_Success) g_erpc_error = true;
}

class BenchTelemetryHandler final : public BenchTelemetry_interface {
 public:
  void Sample(uint32_t seq, uint64_t t_ns, const binary_t *data) override {
    wlb_on_sample(seq, t_ns, data->data, data->dataLength);
  }
};

int submit(void *ctx, const wlb_call_t *call) {
  (void)ctx;
  g_erpc_error = false;
  if (call->kind == WLB_RPC) {
    const int32_t sum = g_rpc_client->Add(call->a, call->b);
    if (g_erpc_error) return WLB_SUBMIT_ERROR;
    wlb_complete_add(call->slot, call->seq, sum);
    return WLB_SUBMIT_OK;
  }
  binary_t req = {.data = const_cast<uint8_t *>(call->data),
                  .dataLength = static_cast<uint32_t>(call->length)};
  binary_t *resp = g_rpc_client->Echo(&req);
  if (g_erpc_error || resp == nullptr) {
    if (resp != nullptr) {
      erpc_free(resp->data);
      erpc_free(resp);
    }
    return WLB_SUBMIT_ERROR;
  }
  wlb_complete_echo(call->slot, call->seq, resp->data, resp->dataLength);
  erpc_free(resp->data);
  erpc_free(resp);
  return WLB_SUBMIT_OK;
}

int rpc_poll(void *ctx, int timeout_ms) {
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
    WlbTcpTransport transport(args.host, args.local_port, true);
    transport.setCrc16(&crc16);
    if (transport.open() != kErpcStatus_Success) return 1;

    SimpleServer server;
    server.setTransport(&transport);
    server.setCodecFactory(&codec_factory);
    server.setMessageBufferFactory(&msg_factory);

    BenchTelemetryHandler handler;
    BenchTelemetry_service service(&handler);
    server.addService(&service);

    wlb_erpc_server_ctx_t ctx = {&transport, &server};
    const int status = wlb_run_subscriber(&args, wlb_erpc_serve_poll, &ctx);
    server.stop();
    transport.close(true);
    return status;
  }

  WlbTcpTransport transport(args.host, args.peer_port, false);
  transport.setCrc16(&crc16);
  wlb_install_signals();
  if (!wlb_erpc_connect_retry(transport)) return 1;

  ClientManager manager;
  manager.setMessageBufferFactory(&msg_factory);
  manager.setCodecFactory(&codec_factory);
  manager.setTransport(&transport);
  manager.setErrorHandler(on_client_error);

  BenchRpc_client rpc_client(&manager);
  g_rpc_client = &rpc_client;
  const wlb_client_ops_t ops = {submit, rpc_poll};
  const int status = wlb_run_client(&args, &ops, nullptr);
  transport.close(false);
  return status;
}
