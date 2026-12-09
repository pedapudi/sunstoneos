# The esp-flash application: the espflash component and main.c (README.md beside it).
include("${CMAKE_CURRENT_LIST_DIR}/../component.cmake")
add_sunstone_application(esp-flash
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" ${ESPFLASH_SOURCES}
  MANIFEST "${CMAKE_CURRENT_LIST_DIR}/../manifest.json"
  INCLUDE_DIRECTORIES ${ESPFLASH_INCLUDE_DIRECTORIES})
target_compile_definitions(esp-flash PRIVATE ${ESPFLASH_DEFINITIONS})
