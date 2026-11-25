// SPDX-License-Identifier: Apache-2.0
// Benchmark schema for stream-framed UART (COBS/CRC16). Identical messages and
// RPCs to schema/bench.wl, with framing = cobs_crc16 on both nodes.
message AddRequest @id(20) { int32 a @id(1); int32 b @id(2); }
message AddResponse @id(21) { int32 sum @id(1); }
message EchoRequest @id(22) { bytes<2000> data @id(1); }
message EchoResponse @id(23) { bytes<2000> data @id(1); }
message Sample @id(30) {
  uint32 seq @id(1);
  uint64 t_ns @id(2);
  bytes<2000> data @id(3);
}
rpc Add(AddRequest) -> AddResponse;
rpc Echo(EchoRequest) -> EchoResponse;

// "server" is the device/responder role, "client" the requester/subscriber role.
node client { framing = cobs_crc16; call Add; call Echo; recv Sample; }
node server { framing = cobs_crc16; serve Add; serve Echo; send Sample; }
