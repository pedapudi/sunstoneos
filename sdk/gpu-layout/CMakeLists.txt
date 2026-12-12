# SPDX-License-Identifier: MIT
# Static application-side GPU operand layout library (freestanding C11).
if(NOT TARGET sunstone-gpu-layout)
  add_library(sunstone-gpu-layout STATIC
    "${CMAKE_CURRENT_LIST_DIR}/sunstone_gpu_layout.c")
  target_include_directories(sunstone-gpu-layout PUBLIC "${SUNSTONE_SOURCE_ROOT}/include")
  if(TARGET sunstone-os-settings)
    target_link_libraries(sunstone-gpu-layout PRIVATE sunstone-os-settings)
  endif()
endif()
