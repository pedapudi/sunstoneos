# The composition measurement (apps/compose-measure/main.c): the NPU's shufflenet jobs beside the HFP gateway, as
# apps/npu-soak takes its graph and reference (apps/cpu-npu-concurrency's vectors tool, input reader and NPU declaration).
set(SUNSTONE_COMPOSE_ARTIFACTS "" CACHE FILEPATH "Artifacts map of the reviewed shufflenet-v2-published graph and vectors")
if(NOT EXISTS "${SUNSTONE_COMPOSE_ARTIFACTS}")
  message(FATAL_ERROR "compose-measure needs SUNSTONE_COMPOSE_ARTIFACTS")
endif()
set(compose_vectors "${CMAKE_CURRENT_BINARY_DIR}/compose-measure-vectors.c")
set(cpu_npu_dir "${CMAKE_CURRENT_LIST_DIR}/../../cpu-npu-concurrency")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${cpu_npu_dir}/vectors.py"
  --artifacts "${SUNSTONE_COMPOSE_ARTIFACTS}" --models "${SUNSTONE_SOURCE_ROOT}/checks/data/npu-test-model-list.json"
  --name shufflenet-v2-published --output "${compose_vectors}"
  COMMAND_ERROR_IS_FATAL ANY)
add_sunstone_application(compose-measure
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" "${compose_vectors}"
  INCLUDE_DIRECTORIES "${cpu_npu_dir}")
include("${SUNSTONE_SOURCE_ROOT}/cmake/npu-declaration.cmake")
sunstone_npu_declaration(compose-measure "${cpu_npu_dir}/npu.json")
