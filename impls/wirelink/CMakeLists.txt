# SPDX-License-Identifier: Apache-2.0
# Wirelink as a subproject: core + its own UDP transport, nothing else.
set(WIRELINK_INSTALL OFF CACHE BOOL "" FORCE)
set(WIRELINK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(WIRELINK_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(WIRELINK_BUILD_UDP_ADAPTER ON CACHE BOOL "" FORCE)
set(WIRELINK_WLC_EXECUTABLE "${WLB_WLC}" CACHE FILEPATH "" FORCE)
set(WIRELINK_ASIO_INCLUDE_DIR "${WLB_ASIO_INCLUDE_DIR}" CACHE PATH "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
add_subdirectory("${WLB_WIRELINK_DIR}" "${CMAKE_BINARY_DIR}/wirelink" EXCLUDE_FROM_ALL)

set(_schema "${PROJECT_SOURCE_DIR}/schema/bench.wl")
foreach(role server client)
  wirelink_wlc_generate(TARGET wlb_wirelink_${role}_protocol SCHEMA "${_schema}" NODE ${role})
  wlb_executable(wirelink_${role} ${role}.c)
  target_link_libraries(wirelink_${role} PRIVATE wlb_wirelink_${role}_protocol Wirelink::udp)
endforeach()
