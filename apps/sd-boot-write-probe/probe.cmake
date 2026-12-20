# The bench-only microSD boot-area writer probe image; include through
# CMAKE_PROJECT_sunstoneos_INCLUDE as apps/sd-backup-probe/probe.cmake is.
# Unlike apps/sd-backup-probe, this target links the write-capable SD core
# (A733_MMC_BOUNDED_WRITER=1, without SUNXI_MMC_READ_ONLY); writes are enforced
# by the verified a733_storage_bounds object bound to the card's CID.
function(sunstone_sd_boot_write_probe)
  get_target_property(sources a733-kernel-check SOURCES)
  list(REMOVE_ITEM sources checks/kernel.c)
  add_executable(sunstone-a733-sd-boot-write-probe EXCLUDE_FROM_ALL ${sources}
    apps/sd-boot-write-probe/main.c apps/sd-boot-write-probe/write_extent.c
    drivers/storage/a733_storage_bounds.c drivers/storage/storage_digest.c
    drivers/storage/sunxi_mmc.c drivers/storage/fat32_ro.c
    drivers/storage/a733_mmc_platform.c drivers/storage/a733_mmc_platform_native.c
    arch/aarch64/device_memory.c
    platform/a733/shared_locks.c platform/a733/counter_clock.c
    drivers/clock/a733_clock_leases.c drivers/power/a733_rail_leases.c drivers/power/a733_pmic.c
    drivers/power/a733_pmic_native.c drivers/power/a733_pmic_consumer.c
    drivers/pinctrl/a733_pins.c drivers/pinctrl/a733_pin_tables.c drivers/pinctrl/a733_pins_native.c
    drivers/gpu/a733_gpu_resources.c drivers/gpu/a733_gpu_resources_native.c drivers/i2c/a733_i2c.c)
  foreach(property INCLUDE_DIRECTORIES COMPILE_OPTIONS COMPILE_DEFINITIONS LINK_OPTIONS LINK_DEPENDS)
    get_target_property(value a733-kernel-check ${property})
    if(NOT value STREQUAL "value-NOTFOUND")
      set_property(TARGET sunstone-a733-sd-boot-write-probe PROPERTY ${property} "${value}")
    endif()
  endforeach()
  target_compile_definitions(sunstone-a733-sd-boot-write-probe PRIVATE A733_MMC_BOUNDED_WRITER=1
    INCLUDE_xTaskGetSchedulerState=1 INCLUDE_xTaskGetCurrentTaskHandle=1 INCLUDE_xSemaphoreGetMutexHolder=1)
  target_include_directories(sunstone-a733-sd-boot-write-probe AFTER PRIVATE "${SUNSTONE_SOURCE_ROOT}/apps/sd-boot-write-probe")
  set_target_properties(sunstone-a733-sd-boot-write-probe PROPERTIES SUFFIX ".elf")
  include("${SUNSTONE_SOURCE_ROOT}/cmake/sunstone-probe.cmake")
  sunstone_enable_probe(sunstone-a733-sd-boot-write-probe)
endfunction()
cmake_language(DEFER CALL sunstone_sd_boot_write_probe)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_FILE}")
