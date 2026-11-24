# SPDX-License-Identifier: Apache-2.0
set(_gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_schema_dir "${PROJECT_SOURCE_DIR}/schema")
add_custom_command(
  OUTPUT "${_gen}/bench.pb.c" "${_gen}/bench.pb.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${_gen}"
  COMMAND "${Python3_EXECUTABLE}" "${WLB_NANOPB_DIR}/generator/nanopb_generator.py"
          -q -I "${_schema_dir}" -D "${_gen}" bench.proto
  WORKING_DIRECTORY "${_schema_dir}"
  DEPENDS "${_schema_dir}/bench.proto" "${_schema_dir}/bench.options"
  COMMENT "nanopb: generating bench.pb.c/h")

add_library(wlb_nanopb_proto STATIC "${_gen}/bench.pb.c"
  "${WLB_NANOPB_DIR}/pb_common.c" "${WLB_NANOPB_DIR}/pb_encode.c" "${WLB_NANOPB_DIR}/pb_decode.c")
target_include_directories(wlb_nanopb_proto PUBLIC "${_gen}" "${WLB_NANOPB_DIR}")

foreach(role server client)
  wlb_executable(nanopb_${role} ${role}.c)
  target_link_libraries(nanopb_${role} PRIVATE wlb_nanopb_proto)
endforeach()
