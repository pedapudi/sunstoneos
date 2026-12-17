# The cached eight-core A733 platform's generated sources, in ${CMAKE_CURRENT_BINARY_DIR}/freertos-a733-smp-cached: the
# FreeRTOS port and the partitioned kernel with the project's patches, and the CPU entry core with the cached
# continuation. The OS image compiles them (cmake/sunstone-os-core.cmake). The option for the measurements of
# platform/a733-smp-cached/perf_session.c is here too.
include("${CMAKE_CURRENT_LIST_DIR}/scheduler-partitioned.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/current-tcb.cmake")
if(NOT DEFINED SUNSTONE_SOURCE_ROOT)
  set(SUNSTONE_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
set(a733_root "${SUNSTONE_SOURCE_ROOT}")
set(a733_port "${FREERTOS_DIR}/portable/GCC/ARM_CR82")
set(a733_build "${CMAKE_CURRENT_BINARY_DIR}/freertos-a733-smp-cached")
file(MAKE_DIRECTORY "${a733_build}")
apply_build_patch("${a733_build}/port-base.c" "${a733_port}/port.c"
  "${a733_root}/patches/freertos-smp-c.patch")
apply_build_patch("${a733_build}/port.c" "${a733_build}/port-base.c"
  "${a733_root}/patches/freertos-a733-smp.patch")
apply_build_patch("${a733_build}/portASM-smp.S" "${a733_port}/portASM.S"
  "${a733_root}/patches/freertos-smp-asm.patch")
apply_build_patch("${a733_build}/portmacro.h" "${a733_port}/portmacro.h"
  "${a733_root}/patches/freertos-smp-macro.patch")
apply_build_patch("${a733_build}/tasks-smp.c" "${FREERTOS_DIR}/tasks.c"
  "${a733_root}/patches/freertos-smp-tasks.patch")
sunstone_scheduler_partitioned_prepare("${a733_build}" "${a733_build}/tasks-smp.c" "${a733_build}/portASM-smp.S")
apply_build_patch("${a733_build}/continue-core.c" "${a733_root}/platform/a733/cpu_continue.c"
  "${a733_root}/platform/a733-smp-cached/continuation-core.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${a733_port}/port.c" "${a733_port}/portASM.S" "${a733_port}/portmacro.h" "${FREERTOS_DIR}/tasks.c"
  "${a733_root}/patches/freertos-smp-c.patch" "${a733_root}/patches/freertos-smp-asm.patch"
  "${a733_root}/patches/freertos-smp-macro.patch" "${a733_root}/patches/freertos-a733-smp.patch"
  "${a733_root}/patches/freertos-smp-tasks.patch" "${a733_root}/platform/a733/cpu_continue.c"
  "${a733_root}/platform/a733-smp-cached/continuation-core.patch")
# Measurements for docs/board-runbooks/multicore-performance-session.md.
option(SUNSTONE_A733_PERF_SESSION "Cached eight-core images with the multicore performance session measurements" OFF)
