include("${CMAKE_CURRENT_LIST_DIR}/scheduler-partitioned.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/current-tcb.cmake")
# Separate cached eight-core A733 diagnostic.
if(NOT DEFINED SUNSTONE_SOURCE_ROOT)
  set(SUNSTONE_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
set(a733_root "${SUNSTONE_SOURCE_ROOT}")
option(SUNSTONE_SPECULATION_MITIGATIONS "Enable A76 store-bypass and EL1 branch-history mitigations" OFF)
set(a733_speculation_definition "$<$<NOT:$<BOOL:${SUNSTONE_SPECULATION_MITIGATIONS}>>:SUNSTONE_A733_SPECULATION_OFF=1>")
set(a733_port "${FREERTOS_DIR}/portable/GCC/ARM_CR82")
set(a733_build "${CMAKE_CURRENT_BINARY_DIR}/freertos-a733-smp-cached")
file(MAKE_DIRECTORY "${a733_build}")
apply_build_patch("${a733_build}/port-base.c" "${a733_port}/port.c"
  "${a733_root}/patches/freertos-smp-c.patch")
apply_build_patch("${a733_build}/port.c" "${a733_build}/port-base.c"
  "${a733_root}/patches/freertos-a733-smp.patch")
apply_build_patch("${a733_build}/portASM-base.S" "${a733_port}/portASM.S"
  "${a733_root}/patches/freertos-smp-asm.patch")
apply_build_patch("${a733_build}/portASM.S" "${a733_build}/portASM-base.S"
  "${a733_root}/patches/freertos-gpu-call.patch")
apply_build_patch("${a733_build}/portmacro.h" "${a733_port}/portmacro.h"
  "${a733_root}/patches/freertos-smp-macro.patch")
apply_build_patch("${a733_build}/tasks.c" "${FREERTOS_DIR}/tasks.c"
  "${a733_root}/patches/freertos-smp-tasks.patch")
sunstone_scheduler_partitioned_prepare("${a733_build}" "${a733_build}/tasks.c")
set(a733_sources
  platform/a733-smp-cached/start.S platform/a733-smp-cached/boot.c platform/a733-smp-cached/admission.c
  platform/a733-smp-cached/platform.c platform/a733-smp-cached/diagnostic.c
  platform/a733/cpu_start.c platform/a733/cpu_entry.c platform/a733/cpu_entry.S
  platform/a733/cpu_entry_native.c platform/a733/cpu_coherence.c platform/a733/cpu_coherence.S
  platform/a733-smp-cached/memory.c
  platform/a733-smp-cached/continue.c platform/a733-smp-cached/continue.S
  runtime/memory.c runtime/memmove.c checks/fp-context.S)
# The address-test definition of the DRAM decode check
# (drivers/dram/a733_dram_decode_probe.c). Without it the table builder keeps its
# refusal, and no image maps DRAM above the boot image.
option(SUNSTONE_A733_DRAM_DECODE_PROBE "Cached images map the upper DRAM after the address-test decode check passes" OFF)
# The OS image always has the unified memory ledger (docs/designs/unified-memory.md): the ledger manages the DRAM that
# this check maps, so the OS image links the check whatever the cache says. The option is for other cached images.
if(SUNSTONE_A733_OS)
  set(SUNSTONE_A733_DRAM_DECODE_PROBE ON CACHE BOOL "Cached images map the upper DRAM after the address-test decode check passes" FORCE)
endif()
if(SUNSTONE_A733_DRAM_DECODE_PROBE)
  list(APPEND a733_sources drivers/dram/a733_dram_decode_probe.c)
endif()
list(TRANSFORM a733_sources PREPEND "${a733_root}/")
apply_build_patch("${a733_build}/continue-core.c" "${a733_root}/platform/a733/cpu_continue.c"
  "${a733_root}/platform/a733-smp-cached/continuation-core.patch")
list(APPEND a733_sources "${a733_build}/continue-core.c")
# Measurements for docs/board-runbooks/multicore-performance-session.md.
option(SUNSTONE_A733_PERF_SESSION "Cached eight-core images with the multicore performance session measurements" OFF)
if(SUNSTONE_A733_PERF_SESSION)
  list(APPEND a733_sources "${a733_root}/platform/a733-smp-cached/perf_session.c")
endif()
sunstone_scheduler_partitioned_sources(a733_sources "${a733_build}")
# This is a build-input identity, not the final ELF digest. The host records both.
set(a733_identity_inputs ${a733_sources}
  "${a733_root}/platform/a733/cpu_continue.c"
  "${a733_root}/platform/a733-smp-cached/continuation-core.patch"
  "${a733_root}/platform/a733-smp-cached/CMakeLists.txt"
  "${a733_root}/include/a733_cpu_start.h" "${a733_root}/include/a733_cpu_entry.h"
  "${a733_root}/include/a733_cpu_continue.h" "${a733_root}/include/a733_cpu_coherence.h"
  "${a733_root}/include/a733_cached_memory.h" "${a733_root}/include/a733_cpu_power.h"
  "${a733_root}/platform/a733-smp-cached/cached.h" "${a733_root}/include/FreeRTOSConfig.h"
  "${a733_root}/include/sunstone_task_priorities.h"
  "${a733_root}/platform/a733-smp-cached/FreeRTOSConfig.h" "${a733_root}/include/a733_smp_placement.h"
  "${a733_root}/platform/a733-smp-cached/boot.h"
  "${a733_root}/platform/a733-smp-cached/link.ld" "${a733_root}/cmake/a733-smp-cached.cmake"
  "${a733_build}/tasks.c" "${FREERTOS_DIR}/queue.c" "${FREERTOS_DIR}/list.c"
  "${a733_build}/port.c" "${a733_build}/portASM.S" "${a733_build}/portmacro.h")
file(GLOB a733_kernel_headers "${FREERTOS_DIR}/include/*.h")
list(APPEND a733_identity_inputs ${a733_kernel_headers}
  "${a733_root}/include/platform.h" "${a733_root}/runtime/include/string.h")
set(a733_identity "${CMAKE_C_COMPILER_ID};${CMAKE_C_COMPILER_VERSION};armv8-a;O2;WBWA;Device-monitor;8;speculation-mitigations=${SUNSTONE_SPECULATION_MITIGATIONS}")
file(GLOB a733_owner_headers "${a733_root}/kernel/scheduler/*.h"
  "${a733_build}/include/*.h")
set(a733_owner_inputs ${a733_owner_headers}
  "${a733_root}/kernel/scheduler/freertos.c"
  "${a733_root}/cmake/scheduler-partitioned.cmake")
foreach(name queue event_groups stream_buffer timers)
  list(APPEND a733_owner_inputs "${a733_build}/${name}.c")
endforeach()
list(APPEND a733_identity_inputs ${a733_owner_inputs})
string(APPEND a733_identity ";partitioned")
if(SUNSTONE_A733_PERF_SESSION)
  list(APPEND a733_identity_inputs "${a733_root}/platform/a733-smp-cached/perf_session.h")
  string(APPEND a733_identity ";perf-session")
endif()
sunstone_sort_inputs(a733_identity_inputs)
foreach(input IN LISTS a733_identity_inputs)
  file(SHA256 "${input}" digest)
  string(APPEND a733_identity "${digest}")
endforeach()
string(SHA256 a733_build_id "${a733_identity}")
string(REGEX REPLACE "(..)" "0x\\1," a733_id_bytes "${a733_build_id}")
file(WRITE "${a733_build}/build-id.c.tmp"
  "const unsigned char a733_smp_build_id[32]={${a733_id_bytes}};\n")
configure_file("${a733_build}/build-id.c.tmp" "${a733_build}/build-id.c" COPYONLY)
file(WRITE "${a733_build}/build-id.txt" "${a733_build_id}\n")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${a733_identity_inputs}
  "${a733_port}/port.c" "${a733_port}/portASM.S" "${a733_port}/portmacro.h"
  "${a733_root}/patches/freertos-smp-c.patch" "${a733_root}/patches/freertos-smp-asm.patch"
  "${a733_root}/patches/freertos-gpu-call.patch"
  "${a733_root}/patches/freertos-smp-macro.patch" "${a733_root}/patches/freertos-a733-smp.patch"
  "${FREERTOS_DIR}/tasks.c" "${a733_root}/patches/freertos-smp-tasks.patch")
add_executable(a733-smp-cached-diagnostic EXCLUDE_FROM_ALL ${a733_sources}
  "${a733_build}/tasks.c" "${FREERTOS_DIR}/queue.c" "${FREERTOS_DIR}/list.c"
  "${a733_build}/port.c" "${a733_build}/portASM.S" "${a733_build}/build-id.c")
target_include_directories(a733-smp-cached-diagnostic PRIVATE "${a733_root}/platform/a733-smp-cached"
  "${a733_root}/include" "${a733_root}/runtime/include" "${FREERTOS_DIR}/include" "${a733_build}")
target_compile_definitions(a733-smp-cached-diagnostic PRIVATE SUNSTONE_A733_SMP_DIAGNOSTIC=1 SUNSTONE_SECURE_MONITOR=1
  "${a733_speculation_definition}"
  $<$<BOOL:${SUNSTONE_A733_PERF_SESSION}>:SUNSTONE_A733_PERF_SESSION=1>)
target_compile_options(a733-smp-cached-diagnostic PRIVATE -march=armv8-a -mstrict-align
  $<$<COMPILE_LANGUAGE:C>:-mgeneral-regs-only>
  -ffreestanding -fno-builtin -fno-stack-protector -fno-unwind-tables
  -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections -O2 -g -Wall -Wextra)
set_source_files_properties(
  "${a733_root}/platform/a733-smp-cached/boot.c" "${a733_root}/platform/a733-smp-cached/platform.c"
  "${a733_root}/platform/a733-smp-cached/admission.c" "${a733_root}/platform/a733-smp-cached/continue.c"
  "${a733_root}/platform/a733/cpu_entry.c" "${a733_root}/platform/a733/cpu_entry_native.c"
  "${a733_root}/platform/a733/cpu_start.c" PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only")
target_link_options(a733-smp-cached-diagnostic PRIVATE -nostdlib -static -Wl,--gc-sections
  "-Wl,-T,${a733_root}/platform/a733-smp-cached/link.ld" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/a733-smp-cached-diagnostic.map")
set_target_properties(a733-smp-cached-diagnostic PROPERTIES SUFFIX ".elf"
  LINK_DEPENDS "${a733_root}/platform/a733-smp-cached/link.ld")

sunstone_scheduler_partitioned_bind(a733-smp-cached-diagnostic "${a733_build}")
