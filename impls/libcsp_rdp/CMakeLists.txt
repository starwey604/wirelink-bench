# SPDX-License-Identifier: Apache-2.0
get_target_property(_csp_inc csp INTERFACE_INCLUDE_DIRECTORIES)

foreach(role server client)
  wlb_executable(libcsp_rdp_${role} ${role}.c)
  target_include_directories(libcsp_rdp_${role} SYSTEM PRIVATE ${_csp_inc})
  target_link_libraries(libcsp_rdp_${role} PRIVATE csp Threads::Threads)
endforeach()
