// SPDX-License-Identifier: Apache-2.0
// Benchmark schema. Every library under test implements the same semantics
// (see schema/README.md); this is the Wirelink spelling.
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

// "server" is the device role, "client" the host role.
node client { lease_ms = 500; call Add; call Echo; recv Sample; }
node server { lease_ms = 500; serve Add; serve Echo; send Sample; }
