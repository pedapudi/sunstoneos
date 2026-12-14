# NPU job timing (main.c): the application reads the graph pack /input/models and its jobs and vectors /input/vectors
# (pack.py), gives the pack to the NPU's open, which registers graph i as model i, and times single and pipelined jobs of
# each through the EL0 ring. tools/npu-app-image.py writes the pack and prints the bench run's inputs.
add_sunstone_application(npu-timing
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/.." "${SUNSTONE_SOURCE_ROOT}/apps/cpu-npu-concurrency"
  INPUTS "${CMAKE_CURRENT_LIST_DIR}/../timing.h")
