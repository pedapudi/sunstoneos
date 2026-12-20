include("${CMAKE_CURRENT_LIST_DIR}/kernel-flags.cmake")
# Cold-entry monitor with the stage-2 slot loader (docs/boot-slots.md). The
# flat image is a boot0 monitor payload for tools/prepare-microsd-boot.py.
if(NOT SUNSTONE_SOURCE_ROOT)
  get_filename_component(SUNSTONE_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
endif()
set(stage2_root "${SUNSTONE_SOURCE_ROOT}")
find_program(SUNSTONE_OBJCOPY NAMES llvm-objcopy-21 llvm-objcopy
  HINTS /usr/lib/llvm-21/bin REQUIRED)
# a733-stage2 enters the slot's OS in a boot-once boot. The two stop builds
# never enter it (docs/designs/card-boot.md, stage 2): a733-stage2-armed-stop
# stops the card and resets the system through WDT_SRST_REG;
# a733-stage2-expiry-stop stops the card and waits for the gate's 0xb1 expiry,
# with that software reset as its fallback. Any other cold boot returns to FEL
# through ROM 0x20 in all three.
function(sunstone_a733_stage2 name)
  add_executable(${name} EXCLUDE_FROM_ALL
    "${stage2_root}/boot/a733/cold-entry.S"
    "${stage2_root}/boot/a733/stage2/loader.c"
    "${stage2_root}/boot/a733/stage2/admission.c"
    "${stage2_root}/boot/a733/stage2/cpu.c"
    "${stage2_root}/platform/a733/remote_writers.c"
    "${stage2_root}/drivers/storage/sunxi_mmc.c"
    "${stage2_root}/drivers/storage/storage_digest.c"
    "${stage2_root}/drivers/storage/storage_digest_extensions.c"
    "${stage2_root}/drivers/storage/storage_digest_ce.S"
    "${stage2_root}/runtime/memory.c")
  target_include_directories(${name} PRIVATE
    "${stage2_root}/include" "${stage2_root}/runtime/include")
  # The loader only reads and uses 3.3 V high-speed four-bit SD; leave the write and UHS-I code out.
  target_compile_definitions(${name} PRIVATE A733_COLD_STAGE2=1 SUNXI_MMC_NO_UHS=1 SUNXI_MMC_READ_ONLY=1 SUNXI_MMC_NO_IRQ=1 ${ARGN})
  # MMU and data cache stay off at EL3: Device memory requires aligned accesses,
  # and no FP/SIMD trap configuration exists before this code runs. The only
  # SIMD code is the SHA-256 assembly, which runs while a733_stage2_hashing
  # (boot/a733/stage2/cpu.c) holds CPTR_EL3.TFP clear.
  target_compile_options(${name} PRIVATE
    ${SUNSTONE_KERNEL_FLAGS} -Werror
    "$<$<COMPILE_LANGUAGE:C>:-mgeneral-regs-only>")
  target_link_options(${name} PRIVATE -nostdlib -static -Wl,--gc-sections
    "-Wl,-T,${stage2_root}/boot/a733/stage2/link.ld"
    "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/${name}.map")
  set_target_properties(${name} PROPERTIES SUFFIX ".elf"
    LINK_DEPENDS "${stage2_root}/boot/a733/stage2/link.ld")
  add_custom_command(TARGET ${name} POST_BUILD
    COMMAND "${SUNSTONE_OBJCOPY}" -O binary "$<TARGET_FILE:${name}>"
      "${CMAKE_CURRENT_BINARY_DIR}/${name}.bin"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/${name}.bin"
    VERBATIM)
endfunction()
sunstone_a733_stage2(a733-stage2)
sunstone_a733_stage2(a733-stage2-armed-stop A733_STAGE2_STOP_ARMED=1)
sunstone_a733_stage2(a733-stage2-expiry-stop A733_STAGE2_STOP_ARMED=1 A733_STAGE2_STOP_EXPIRY=1)

# Keep cold ownership within the fixed monitor reservation. SD and hashing
# retain the shared -O2 setting; these control paths run only during boot.
set_source_files_properties(
  "${stage2_root}/drivers/storage/sunxi_mmc.c"
  PROPERTIES COMPILE_OPTIONS "-Os")
set_source_files_properties(
  "${stage2_root}/boot/a733/stage2/loader.c"
  "${stage2_root}/boot/a733/stage2/cpu.c"
  PROPERTIES COMPILE_OPTIONS "-Oz")
# Admission includes the fixed predecessor checks; size optimization keeps
# the report ABI unchanged. The SD transfer and digest implementations stay O2.
set_source_files_properties("${stage2_root}/boot/a733/stage2/admission.c"
  PROPERTIES COMPILE_OPTIONS "-Oz")
# Keep the cold image below the fixed report boundary. The shared memory
# routines use size optimization only in the stage-2 targets.
set_property(SOURCE "${stage2_root}/runtime/memory.c" APPEND PROPERTY COMPILE_OPTIONS
  "$<$<IN_LIST:A733_COLD_STAGE2=1,$<TARGET_PROPERTY:COMPILE_DEFINITIONS>>:-Oz>")
