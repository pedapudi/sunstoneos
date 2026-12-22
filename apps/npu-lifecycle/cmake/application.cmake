# The NPU lifecycle diagnostic (apps/npu-lifecycle/README.md): twenty cycles of start, inference, CLOSE and local stop across
# two graphs while every CPU core runs checked matrix products. The OS image links no graph: the application carries both
# graphs and their authenticated vectors (apps/npu-graphs/vectors.py) and registers the graphs at run time.
set(SUNSTONE_NPU_LIFECYCLE_ARTIFACTS "" CACHE FILEPATH "The artifacts map (name -> model, input and reference files) of the graphs in apps/npu-lifecycle/models.json")
if(NOT EXISTS "${SUNSTONE_NPU_LIFECYCLE_ARTIFACTS}")
  message(FATAL_ERROR "The NPU lifecycle diagnostic requires SUNSTONE_NPU_LIFECYCLE_ARTIFACTS")
endif()
set(npu_lifecycle_vectors "${CMAKE_CURRENT_BINARY_DIR}/npu-lifecycle-vectors.c")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/npu-lifecycle-linked.json" "{\"npu_models\": []}\n")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${SUNSTONE_SOURCE_ROOT}/apps/npu-graphs/vectors.py"
  --artifacts "${SUNSTONE_NPU_LIFECYCLE_ARTIFACTS}" --models "${CMAKE_CURRENT_BINARY_DIR}/npu-lifecycle-linked.json"
  --runtime-models "${CMAKE_CURRENT_LIST_DIR}/../models.json" --output "${npu_lifecycle_vectors}"
  COMMAND_ERROR_IS_FATAL ANY)
add_sunstone_application(npu-lifecycle
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" "${SUNSTONE_SOURCE_ROOT}/apps/cpu-npu-concurrency/platform-puts.c" "${npu_lifecycle_vectors}"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/.." "${SUNSTONE_SOURCE_ROOT}/apps/npu-graphs" "${SUNSTONE_SOURCE_ROOT}/apps/cpu-npu-concurrency"
  INPUTS "${CMAKE_CURRENT_LIST_DIR}/../receipt.h" "${CMAKE_CURRENT_LIST_DIR}/../models.json" "${SUNSTONE_SOURCE_ROOT}/apps/npu-graphs/vectors.py"
         "${SUNSTONE_SOURCE_ROOT}/apps/npu-graphs/vectors.h" "${SUNSTONE_SOURCE_ROOT}/apps/cpu-npu-concurrency/gemm.h")
target_compile_options(npu-lifecycle PRIVATE -ffp-contract=off)
include("${SUNSTONE_SOURCE_ROOT}/cmake/npu-declaration.cmake")
sunstone_npu_declaration(npu-lifecycle "${CMAKE_CURRENT_LIST_DIR}/../npu.json")
# The matrix products use FP in the task's saved FP context (as apps/cpu-npu-concurrency); the C library's console hook stays
# general-register only.
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/../main.c" PROPERTIES
  COMPILE_OPTIONS "-Xclang;-target-feature;-Xclang;+fp-armv8;-Xclang;-target-feature;-Xclang;+neon")
set_source_files_properties("${SUNSTONE_SOURCE_ROOT}/apps/cpu-npu-concurrency/platform-puts.c" PROPERTIES COMPILE_OPTIONS -mgeneral-regs-only)

# Reserve the existing performance mailbox in this diagnostic image only.
set(rate_source "${CMAKE_CURRENT_LIST_DIR}/../rates.c")
target_sources(sunstone-a733-os-core PRIVATE "${rate_source}")
target_link_options(sunstone-a733-os-core INTERFACE -Wl,--wrap=os_perf_usb)
set_property(TARGET npu-lifecycle APPEND PROPERTY SUNSTONE_APPLICATION_INPUTS "${rate_source}")
