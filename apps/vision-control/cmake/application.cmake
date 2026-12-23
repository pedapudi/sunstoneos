set(src "${CMAKE_CURRENT_LIST_DIR}/..")
add_sunstone_application(vision-control
  SOURCES "${src}/main.c" "${src}/vision.c" "${src}/infer.c" "${src}/control.c" "${src}/gpu.c"
  INPUTS "${src}/vision.h" "${src}/input.h" "${src}/infer.h" "${src}/control.h" "${src}/gpu.h"
         "${src}/../accel-overlap/result.h" "${src}/../accel-overlap/wake.h" "${src}/../queue-add/program.h"
  LIBRARIES sunstone-a733-os-video-decode)
