get_target_property(mesa_archive sunstone-mesa-vulkan IMPORTED_LOCATION)
add_sunstone_application(vulkan-compute-transfer
  SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/main.c" "${CMAKE_CURRENT_SOURCE_DIR}/workload.c"
  AREA_LIBRARIES sunstone-mesa-vulkan
  RUNTIME_LIBRARIES sunstone-mesa-runtime
  INPUTS "${mesa_archive}")
