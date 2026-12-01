# SPDX-License-Identifier: Apache-2.0
# Wirelink as a subproject: core + its own UDP transport, nothing else.
set(WIRELINK_INSTALL OFF CACHE BOOL "" FORCE)
set(WIRELINK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(WIRELINK_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(WIRELINK_BUILD_UDP_ADAPTER ON CACHE BOOL "" FORCE)
if(LIBUSB_FOUND AND EXISTS "${WLB_ASTRIAL_DIR}/CMakeLists.txt")
  set(WIRELINK_BUILD_ASTRIAL_USB_ADAPTER ON CACHE BOOL "" FORCE)
  set(WIRELINK_ASTRIAL_SOURCE_DIR "${WLB_ASTRIAL_DIR}" CACHE PATH "" FORCE)
endif()
set(WIRELINK_WLC_EXECUTABLE "${WLB_WLC}" CACHE FILEPATH "" FORCE)
set(WIRELINK_ASIO_INCLUDE_DIR "${WLB_ASIO_INCLUDE_DIR}" CACHE PATH "" FORCE)
add_subdirectory("${WLB_WIRELINK_DIR}" "${CMAKE_BINARY_DIR}/wirelink" EXCLUDE_FROM_ALL)

set(_schema "${PROJECT_SOURCE_DIR}/schema/bench.wl")
foreach(role server client)
  wlb_executable(wirelink_${role} ${role}.c)
  wirelink_target_schema(wirelink_${role} "${_schema}" NODE ${role} TRANSPORT udp)
endforeach()
