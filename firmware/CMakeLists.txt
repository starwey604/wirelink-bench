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
list(APPEND ZEPHYR_EXTRA_MODULES "${WLB_WIRELINK_DIR}")

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wirelink_bench_esp32_uart LANGUAGES C)

target_include_directories(app PRIVATE "${_bench_root}/impls/common")
target_sources(app PRIVATE src/main.c)
target_compile_features(app PRIVATE c_std_11)
target_compile_options(app PRIVATE -Wall -Wextra -Werror)

if(CONFIG_WLB_FW_IMPL_EMPTY)
  target_sources(app PRIVATE src/impl_empty.c)
elseif(CONFIG_WLB_FW_IMPL_RAW_UART)
  target_sources(app PRIVATE src/impl_raw_uart.c)
elseif(CONFIG_WLB_FW_IMPL_WIRELINK_IRQ OR CONFIG_WLB_FW_IMPL_WIRELINK_DMA)
  include("${WLB_WIRELINK_DIR}/cmake/WirelinkWlc.cmake")
  if(CONFIG_WLB_FW_ROLE_SERVER)
    set(_wlb_node server)
  else()
    set(_wlb_node client)
  endif()
  wirelink_wlc_generate(TARGET wlb_fw_protocol
    SCHEMA "${_bench_root}/schema/bench_uart.wl"
    NODE ${_wlb_node})
  target_link_libraries(app PRIVATE wlb_fw_protocol)
  target_sources(app PRIVATE src/impl_wirelink.c)
endif()
