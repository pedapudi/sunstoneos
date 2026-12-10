add_sunstone_application(vulkan-cube
  SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/main.c" "${CMAKE_CURRENT_SOURCE_DIR}/cube.c"
  LIBRARIES sunstone-mesa-vulkan)
