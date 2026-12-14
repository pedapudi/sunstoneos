# The actual native station on the radio's driver stack (cmake/radio-model.cmake) with modeled MMIO.
if(COMMAND sunstone_radio_model AND SUNSTONE_RADIO_BLOBS AND NOT TARGET radio-station-model)
  get_filename_component(radio_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
  sunstone_radio_model(radio-station-model
    "${radio_root}/drivers/net/a733_radio.c"
    "${radio_root}/drivers/net/a733_radio_platform.c"
    "${radio_root}/drivers/clock/a733_clock_leases.c"
    "${radio_root}/drivers/power/a733_rail_leases.c"
    "${radio_root}/drivers/power/a733_pmic.c"
    "${radio_root}/drivers/gpu/a733_gpu_resources.c"
    "${radio_root}/drivers/pinctrl/a733_pins.c"
    "${radio_root}/drivers/pinctrl/a733_pin_tables.c"
    "${radio_root}/checks/a733-radio.c" "${SUNSTONE_RADIO_BLOBS}")
  # The external freestanding libc's stdatomic.h uses integer typedefs before
  # including stdint.h. Supply them for the newly composed platform units.
  foreach(source IN ITEMS drivers/net/a733_radio.c drivers/net/a733_radio_platform.c
      drivers/clock/a733_clock_leases.c drivers/power/a733_rail_leases.c
      drivers/power/a733_pmic.c drivers/gpu/a733_gpu_resources.c
      drivers/pinctrl/a733_pins.c drivers/pinctrl/a733_pin_tables.c checks/a733-radio.c)
    set_property(SOURCE "${radio_root}/${source}" TARGET_DIRECTORY radio-station-model
      APPEND PROPERTY COMPILE_OPTIONS -include stdint.h)
  endforeach()
endif()
