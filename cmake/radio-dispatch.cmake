# The receive dispatcher on the radio's driver stack (cmake/radio-model.cmake), checked by checks/aic8800-dispatch.c.
if(COMMAND sunstone_radio_model AND NOT TARGET radio-dispatch-model)
  get_filename_component(dispatch_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
  sunstone_radio_model(radio-dispatch-model "${dispatch_root}/checks/aic8800-dispatch.c")
endif()
