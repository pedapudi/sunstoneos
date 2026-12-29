# Compile the toolkit into an application's EL0 code. Emulation also needs
# the encoders because it validates each graph against a canonical rebuild.
function(sunstone_npu_compiler target)
  cmake_parse_arguments(NPU "EMULATOR" "" "" ${ARGN})
  if(NPU_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "Unknown NPU compiler option: ${NPU_UNPARSED_ARGUMENTS}")
  endif()
  set(src "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
  set(files npucc encoder sp conv subsample2 activation linear transpose matmul deep softmax
      layernorm glu slice heads attn_dot attn_reduce attn_rescale attn_finish shader gather
      relative resize requantize division pad depthwise subsample_layout silu)
  if(NPU_EMULATOR)
    list(APPEND files emulate subsample_eval legacy)
    # The OS has a separate reader. Keep calls within the application.
    target_sources(${target} PRIVATE
      "${SUNSTONE_SOURCE_ROOT}/drivers/npu/nbg_model.c"
      "${SUNSTONE_SOURCE_ROOT}/drivers/storage/storage_digest.c")
    foreach(fn IN ITEMS init add end bytes)
      target_compile_definitions(${target} PRIVATE "storage_digest_${fn}=emu_digest_${fn}")
    endforeach()
    target_compile_definitions(${target} PRIVATE storage_sha256_k=emu_sha256_k)
    foreach(fn IN ITEMS open section tensor operation patch table)
      target_compile_definitions(${target} PRIVATE "nbg_model_${fn}=emu_model_${fn}")
    endforeach()
  endif()
  list(TRANSFORM files PREPEND "${src}/")
  list(TRANSFORM files APPEND ".c")
  target_sources(${target} PRIVATE ${files})
  target_include_directories(${target} PRIVATE "${src}")
endfunction()
