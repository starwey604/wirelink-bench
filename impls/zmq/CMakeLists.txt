# SPDX-License-Identifier: Apache-2.0
foreach(role server client)
  wlb_executable(zmq_${role} ${role}.c)
  target_link_libraries(zmq_${role} PRIVATE wlb_nanopb_proto PkgConfig::ZMQ)
endforeach()
