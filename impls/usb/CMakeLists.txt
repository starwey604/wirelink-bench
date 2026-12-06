# SPDX-License-Identifier: Apache-2.0
add_library(wlb_usb_host STATIC
  usb_bulk_host.c
  tty_host.c
)
target_include_directories(wlb_usb_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(wlb_usb_host PUBLIC wlb_harness PkgConfig::LIBUSB)
target_compile_options(wlb_usb_host PRIVATE -Wall -Wextra -Wpedantic -Werror)

wlb_executable(usb_raw_bulk_client raw_bulk_client.c)
target_link_libraries(usb_raw_bulk_client PRIVATE wlb_usb_host)

wlb_executable(usb_nanopb_bulk_client nanopb_bulk_client.c)
target_link_libraries(usb_nanopb_bulk_client PRIVATE wlb_usb_host wlb_nanopb_proto)

if(TARGET Wirelink::usb)
  wlb_executable(usb_wirelink_bulk_client wirelink_bulk_client.cpp)
  target_include_directories(usb_wirelink_bulk_client PRIVATE "${PROJECT_SOURCE_DIR}/impls/wirelink")
  wirelink_target_schema(usb_wirelink_bulk_client "${PROJECT_SOURCE_DIR}/schema/bench.wl" NODE client TRANSPORT usb_bulk)

  wlb_executable(usb_wirelink_bulk_session_client wirelink_bulk_client.cpp)
  target_include_directories(usb_wirelink_bulk_session_client PRIVATE "${PROJECT_SOURCE_DIR}/impls/wirelink" "${PROJECT_SOURCE_DIR}/impls/wirelink_session")
  wirelink_target_schema(usb_wirelink_bulk_session_client "${PROJECT_SOURCE_DIR}/schema/bench_session.wl" NODE client TRANSPORT usb_bulk)
  target_compile_definitions(usb_wirelink_bulk_session_client PRIVATE WLB_WIRELINK_SESSION=1)
endif()

wlb_executable(usb_raw_cdc_client raw_cdc_client.c)
target_link_libraries(usb_raw_cdc_client PRIVATE wlb_usb_host)

wlb_executable(usb_nanopb_cdc_client nanopb_cdc_client.c)
target_link_libraries(usb_nanopb_cdc_client PRIVATE wlb_usb_host wlb_nanopb_proto)

get_target_property(_csp_inc csp INTERFACE_INCLUDE_DIRECTORIES)
wlb_executable(usb_libcsp_cdc_client libcsp_cdc_client.c csp_cdc_link.c)
target_include_directories(usb_libcsp_cdc_client SYSTEM PRIVATE ${_csp_inc})
target_link_libraries(usb_libcsp_cdc_client PRIVATE wlb_usb_host csp Threads::Threads)

wlb_executable(usb_libcsp_rdp_cdc_client libcsp_rdp_cdc_client.c csp_cdc_link.c)
target_include_directories(usb_libcsp_rdp_cdc_client SYSTEM PRIVATE ${_csp_inc})
target_link_libraries(usb_libcsp_rdp_cdc_client PRIVATE wlb_usb_host csp Threads::Threads)

wlb_executable(usb_erpc_cdc_client erpc_cdc_client.cpp)
target_include_directories(usb_erpc_cdc_client PRIVATE "${PROJECT_SOURCE_DIR}/impls/erpc")
target_link_libraries(usb_erpc_cdc_client PRIVATE wlb_usb_host wlb_erpc_stubs)
