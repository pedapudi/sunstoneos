# The composition measurement (apps/compose-measure/main.c): the NPU's shufflenet jobs beside the HFP gateway, as
# apps/npu-soak takes its graph and reference (apps/cpu-npu-concurrency's vectors tool). With SUNSTONE_A733_OS_SD_WRITE
# the image links the storage service, and the session's first input is the card's write bounds.
set(SUNSTONE_COMPOSE_ARTIFACTS "" CACHE FILEPATH "Artifacts map of the reviewed shufflenet-v2-published graph and vectors")
if(NOT EXISTS "${SUNSTONE_COMPOSE_ARTIFACTS}")
  message(FATAL_ERROR "compose-measure needs SUNSTONE_COMPOSE_ARTIFACTS")
endif()
if(NOT (SUNSTONE_A733_OS_RADIO_SCAN AND SUNSTONE_A733_OS_CLASSIC_PROFILES))
  message(FATAL_ERROR "compose-measure needs the radio owner and the Classic profiles")
endif()
set(compose_vectors "${CMAKE_CURRENT_BINARY_DIR}/compose-measure-vectors.c")
set(cpu_npu_dir "${CMAKE_CURRENT_LIST_DIR}/../../cpu-npu-concurrency")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${cpu_npu_dir}/vectors.py"
  --artifacts "${SUNSTONE_COMPOSE_ARTIFACTS}" --models "${SUNSTONE_SOURCE_ROOT}/checks/data/npu-test-model-list.json"
  --name shufflenet-v2-published --output "${compose_vectors}"
  COMMAND_ERROR_IS_FATAL ANY)
set(compose_libraries)
if(SUNSTONE_A733_OS_SD_WRITE)
  set(compose_libraries LIBRARIES sunstone-a733-os-storage)
endif()
add_sunstone_application(compose-measure
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" "${compose_vectors}"
  INCLUDE_DIRECTORIES "${cpu_npu_dir}"
  ${compose_libraries})
if(SUNSTONE_A733_OS_SD_WRITE)
  target_compile_definitions(compose-measure PRIVATE COMPOSE_CARD=1)
endif()
