# Include after sunstone-os-core.cmake and sunstone-image.cmake.
add_sunstone_application(dma-events
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/..")
add_sunstone_image(sunstone-a733-os-dma-events LIFETIME return APPLICATION dma-events)
