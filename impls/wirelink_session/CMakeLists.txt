# SPDX-License-Identifier: Apache-2.0
foreach(role server client)
  wlb_executable(wirelink_session_${role} ${role}.c)
  target_include_directories(wirelink_session_${role} PRIVATE "${PROJECT_SOURCE_DIR}/impls/wirelink")
  wirelink_target_schema(wirelink_session_${role} "${PROJECT_SOURCE_DIR}/schema/bench_session.wl" NODE ${role} TRANSPORT udp)
endforeach()
