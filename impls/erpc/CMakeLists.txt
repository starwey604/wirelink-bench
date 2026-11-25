# SPDX-License-Identifier: Apache-2.0
find_package(FLEX REQUIRED)
find_package(BISON REQUIRED)

set(_erpc_gen_dir "${WLB_ERPC_DIR}/erpcgen")
set(_erpc_c_dir "${WLB_ERPC_DIR}/erpc_c")
set(_erpcgen_bin_dir "${CMAKE_CURRENT_BINARY_DIR}/erpcgen_build")
set(_erpcgen_tpl_dir "${_erpcgen_bin_dir}/src/templates")
set(_txt_to_c "${_erpc_gen_dir}/bin/txt_to_c.py")

set(_erpcgen_templates
  c_common_header.template
  cpp_interface_header.template
  cpp_interface_source.template
  cpp_client_header.template
  cpp_client_source.template
  cpp_server_header.template
  cpp_server_source.template
  cpp_coders.template
  cpp_common_functions.template
  c_client_header.template
  c_client_source.template
  c_server_header.template
  c_server_source.template
  c_crc.template
  py_init.template
  py_common.template
  py_client.template
  py_server.template
  py_interface.template
  py_coders.template
  py_global_init.template
  java_struct.template
  java_server.template
  java_interface.template
  java_enum.template
  java_const.template
  java_coders.template
  java_client.template
)

set(_erpcgen_tpl_c "")
foreach(_tpl ${_erpcgen_templates})
  string(REGEX REPLACE "[.]template$" ".c" _cfile "${_tpl}")
  add_custom_command(
    OUTPUT "${_erpcgen_tpl_dir}/${_cfile}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_erpcgen_tpl_dir}"
    COMMAND "${Python3_EXECUTABLE}" "${_txt_to_c}" -o "${_erpcgen_tpl_dir}/${_cfile}"
            "${_erpc_gen_dir}/src/templates/${_tpl}"
    DEPENDS "${_erpc_gen_dir}/src/templates/${_tpl}"
    COMMENT "eRPC: converting ${_tpl}")
  list(APPEND _erpcgen_tpl_c "${_erpcgen_tpl_dir}/${_cfile}")
endforeach()

file(MAKE_DIRECTORY "${_erpcgen_bin_dir}")
flex_target(wlb_erpcgen_lexer
  "${_erpc_gen_dir}/src/erpcgen_lexer.l"
  "${_erpcgen_bin_dir}/erpcgen_lexer.cpp")
bison_target(wlb_erpcgen_parser
  "${_erpc_gen_dir}/src/erpcgen_parser.y"
  "${_erpcgen_bin_dir}/erpcgen_parser.tab.cpp"
  DEFINES_FILE "${_erpcgen_bin_dir}/erpcgen_parser.tab.hpp")
add_flex_bison_dependency(wlb_erpcgen_lexer wlb_erpcgen_parser)

add_executable(wlb_erpcgen
  "${_erpc_gen_dir}/src/cpptemplate/cpptempl.cpp"
  "${_erpc_gen_dir}/src/format_string.cpp"
  "${_erpc_gen_dir}/src/HexValues.cpp"
  "${_erpc_gen_dir}/src/Logging.cpp"
  "${_erpc_gen_dir}/src/options.cpp"
  "${_erpc_gen_dir}/src/SearchPath.cpp"
  "${_erpc_gen_dir}/src/AstNode.cpp"
  "${_erpc_gen_dir}/src/AstWalker.cpp"
  "${_erpc_gen_dir}/src/UniqueIdChecker.cpp"
  "${_erpc_gen_dir}/src/CGenerator.cpp"
  "${_erpc_gen_dir}/src/PythonGenerator.cpp"
  "${_erpc_gen_dir}/src/JavaGenerator.cpp"
  "${_erpc_gen_dir}/src/erpcgen.cpp"
  "${_erpc_gen_dir}/src/ErpcLexer.cpp"
  "${_erpc_gen_dir}/src/Generator.cpp"
  "${_erpc_gen_dir}/src/InterfaceDefinition.cpp"
  "${_erpc_gen_dir}/src/SymbolScanner.cpp"
  "${_erpc_gen_dir}/src/Token.cpp"
  "${_erpc_gen_dir}/src/ParseErrors.cpp"
  "${_erpc_gen_dir}/src/Utils.cpp"
  "${_erpc_gen_dir}/src/types/Type.cpp"
  "${_erpc_c_dir}/infra/erpc_crc16.cpp"
  ${FLEX_wlb_erpcgen_lexer_OUTPUTS}
  ${BISON_wlb_erpcgen_parser_OUTPUTS}
  ${_erpcgen_tpl_c}
)
target_include_directories(wlb_erpcgen PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/config"
  "${_erpc_gen_dir}/src"
  "${_erpc_gen_dir}/src/cpptemplate"
  "${_erpc_gen_dir}/src/types"
  "${_erpc_gen_dir}/VisualStudio_v14"
  "${_erpc_c_dir}/infra"
  "${_erpc_c_dir}/port"
  "${_erpcgen_bin_dir}"
)
set_target_properties(wlb_erpcgen PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_compile_options(wlb_erpcgen PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include cstdint>)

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
  "${_erpc_c_dir}/port/erpc_port_stdlib.cpp"
  "${_erpc_c_dir}/port/erpc_threading_pthreads.cpp"
  "${_erpc_c_dir}/transports/erpc_tcp_transport.cpp"
)
target_include_directories(wlb_erpc PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/config"
  "${_erpc_c_dir}/infra"
  "${_erpc_c_dir}/port"
  "${_erpc_c_dir}/transports"
)
target_link_libraries(wlb_erpc PUBLIC Threads::Threads)

set(_gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_idl "${PROJECT_SOURCE_DIR}/schema/bench.erpc")
add_custom_command(
  OUTPUT
    "${_gen}/bench_common.hpp"
    "${_gen}/bench_interface.hpp"
    "${_gen}/bench_interface.cpp"
    "${_gen}/bench_client.hpp"
    "${_gen}/bench_client.cpp"
    "${_gen}/bench_server.hpp"
    "${_gen}/bench_server.cpp"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${_gen}"
  COMMAND wlb_erpcgen -o "${_gen}" "${_idl}"
  DEPENDS wlb_erpcgen "${_idl}"
  COMMENT "eRPC: generating C++ stubs from bench.erpc"
)

add_library(wlb_erpc_stubs STATIC
  "${_gen}/bench_interface.cpp"
  "${_gen}/bench_client.cpp"
  "${_gen}/bench_server.cpp"
)
target_include_directories(wlb_erpc_stubs PUBLIC "${_gen}")
target_link_libraries(wlb_erpc_stubs PUBLIC wlb_erpc)

foreach(role server client)
  wlb_executable(erpc_${role} ${role}.cpp)
  target_link_libraries(erpc_${role} PRIVATE wlb_erpc_stubs)
endforeach()
