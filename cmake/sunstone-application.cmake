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
  if(NOT DEFINED APP_TASK_COUNT AND DEFINED SUNSTONE_APPLICATION_${name}_TASK_COUNT)
    set(APP_TASK_COUNT "${SUNSTONE_APPLICATION_${name}_TASK_COUNT}")
  endif()
  if("TASK_COUNT" IN_LIST APP_KEYWORDS_MISSING_VALUES OR
     (DEFINED APP_TASK_COUNT AND NOT APP_TASK_COUNT MATCHES "^(0|[1-9][0-9]*)$"))
    message(FATAL_ERROR "TASK_COUNT requires the maximum concurrent tasks outside the linked task contributions")
  endif()
  # Older registrations explicitly request services that the OS core now provides.
  list(REMOVE_ITEM APP_LIBRARIES sunstone-a733-os-audio sunstone-a733-os-gpu sunstone-a733-os-npu sunstone-a733-os-radio)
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
