# Reserve the USB DMA parent before enabling the controller or publishing the
# application alias. USB 2.0 section 4.1.1 bounds the reservation by the 127
# nonzero wire addresses. The controller reports its usable slot count later.
include_guard(GLOBAL)
set(SUNSTONE_USB_HOST_DEVICES 127 CACHE STRING "Backing for USB device records in the OS image (1 to 127)")
option(SUNSTONE_USB_PD_6W_QUALIFIED "TYPEC24 has passed 4.75-5.25 V at 1.2 A under board load (docs/typec.md)" OFF)
set(SUNSTONE_USB_HOST_HUB_TIERS 5 CACHE STRING "Maximum depth of USB 2.0 hubs (1 to 5)")

# Compile the count into the targets that size or check the arena: the OS core, the USB2 host stack and the settings that
# applications inherit. All three must agree, so one setting defines it for every image of a build directory.
function(sunstone_usb_host_devices)
  if(NOT SUNSTONE_USB_HOST_DEVICES MATCHES "^[0-9]+$" OR SUNSTONE_USB_HOST_DEVICES LESS 1 OR
     SUNSTONE_USB_HOST_DEVICES GREATER 127)
    message(FATAL_ERROR "SUNSTONE_USB_HOST_DEVICES is a USB address count, 1 to 127 (USB 2.0 section 4.1.1)")
  endif()
  if(NOT SUNSTONE_USB_HOST_HUB_TIERS MATCHES "^[1-5]$")
    message(FATAL_ERROR "SUNSTONE_USB_HOST_HUB_TIERS must be 1 to 5")
  endif()
  set_property(SOURCE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../apps/os/main.c" TARGET_DIRECTORY sunstone-a733-os-core
    APPEND PROPERTY COMPILE_DEFINITIONS SUNSTONE_USB_HOST_HUB_TIERS=${SUNSTONE_USB_HOST_HUB_TIERS}u)
  if(SUNSTONE_USB_PD_6W_QUALIFIED)
    set_property(SOURCE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../apps/os/main.c" TARGET_DIRECTORY sunstone-a733-os-core
      APPEND PROPERTY COMPILE_DEFINITIONS SUNSTONE_USB_PD_6W_QUALIFIED=1)
  endif()
  foreach(target IN LISTS ARGN)
    get_target_property(kind ${target} TYPE)
    if(kind STREQUAL "INTERFACE_LIBRARY")
      target_compile_definitions(${target} INTERFACE SUNSTONE_USB_HOST_DEVICES=${SUNSTONE_USB_HOST_DEVICES}u)
    else()
      target_compile_definitions(${target} PRIVATE SUNSTONE_USB_HOST_DEVICES=${SUNSTONE_USB_HOST_DEVICES}u)
    endif()
  endforeach()
endfunction()
