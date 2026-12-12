# The caller owns the existing SDIO/runtime/Wi-Fi/data target and FreeRTOS port.
# External source remains outside Git; verify every source/header before use.
include("${CMAKE_CURRENT_LIST_DIR}/patch.cmake")
function(sunstone_prepare_rsn_stack_sources upstream overlay)
  # Quoted includes in the three state-machine units must use the same
  # patched private header. Keep the reviewed archive untouched.
  get_filename_component(radio_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
  set(rsn "${upstream}/src/rsn_supp")
  set(state_patch "${radio_root}/patches/wpa-state-stack-callbacks.patch")
  set(supplicant_patch "${radio_root}/patches/wpa-supplicant-stack-callbacks.patch")
  file(MAKE_DIRECTORY "${overlay}")
  apply_build_patch("${overlay}/wpa_i.h" "${rsn}/wpa_i.h" "${state_patch}")
  apply_build_patch("${overlay}/wpa.c" "${rsn}/wpa.c" "${supplicant_patch}")
  configure_file("${rsn}/wpa_ie.c" "${overlay}/wpa_ie.c" COPYONLY)
  configure_file("${rsn}/pmksa_cache.c" "${overlay}/pmksa_cache.c" COPYONLY)
  if(NOT CMAKE_SCRIPT_MODE_FILE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${state_patch}" "${supplicant_patch}" "${rsn}/wpa_i.h" "${rsn}/wpa.c")
  endif()
endfunction()

function(sunstone_enable_radio_security target upstream)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  get_filename_component(radio_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
  execute_process(COMMAND "${Python3_EXECUTABLE}" "${radio_root}/checks/aic8800-security.py"
    --upstream "${upstream}" RESULT_VARIABLE radio_verify OUTPUT_VARIABLE radio_verify_log
    ERROR_VARIABLE radio_verify_error)
  if(NOT radio_verify EQUAL 0)
    message(FATAL_ERROR "RSN source authentication failed: ${radio_verify_log}${radio_verify_error}")
  endif()
  get_filename_component(rsn_release "${upstream}" NAME)
  set(overlay "${CMAKE_CURRENT_BINARY_DIR}/radio-rsn-stack/${rsn_release}")
  set(rsn "${upstream}/src/rsn_supp")
  sunstone_prepare_rsn_stack_sources("${upstream}" "${overlay}")
  set(radio_rsn_sources
    common/wpa_common.c common/ieee802_11_common.c utils/common.c utils/wpabuf.c
    crypto/sha1.c crypto/sha1-internal.c crypto/sha1-prf.c crypto/sha1-pbkdf2.c
    crypto/sha256.c crypto/sha256-internal.c crypto/sha256-prf.c
    crypto/md5.c crypto/md5-internal.c crypto/aes-internal.c
    crypto/aes-internal-enc.c crypto/aes-internal-dec.c
    crypto/aes-wrap.c crypto/aes-unwrap.c crypto/aes-omac1.c)
  list(TRANSFORM radio_rsn_sources PREPEND "${upstream}/src/")
  list(PREPEND radio_rsn_sources "${overlay}/wpa.c" "${overlay}/wpa_ie.c" "${overlay}/pmksa_cache.c")
  target_sources(${target} PRIVATE ${radio_rsn_sources} "${overlay}/wpa_i.h"
    "${radio_root}/drivers/net/aic8800_security.c"
    "${radio_root}/drivers/net/aic8800_supplicant.c"
    "${radio_root}/drivers/net/aic8800_supplicant_os.c")
  set_source_files_properties(${radio_rsn_sources} TARGET_DIRECTORY ${target}
    PROPERTIES COMPILE_OPTIONS "-include;${radio_root}/include/aic8800_supplicant_port.h;-Wno-unused-parameter")
  target_compile_definitions(${target} PRIVATE SUNSTONE_AIC8800_RSN)
  target_include_directories(${target} PRIVATE "${radio_root}/include" "${upstream}/src" "${upstream}/src/utils" "${rsn}")
  target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(${target} PRIVATE -Wl,--gc-sections)
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
  sunstone_prepare_rsn_stack_sources("${RSN_SOURCE}" "${RSN_OVERLAY}")
endif()
