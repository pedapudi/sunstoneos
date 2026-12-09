# NPU job timing (main.c): the OS takes the graphs from the models input at admission (graph_input of npu.json, the session's
# NPU bounds); the application times single and pipelined jobs of each through the EL0 ring. tools/npu-app-image.py writes the
# bounds and the session (a 20 s run deadline, --run-us, and a 27072-byte result, --result-bytes).
if(SUNSTONE_A733_OS_GPU OR SUNSTONE_A733_OS_DMA OR SUNSTONE_A733_OS_USB_CLASSES)
  message(FATAL_ERROR "The NPU timing application requires an OS image without the GPU, DMA or USB class services")
endif()
add_sunstone_application(npu-timing
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/.."
  INPUTS "${CMAKE_CURRENT_LIST_DIR}/../timing.h")
