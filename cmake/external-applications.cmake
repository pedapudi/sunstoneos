set(SUNSTONE_APPLICATION "" CACHE STRING "Registered OS application name; empty builds only OS services")
set(SUNSTONE_EXTERNAL_APPLICATIONS "" CACHE STRING "External application checkout paths")

# Only application records define compatibility aliases. A provenance record
# without application_directory does not register a checkout.
file(GLOB application_records CONFIGURE_DEPENDS "${SUNSTONE_SOURCE_ROOT}/apps/*/source.json")
# Collect aliases separately so record order cannot change the caller's list.
set(compatibility_checkouts)
foreach(record IN LISTS application_records)
  get_filename_component(record_directory "${record}" DIRECTORY)
  get_filename_component(application_name "${record_directory}" NAME)
  string(REPLACE "-" "_" alias "${application_name}")
  string(TOUPPER "${alias}_DIR" compatibility_variable)
  if(NOT SUNSTONE_APPLICATION STREQUAL application_name AND NOT DEFINED ${compatibility_variable}
      AND NOT SUNSTONE_EXTERNAL_APPLICATIONS)
    continue()
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${record}")
  file(READ "${record}" application_record)
  string(JSON application_directory ERROR_VARIABLE application_error
    GET "${application_record}" application_directory)
  if(NOT application_error STREQUAL "NOTFOUND")
    continue()
  endif()
  string(JSON application_task_count ERROR_VARIABLE task_count_error GET "${application_record}" task_count)
  if(task_count_error STREQUAL "NOTFOUND")
    set(SUNSTONE_APPLICATION_${application_name}_TASK_COUNT "${application_task_count}")
  endif()

  # An explicit checkout list or even an empty alias overrides the default.
  # Never cache a derived path. Switching applications must drop that checkout.
  if(SUNSTONE_APPLICATION STREQUAL application_name AND NOT DEFINED ${compatibility_variable}
      AND NOT SUNSTONE_EXTERNAL_APPLICATIONS)
    string(JSON checkout ERROR_VARIABLE checkout_error GET "${application_record}" local_worktree)
    if(checkout_error STREQUAL "NOTFOUND")
      if(NOT IS_DIRECTORY "${checkout}")
        string(JSON repository GET "${application_record}" repository)
        string(JSON revision GET "${application_record}" revision)
        message(FATAL_ERROR "Missing ${application_name} checkout at ${checkout}\n"
          "git clone ${repository} ${checkout} && git -C ${checkout} checkout ${revision}")
      endif()
      set(${compatibility_variable} "${checkout}")
    endif()
  endif()
  if(${compatibility_variable})
    list(APPEND compatibility_checkouts "${${compatibility_variable}}")
  endif()
endforeach()
list(APPEND SUNSTONE_EXTERNAL_APPLICATIONS ${compatibility_checkouts})
list(REMOVE_DUPLICATES SUNSTONE_EXTERNAL_APPLICATIONS)
foreach(checkout IN LISTS SUNSTONE_EXTERNAL_APPLICATIONS)
  include("${checkout}/sunstoneos/cmake/register.cmake")
endforeach()
