# The espflash component for any application: include this file, then add ${ESPFLASH_SOURCES} to the application's
# SOURCES and ${ESPFLASH_INCLUDE_DIRECTORIES} to its INCLUDE_DIRECTORIES, and compile with ${ESPFLASH_DEFINITIONS}
# (apps/esp-flash/cmake/application.cmake does all three). esp-serial-flasher comes from the source cache, checked against
# its pin in sources.lock.json: tools/fetch-sources.py esp-serial-flasher.
#
# Only the serial (SLIP) loader is built: no SPI or SDIO transport, no eFuse module (esp_loader_efuse*.c are not
# compiled, so no eFuse write can be linked), and one flasher stub per part in espflash_parts.c.
include_guard(GLOBAL)
set(ESPFLASH_UPSTREAM_REVISION 24997fe693ff17e6598d7eb1d37af312752100aa)
set(ESPFLASH_UPSTREAM_DIR "${SUNSTONE_SOURCE_CACHE}/esp-serial-flasher-${ESPFLASH_UPSTREAM_REVISION}" CACHE PATH
  "esp-serial-flasher source tree (tools/fetch-sources.py esp-serial-flasher)")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../../tools/fetch-sources.py"
  esp-serial-flasher --verify "${ESPFLASH_UPSTREAM_DIR}"
  OUTPUT_VARIABLE espflash_pinned RESULT_VARIABLE espflash_verified)
if(NOT espflash_verified EQUAL 0)
  message(FATAL_ERROR "esp-serial-flasher at ${ESPFLASH_UPSTREAM_DIR} does not match its pin: "
    "run tools/fetch-sources.py esp-serial-flasher")
endif()
string(REPLACE "\n" ";" espflash_pinned "${espflash_pinned}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${espflash_pinned})
set(ESPFLASH_SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/espflash.c"
  "${CMAKE_CURRENT_LIST_DIR}/espflash_port.c"
  "${CMAKE_CURRENT_LIST_DIR}/espflash_parts.c"
  "${CMAKE_CURRENT_LIST_DIR}/espflash_package.c"
  "${ESPFLASH_UPSTREAM_DIR}/src/esp_loader.c"
  "${ESPFLASH_UPSTREAM_DIR}/src/esp_targets.c"
  "${ESPFLASH_UPSTREAM_DIR}/src/md5_hash.c"
  "${ESPFLASH_UPSTREAM_DIR}/src/protocol_serial.c"
  "${ESPFLASH_UPSTREAM_DIR}/src/protocol_uart.c"
  "${ESPFLASH_UPSTREAM_DIR}/src/slip.c"
  "${ESPFLASH_UPSTREAM_DIR}/src/stubs/esp_stub_esp32s3.c")
set(ESPFLASH_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}" "${ESPFLASH_UPSTREAM_DIR}/include"
  "${ESPFLASH_UPSTREAM_DIR}/private_include")
# The loader's log calls compile away: errors reach the caller as return codes. Its MD5 functions are renamed because
# an image may link another MD5 under the same names (the OS core links wpa_supplicant's md5-internal.c).
set(ESPFLASH_DEFINITIONS SERIAL_FLASHER_LOG_LEVEL=0 MD5Init=espflash_MD5Init MD5Update=espflash_MD5Update
  MD5Final=espflash_MD5Final)
