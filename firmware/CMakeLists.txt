# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.21.0)

get_filename_component(_bench_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT DEFINED WLB_WIRELINK_DIR)
  get_filename_component(_sibling_wirelink "${_bench_root}/../wirelink" ABSOLUTE)
  if(EXISTS "${_sibling_wirelink}/zephyr/module.yml")
    set(WLB_WIRELINK_DIR "${_sibling_wirelink}")
  else()
    set(WLB_WIRELINK_DIR "${_bench_root}/deps/wirelink")
  endif()
endif()
list(APPEND ZEPHYR_EXTRA_MODULES
  "${WLB_WIRELINK_DIR}"
  "${_bench_root}/deps/libcsp"
)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
if(CONFIG_WLB_FW_IMPL_ERPC OR CONFIG_WLB_FW_IMPL_ERPC_CDC OR CONFIG_CPP)
  project(wirelink_bench_fw LANGUAGES C CXX)
else()
  project(wirelink_bench_fw LANGUAGES C)
endif()

if(CONFIG_WLB_FW_TRANSPORT_USB AND NOT CONFIG_WLB_FW_WIRELINK_USB_DEVICE)
  include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
endif()

target_include_directories(app PRIVATE "${_bench_root}/impls/common")
target_sources(app PRIVATE src/main.c)
if(NOT CONFIG_WLB_FW_IMPL_EMPTY AND NOT CONFIG_WLB_FW_IMPL_EMPTY_USB)
  target_sources(app PRIVATE src/fault.c)
endif()
target_compile_features(app PRIVATE c_std_11)
target_compile_options(app PRIVATE
  $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Wno-type-limits -Werror>
  $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>
)

if(CONFIG_WLB_FW_IMPL_EMPTY OR CONFIG_WLB_FW_IMPL_EMPTY_USB)
  target_sources(app PRIVATE src/impl_empty.c)
elseif(CONFIG_WLB_FW_IMPL_RAW_UART OR CONFIG_WLB_FW_IMPL_RAW_CDC)
  target_sources(app PRIVATE src/impl_raw_uart.c)
elseif(CONFIG_WLB_FW_IMPL_RAW_USB_BULK)
  target_sources(app PRIVATE src/usb_bulk_raw.c src/impl_raw_usb_bulk.c)
elseif(CONFIG_WLB_FW_IMPL_NANOPB_COBS OR CONFIG_WLB_FW_IMPL_NANOPB_CDC OR CONFIG_WLB_FW_IMPL_NANOPB_USB_BULK)
  if(NOT DEFINED WLB_NANOPB_PYTHON)
    set(WLB_NANOPB_PYTHON "/usr/bin/python3")
  endif()
  set(_nanopb_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/nanopb_gen")
  set(_schema_dir "${_bench_root}/schema")
  add_custom_command(
    OUTPUT "${_nanopb_gen_dir}/bench.pb.c" "${_nanopb_gen_dir}/bench.pb.h"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_nanopb_gen_dir}"
    COMMAND "${WLB_NANOPB_PYTHON}"
            "${_bench_root}/modules/lib/nanopb/generator/nanopb_generator.py"
            -q -I "${_schema_dir}" -D "${_nanopb_gen_dir}" bench.proto
    WORKING_DIRECTORY "${_schema_dir}"
    DEPENDS "${_schema_dir}/bench.proto" "${_schema_dir}/bench.options"
    COMMENT "nanopb: generating bench.pb.c/h"
  )
  add_library(wlb_nanopb_gen STATIC "${_nanopb_gen_dir}/bench.pb.c")
  target_include_directories(wlb_nanopb_gen PUBLIC "${_nanopb_gen_dir}")
  target_link_libraries(wlb_nanopb_gen PUBLIC zephyr_interface)
  target_link_libraries(app PRIVATE wlb_nanopb_gen)
  if(CONFIG_WLB_FW_IMPL_NANOPB_USB_BULK)
    target_sources(app PRIVATE src/usb_bulk_raw.c src/impl_nanopb_usb_bulk.c)
  else()
    target_sources(app PRIVATE src/impl_nanopb_cobs.c)
  endif()
elseif(CONFIG_WLB_FW_IMPL_LIBCSP OR CONFIG_WLB_FW_IMPL_LIBCSP_CDC OR
       CONFIG_WLB_FW_IMPL_LIBCSP_RDP OR CONFIG_WLB_FW_IMPL_LIBCSP_RDP_CDC)
  target_sources(app PRIVATE src/impl_libcsp.c)
elseif(CONFIG_WLB_FW_IMPL_ERPC OR CONFIG_WLB_FW_IMPL_ERPC_CDC)
  if(NOT DEFINED WLB_ERPCGEN_EXECUTABLE)
    set(WLB_ERPCGEN_EXECUTABLE "${_bench_root}/build/host/impls/erpc/wlb_erpcgen")
  endif()
  if(NOT EXISTS "${WLB_ERPCGEN_EXECUTABLE}")
    message(FATAL_ERROR "wlb_erpcgen not found at ${WLB_ERPCGEN_EXECUTABLE}; build host first or pass -DWLB_ERPCGEN_EXECUTABLE=...")
  endif()
  set(_erpc_c_dir "${_bench_root}/deps/erpc/erpc_c")
  add_library(wlb_erpc STATIC
    "${_erpc_c_dir}/infra/erpc_basic_codec.cpp"
    "${_erpc_c_dir}/infra/erpc_client_manager.cpp"
    "${_erpc_c_dir}/infra/erpc_crc16.cpp"
    "${_erpc_c_dir}/infra/erpc_framed_transport.cpp"
    "${_erpc_c_dir}/infra/erpc_message_buffer.cpp"
    "${_erpc_c_dir}/infra/erpc_pre_post_action.cpp"
    "${_erpc_c_dir}/infra/erpc_server.cpp"
    "${_erpc_c_dir}/infra/erpc_simple_server.cpp"
    "${_erpc_c_dir}/infra/erpc_utils.cpp"
    "${_erpc_c_dir}/port/erpc_port_zephyr.cpp"
    "${_erpc_c_dir}/port/erpc_threading_zephyr.cpp"
  )
  target_include_directories(wlb_erpc PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/erpc_config"
    "${_erpc_c_dir}/infra"
    "${_erpc_c_dir}/port"
    "${_erpc_c_dir}/transports"
  )
  target_link_libraries(wlb_erpc PUBLIC zephyr_interface)
  add_dependencies(wlb_erpc zephyr_generated_headers)
  set(_erpc_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/erpc_gen")
  set(_erpc_idl "${_bench_root}/schema/bench.erpc")
  add_custom_command(
    OUTPUT
      "${_erpc_gen_dir}/bench_common.hpp"
      "${_erpc_gen_dir}/bench_interface.hpp"
      "${_erpc_gen_dir}/bench_interface.cpp"
      "${_erpc_gen_dir}/bench_client.hpp"
      "${_erpc_gen_dir}/bench_client.cpp"
      "${_erpc_gen_dir}/bench_server.hpp"
      "${_erpc_gen_dir}/bench_server.cpp"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_erpc_gen_dir}"
    COMMAND "${WLB_ERPCGEN_EXECUTABLE}" -o "${_erpc_gen_dir}" "${_erpc_idl}"
    DEPENDS "${_erpc_idl}"
    COMMENT "eRPC: generating C++ stubs from bench.erpc"
  )
  add_library(wlb_erpc_stubs STATIC
    "${_erpc_gen_dir}/bench_interface.cpp"
    "${_erpc_gen_dir}/bench_client.cpp"
    "${_erpc_gen_dir}/bench_server.cpp"
  )
  target_include_directories(wlb_erpc_stubs PUBLIC "${_erpc_gen_dir}")
  target_link_libraries(wlb_erpc_stubs PUBLIC wlb_erpc)
  target_link_libraries(app PRIVATE wlb_erpc_stubs)
  target_sources(app PRIVATE src/impl_erpc.cpp)
elseif(CONFIG_WLB_FW_WIRELINK_USB_DEVICE)
  if(CONFIG_WLB_FW_IMPL_WIRELINK_USB_BULK_SESSION)
    wirelink_target_schema(app "${_bench_root}/schema/bench_session.wl" NODE server)
  else()
    wirelink_target_schema(app "${_bench_root}/schema/bench.wl" NODE server)
  endif()
  target_sources(app PRIVATE src/impl_wirelink_usb_bulk.c)
elseif(CONFIG_WLB_FW_IMPL_WIRELINK_IRQ OR CONFIG_WLB_FW_IMPL_WIRELINK_DMA OR
       CONFIG_WLB_FW_IMPL_WIRELINK_IRQ_SESSION OR CONFIG_WLB_FW_IMPL_WIRELINK_DMA_SESSION)
  if(CONFIG_WLB_FW_ROLE_SERVER)
    set(_wlb_node server)
  else()
    set(_wlb_node client)
  endif()
  if(CONFIG_WLB_FW_IMPL_WIRELINK_IRQ_SESSION OR CONFIG_WLB_FW_IMPL_WIRELINK_DMA_SESSION)
    wirelink_target_schema(app "${_bench_root}/schema/bench_session.wl" NODE ${_wlb_node})
  else()
    wirelink_target_schema(app "${_bench_root}/schema/bench.wl" NODE ${_wlb_node})
  endif()
  target_sources(app PRIVATE src/impl_wirelink.c)
endif()
