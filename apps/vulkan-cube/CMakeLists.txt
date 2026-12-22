get_target_property(mesa_archive sunstone-mesa-vulkan IMPORTED_LOCATION)
add_sunstone_application(vulkan-cube
  SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/main.c" "${CMAKE_CURRENT_SOURCE_DIR}/cube.c"
  AREA_LIBRARIES sunstone-mesa-vulkan
  RUNTIME_LIBRARIES sunstone-mesa-runtime
  INPUTS "${mesa_archive}")

# Use the same sampled CPU trip as accel-overlap, only in this bench image.
if(SUNSTONE_THERMAL_PERF_PASSIVE_MC)
  if(NOT SUNSTONE_THERMAL_PERF_PASSIVE_MC STREQUAL "44000" OR NOT SUNSTONE_NPU_WAKE_TIMING)
    message(FATAL_ERROR "The cube cooling check needs a 44000 mC CPU trip and NPU wake timing")
  endif()
  set_property(SOURCE "${SUNSTONE_SOURCE_ROOT}/apps/os/thermal.c" TARGET_DIRECTORY sunstone-a733-os-core
               APPEND PROPERTY COMPILE_DEFINITIONS SUNSTONE_THERMAL_PERF_PASSIVE_MC=44000)
  target_compile_definitions(vulkan-cube PRIVATE CUBE_COOLING=1)
  set(observer "${CMAKE_CURRENT_SOURCE_DIR}/admission.c")
  target_sources(sunstone-a733-os-core PRIVATE "${observer}")
  set_property(TARGET vulkan-cube APPEND PROPERTY SUNSTONE_APPLICATION_INPUTS "${observer}")
  target_link_options(sunstone-a733-os-core INTERFACE -Wl,--wrap=os_gpu_vulkan_admit)
endif()
