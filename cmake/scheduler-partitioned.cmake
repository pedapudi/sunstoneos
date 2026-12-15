# Build the complete private fork as one configuration and source unit.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/patch.cmake")

include("${CMAKE_CURRENT_LIST_DIR}/current-tcb.cmake")
# Every file here is written only when its content changes (configure_file COPYONLY, apply_build_patch), so a configure
# of an unchanged tree rewrites nothing and recompiles nothing. No step writes a file that a later step overwrites:
# smp_tasks and smp_asm are the SMP-patched inputs under their own names, and the object patch runs in a stage
# directory whose results are then copied.
function(sunstone_scheduler_partitioned_prepare output smp_tasks smp_asm)
  get_filename_component(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
  file(MAKE_DIRECTORY "${output}/include")
  # Copy the full header set: quoted includes in task.h must resolve the same
  # private FreeRTOS.h used by external StaticTask_t consumers. FreeRTOS.h itself is the patched one, below.
  file(GLOB headers "${FREERTOS_DIR}/include/*.h")
  foreach(header IN LISTS headers)
    get_filename_component(name "${header}" NAME)
    if(NOT name STREQUAL "FreeRTOS.h")
      configure_file("${header}" "${output}/include/${name}" COPYONLY)
    endif()
  endforeach()
  apply_build_patch("${output}/include/FreeRTOS.h"
    "${FREERTOS_DIR}/include/FreeRTOS.h"
    "${root}/patches/freertos-partitioned-layout.patch")
  apply_build_patch("${output}/tasks-layout.c" "${smp_tasks}"
    "${root}/patches/freertos-partitioned-tasks.patch")
  apply_build_patch("${output}/tasks.c" "${output}/tasks-layout.c"
    "${root}/patches/freertos-partitioned-api.patch")
  apply_build_patch("${output}/portASM.S" "${smp_asm}"
    "${root}/patches/freertos-partitioned-port-asm.patch")
  set(stage "${output}/objects-stage")
  file(MAKE_DIRECTORY "${stage}")
  foreach(name queue event_groups stream_buffer timers)
    file(COPY_FILE "${FREERTOS_DIR}/${name}.c" "${stage}/${name}.c")
  endforeach()
  execute_process(COMMAND patch --fuzz=0 --no-backup-if-mismatch --reject-file=-
    -d "${stage}" -p0 -i "${root}/patches/freertos-partitioned-objects.patch"
    RESULT_VARIABLE status OUTPUT_VARIABLE report ERROR_VARIABLE report)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR "Cannot prepare private kernel objects: ${report}")
  endif()
  foreach(name queue event_groups stream_buffer timers)
    configure_file("${stage}/${name}.c" "${output}/${name}.c" COPYONLY)
  endforeach()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${headers}
    "${root}/patches/freertos-partitioned-layout.patch"
    "${root}/patches/freertos-partitioned-tasks.patch"
    "${root}/patches/freertos-partitioned-api.patch"
    "${root}/patches/freertos-partitioned-objects.patch"
    "${root}/patches/freertos-partitioned-port-asm.patch")
  foreach(name queue event_groups stream_buffer timers)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FREERTOS_DIR}/${name}.c")
  endforeach()
endfunction()

function(sunstone_scheduler_partitioned_sources variable output)
  get_filename_component(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
  set(sources "${${variable}}")
  # The fork replaces the kernel's own task source as well as its object sources.
  list(TRANSFORM sources REPLACE "^${FREERTOS_DIR}/tasks\\.c$" "${output}/tasks.c")
  foreach(name queue event_groups stream_buffer timers)
    list(TRANSFORM sources REPLACE "^${FREERTOS_DIR}/${name}\\.c$" "${output}/${name}.c")
  endforeach()
  foreach(name owner notification deadline freertos_registry freertos_control)
    list(APPEND sources "${root}/kernel/scheduler/${name}.c")
  endforeach()
  list(REMOVE_DUPLICATES sources)
  set(${variable} "${sources}" PARENT_SCOPE)
endfunction()

# Apply this to a complete SMP image. Its application settings must publish
# these exact include directories and definitions to separately built objects.
function(sunstone_scheduler_partitioned_bind target output)
  get_filename_component(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
  get_target_property(sources ${target} SOURCES)
  sunstone_scheduler_partitioned_sources(sources "${output}")
  set_property(TARGET ${target} PROPERTY SOURCES "${sources}")
  # The include path sits on the sources themselves, so an image that copies this target's sources
  # (get_target_property ... SOURCES) compiles the object-locked kernel files with the adapter they need.
  set(generated "${output}/tasks.c" "${output}/queue.c" "${output}/event_groups.c" "${output}/stream_buffer.c" "${output}/timers.c")
  set(owned)
  foreach(name owner notification deadline freertos_registry freertos_control)
    list(APPEND owned "${root}/kernel/scheduler/${name}.c")
  endforeach()
  set_source_files_properties(${owned} PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only"
    INCLUDE_DIRECTORIES "${output}/include;${root}/kernel/scheduler")
  # The generated tasks.c keeps upstream lists and helpers that only some configurations' paths use (tracing, tickless
  # idle, deferred deletion); the routes use none of them, and a configuration without
  # those paths leaves them unused.
  set_source_files_properties(${generated} PROPERTIES
    COMPILE_OPTIONS "-mgeneral-regs-only;-Wno-unused-function;-Wno-unused-variable;-Wno-unused-const-variable"
    INCLUDE_DIRECTORIES "${output}/include;${root}/kernel/scheduler")
  target_include_directories(${target} BEFORE PRIVATE "${output}/include" "${root}/kernel/scheduler")
  # CPUs 1-7 arm their own one-shot timers (docs/designs/scheduler-partitioned.md, "One-shot local timers replace
  # periodic scheduler ticks"); a platform that never publishes the counter time base keeps CPU0's periodic release.
  # Two builds own PPI 30 on CPUs 1-7 themselves: the control interrupt measurement and the QEMU checks that set
  # the target property SUNSTONE_TIMER_PPI_CHECK.
  set(local_timers "$<NOT:$<OR:$<BOOL:${SUNSTONE_CONTROL_IRQ}>,$<BOOL:${SUNSTONE_LATENCY_CONTROL}>,$<BOOL:$<TARGET_PROPERTY:SUNSTONE_TIMER_PPI_CHECK>>>>")
  target_compile_definitions(${target} PRIVATE "$<${local_timers}:SUNSTONE_LOCAL_TIMERS=1>")
  target_compile_options(${target} PRIVATE -march=armv8.1-a+lse)
endfunction()
