# Same supervised board provider composition with one retained DI301 WEAVE, initial MOTION or fixed-strength TNR task.
include("${SUNSTONE_SOURCE_ROOT}/cmake/a733-board-application.cmake")
sunstone_board_application_parent(DEINTERLACE)
set(deinterlace_build "${CMAKE_CURRENT_BINARY_DIR}/deinterlace-application")
file(MAKE_DIRECTORY "${deinterlace_build}")
apply_build_patch("${deinterlace_build}/boot-compact.c" "${board_build}/boot-supervised.c"
 "${SUNSTONE_SOURCE_ROOT}/apps/deinterlace/boot.patch")
apply_build_patch("${deinterlace_build}/boot.c" "${deinterlace_build}/boot-compact.c"
 "${SUNSTONE_SOURCE_ROOT}/apps/deinterlace/extended-boot.patch")
apply_build_patch("${deinterlace_build}/link.ld" "${SUNSTONE_SOURCE_ROOT}/platform/a733-smp-cached/link-devices.ld"
 "${SUNSTONE_SOURCE_ROOT}/apps/deinterlace/extended-link.patch")
set(di_generated "${deinterlace_build}/di301")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${SUNSTONE_SOURCE_ROOT}/apps/deinterlace/adapt.py"
 --cache "$ENV{HOME}/.cache/sunstoneos/sources/deinterlace-native" --output "${di_generated}"
 RESULT_VARIABLE di_adapt_status)
if(NOT di_adapt_status EQUAL 0)
 message(FATAL_ERROR "Pinned DI301 configuration adaptation failed")
endif()
# Original Linux debug-only locals are unused when diagnostics are disabled.
set_source_files_properties("${SUNSTONE_SOURCE_ROOT}/drivers/deinterlace/a733_deinterlace.c"
 "${di_generated}/di301_alg.c" "${di_generated}/di-formats.c" PROPERTIES COMPILE_OPTIONS "-w")
file(GLOB di_generated_inputs "${di_generated}/*")
sunstone_board_application(deinterlace BOOT "${deinterlace_build}/boot.c"
 LINK_SCRIPT "${deinterlace_build}/link.ld"
 TAG "runtime-native-di301-weave-initial-motion1;supervised20;NV12-640x480;private-copy;extended-NC-guards"
 CONTRACT_MAGIC 0x4153373344494331ULL RESULT_MAGIC 0x4153373344495231ULL
 DEFINITIONS SUNSTONE_A733_EXTENDED_DEVICE_MEMORY=1 A733_BOARD_SUPERVISED_SECONDS=20
  SUNSTONE_A733_IRQ_TABLE=1 SUNSTONE_TASK_DEADLINES=1
 PROFILE deinterlace-supervised-v1 WORKLOAD copied-NV12-offline-weave-motion-or-fixed-tnr
 SOURCES platform/a733/device_memory_layout.c apps/deinterlace/main.c apps/deinterlace/input.c
  apps/deinterlace/memory.c apps/deinterlace/native.c apps/deinterlace/usb.c
  apps/deinterlace/admission.c apps/deinterlace/snapshot.c drivers/deinterlace/a733_deinterlace.c
  drivers/iommu/a733_iommu.c drivers/gpu/gicv3_spi.c platform/a733-smp-cached/irq_table.c
  runtime/deadline.c runtime/deadline-a733.c "${di_generated}/di301_alg.c" "${di_generated}/di-formats.c"
 INCLUDES "${di_generated}" drivers/deinterlace
 INPUTS ${di_generated_inputs} apps/deinterlace/adapt.py apps/deinterlace/extended-boot.patch
  apps/deinterlace/extended-link.patch platform/a733-smp-cached/link-devices.ld
  include/a733_deinterlace_application.h include/a733_deinterlace.h drivers/deinterlace/di-port.h
  apps/deinterlace/sources.json)

# A finite WEAVE probe uses the ordinary single-core watchdog monitor. The
# retained USB application above remains available for its multi-job modes.
if(TARGET a733-kernel-check)
  get_target_property(di_probe_sources a733-kernel-check SOURCES)
  list(REMOVE_ITEM di_probe_sources checks/kernel.c checks/fp-context.S platform/a733/monitor.c platform/a733/platform.c)
  configure_file("${SUNSTONE_SOURCE_ROOT}/platform/a733/monitor.c" "${deinterlace_build}/probe-monitor.c" COPYONLY)
  configure_file("${SUNSTONE_SOURCE_ROOT}/platform/a733/platform.c" "${deinterlace_build}/probe-platform.c" COPYONLY)
  set_source_files_properties("${deinterlace_build}/probe-monitor.c" PROPERTIES
    COMPILE_OPTIONS "-mgeneral-regs-only"
    COMPILE_DEFINITIONS "monitor_init=di_probe_monitor_init;sunstone_probe_restore_interrupts=di_probe_monitor_restore")
  set_source_files_properties("${deinterlace_build}/probe-platform.c" PROPERTIES
    COMPILE_DEFINITIONS "vApplicationFPUSafeIRQHandler=di_probe_platform_irq")
  set_source_files_properties("${SUNSTONE_SOURCE_ROOT}/apps/deinterlace/probe-platform.c" PROPERTIES
    COMPILE_OPTIONS "-mgeneral-regs-only")
  add_executable(sunstone-a733-deinterlace-probe EXCLUDE_FROM_ALL ${di_probe_sources}
    "${deinterlace_build}/probe-monitor.c" "${deinterlace_build}/probe-platform.c"
    apps/deinterlace/probe.c apps/deinterlace/probe-platform.c
    drivers/deinterlace/a733_deinterlace.c "${di_generated}/di301_alg.c" "${di_generated}/di-formats.c"
    drivers/iommu/a733_iommu_owner.c drivers/gpu/gicv3_spi.c drivers/i2c/a733_i2c.c
    arch/aarch64/device_memory.c runtime/device_memory_pool.c platform/a733/memory_uncached.c)
  foreach(property INCLUDE_DIRECTORIES COMPILE_OPTIONS COMPILE_DEFINITIONS LINK_OPTIONS LINK_DEPENDS)
    get_target_property(value a733-kernel-check ${property})
    if(property STREQUAL "LINK_OPTIONS")
      list(FILTER value EXCLUDE REGEX "^-Wl,-Map,")
    endif()
    if(NOT value STREQUAL "value-NOTFOUND")
      set_property(TARGET sunstone-a733-deinterlace-probe PROPERTY ${property} "${value}")
    endif()
  endforeach()
  target_include_directories(sunstone-a733-deinterlace-probe PRIVATE "${di_generated}" drivers/deinterlace drivers/iommu)
  target_link_options(sunstone-a733-deinterlace-probe PRIVATE -Wl,--defsym=__uncached_pool_size=2097152)
  set_target_properties(sunstone-a733-deinterlace-probe PROPERTIES SUFFIX ".elf")
  include("${SUNSTONE_SOURCE_ROOT}/cmake/sunstone-probe.cmake")
  sunstone_enable_probe(sunstone-a733-deinterlace-probe)
endif()
