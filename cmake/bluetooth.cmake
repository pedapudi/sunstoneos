# Bluetooth can pair before the Wi-Fi supplicant has an allocation context.
file(READ "${os_root}/sources.lock.json" os_source_lock)
string(JSON os_tinycrypt_dir GET "${os_source_lock}" bluetooth-tinycrypt directory)
string(JSON os_tinycrypt_files GET "${os_source_lock}" bluetooth-tinycrypt files)
string(JSON os_tinycrypt_count LENGTH "${os_tinycrypt_files}")
math(EXPR os_tinycrypt_last "${os_tinycrypt_count}-1")
set(os_tinycrypt "${SUNSTONE_SOURCE_CACHE}/${os_tinycrypt_dir}")
if(NOT IS_DIRECTORY "${os_tinycrypt}")
  message(FATAL_ERROR "Fetch the Bluetooth AES backend with tools/fetch-sources.py bluetooth-tinycrypt")
endif()
foreach(index RANGE 0 ${os_tinycrypt_last})
  string(JSON name MEMBER "${os_tinycrypt_files}" ${index})
  string(JSON expected GET "${os_tinycrypt_files}" "${name}")
  set(input "${os_tinycrypt}/${name}")
  file(SHA256 "${input}" actual)
  if(NOT actual STREQUAL expected)
    message(FATAL_ERROR "Pinned Bluetooth AES backend differs: ${name}")
  endif()
  list(APPEND os_external_inputs "${input}")
  if(name MATCHES "\\.c$")
    target_sources(sunstone-a733-os-bluetooth PRIVATE "${input}")
  endif()
endforeach()

set(SUNSTONE_BT_SECURITY_DIR "" CACHE PATH "Pinned Zephyr BR/EDR security source directory")
set(SUNSTONE_BT_SBC_DIR "" CACHE PATH "Pinned BlueZ libsbc2.0 source directory")
if(NOT (SUNSTONE_BT_SECURITY_DIR AND SUNSTONE_BT_SBC_DIR))
  message(FATAL_ERROR "The OS image links the Classic profiles: name the pinned Bluetooth security and SBC inputs "
    "(SUNSTONE_BT_SECURITY_DIR, SUNSTONE_BT_SBC_DIR)")
endif()
list(APPEND os_external_inputs "${CMAKE_CURRENT_LIST_FILE}"
  "${os_root}/apps/os/bluetooth-classic.h" "${os_root}/apps/os/bluetooth-classic-audio.h"
  "${os_root}/apps/os/bluetooth-classic-hfp.h"
  "${os_root}/include/sunstone_classic.h"
  "${os_root}/include/sunstone_bonds.h")
set(os_bluetooth "${os_build}/bluetooth")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${os_root}/drivers/bluetooth/security-source.py"
  --source "${SUNSTONE_BT_SECURITY_DIR}" --output "${os_bluetooth}" RESULT_VARIABLE os_security_status)
if(NOT os_security_status EQUAL 0)
  message(FATAL_ERROR "Pinned Bluetooth security source verification failed")
endif()
file(READ "${os_root}/drivers/bluetooth/security-source.json" os_security_record)
string(JSON os_security_count LENGTH "${os_security_record}" sources)
math(EXPR os_security_last "${os_security_count}-1")
foreach(index RANGE 0 ${os_security_last})
  string(JSON name MEMBER "${os_security_record}" sources ${index})
  list(APPEND os_external_inputs "${SUNSTONE_BT_SECURITY_DIR}/${name}")
endforeach()
set(os_zephyr_sources "${os_bluetooth}/zephyr-ssp.c" "${os_bluetooth}/zephyr-keys_br.c"
  "${os_bluetooth}/zephyr-security-level.c")
target_sources(sunstone-a733-os-bluetooth PRIVATE ${os_zephyr_sources})
list(APPEND os_external_inputs ${os_zephyr_sources} "${os_root}/drivers/bluetooth/security-source.json"
  "${os_root}/drivers/bluetooth/security-source.py"
  "${os_bluetooth}/zephyr-security-wire.h")
# The pinned libsbc sources, checked against drivers/bluetooth/msbc-source.json.
file(READ "${os_root}/drivers/bluetooth/msbc-source.json" os_sbc_manifest)
string(JSON os_sbc_count LENGTH "${os_sbc_manifest}" sources)
math(EXPR os_sbc_last "${os_sbc_count}-1")
foreach(index RANGE 0 ${os_sbc_last})
  string(JSON name GET "${os_sbc_manifest}" sources ${index} path)
  string(JSON expected GET "${os_sbc_manifest}" sources ${index} sha256)
  file(SHA256 "${SUNSTONE_BT_SBC_DIR}/${name}" actual)
  if(NOT actual STREQUAL expected)
    message(FATAL_ERROR "Pinned libsbc input differs: ${name}")
  endif()
  list(APPEND os_external_inputs "${SUNSTONE_BT_SBC_DIR}/${name}")
endforeach()
list(APPEND os_external_inputs "${os_root}/drivers/bluetooth/msbc-source.json")
# The libsbc license (LGPL-2.1-or-later) and its pinned source record stay beside the build that links the codec.
file(COPY "${SUNSTONE_BT_SBC_DIR}/COPYING.LIB" "${os_root}/drivers/bluetooth/msbc-source.json"
  DESTINATION "${os_bluetooth}/msbc-license")
set(os_sbc_sources "${SUNSTONE_BT_SBC_DIR}/sbc/sbc.c" "${SUNSTONE_BT_SBC_DIR}/sbc/sbc_primitives.c")
target_sources(sunstone-a733-os-bluetooth PRIVATE ${os_sbc_sources})
target_include_directories(sunstone-a733-os-bluetooth PRIVATE
  "${os_tinycrypt}/lib/include" "${os_bluetooth}" "${SUNSTONE_BT_SBC_DIR}")
set_source_files_properties(${os_sbc_sources} TARGET_DIRECTORY sunstone-a733-os-bluetooth
  PROPERTIES COMPILE_DEFINITIONS SBC_HIGH_PRECISION=1 COMPILE_OPTIONS "-iquote;${SUNSTONE_BT_SBC_DIR}/sbc")

# The controller and the SDIO loader share AIC8800_BT_UART_DEFAULT_BAUD.
# Only measurement builds need a rate override.
set(SUNSTONE_A733_BLUETOOTH_UART_BAUD "" CACHE STRING "Optional override of the Bluetooth UART rate in baud")
set(bt_uart_baud "${SUNSTONE_A733_BLUETOOTH_UART_BAUD}")
if(bt_uart_baud STREQUAL "")
  return()
endif()
if(NOT bt_uart_baud MATCHES "^[1-9][0-9]+$"
   OR bt_uart_baud LESS 1500000 OR bt_uart_baud GREATER 3250000)
  message(FATAL_ERROR "Bluetooth UART rate selection needs a rate from 1500000 to 3250000 baud")
endif()
# A733 APB_UART can divide either nominal PLL_PERI0 leaf by an integer from one through 32.
math(EXPR bt_uart_clock "16 * ${bt_uart_baud}")
math(EXPR bt_uart_480_rem "480000000 % ${bt_uart_clock}")
math(EXPR bt_uart_600_rem "600000000 % ${bt_uart_clock}")
if(NOT bt_uart_480_rem EQUAL 0 AND NOT bt_uart_600_rem EQUAL 0)
  message(FATAL_ERROR "The Bluetooth baud rate needs an exact divisor of a nominal APB_UART parent")
endif()
