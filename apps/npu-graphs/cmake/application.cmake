# SunstoneOS test graphs through the OS NPU service: every graph of the model list runs once through the SDK and its
# output is compared with the simulator's. The OS image links no graph: the application carries every graph of the model list
# and registers it with the OS at run time (ss_npu_register_graph). The OS composition is that of the CPU/NPU diagnostic.
set(npu_graph_vectors "${CMAKE_CURRENT_BINARY_DIR}/npu-graph-vectors.c")
set(SUNSTONE_NPU_GRAPHS_ARTIFACTS "" CACHE FILEPATH "The artifacts map of the graphs in the model list (name -> model, input and reference files)")
set(SUNSTONE_NPU_GRAPHS_MODELS "" CACHE FILEPATH "The model list ({\"npu_models\": [names]}) of the graphs the application registers with the OS at run time")
if(NOT EXISTS "${SUNSTONE_NPU_GRAPHS_ARTIFACTS}" OR NOT EXISTS "${SUNSTONE_NPU_GRAPHS_MODELS}")
  message(FATAL_ERROR "The NPU graph application requires SUNSTONE_NPU_GRAPHS_ARTIFACTS and SUNSTONE_NPU_GRAPHS_MODELS")
endif()
# No graph is linked into the OS image: the list the vectors tool takes for linked models is empty.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/npu-graphs-linked.json" "{\"npu_models\": []}\n")
set(npu_graph_runtime_option --runtime-models "${SUNSTONE_NPU_GRAPHS_MODELS}")
set(SUNSTONE_NPU_GRAPHS_QUEUE OFF CACHE BOOL "Run the EL0 queue backpressure study instead of the synchronous loop")
if(NOT SUNSTONE_NPU_GRAPHS_QUEUE)
  list(APPEND npu_graph_runtime_option --corpus)
endif()
option(SUNSTONE_NPU_GRAPHS_COMPILE "Recompile and compare each graph before registration" OFF)
if(SUNSTONE_NPU_GRAPHS_COMPILE)
  list(APPEND npu_graph_runtime_option --compile-cache "${SUNSTONE_SOURCE_CACHE}/..")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SUNSTONE_SOURCE_ROOT}/tools/npu-conformance-references.json")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${SUNSTONE_NPU_GRAPHS_MODELS}" "${SUNSTONE_NPU_GRAPHS_ARTIFACTS}" "${CMAKE_CURRENT_LIST_DIR}/../vectors.py"
  "${SUNSTONE_SOURCE_ROOT}/tools/npu-catalogue.py" "${SUNSTONE_SOURCE_ROOT}/tools/npu-fixtures.json")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../vectors.py"
  --artifacts "${SUNSTONE_NPU_GRAPHS_ARTIFACTS}" --models "${CMAKE_CURRENT_BINARY_DIR}/npu-graphs-linked.json" --output "${npu_graph_vectors}"
  ${npu_graph_runtime_option}
  COMMAND_ERROR_IS_FATAL ANY)
# The backpressure study: the application opens the EL0 ring on the routed core (a Cortex-A55) and declares the 31 slots
# and the 64 in-flight jobs that select the ring (npu-queue.json; npu-joined.json adds the joined sequence). The study's main
# task runs on a Cortex-A55 core, the one-run-each loop's on a Cortex-A76 core (npu_graphs_init). The chain study
# (NPU_GRAPHS_CHAIN) reads its records from /input/chain (chain.h).
add_sunstone_application(npu-graphs
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" "${npu_graph_vectors}"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/.." "${SUNSTONE_SOURCE_ROOT}/apps/cpu-npu-concurrency"
  INPUTS "${CMAKE_CURRENT_LIST_DIR}/../vectors.py" "${CMAKE_CURRENT_LIST_DIR}/../vectors.h" "${CMAKE_CURRENT_LIST_DIR}/../receipt.h")
if(SUNSTONE_NPU_GRAPHS_COMPILE)
  if(SUNSTONE_NPU_GRAPHS_QUEUE)
    message(FATAL_ERROR "On-board compilation uses the one-run-each loop")
  endif()
  set(cc_dir "${SUNSTONE_SOURCE_ROOT}/tools/npu")
  target_sources(npu-graphs PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../compile.c"
    "${cc_dir}/npucc.c" "${cc_dir}/conv.c" "${cc_dir}/subsample2.c" "${cc_dir}/sp.c"
    "${cc_dir}/activation.c" "${cc_dir}/linear.c" "${cc_dir}/transpose.c"
    "${cc_dir}/matmul.c" "${cc_dir}/deep.c" "${cc_dir}/glu.c" "${cc_dir}/slice.c" "${cc_dir}/heads.c"
    "${cc_dir}/subsample_layout.c"
    "${cc_dir}/attn_dot.c" "${cc_dir}/attn_reduce.c" "${cc_dir}/attn_rescale.c" "${cc_dir}/attn_finish.c"
    "${cc_dir}/softmax.c" "${cc_dir}/layernorm.c" "${cc_dir}/shader.c"
    "${cc_dir}/gather.c" "${cc_dir}/relative.c" "${cc_dir}/resize.c" "${cc_dir}/division.c" "${cc_dir}/pad.c"
    "${cc_dir}/depthwise.c" "${cc_dir}/silu.c")
  target_include_directories(npu-graphs PRIVATE "${cc_dir}")
  target_compile_definitions(npu-graphs PRIVATE NPU_GRAPHS_COMPILE=1)
endif()
set(SUNSTONE_NPU_GRAPHS_QUEUE_DEFS "" CACHE STRING "Definitions for the queue study: QUEUE_JOBS=n, QUEUE_KMAX=n, NPU_GRAPHS_QUEUE_NO_LINK=1")
if(SUNSTONE_NPU_GRAPHS_QUEUE)
  target_compile_definitions(npu-graphs PRIVATE NPU_GRAPHS_QUEUE=1 ${SUNSTONE_NPU_GRAPHS_QUEUE_DEFS})
endif()
# The NPU declaration: the joined sequence's, the queue's or the loop's.
if(SUNSTONE_NPU_GRAPHS_QUEUE AND SUNSTONE_NPU_GRAPHS_QUEUE_DEFS MATCHES "NPU_GRAPHS_JOINED")
  set(npu_graphs_declaration npu-joined.json)
elseif(SUNSTONE_NPU_GRAPHS_QUEUE)
  set(npu_graphs_declaration npu-queue.json)
else()
  set(npu_graphs_declaration npu.json)
endif()
include("${SUNSTONE_SOURCE_ROOT}/cmake/npu-declaration.cmake")
sunstone_npu_declaration(npu-graphs "${CMAKE_CURRENT_LIST_DIR}/../${npu_graphs_declaration}")
