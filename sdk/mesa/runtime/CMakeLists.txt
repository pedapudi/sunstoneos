# The Mesa build supplies src/c11/impl/threads_posix.c and time.c.
# All Mesa objects must use this same pthread ABI.
add_library(sunstone-mesa-runtime STATIC EXCLUDE_FROM_ALL locks.c stdio.c threads.c time.c)
target_include_directories(sunstone-mesa-runtime BEFORE PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(sunstone-mesa-runtime PRIVATE sunstone-os-settings)
sunstone_relax_application(sunstone-mesa-runtime)
if(DEFINED SUNSTONE_MESA_THREAD_STACK_BYTES)
  target_compile_definitions(sunstone-mesa-runtime PRIVATE
    SUNSTONE_MESA_THREAD_STACK_BYTES=${SUNSTONE_MESA_THREAD_STACK_BYTES})
endif()
