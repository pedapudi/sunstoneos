if(NOT os_lifetime STREQUAL "return" OR SUNSTONE_A733_OS_DMA OR
    SUNSTONE_A733_OS_USB_CLASSES OR SUNSTONE_A733_OS_GPU OR SUNSTONE_A733_OS_RADIO_SCAN OR
    SUNSTONE_A733_OS_SD_WRITE OR SUNSTONE_A733_HW_FACTS)
  message(FATAL_ERROR "The I2S capture fixture requires the returning OS with exclusive I2S0 and DMA0")
endif()
set(audio_return "${CMAKE_CURRENT_LIST_DIR}/..")
set(audio_return_os "${SUNSTONE_SOURCE_ROOT}/apps/os")
add_sunstone_application(audio-returning SOURCES "${audio_return}/main.c"
  INCLUDE_DIRECTORIES "${audio_return_os}" INPUTS "${audio_return_os}/audio-return.h")
target_sources(sunstone-a733-os-core PRIVATE "${audio_return_os}/audio-return.c")
target_compile_definitions(sunstone-a733-os-core PUBLIC SUNSTONE_A733_OS_AUDIO_RETURN=1 SUNSTONE_A733_OS_RETURN_ONLY=1)
# The owner is linked from a separate object target, not compiled by the core.
target_compile_definitions(sunstone-a733-os-audio PRIVATE SUNSTONE_A733_OS_AUDIO_RETURN=1)
set_property(TARGET sunstone-a733-os-core APPEND PROPERTY SUNSTONE_INPUTS
  "${audio_return_os}/audio-return.c" "${audio_return_os}/audio-return.h")
