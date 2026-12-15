# apps/all-services: every service of the OS image at once (apps/all-services/README.md). The NPU worker takes
# compose-measure's graph and reference (apps/cpu-npu-concurrency's vectors tool, SUNSTONE_COMPOSE_ARTIFACTS), the GPU
# worker apps/queue-add's compiled program; the storage service gives the card's files. The Wi-Fi worker
# (station.c) runs on the radio's client task at EL1, as apps/wifi-udp-check's exchange does, so it is an OS-side
# library of the application and the image wraps board_radio_client_poll (cmake/a733-os.cmake).
set(SUNSTONE_COMPOSE_ARTIFACTS "" CACHE FILEPATH "Artifacts map of the reviewed shufflenet-v2-published graph and vectors")
if(NOT EXISTS "${SUNSTONE_COMPOSE_ARTIFACTS}")
  message(FATAL_ERROR "all-services needs SUNSTONE_COMPOSE_ARTIFACTS (the NPU graph's reference, as compose-measure)")
endif()
if(NOT TARGET sunstone-a733-os-ssh)
  message(FATAL_ERROR "all-services needs Monocypher (tools/fetch-sources.py monocypher)")
endif()
set(all_services_dir "${CMAKE_CURRENT_LIST_DIR}/..")
set(all_services_vectors "${CMAKE_CURRENT_BINARY_DIR}/all-services-vectors.c")
set(cpu_npu_dir "${all_services_dir}/../cpu-npu-concurrency")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${cpu_npu_dir}/vectors.py"
  --artifacts "${SUNSTONE_COMPOSE_ARTIFACTS}" --models "${SUNSTONE_SOURCE_ROOT}/checks/data/npu-test-model-list.json"
  --name shufflenet-v2-published --output "${all_services_vectors}"
  COMMAND_ERROR_IS_FATAL ANY)
add_library(sunstone-a733-os-all-services-station OBJECT EXCLUDE_FROM_ALL
  "${all_services_dir}/station.c" "${all_services_dir}/station.h" "${all_services_dir}/result.h")
target_link_libraries(sunstone-a733-os-all-services-station PRIVATE sunstone-os-settings)
add_sunstone_application(all-services
  SOURCES "${all_services_dir}/main.c" "${all_services_vectors}"
  INCLUDE_DIRECTORIES "${cpu_npu_dir}" "${all_services_dir}/../queue-add"
  LIBRARIES sunstone-a733-os-ssh sunstone-a733-os-storage sunstone-a733-os-all-services-station)
