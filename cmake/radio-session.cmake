# The actual native session on the radio's driver stack (cmake/radio-model.cmake) with modeled MMIO.
if(COMMAND sunstone_radio_model AND SUNSTONE_SESSION_BLOBS AND NOT TARGET radio-session-model)
  get_filename_component(session_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
  sunstone_radio_model(radio-session-model
    "${session_root}/drivers/net/a733_radio_session.c"
    "${session_root}/drivers/net/a733_radio_platform.c"
    "${session_root}/drivers/clock/a733_clock_leases.c"
    "${session_root}/drivers/power/a733_rail_leases.c"
    "${session_root}/drivers/power/a733_pmic.c"
    "${session_root}/drivers/gpu/a733_gpu_resources.c"
    "${session_root}/drivers/pinctrl/a733_pins.c"
    "${session_root}/drivers/pinctrl/a733_pin_tables.c"
    "${session_root}/checks/a733-radio-session.c" "${SUNSTONE_SESSION_BLOBS}")
  # The external freestanding libc's stdatomic.h uses integer typedefs before
  # including stdint.h. Supply them for the newly composed platform units.
  foreach(source IN ITEMS drivers/net/a733_radio_session.c drivers/net/a733_radio_platform.c
      drivers/clock/a733_clock_leases.c drivers/power/a733_rail_leases.c
      drivers/power/a733_pmic.c drivers/gpu/a733_gpu_resources.c
      drivers/pinctrl/a733_pins.c drivers/pinctrl/a733_pin_tables.c checks/a733-radio-session.c)
    set_property(SOURCE "${session_root}/${source}" TARGET_DIRECTORY radio-session-model
      APPEND PROPERTY COMPILE_OPTIONS -include stdint.h)
  endforeach()
endif()
