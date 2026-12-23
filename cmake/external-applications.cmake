set(SUNSTONE_APPLICATION "" CACHE STRING "Registered OS application name; empty builds only OS services")
set(SUNSTONE_EXTERNAL_APPLICATIONS "" CACHE STRING "External application checkout paths")

# Keep the selected application's default out of the cache so switching
# applications drops its checkout.
set(record "${SUNSTONE_SOURCE_ROOT}/apps/${SUNSTONE_APPLICATION}/source.json")
if(NOT SUNSTONE_EXTERNAL_APPLICATIONS AND SUNSTONE_APPLICATION MATCHES "^[a-z][a-z0-9-]*$"
    AND EXISTS "${record}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${record}")
  file(READ "${record}" application_record)
  string(JSON application_directory ERROR_VARIABLE application_error
    GET "${application_record}" application_directory)
  if(application_error STREQUAL "NOTFOUND")
    string(JSON checkout GET "${application_record}" local_worktree)
    if(NOT IS_DIRECTORY "${checkout}")
      string(JSON repository GET "${application_record}" repository)
      string(JSON revision GET "${application_record}" revision)
      message(FATAL_ERROR "Missing ${SUNSTONE_APPLICATION} checkout at ${checkout}\n"
        "git clone ${repository} ${checkout} && git -C ${checkout} checkout ${revision}")
    endif()
    set(SUNSTONE_EXTERNAL_APPLICATIONS "${checkout}")
  endif()
endif()

list(REMOVE_DUPLICATES SUNSTONE_EXTERNAL_APPLICATIONS)
foreach(checkout IN LISTS SUNSTONE_EXTERNAL_APPLICATIONS)
  include("${checkout}/sunstoneos/cmake/register.cmake")
endforeach()
