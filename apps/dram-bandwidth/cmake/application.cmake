# SPDX-License-Identifier: GPL-2.0-only
add_sunstone_application(dram-bandwidth
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" "${CMAKE_CURRENT_LIST_DIR}/../kernel.c"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/..")
