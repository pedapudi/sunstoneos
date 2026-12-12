# SPDX-License-Identifier: GPL-2.0-only
add_sunstone_application(thermal-perf SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c"
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/.." "${CMAKE_CURRENT_LIST_DIR}/../../cpu-npu-concurrency"
    TASK_PRIORITY_MAX 2 TASK_COUNT 0)
add_sunstone_image(sunstone-a733-os-thermal-perf LIFETIME return APPLICATION thermal-perf)
