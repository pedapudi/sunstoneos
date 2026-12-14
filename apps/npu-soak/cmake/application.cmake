# The NPU soak (apps/npu-soak/main.c): one synchronous graph run after another for SOAK_SECONDS. The graph and its input
# are the files /input/models and /input/vectors and the reference output is linked, as for apps/cpu-npu-concurrency, whose
# vectors tool, input reader, header and NPU declaration (npu.json) this application shares.
set(SUNSTONE_NPU_SOAK_ARTIFACTS "" CACHE FILEPATH "Artifacts map of the reviewed shufflenet-v2-published graph and vectors")
if(NOT EXISTS "${SUNSTONE_NPU_SOAK_ARTIFACTS}")
  message(FATAL_ERROR "npu-soak needs SUNSTONE_NPU_SOAK_ARTIFACTS")
endif()
set(npu_soak_vectors "${CMAKE_CURRENT_BINARY_DIR}/npu-soak-vectors.c")
set(cpu_npu_dir "${CMAKE_CURRENT_LIST_DIR}/../../cpu-npu-concurrency")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${cpu_npu_dir}/vectors.py"
  --artifacts "${SUNSTONE_NPU_SOAK_ARTIFACTS}" --models "${SUNSTONE_SOURCE_ROOT}/checks/data/npu-test-model-list.json"
  --name shufflenet-v2-published --output "${npu_soak_vectors}"
  COMMAND_ERROR_IS_FATAL ANY)
set(SUNSTONE_NPU_SOAK_SECONDS "150" CACHE STRING "How long the NPU works")
add_sunstone_application(npu-soak
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" "${npu_soak_vectors}"
  INCLUDE_DIRECTORIES "${cpu_npu_dir}")
target_compile_definitions(npu-soak PRIVATE SOAK_SECONDS=${SUNSTONE_NPU_SOAK_SECONDS}u)
include("${SUNSTONE_SOURCE_ROOT}/cmake/npu-declaration.cmake")
sunstone_npu_declaration(npu-soak "${cpu_npu_dir}/npu.json")
