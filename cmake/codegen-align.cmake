include_guard(GLOBAL)
# Which OS units are compiled for strict alignment, and the code generation every OS unit shares.
#
# The kernel flags (cmake/kernel-flags.cmake) set -mstrict-align, because the first code of a boot runs with the MMU off and
# every data access then is a Device access, which faults when unaligned. After the MMU maps DRAM as Normal memory and
# SCTLR_EL1.A is clear, a Cortex-A55 or A76 handles an unaligned access to it in hardware, and strict alignment only makes the
# compiler assemble a halfword, word or doubleword from bytes (about a quarter of the instructions of the NPU graph inspection
# of admission) and send every copy of unknown alignment to a byte loop (runtime/memory.c).
# The OS targets also receive -march=armv8.1-a+lse from cmake/scheduler-partitioned.cmake.
#
# Every C and C++ unit of an OS image is relaxed (-mno-strict-align, and the unaligned memory routines of
# runtime/memory_unaligned.c through include/sunstone_relaxed_memory.h) except the units that match SUNSTONE_STRICT_ALIGN.
# A new unit is therefore relaxed. A unit belongs on the strict list when
#  - it runs before the MMU is on or at EL3, or
#  - it reaches Device memory (registers) through an ordinary pointer or a memory routine. Registers read and written through
#    the volatile accessors of include/a733_mmio.h stay naturally aligned in a relaxed unit, because the compiler never
#    widens or splits a volatile access. Normal non-cacheable memory (descriptors, queues, DMA buffers) takes an unaligned
#    access like Normal write-back memory does.
# checks/codegen-alignment.py requires the strict units to be strict, the relaxed ones relaxed, and no function of a relaxed
# unit to be reachable by direct calls from the EL3 boot. A call through a pointer from EL3 is not followed, so a unit that EL3
# reaches that way belongs on the strict list by hand. The list is written to alignment-classes.json in the build directory
# for that check.
#
# Entries are regular expressions over the absolute path of the source, in the syntax that CMake and Python share.
set(SUNSTONE_STRICT_ALIGN
  # Before the MMU, at EL3, and the code that enables the translation: data accesses with the MMU off are Device accesses.
  "/platform/"
  "/arch/"
  "/os-image/(boot|continue|platform)\\.[cS]$"
  "/freertos-a733-smp-cached/continue-core\\.c$"
  "/apps/os/(admission|boot|continue|dma-open|dram-restore|platform|cpu-return[^/]*|identity)\\.[cS]$"
  # The digest runs at EL3 from the boot, before the MMU is on; checks/codegen-alignment.py finds such units by the calls
  # from the EL3 roots.
  "/drivers/storage/storage_digest[a-z_]*\\.[cS]$"
  # Registers, and the controllers' FIFOs and descriptors in Device or non-cacheable memory.
  "/drivers/[^/]+/[^/]*_native[^/]*\\.[cS]$"
  "/drivers/(board|clock|crypto|dram|gpu|i2c|pinctrl|power|thermal|usb)/"
  "/drivers/storage/(sunxi_mmc|sunxi_sdio|a733_mmc_platform_native)\\.c$"
  "/drivers/npu/(a733_npu_controller|a733_npu_memory|a733_npu_mmu|a733_npu_platform|a733_npu_sequence|a733_npu_startup|npu_runtime_queue)\\.c$"
  "/apps/os/(large_sd|watchdog|perf|cpu|thermal)\\.c$"
  # The memory routines that pre-MMU and Device callers link; the relaxed units link runtime/memory_unaligned.c.
  "/runtime/(memory|memmove)\\.c$"
  "/tinyusb-[^/]+/"
  # The kernel port with the privileged-task hook and the patched USB0 device controller (cmake/sunstone-os-core.cmake).
  "/os-image/(port\\.c|tinyusb/)")

# The strict memory routines are tuned for the Cortex-A55 although they stay strict: the tuned loops copy 1.7 times faster
# (checks of apps/memcpy-bench: 4.7 against 8.0 GB/s aligned, 0.6 against 1.0 GB/s with differing alignments).
set(SUNSTONE_TUNED_STRICT_ALIGN "/runtime/(memory|memmove)\\.c$")

# Add -mno-strict-align to the units of the named targets that the strict list does not name, for those targets only: the same
# source file is also built by other targets (models and diagnostics) that keep the kernel flags.
function(sunstone_relax_alignment)
  set(cond)
  set(relaxed_sources)
  foreach(target IN LISTS ARGN)
    list(APPEND cond "$<STREQUAL:$<TARGET_PROPERTY:NAME>,${target}>")
    get_target_property(sources ${target} SOURCES)
    foreach(source IN LISTS sources)
      if(NOT source MATCHES "^[A-Za-z0-9_/.+-]+$" OR NOT source MATCHES "\\.(c|cc|cpp)$")
        continue()
      endif()
      get_filename_component(path "${source}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
      set(strict FALSE)
      foreach(pattern IN LISTS SUNSTONE_STRICT_ALIGN)
        if(path MATCHES "${pattern}")
          set(strict TRUE)
        endif()
      endforeach()
      if(NOT strict)
        list(APPEND relaxed_sources "${source}")
      endif()
    endforeach()
  endforeach()
  list(REMOVE_DUPLICATES relaxed_sources)
  list(JOIN cond "," cond)
  foreach(target IN LISTS ARGN)
    get_target_property(sources ${target} SOURCES)
    foreach(source IN LISTS sources)
      if(source MATCHES "^[A-Za-z0-9_/.+-]+$" AND source MATCHES "${SUNSTONE_TUNED_STRICT_ALIGN}")
        set_property(SOURCE "${source}" DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" APPEND PROPERTY COMPILE_OPTIONS
          "$<$<OR:${cond}>:-mtune=cortex-a55>")
      endif()
    endforeach()
  endforeach()
  foreach(source IN LISTS relaxed_sources)
    set_property(SOURCE "${source}" DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" APPEND PROPERTY COMPILE_OPTIONS
      "$<$<OR:${cond}>:-mno-strict-align;-mtune=cortex-a55>")
    sunstone_relaxed_memory_calls("${source}" "${cond}")
  endforeach()
endfunction()

# The C and C++ units of the relaxed set call the unaligned memory routines (include/sunstone_relaxed_memory.h).
function(sunstone_relaxed_memory_calls source cond)
  if(source MATCHES "\\.(c|cc|cpp)$" AND NOT source MATCHES "/runtime/memory_unaligned\\.c$")
    set_property(SOURCE "${source}" DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" APPEND PROPERTY COMPILE_OPTIONS
      "$<$<OR:${cond}>:--include=${SUNSTONE_SOURCE_ROOT}/include/sunstone_relaxed_memory.h>")
  endif()
endfunction()

# An application's objects run at EL0 under Normal write-back memory and take the same treatment as a relaxed unit.
function(sunstone_relax_application target)
  set_property(GLOBAL APPEND PROPERTY SUNSTONE_ALIGN_APPLICATIONS ${target})
endfunction()

# Runs once, after every target and source of the directory is known (the OS image adds sources in several files).
function(sunstone_apply_alignment)
  set(targets sunstone-a733-os-core sunstone-a733-os-sd)
  foreach(candidate IN ITEMS audio gpu npu radio ssh storage video-core video-decode video-encode)
    if(TARGET sunstone-a733-os-${candidate})
      list(APPEND targets sunstone-a733-os-${candidate})
    endif()
  endforeach()
  get_property(applications GLOBAL PROPERTY SUNSTONE_ALIGN_APPLICATIONS)
  sunstone_relax_alignment(${targets})
  foreach(target IN LISTS applications)
    get_target_property(sources ${target} SOURCES)
    set(cond "$<STREQUAL:$<TARGET_PROPERTY:NAME>,${target}>")
    foreach(source IN LISTS sources)
      if(source MATCHES "\\.(c|cc|cpp)$")
        set_property(SOURCE "${source}" DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" APPEND PROPERTY COMPILE_OPTIONS
          "$<${cond}:-mno-strict-align;-mtune=cortex-a55>")
        sunstone_relaxed_memory_calls("${source}" "${cond}")
      endif()
    endforeach()
  endforeach()
  sunstone_write_alignment_classes("${targets}" "${applications}")
endfunction()

# The record that checks/codegen-alignment.py reads next to compile_commands.json.
function(sunstone_write_alignment_classes targets applications)
  set(json "{\n  \"strict\": [")
  list(JOIN SUNSTONE_STRICT_ALIGN "\", \"" strict)
  string(REPLACE "\\" "\\\\" strict "${strict}")
  list(JOIN targets "\", \"" targets_text)
  list(JOIN applications "\", \"" applications_text)
  if(applications_text)
    set(applications_text "\"${applications_text}\"")
  endif()
  string(APPEND json "\"${strict}\"],\n")
  string(REPLACE "\\" "\\\\" tuned_strict "${SUNSTONE_TUNED_STRICT_ALIGN}")
  string(APPEND json "  \"tuned_strict\": [\"${tuned_strict}\"],\n")
  string(APPEND json "  \"targets\": [\"${targets_text}\"],\n  \"applications\": [${applications_text}],\n  \"tune\": \"cortex-a55\"\n}\n")
  sunstone_write_if_changed("${CMAKE_BINARY_DIR}/alignment-classes.json" "${json}")
endfunction()
