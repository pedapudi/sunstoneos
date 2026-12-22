# Concurrent GPU, NPU and CPU streaming work (main.c), with the completion latency of both accelerators on one counter. The
# application opens the NPU with the relu graphs of its /input/models pack (README.md).
if(NOT SUNSTONE_GPU_FAST_TIMING OR NOT SUNSTONE_NPU_WAKE_TIMING OR NOT SUNSTONE_ACCEL_PLL_WATCH)
  message(FATAL_ERROR "accel-overlap needs SUNSTONE_GPU_FAST_TIMING, SUNSTONE_NPU_WAKE_TIMING and "
                      "SUNSTONE_ACCEL_PLL_WATCH: it reads both completion stamps and the PLL_NPU watch")
endif()
add_sunstone_application(accel-overlap
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/.."
  INPUTS "${CMAKE_CURRENT_LIST_DIR}/../result.h" "${SUNSTONE_SOURCE_ROOT}/apps/queue-add/program.h"
         "${CMAKE_CURRENT_LIST_DIR}/../add4/program.h" "${CMAKE_CURRENT_LIST_DIR}/../add4inline/program.h")
# The streaming sweep (main.c, ACCEL_OVERLAP_SWEEP): both accelerators under five streaming sets, with a dependent-load chase.
option(SUNSTONE_ACCEL_OVERLAP_SWEEP "Build accel-overlap as the streaming sweep" OFF)
# The larger-job sweep (ACCEL_OVERLAP_LARGE): 262,144-element GPU adds, a 1024x176 relu (the graphs directory names it), nine
# phases with device-alone controls and interleaved streams.
option(SUNSTONE_ACCEL_OVERLAP_LARGE "Build accel-overlap as the larger-job streaming sweep" OFF)
# The GPU-width run (ACCEL_OVERLAP_WIDTH): the larger-job build with the four-elements-per-lane add (add4/) and only the
# GPU-alone phase.
option(SUNSTONE_ACCEL_OVERLAP_WIDTH "Build accel-overlap as the GPU-alone run of the four-elements-per-lane add" OFF)
# The NSI counter periods (ACCEL_OVERLAP_COUNTERS): the GPU-width build on the inline-argument program (add4inline/) with
# eight phases (idle, the GPU with arguments per lane and once per task, the NPU relu at widths 176, 128, 144 at a 320-byte output stride, and 256, the
# core-2 stream), each counted on NSI ports 6 and 18 by the OS counter owner over five 100 ms periods. It needs
# a models pack of four graphs (the application takes its 4 MiB GPU input with ss_memory_acquire) and the OS built with
# SUNSTONE_ACCEL_NSI_COUNTERS.
option(SUNSTONE_ACCEL_OVERLAP_COUNTERS "Build accel-overlap as the NSI port 6 and 18 counter calibration" OFF)
# Only this diagnostic lowers the CPU policy trip. Keep the production alarm codes.
option(SUNSTONE_ACCEL_OVERLAP_THERMAL "Check live queue recovery at a 44 C CPU passive trip" OFF)
if(SUNSTONE_ACCEL_OVERLAP_THERMAL)
  if(SUNSTONE_ACCEL_OVERLAP_LARGE OR SUNSTONE_ACCEL_OVERLAP_WIDTH OR SUNSTONE_ACCEL_OVERLAP_COUNTERS)
    message(FATAL_ERROR "The thermal trial uses the small streaming sweep")
  endif()
  set(trial_mc 44000)
  set_property(SOURCE "${SUNSTONE_SOURCE_ROOT}/apps/os/thermal.c" TARGET_DIRECTORY sunstone-a733-os-core
               APPEND PROPERTY COMPILE_DEFINITIONS SUNSTONE_THERMAL_PERF_PASSIVE_MC=${trial_mc})
  target_compile_definitions(accel-overlap PRIVATE ACCEL_OVERLAP_SWEEP=1 ACCEL_OVERLAP_THERMAL=${trial_mc})
elseif(SUNSTONE_ACCEL_OVERLAP_COUNTERS)
  if(NOT SUNSTONE_ACCEL_NSI_COUNTERS)
    message(FATAL_ERROR "SUNSTONE_ACCEL_OVERLAP_COUNTERS needs the OS counter owner (SUNSTONE_ACCEL_NSI_COUNTERS)")
  endif()
  target_compile_definitions(accel-overlap PRIVATE ACCEL_OVERLAP_SWEEP=1 ACCEL_OVERLAP_LARGE=1 ACCEL_OVERLAP_WIDTH=1
                             ACCEL_OVERLAP_COUNTERS=1 SUNSTONE_ACCEL_NSI_COUNTERS=1)
  set_property(TARGET accel-overlap APPEND PROPERTY SUNSTONE_APPLICATION_INPUTS
               "${SUNSTONE_SOURCE_ROOT}/include/a733_nsi_counters.h")
elseif(SUNSTONE_ACCEL_OVERLAP_WIDTH)
  target_compile_definitions(accel-overlap PRIVATE ACCEL_OVERLAP_SWEEP=1 ACCEL_OVERLAP_LARGE=1 ACCEL_OVERLAP_WIDTH=1)
elseif(SUNSTONE_ACCEL_OVERLAP_LARGE)
  target_compile_definitions(accel-overlap PRIVATE ACCEL_OVERLAP_SWEEP=1 ACCEL_OVERLAP_LARGE=1)
elseif(SUNSTONE_ACCEL_OVERLAP_SWEEP)
  # The audit includes address-taken worker entries in its indirect call
  # set. Keep these integer workloads inside that proof without exceptions.
  if(SUNSTONE_IRQ_FP_UNSAVED)
    target_compile_options(accel-overlap PRIVATE -mgeneral-regs-only)
  endif()
  # Instrument only the small sweep. IRQ code must preserve interrupted FP state.
  set(wake_source "${CMAKE_CURRENT_LIST_DIR}/../wake.c")
  set(wake_vector "${CMAKE_CURRENT_LIST_DIR}/../wake-vector.S")
  target_sources(sunstone-a733-os-core PRIVATE "${wake_source}" "${wake_vector}")
  set_source_files_properties("${wake_source}" PROPERTIES COMPILE_OPTIONS -mgeneral-regs-only)
  target_link_options(sunstone-a733-os-core INTERFACE -Wl,--wrap=FreeRTOS_IRQ_Handler
                      -Wl,--wrap=ss_kernel_local_timer_irq -Wl,--wrap=ss_kernel_notify_take_until
                      -Wl,--wrap=ssKernelOwnerIRQExit -Wl,--wrap=vTaskSwitchContext)
  set_property(TARGET accel-overlap APPEND PROPERTY SUNSTONE_APPLICATION_INPUTS
               "${wake_source}" "${wake_vector}" "${CMAKE_CURRENT_LIST_DIR}/../wake.h")
  target_compile_definitions(accel-overlap PRIVATE ACCEL_OVERLAP_SWEEP=1)
endif()
