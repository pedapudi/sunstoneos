include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/patch.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/sunstone-application.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/sunstone-build-identity.cmake")

function(sunstone_prepare_newlib_stack)
  if(TARGET sunstone-newlib-stack)
    return()
  endif()
  set(lock "${SUNSTONE_SOURCE_ROOT}/sources.lock.json")
  set(build_record "${NEWLIB_SMP_ROOT}/build.json")
  file(READ "${lock}" source_lock)
  file(READ "${build_record}" newlib_build)
  string(JSON directory GET "${source_lock}" newlib directory)
  set(source "${SUNSTONE_SOURCE_CACHE}/${directory}")
  set(reclaim "${SUNSTONE_SOURCE_ROOT}/patches/newlib-reclaim.patch")
  string(JSON expected GET "${newlib_build}" identity patch)
  file(SHA256 "${reclaim}" actual)
  if(NOT actual STREQUAL expected)
    message(FATAL_ERROR "The SMP newlib was built with a different reclaim patch")
  endif()
  set(inputs "${lock}" "${reclaim}")
  foreach(unit newlib/libc/reent/reent.c newlib/libc/stdio/findfp.c newlib/libc/stdio/local.h)
    string(JSON expected GET "${newlib_build}" identity source "${unit}")
    file(SHA256 "${source}/${unit}" actual)
    if(NOT actual STREQUAL expected)
      message(FATAL_ERROR "The SMP newlib was built from different ${unit}")
    endif()
    list(APPEND inputs "${source}/${unit}")
  endforeach()
  set(output "${CMAKE_CURRENT_BINARY_DIR}/newlib-stack")
  file(MAKE_DIRECTORY "${output}")
  apply_build_patch("${output}/reent-smp.c" "${source}/newlib/libc/reent/reent.c" "${reclaim}")
  foreach(unit "reent|${output}/reent-smp.c" "findfp|${source}/newlib/libc/stdio/findfp.c")
    string(REPLACE "|" ";" fields "${unit}")
    list(GET fields 0 name)
    list(GET fields 1 original)
    set(patch "${SUNSTONE_SOURCE_ROOT}/patches/newlib-${name}-stack-callbacks.patch")
    apply_build_patch("${output}/${name}.c" "${original}" "${patch}")
    list(APPEND inputs "${patch}")
  endforeach()
  string(JSON flags GET "${newlib_build}" identity flags)
  separate_arguments(flags UNIX_COMMAND "${flags}")
  add_library(sunstone-newlib-stack OBJECT EXCLUDE_FROM_ALL "${output}/reent.c" "${output}/findfp.c")
  target_include_directories(sunstone-newlib-stack PRIVATE
    "${SUNSTONE_SOURCE_ROOT}/include" "${source}/newlib/libc/stdio")
  target_include_directories(sunstone-newlib-stack SYSTEM PRIVATE "${smp_libc}/include")
  target_compile_options(sunstone-newlib-stack PRIVATE ${flags} -fno-builtin -UNDEBUG -fstack-size-section)
  target_compile_definitions(sunstone-newlib-stack PRIVATE
    HAVE_CONFIG_H _LIBC __NO_SYSCALLS__ _HAVE_INIT_FINI SUNSTONE_STACK_CALLBACK_METADATA=1)
  list(APPEND inputs "${SUNSTONE_SOURCE_ROOT}/include/sunstone_stack_callbacks.h"
    "${smp_libc}/include/newlib.h" "${smp_libc}/include/sys/config.h" "${smp_libc}/include/sys/reent.h")
  set_property(TARGET sunstone-newlib-stack PROPERTY SUNSTONE_INPUTS "${inputs}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${inputs} "${build_record}")
endfunction()

# Hash source inputs and effective settings of each linked application library.
# Archives supplied by path must exist at configure time; targets contribute
# their source closure, including private headers, before their archive exists.
function(sunstone_application_closure target output_inputs output_settings visited)
  if(target IN_LIST visited)
    set(${output_inputs} "" PARENT_SCOPE)
    set(${output_settings} "" PARENT_SCOPE)
    return()
  endif()
  list(APPEND visited "${target}")
  set(inputs)
  set(settings)
  get_target_property(source_dir ${target} SOURCE_DIR)
  get_target_property(sources ${target} SOURCES)
  if(NOT sources STREQUAL "sources-NOTFOUND")
    foreach(source IN LISTS sources)
      if(NOT source MATCHES "^\\$<")
        get_filename_component(source "${source}" ABSOLUTE BASE_DIR "${source_dir}")
        list(APPEND inputs "${source}")
      endif()
    endforeach()
  endif()
  foreach(property COMPILE_OPTIONS COMPILE_DEFINITIONS INCLUDE_DIRECTORIES COMPILE_FEATURES
      INTERFACE_COMPILE_OPTIONS INTERFACE_COMPILE_DEFINITIONS INTERFACE_INCLUDE_DIRECTORIES)
    get_target_property(value ${target} ${property})
    if(NOT value STREQUAL "value-NOTFOUND")
      sunstone_portable_text(portable "${value}")
      string(APPEND settings ";${target}:${property}=${portable}")
      if(property MATCHES "INCLUDE_DIRECTORIES$")
        foreach(directory IN LISTS value)
          if(NOT directory MATCHES "^\\$<")
            file(GLOB_RECURSE headers CONFIGURE_DEPENDS "${directory}/*.h" "${directory}/*.hpp" "${directory}/*.inc")
            list(APPEND inputs ${headers})
          endif()
        endforeach()
      endif()
    endif()
  endforeach()
  get_target_property(libraries ${target} LINK_LIBRARIES)
  if(NOT libraries STREQUAL "libraries-NOTFOUND")
    foreach(library IN LISTS libraries)
      if(TARGET "${library}")
        sunstone_application_closure("${library}" nested_inputs nested_settings "${visited}")
        list(APPEND inputs ${nested_inputs})
        string(APPEND settings ";${nested_settings}")
      elseif(IS_ABSOLUTE "${library}")
        list(APPEND inputs "${library}")
      endif()
    endforeach()
  endif()
  set(${output_inputs} "${inputs}" PARENT_SCOPE)
  set(${output_settings} "${settings}" PARENT_SCOPE)
endfunction()

function(add_sunstone_image target)
  cmake_parse_arguments(IMAGE "" "LIFETIME;APPLICATION" "" ${ARGN})
  if(IMAGE_UNPARSED_ARGUMENTS OR NOT IMAGE_LIFETIME MATCHES "^(supervised|return)$" OR
     (IMAGE_APPLICATION AND NOT TARGET "${IMAGE_APPLICATION}"))
    message(FATAL_ERROR "add_sunstone_image requires LIFETIME and a registered APPLICATION")
  endif()
  if(IMAGE_APPLICATION)
    get_target_property(name ${IMAGE_APPLICATION} SUNSTONE_APPLICATION_NAME)
    get_target_property(task_priority_max ${IMAGE_APPLICATION} SUNSTONE_APPLICATION_TASK_PRIORITY_MAX)
    get_target_property(task_count ${IMAGE_APPLICATION} SUNSTONE_APPLICATION_TASK_COUNT)
    string(REPLACE "-" "_" cname "${name}")
  else()
    set(name "")
    set(task_priority_max "")
  endif()
  # Every image using this OS core shares its compile-time priority storage.
  get_property(priority_set TARGET sunstone-a733-os-core PROPERTY SUNSTONE_IMAGE_TASK_PRIORITY_MAX SET)
  if(priority_set)
    get_property(core_priority_max TARGET sunstone-a733-os-core PROPERTY SUNSTONE_IMAGE_TASK_PRIORITY_MAX)
    if(NOT "${task_priority_max}" STREQUAL "${core_priority_max}")
      message(FATAL_ERROR "Images with different task priority declarations require separate OS core builds")
    endif()
  else()
    set_property(TARGET sunstone-a733-os-core PROPERTY SUNSTONE_IMAGE_TASK_PRIORITY_MAX "${task_priority_max}")
    if(NOT task_priority_max STREQUAL "")
      target_compile_definitions(sunstone-a733-os-core PRIVATE "SUNSTONE_TASK_PRIORITY_MAX=${task_priority_max}")
      target_compile_definitions(sunstone-os-settings INTERFACE "SUNSTONE_TASK_PRIORITY_MAX=${task_priority_max}")
    endif()
  endif()
  if(target STREQUAL "sunstone-a733-os")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/os-image")
  else()
    set(output "${CMAKE_CURRENT_BINARY_DIR}/os-image/${target}")
  endif()
  file(MAKE_DIRECTORY "${output}")
  # The image's fixed composition, compiled with the application's name and entry (apps/os/image-tables.c).
  add_executable(${target} EXCLUDE_FROM_ALL "${SUNSTONE_SOURCE_ROOT}/apps/os/image-tables.c")
  if(IMAGE_APPLICATION)
    target_compile_definitions(${target} PRIVATE "SUNSTONE_APPLICATION_NAME=\"${name}\""
      "SUNSTONE_APPLICATION_ENTRY=${cname}")
    if(task_count)
      target_compile_definitions(${target} PRIVATE "SUNSTONE_APPLICATION_TASK_COUNT=${task_count}")
    endif()
  endif()
  get_target_property(devices sunstone-a733-os-core SUNSTONE_DEVICE_OBJECTS)
  # The application's objects form libsunstone-app.a, which the OS link script places in the application image area
  # (apps/os/sealed-link.patch, docs/designs/application-memory-layout.md). OS service libraries link in the core.
  set(app_archive)
  if(IMAGE_APPLICATION)
    set(area_objects $<TARGET_OBJECTS:${IMAGE_APPLICATION}>)
    set(area_archives)
    get_target_property(area_libraries ${IMAGE_APPLICATION} SUNSTONE_APPLICATION_AREA_LIBRARIES)
    foreach(library IN LISTS area_libraries)
      get_target_property(library_type ${library} TYPE)
      if(library_type STREQUAL "OBJECT_LIBRARY")
        list(APPEND area_objects $<TARGET_OBJECTS:${library}>)
      elseif(library_type STREQUAL "STATIC_LIBRARY")
        list(APPEND area_archives "$<TARGET_FILE:${library}>")
      else()
        message(FATAL_ERROR "${library} must be an object or static application library")
      endif()
    endforeach()
    add_library(${target}-application STATIC ${area_objects})
    set_target_properties(${target}-application PROPERTIES OUTPUT_NAME sunstone-app LINKER_LANGUAGE C
      ARCHIVE_OUTPUT_DIRECTORY "${output}/application")
    add_dependencies(${target} ${target}-application)
    set(app_archive "$<TARGET_FILE:${target}-application>")
    if(area_archives)
      # Flatten static libraries so the linker sees their sections as members of libsunstone-app.a.
      find_program(SUNSTONE_APPLICATION_AR NAMES llvm-ar-21 llvm-ar REQUIRED)
      set(app_archive "${output}/application/area/libsunstone-app.a")
      file(MAKE_DIRECTORY "${output}/application/area")
      set(script "CREATE \"${app_archive}\"\nADDLIB \"$<TARGET_FILE:${target}-application>\"\n")
      foreach(archive IN LISTS area_archives)
        string(APPEND script "ADDLIB \"${archive}\"\n")
      endforeach()
      set(mri "${output}/application/archive.mri")
      set(pack "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/sunstone-pack-archive.cmake")
      file(GENERATE OUTPUT "${mri}" CONTENT "${script}SAVE\nEND\n")
      add_custom_command(OUTPUT "${app_archive}"
        COMMAND "${CMAKE_COMMAND}" "-DAR=${SUNSTONE_APPLICATION_AR}" "-DMRI=${mri}" -P "${pack}"
        DEPENDS ${target}-application ${area_archives} "${mri}" "${pack}" VERBATIM)
      add_custom_target(${target}-application-area DEPENDS "${app_archive}")
      add_dependencies(${target} ${target}-application-area)
    endif()
    set(app_archive "-Wl,--whole-archive" "${app_archive}" "-Wl,--no-whole-archive")
  endif()
  target_link_libraries(${target} PRIVATE sunstone-os-settings sunstone-a733-os-core ${devices}
    ${app_archive} a733-board-usb2-host)
  # The image's tables route the USB0 device controller only in the resident lifetime (apps/os/image-tables.c).
  if(IMAGE_LIFETIME STREQUAL "supervised")
    target_compile_definitions(${target} PRIVATE SUNSTONE_IMAGE_RESIDENT=1)
  endif()
  if(SUNSTONE_PMU_RESULT)
    if(NOT IMAGE_APPLICATION OR NOT IMAGE_LIFETIME STREQUAL "return")
      message(FATAL_ERROR "SUNSTONE_PMU_RESULT requires a returning application image")
    endif()
    target_sources(${target} PRIVATE "${SUNSTONE_SOURCE_ROOT}/runtime/pmu_result.c")
    target_link_options(${target} PRIVATE -Wl,--wrap=ss_activity_begin -Wl,--wrap=ss_activity_end -Wl,--wrap=ss_finish)
  endif()
  # The SD0 binding of the large-region loader and its transfer buffers: only where the card is used in large pieces, in a
  # write-capable build or for an application that lists the loader in LIBRARIES.
  set(image_uses_card ${SUNSTONE_A733_OS_SD_WRITE})
  set(app_libraries)
  set(app_runtime)
  if(IMAGE_APPLICATION)
    get_target_property(app_libraries ${IMAGE_APPLICATION} SUNSTONE_APPLICATION_LIBRARIES)
    get_target_property(app_runtime ${IMAGE_APPLICATION} SUNSTONE_APPLICATION_RUNTIME_LIBRARIES)
    if("sunstone-a733-os-sd" IN_LIST app_libraries)
      set(image_uses_card ON)
      list(REMOVE_ITEM app_libraries sunstone-a733-os-sd)
    endif()
  endif()
  if(SUNSTONE_MICROPYTHON AND "sunstone-a733-os-ssh" IN_LIST app_libraries)
    # Include references to data as well as calls, so the IRQ proof can check who can reach VM method tables.
    target_link_options(${target} PRIVATE -Wl,--cref)
  endif()
  if(image_uses_card)
    target_link_libraries(${target} PRIVATE sunstone-a733-os-sd)
    # A read-only image's tables then count the loader's deadline owner (apps/os/os-services.h, OS_LARGE_SD_DEADLINES); in
    # a write-capable image the sd start row counts the owner instead, and the loader adds no slot.
    target_compile_definitions(${target} PRIVATE SUNSTONE_A733_OS_LARGE_SD=1)
  endif()
  # Services with large dependencies (the headset with its Bluetooth stack and mSBC codec, the video decoder) are linked
  # because the application's registration lists them in LIBRARIES (add_sunstone_application); each carries the definition
  # that puts its start entry in the image's tables (apps/os/os-services.h).
  # The video decoder and encoder services share one unit core (drivers/video/a733_video_unit.c), linked once for an image that
  # carries either or both.
  if(NOT SUNSTONE_A733_OS_USB_JPEG AND "${app_libraries}" MATCHES "sunstone-a733-os-video-(decode|encode)")
    list(APPEND app_libraries sunstone-a733-os-video-core)
  endif()
  sunstone_prepare_newlib_stack()
  # These are alternate versions of archive members. Add them before libc.a
  # without pulling stdio into an image that never calls it.
  add_dependencies(${target} sunstone-newlib-stack)
  target_link_options(${target} PRIVATE
    "LINKER:SHELL:--start-lib \"$<JOIN:$<TARGET_OBJECTS:sunstone-newlib-stack>,\" \">\" --end-lib")
  target_link_libraries(${target} PRIVATE ${app_libraries} ${app_runtime}
    "${newlib_sysroot}/lib/libstdc++.a" "${newlib_sysroot}/lib/libsupc++.a"
    "${smp_libc}/lib/libm.a" "${smp_libc}/lib/libc.a"
    "${NEWLIB_ROOT}/lib/gcc/aarch64-none-elf/14.3.1/libgcc.a")
  get_target_property(options sunstone-a733-os-core LINK_OPTIONS)
  list(FILTER options EXCLUDE REGEX "Map,|__runtime_heap_size")
  # The linked heap; beyond it the heap grows from the memory ledger (tools/memory_layout.py, runtime/newlib.c).
  execute_process(COMMAND "${Python3_EXECUTABLE}" "${SUNSTONE_SOURCE_ROOT}/tools/memory_layout.py" --get heap_base
    OUTPUT_VARIABLE heap OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  target_link_options(${target} PRIVATE ${options} -Wl,--wrap=_impure_ptr
    "-Wl,--defsym=__runtime_heap_size=${heap}" "-Wl,-Map,${output}/image.map")
  get_target_property(link_script sunstone-a733-os-core SUNSTONE_LINK_SCRIPT)
  set_target_properties(${target} PROPERTIES SUFFIX ".elf" LINKER_LANGUAGE CXX LINK_DEPENDS "${link_script}")
  set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "$<TARGET_OBJECTS:sunstone-newlib-stack>")
  get_target_property(inputs sunstone-a733-os-core SUNSTONE_INPUTS)
  get_target_property(newlib_inputs sunstone-newlib-stack SUNSTONE_INPUTS)
  list(APPEND inputs ${newlib_inputs})
  if(SUNSTONE_PMU_RESULT)
    list(APPEND inputs "${SUNSTONE_SOURCE_ROOT}/runtime/pmu_result.c"
      "${SUNSTONE_SOURCE_ROOT}/runtime/pmu_result.h")
  endif()
  set(app_sources)
  set(app_inputs)
  if(IMAGE_APPLICATION)
  get_target_property(app_sources ${IMAGE_APPLICATION} SOURCES)
  get_target_property(app_source_dir ${IMAGE_APPLICATION} SOURCE_DIR)
  foreach(source IN LISTS app_sources)
    get_filename_component(source "${source}" ABSOLUTE BASE_DIR "${app_source_dir}")
    list(APPEND inputs "${source}")
  endforeach()
  get_target_property(app_inputs ${IMAGE_APPLICATION} SUNSTONE_APPLICATION_INPUTS)
  sunstone_application_closure(${IMAGE_APPLICATION} closure_inputs closure_settings "")
  list(APPEND app_inputs ${closure_inputs})
  endif()
  set(stack_tools
    "${SUNSTONE_SOURCE_ROOT}/tools/os-passive-idle-stack.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-scheduler-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-ssh-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-irq-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-gpu-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-gpu-worker-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-service-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-umem-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-npu-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-dma-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-iommu-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-pmic-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-typec-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-thermal-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-usb0-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/os-stack-sd-spec.py"
    "${SUNSTONE_SOURCE_ROOT}/tools/task-stack-depth.py")
  list(APPEND inputs ${app_inputs} "${SUNSTONE_SOURCE_ROOT}/apps/os/image-tables.c"
    "${SUNSTONE_SOURCE_ROOT}/cmake/sunstone-application.cmake"
    "${SUNSTONE_SOURCE_ROOT}/cmake/sunstone-image.cmake"
    "${SUNSTONE_SOURCE_ROOT}/apps/os/passive-idle-stack.S"
    ${stack_tools})
  if(area_archives)
    list(APPEND inputs "${pack}")
  endif()
  list(REMOVE_DUPLICATES inputs)
  set(identity "sunstone-image-1;${name};${IMAGE_LIFETIME};${CMAKE_C_COMPILER_ID};${CMAKE_C_COMPILER_VERSION}")
  set(identity_text "sunstone-image-1;${name};${IMAGE_LIFETIME};${CMAKE_C_COMPILER_ID};${CMAKE_C_COMPILER_VERSION}")
  get_target_property(newlib_options sunstone-newlib-stack COMPILE_OPTIONS)
  string(APPEND identity ";newlib_overlay_flags=${newlib_options}")
  string(APPEND identity_text "\nnewlib_overlay_flags=${newlib_options}")
  string(APPEND identity ";${closure_settings}")
  string(APPEND identity_text "\n${closure_settings}")
  if(task_count)
    string(APPEND identity ";task_count=${task_count}")
    string(APPEND identity_text "\ntask_count=${task_count}")
  endif()
  if(area_libraries OR app_runtime)
    string(APPEND identity ";AREA_LIBRARIES=${area_libraries};RUNTIME_LIBRARIES=${app_runtime}")
    string(APPEND identity_text "\nAREA_LIBRARIES=${area_libraries}\nRUNTIME_LIBRARIES=${app_runtime}")
  endif()
  foreach(property COMPILE_OPTIONS INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_FEATURES)
    get_target_property(value sunstone-os-settings INTERFACE_${property})
    sunstone_portable_text(value "${value}")
    string(APPEND identity ";${property}=${value}")
    string(APPEND identity_text "\n${property}=${value}")
  endforeach()
  string(TOUPPER "${CMAKE_BUILD_TYPE}" configuration)
  foreach(language C CXX ASM)
    sunstone_portable_text(flags "${CMAKE_${language}_FLAGS};${CMAKE_${language}_FLAGS_${configuration}}")
    string(APPEND identity ";${language}_FLAGS=${flags}")
    string(APPEND identity_text "\n${language}_FLAGS=${flags}")
  endforeach()
  foreach(library "${newlib_sysroot}/lib/libstdc++.a" "${newlib_sysroot}/lib/libsupc++.a"
      "${smp_libc}/lib/libm.a" "${smp_libc}/lib/libc.a"
      "${NEWLIB_ROOT}/lib/gcc/aarch64-none-elf/14.3.1/libgcc.a")
    list(APPEND inputs "${library}")
  endforeach()
  sunstone_identity_digests(identity identity_text ${inputs})
  string(SHA256 build_id "${identity}")
  file(WRITE "${output}/build-id-inputs.txt" "${identity_text}\n")
  string(REGEX REPLACE "(..)" "0x\\1," id_bytes "${build_id}")
  file(WRITE "${output}/${target}-build-id.c" "const unsigned char a733_smp_build_id[32]={${id_bytes}};\n")
  file(WRITE "${output}/build-id.txt" "${build_id}\n")
  target_sources(${target} PRIVATE "${output}/${target}-build-id.c")
  get_filename_component(cache_root "${SUNSTONE_SOURCE_CACHE}/.." ABSOLUTE)
  find_program(SUNSTONE_STACK_PYTHON NAMES python3 HINTS "${cache_root}/venv/bin" REQUIRED)
  set(stack_size_tool "${SUNSTONE_SOURCE_ROOT}/tools/os-passive-idle-stack.py")
  target_sources(${target} PRIVATE "${SUNSTONE_SOURCE_ROOT}/apps/os/passive-idle-stack.S")
  set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${stack_tools}
    "${SUNSTONE_SOURCE_ROOT}/sources.lock.json")
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND "${SUNSTONE_STACK_PYTHON}" -B "${stack_size_tool}"
      "$<TARGET_FILE:${target}>" --report "${output}/passive-idle-stack.json"
      --task-report "${output}/task-stacks.json"
      --source-cache "${SUNSTONE_SOURCE_CACHE}"
    BYPRODUCTS "${output}/passive-idle-stack.json" "${output}/task-stacks.json"
    VERBATIM)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${inputs})
  set(symbol_arguments)
  # The report of which objects call the strict and which the unaligned memory routines (cmake/codegen-align.cmake).
  list(APPEND symbol_arguments --memory-objects "$<TARGET_OBJECTS:sunstone-a733-os-core>")
  foreach(device IN LISTS devices)
    list(APPEND symbol_arguments --memory-objects "$<TARGET_OBJECTS:${device}>")
  endforeach()
  if(NOT name)
    set(name none)
  else()
    list(APPEND symbol_arguments --application-objects ${area_objects})
    list(APPEND symbol_arguments --memory-objects ${area_objects})
    foreach(archive IN LISTS area_archives)
      list(APPEND symbol_arguments --application-library "${archive}")
    endforeach()
    foreach(library IN LISTS app_runtime)
      get_target_property(library_type "${library}" TYPE)
      if(NOT library_type STREQUAL "STATIC_LIBRARY")
        message(FATAL_ERROR "${library} must be a static platform runtime library")
      endif()
      list(APPEND symbol_arguments --runtime-library "$<TARGET_FILE:${library}>")
    endforeach()
    foreach(library IN LISTS app_libraries)
      if(TARGET "${library}")
        get_target_property(library_type "${library}" TYPE)
      endif()
      if(TARGET "${library}" AND library_type STREQUAL "OBJECT_LIBRARY")
        # An OS service that the application links (the headset, the video decoder): OS code, reported like the core's.
        list(APPEND symbol_arguments --memory-objects "$<TARGET_OBJECTS:${library}>")
      elseif(TARGET "${library}")
        list(APPEND symbol_arguments --application-library "$<TARGET_FILE:${library}>")
      elseif(IS_ABSOLUTE "${library}")
        list(APPEND symbol_arguments --application-library "${library}")
      endif()
    endforeach()
    foreach(library "${newlib_sysroot}/lib/libstdc++.a" "${newlib_sysroot}/lib/libsupc++.a"
        "${smp_libc}/lib/libm.a" "${smp_libc}/lib/libc.a"
        "${NEWLIB_ROOT}/lib/gcc/aarch64-none-elf/14.3.1/libgcc.a")
      list(APPEND symbol_arguments --runtime-library "${library}")
    endforeach()
  endif()
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND "${Python3_EXECUTABLE}" "${SUNSTONE_SOURCE_ROOT}/tools/sunstone-image-link.py"
      --image "$<TARGET_FILE:${target}>"
      --application "${name}" --build-id "${output}/build-id.txt"
      --lifetime "${IMAGE_LIFETIME}" --output "${output}/link-check.json"
      --nm "${CMAKE_NM}" ${symbol_arguments}
    COMMAND "${Python3_EXECUTABLE}" "${SUNSTONE_SOURCE_ROOT}/tools/board_readme.py"
      --manifest "${output}/link-check.json" --image "$<TARGET_FILE:${target}>"
      --output "${output}/README.md"
    COMMAND_EXPAND_LISTS VERBATIM)
endfunction()
