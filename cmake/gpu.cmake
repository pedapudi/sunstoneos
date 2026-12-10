include("${CMAKE_CURRENT_LIST_DIR}/kernel-flags.cmake")
# Firmware is an external, pinned build input, never a tracked generated array.
set(SUNSTONE_GPU_FIRMWARE "" CACHE FILEPATH "Pinned A733 GPU firmware for the service emulator check")
if(SUNSTONE_GPU_FIRMWARE)
  file(SHA256 "${SUNSTONE_GPU_FIRMWARE}" gpu_firmware_hash)
  if(NOT gpu_firmware_hash STREQUAL "1db1c399c17401d1f79d46c880db81c724d748c784d4639433b076aba2f9c0d2")
    message(FATAL_ERROR "GPU service fixture requires the pinned A733 firmware")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SUNSTONE_GPU_FIRMWARE}")
  set(gpu_image "${CMAKE_CURRENT_BINARY_DIR}/gpu-service-firmware.S")
  file(WRITE "${gpu_image}.tmp" ".section .rodata.gpu_firmware,\"a\"\n.balign 16\n.global gpu_firmware\ngpu_firmware:\n.incbin \"${SUNSTONE_GPU_FIRMWARE}\"\n.global gpu_firmware_end\ngpu_firmware_end:\n")
  configure_file("${gpu_image}.tmp" "${gpu_image}" COPYONLY)
  file(REMOVE "${gpu_image}.tmp")
  set_source_files_properties("${gpu_image}" PROPERTIES OBJECT_DEPENDS "${SUNSTONE_GPU_FIRMWARE}")
  apply_build_patch("${CMAKE_CURRENT_BINARY_DIR}/gpu-service-port.c" "${smp_build}/port.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/patches/freertos-smp-privileged.patch")
  # Reuse the checked privilege extension with this service's private hook.
  set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/gpu-service-port.c" PROPERTIES
    COMPILE_DEFINITIONS "npu_service_task_privileged=pvr_gpu_service_task_privileged")
  # The combined service links the real reservation adapters even when a fixture
  # does not admit graphics. Reuse production pool geometry; absent pools stay
  # empty and cannot confer allocation authority.
  set(gpu_linker_inputs
    "${CMAKE_CURRENT_SOURCE_DIR}/platform/qemu-smp/link.ld"
    "${CMAKE_CURRENT_SOURCE_DIR}/platform/a733/link.ld")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${gpu_linker_inputs})
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/platform/a733/link.ld" gpu_native_linker)
  string(FIND "${gpu_native_linker}" "    /* An absent pool" gpu_pool_start)
  string(FIND "${gpu_native_linker}" "    /DISCARD/" gpu_pool_end)
  if(gpu_pool_start LESS 0 OR gpu_pool_end LESS gpu_pool_start)
    message(FATAL_ERROR "GPU service cannot locate production pool reservations")
  endif()
  math(EXPR gpu_pool_length "${gpu_pool_end} - ${gpu_pool_start}")
  string(SUBSTRING "${gpu_native_linker}" ${gpu_pool_start} ${gpu_pool_length} gpu_pool_sections)
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/platform/qemu-smp/link.ld" gpu_linker_text)
  string(REPLACE "    /DISCARD/" "    __heap_end = .;\n${gpu_pool_sections}    /DISCARD/"
    gpu_linker_text "${gpu_linker_text}")
  set(gpu_service_linker "${CMAKE_CURRENT_BINARY_DIR}/gpu-service-link.ld")
  file(WRITE "${gpu_service_linker}.tmp" "${gpu_linker_text}")
  configure_file("${gpu_service_linker}.tmp" "${gpu_service_linker}" COPYONLY)
  file(REMOVE "${gpu_service_linker}.tmp")
  set(gpu_compute_sources
    drivers/gpu/pvr_compute_mode.c
    drivers/gpu/pvr_compute_service.c drivers/gpu/pvr_compute_package.c drivers/gpu/pvr_compute_job.c
    drivers/gpu/pvr_compute_programs.c drivers/gpu/pvr_compute_context.c
    drivers/gpu/pvr_cccb.c drivers/gpu/pvr_gpu_vm.c
    drivers/gpu/pvr_render_target.c
    drivers/gpu/pvr_render_programs.c drivers/gpu/pvr_render_draw.c drivers/gpu/pvr_render_texture.c
    drivers/gpu/pvr_render_context.c
    drivers/gpu/pvr_render_job.c drivers/gpu/pvr_render_service.c
    platform/a733/gpu_graphics_memory.c platform/a733/gpu_compute_reserved.c
    platform/a733/memory_reservations.c platform/a733/memory_uncached.c
    runtime/device_memory_pool.c
    platform/a733/gpu_vm_memory.c arch/aarch64/device_memory.c)
  add_executable(gpu-service-model EXCLUDE_FROM_ALL ${gpu_compute_sources}
    "${CMAKE_CURRENT_BINARY_DIR}/npu-service-start.S" platform/qemu-smp/platform.c
    runtime/memory.c runtime/memmove.c checks/pvr-gpu-service.c "${gpu_image}"
    drivers/gpu/pvr_gpu_service.c drivers/gpu/pvr_gpu_flush.c drivers/gpu/pvr_firmware.c drivers/gpu/pvr_mips.c
    drivers/gpu/pvr_fw_state.c drivers/gpu/pvr_ccb.c drivers/gpu/pvr_gpu_start.c
    drivers/gpu/pvr_gpu_control.c drivers/gpu/pvr_gpu_stop.c
    drivers/gpu/pvr_free_list.c drivers/gpu/pvr_gpu_events.c
    "${FREERTOS_DIR}/tasks.c" "${FREERTOS_DIR}/queue.c" "${FREERTOS_DIR}/list.c"
    "${CMAKE_CURRENT_BINARY_DIR}/gpu-service-port.c" "${smp_build}/portASM.S")
  target_include_directories(gpu-service-model PRIVATE platform/qemu-smp include runtime/include
    "${FREERTOS_DIR}/include" "${smp_build}")
  target_compile_definitions(gpu-service-model PRIVATE
    INCLUDE_xTaskGetSchedulerState=1 INCLUDE_xTaskGetCurrentTaskHandle=1)
  target_compile_options(gpu-service-model PRIVATE
    ${SUNSTONE_KERNEL_FLAGS} -Werror -fstack-usage)
  target_link_options(gpu-service-model PRIVATE -nostdlib -static -Wl,--gc-sections
    "-Wl,-T,${gpu_service_linker}"
    "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/gpu-service-model.map")
  set_target_properties(gpu-service-model PROPERTIES SUFFIX ".elf"
    LINK_DEPENDS "${gpu_service_linker};${gpu_linker_inputs}")

  apply_build_patch("${CMAKE_CURRENT_BINARY_DIR}/gpu-memory-platform.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/platform/qemu-smp/platform.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/checks/gpu-memory-platform.patch")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    platform/qemu-smp/platform.c checks/gpu-memory-platform.patch)
  get_target_property(gpu_service_sources gpu-service-model SOURCES)
  list(REMOVE_ITEM gpu_service_sources platform/qemu-smp/platform.c)
  add_executable(gpu-memory-model EXCLUDE_FROM_ALL ${gpu_service_sources}
    "${CMAKE_CURRENT_BINARY_DIR}/gpu-memory-platform.c"
    platform/a733/gpu_memory.c)
  foreach(property IN ITEMS INCLUDE_DIRECTORIES COMPILE_OPTIONS LINK_OPTIONS LINK_DEPENDS)
    get_target_property(value gpu-service-model ${property})
    set_property(TARGET gpu-memory-model PROPERTY ${property} "${value}")
  endforeach()
  # Keep the integration artifact's map separate from the service-only evidence.
  get_target_property(gpu_memory_link_options gpu-memory-model LINK_OPTIONS)
  list(REMOVE_ITEM gpu_memory_link_options "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/gpu-service-model.map")
  set_property(TARGET gpu-memory-model PROPERTY LINK_OPTIONS "${gpu_memory_link_options}")
  target_link_options(gpu-memory-model PRIVATE "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/gpu-memory-model.map")
  target_compile_definitions(gpu-memory-model PRIVATE SUNSTONE_GPU_NATIVE_MEMORY=1
    INCLUDE_xTaskGetSchedulerState=1 INCLUDE_xTaskGetCurrentTaskHandle=1)
  set_target_properties(gpu-memory-model PROPERTIES SUFFIX ".elf")

  get_target_property(gpu_compute_model_sources gpu-memory-model SOURCES)
  list(REMOVE_ITEM gpu_compute_model_sources checks/pvr-gpu-service.c)
  add_executable(gpu-compute-service-model EXCLUDE_FROM_ALL
    ${gpu_compute_model_sources} checks/pvr-compute-service.c)
  foreach(property IN ITEMS INCLUDE_DIRECTORIES COMPILE_OPTIONS COMPILE_DEFINITIONS LINK_OPTIONS LINK_DEPENDS)
    get_target_property(value gpu-memory-model ${property})
    set_property(TARGET gpu-compute-service-model PROPERTY ${property} "${value}")
  endforeach()
  get_target_property(gpu_compute_link_options gpu-compute-service-model LINK_OPTIONS)
  list(REMOVE_ITEM gpu_compute_link_options "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/gpu-memory-model.map")
  set_property(TARGET gpu-compute-service-model PROPERTY LINK_OPTIONS "${gpu_compute_link_options}")
  target_link_options(gpu-compute-service-model PRIVATE
    "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/gpu-compute-service-model.map")
  set_target_properties(gpu-compute-service-model PROPERTIES SUFFIX ".elf")

  get_target_property(gpu_power_sources gpu-service-model SOURCES)
  add_executable(gpu-power-service-model EXCLUDE_FROM_ALL ${gpu_power_sources}
    drivers/gpu/a733_gpu_power.c)
  foreach(property IN ITEMS INCLUDE_DIRECTORIES COMPILE_OPTIONS LINK_OPTIONS LINK_DEPENDS)
    get_target_property(value gpu-service-model ${property})
    set_property(TARGET gpu-power-service-model PROPERTY ${property} "${value}")
  endforeach()
  get_target_property(gpu_power_link_options gpu-power-service-model LINK_OPTIONS)
  list(REMOVE_ITEM gpu_power_link_options "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/gpu-service-model.map")
  set_property(TARGET gpu-power-service-model PROPERTY LINK_OPTIONS "${gpu_power_link_options}")
  target_link_options(gpu-power-service-model PRIVATE "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/gpu-power-service-model.map")
  target_compile_definitions(gpu-power-service-model PRIVATE SUNSTONE_GPU_ASYNC_POWER=1
    INCLUDE_xTaskGetSchedulerState=1 INCLUDE_xTaskGetCurrentTaskHandle=1)
  set_target_properties(gpu-power-service-model PROPERTIES SUFFIX ".elf")
endif()
# The SMP port runs the partitioned kernel only (cmake/scheduler-partitioned.cmake).
foreach(target IN ITEMS gpu-service-model gpu-memory-model gpu-compute-service-model gpu-power-service-model)
  if(TARGET ${target})
    sunstone_scheduler_partitioned_bind(${target} "${smp_build}")
  endif()
endforeach()
