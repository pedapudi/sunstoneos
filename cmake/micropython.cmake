# The service uses the VM core and register collector from the embed port and
# the upstream raw-paste protocol shared with the bare-metal ports.
function(sunstone_enable_micropython target)
  set(MICROPY_DIR "${SUNSTONE_SOURCE_CACHE}/micropython-1.29.0")
  if(NOT EXISTS "${MICROPY_DIR}/py/mpconfig.h")
    message(FATAL_ERROR "Fetch the verified interpreter with tools/fetch-sources.py micropython")
  endif()
  get_filename_component(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
  set(port "${root}/runtime/micropython")
  include("${MICROPY_DIR}/py/py.cmake")
  set(sources ${MICROPY_SOURCE_PY}
    ${MICROPY_DIR}/shared/runtime/pyexec.c ${MICROPY_DIR}/shared/runtime/stdout_helpers.c
    ${MICROPY_DIR}/shared/runtime/gchelper_generic.c ${MICROPY_DIR}/shared/runtime/interrupt_char.c
    ${port}/stdio.c ${MICROPY_DIR}/shared/readline/readline.c
    ${MICROPY_DIR}/extmod/modtime.c ${port}/vm.c ${port}/files.c ${port}/module.c)
  set(dirs ${port} ${MICROPY_DIR} ${MICROPY_DIR}/ports/embed ${CMAKE_BINARY_DIR}
    ${root}/network/ssh ${root}/include ${root}/apps/os)
  # Keep transient generator outputs out of the native image source identity.
  add_custom_target(micropython-generators)
  set(MICROPY_TARGET micropython-generators)
  set(MICROPY_SOURCE_QSTR ${sources})
  set(MICROPY_CPP_FLAGS -std=gnu11)
  if(CMAKE_C_COMPILER_TARGET)
    list(APPEND MICROPY_CPP_FLAGS --target=${CMAKE_C_COMPILER_TARGET})
  endif()
  if(NEWLIB_SMP_ROOT)
    list(APPEND dirs ${NEWLIB_SMP_ROOT}/aarch64-none-elf/include)
  endif()
  set(MICROPY_CPP_INC_EXTRA ${dirs} ${SS_PYTHON_TEST_INCLUDES})
  include("${MICROPY_DIR}/py/mkrules.cmake")
  target_sources(${target} PRIVATE ${sources})
  add_custom_command(OUTPUT ${MICROPY_QSTRDEFS_LAST} APPEND DEPENDS ${port}/mpconfigport.h)
  add_custom_target(micropython-headers DEPENDS ${MICROPY_MPVERSION}
    ${MICROPY_MODULEDEFS} ${MICROPY_ROOT_POINTERS} ${MICROPY_QSTRDEFS_GENERATED})
  add_dependencies(${target} micropython-headers)
  # The image hashes the verified upstream archive pin, port headers, CMake
  # configuration and compiled source files. The build tree contains unrelated images.
  target_sources(${target} PRIVATE ${root}/sources.lock.json ${port}/mpconfigport.h ${port}/port.h
    ${CMAKE_CURRENT_FUNCTION_LIST_FILE})
  list(TRANSFORM dirs PREPEND "-I")
  set_source_files_properties(${sources} PROPERTIES COMPILE_OPTIONS "-std=gnu11;-fno-strict-aliasing;-Wno-error;${dirs}"
    COMPILE_DEFINITIONS NDEBUG)
endfunction()
