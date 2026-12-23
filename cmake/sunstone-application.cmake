include_guard(GLOBAL)

# Application sources are compiled independently of the OS image that links them. The name names the entry points, <name>_main and the optional <name>_init, with '-' replaced by '_'
# (include/sunstone_app.h). LIBRARIES lists what the application links, the OS services with large dependencies among
# them (cmake/sunstone-image.cmake). AREA_LIBRARIES lists the application-side libraries to place with its code.
# RUNTIME_LIBRARIES lists platform runtime interfaces linked alongside the OS's C library.
function(add_sunstone_application name)
  cmake_parse_arguments(APP "" "TASK_PRIORITY_MAX;TASK_COUNT"
    "SOURCES;LIBRARIES;AREA_LIBRARIES;RUNTIME_LIBRARIES;INCLUDE_DIRECTORIES;INPUTS" ${ARGN})
  if(APP_UNPARSED_ARGUMENTS OR NOT APP_SOURCES)
    message(FATAL_ERROR "add_sunstone_application requires SOURCES")
  endif()
  if(NOT name MATCHES "^[a-z][a-z0-9-]*$")
    message(FATAL_ERROR "add_sunstone_application: ${name} is not [a-z][a-z0-9-]*")
  endif()
  if(NOT TARGET sunstone-os-settings)
    message(FATAL_ERROR "Configure the OS core before registering applications")
  endif()
  if("TASK_PRIORITY_MAX" IN_LIST APP_KEYWORDS_MISSING_VALUES OR
     (DEFINED APP_TASK_PRIORITY_MAX AND NOT APP_TASK_PRIORITY_MAX MATCHES "^(0|[1-9][0-9]?)$"))
    message(FATAL_ERROR "TASK_PRIORITY_MAX requires the application's highest numeric task priority")
  endif()
  if("TASK_COUNT" IN_LIST APP_KEYWORDS_MISSING_VALUES OR
     (DEFINED APP_TASK_COUNT AND NOT APP_TASK_COUNT MATCHES "^(0|[1-9][0-9]*)$"))
    message(FATAL_ERROR "TASK_COUNT requires the maximum concurrent tasks outside the linked task contributions")
  endif()
  add_library(${name} OBJECT EXCLUDE_FROM_ALL ${APP_SOURCES})
  target_link_libraries(${name} PRIVATE sunstone-os-settings ${APP_LIBRARIES} ${APP_AREA_LIBRARIES}
    ${APP_RUNTIME_LIBRARIES})
  # The application runs at EL0 under Normal memory (cmake/codegen-align.cmake).
  sunstone_relax_application(${name})
  target_include_directories(${name} PRIVATE ${APP_INCLUDE_DIRECTORIES})
  set_target_properties(${name} PROPERTIES SUNSTONE_APPLICATION_NAME "${name}"
    SUNSTONE_APPLICATION_LIBRARIES "${APP_LIBRARIES}"
    SUNSTONE_APPLICATION_AREA_LIBRARIES "${APP_AREA_LIBRARIES}"
    SUNSTONE_APPLICATION_RUNTIME_LIBRARIES "${APP_RUNTIME_LIBRARIES}"
    SUNSTONE_APPLICATION_INPUTS "${APP_INPUTS}"
    SUNSTONE_APPLICATION_TASK_PRIORITY_MAX "${APP_TASK_PRIORITY_MAX}"
    SUNSTONE_APPLICATION_TASK_COUNT "${APP_TASK_COUNT}")
endfunction()

# One VE0 owner per image. With no selection, the service provides JPEG.
function(sunstone_video_decoder)
  set(decoder_target sunstone-a733-os-video-decode)
  set(codecs ${ARGN})
  list(REMOVE_DUPLICATES codecs)
  foreach(codec IN LISTS codecs)
    if(NOT codec MATCHES "^(jpeg|h264|hevc)$")
      message(FATAL_ERROR "Unknown video decoder: ${codec}")
    endif()
    string(TOUPPER "${codec}" name)
    target_compile_definitions(${decoder_target} PUBLIC SUNSTONE_VDEC_${name}=1)
    if(NOT codec STREQUAL "jpeg")
      target_sources(${decoder_target} PRIVATE
        "${SUNSTONE_SOURCE_ROOT}/apps/os/video_decode_${codec}.c"
        "${SUNSTONE_SOURCE_ROOT}/drivers/video/a733_video_${codec}.c")
    endif()
  endforeach()
  if("hevc" IN_LIST codecs)
    set(SUNSTONE_HEVC_SOURCE "" CACHE PATH "Pinned GStreamer HEVC parser and Cedrus source")
    set(SUNSTONE_HEVC_READER_SOURCE "" CACHE PATH "Pinned GStreamer NAL reader")
    set(hevc_gst "${CMAKE_CURRENT_BINARY_DIR}/os-hevc-parser")
    execute_process(COMMAND "${Python3_EXECUTABLE}" "${SUNSTONE_SOURCE_ROOT}/drivers/video/hevc/gst-source.py"
      --source "${SUNSTONE_HEVC_SOURCE}" --reader "${SUNSTONE_HEVC_READER_SOURCE}" --output "${hevc_gst}"
      COMMAND_ERROR_IS_FATAL ANY)
    target_sources(${decoder_target} PRIVATE
      "${SUNSTONE_SOURCE_ROOT}/drivers/video/hevc/parse.c"
      "${hevc_gst}/gst-hevc-parser.c" "${hevc_gst}/gst-nal.c")
    target_include_directories(${decoder_target} PRIVATE "${hevc_gst}" "${SUNSTONE_SOURCE_ROOT}/drivers/video/hevc")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${SUNSTONE_SOURCE_ROOT}/drivers/video/hevc/gst-source.py" "${SUNSTONE_SOURCE_ROOT}/drivers/video/hevc/sources.json"
      "${SUNSTONE_HEVC_READER_SOURCE}/pins.json")
  endif()
endfunction()
