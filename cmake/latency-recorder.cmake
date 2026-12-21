include("${CMAKE_CURRENT_LIST_DIR}/kernel-flags.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/latency-instrumentation.cmake")
add_executable(latency-recorder-model EXCLUDE_FROM_ALL
  platform/qemu-smp/start.S platform/qemu-smp/platform.c runtime/memory.c
  runtime/latency.c checks/latency-recorder.c
  "${FREERTOS_DIR}/tasks.c" "${FREERTOS_DIR}/queue.c" "${FREERTOS_DIR}/list.c"
  "${smp_build}/port.c" "${smp_build}/portASM.S")
target_include_directories(latency-recorder-model PRIVATE platform/qemu-smp include runtime/include
  "${FREERTOS_DIR}/include" "${smp_build}")
target_compile_definitions(latency-recorder-model PRIVATE SUNSTONE_LATENCY=1)
target_compile_options(latency-recorder-model PRIVATE ${SUNSTONE_KERNEL_FLAGS}
  $<$<COMPILE_LANGUAGE:C>:-mgeneral-regs-only> -Werror)
target_link_options(latency-recorder-model PRIVATE -nostdlib -static -Wl,--gc-sections
  "-Wl,-T,${SUNSTONE_SOURCE_ROOT}/platform/qemu-smp/link.ld")
set_target_properties(latency-recorder-model PROPERTIES SUFFIX ".elf"
  LINK_DEPENDS "${SUNSTONE_SOURCE_ROOT}/platform/qemu-smp/link.ld")
sunstone_enable_latency_port(latency-recorder-model)
if(SUNSTONE_SCHED_LATENCY_TRACE)
  sunstone_enable_scheduler_trace_core(latency-recorder-model)
endif()
# The SMP port runs the partitioned kernel only (cmake/scheduler-partitioned.cmake).
foreach(target IN ITEMS latency-recorder-model)
  if(TARGET ${target})
    sunstone_scheduler_partitioned_bind(${target} "${smp_build}")
  endif()
endforeach()
