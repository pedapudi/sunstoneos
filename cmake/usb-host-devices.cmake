# The number of USB host device records an OS image with the USB class services holds (SUNSTONE_USB_HOST_DEVICES).
# Each record is one device context and its endpoint rings in the ledger-backed NC arena (include/a733_usb_memory.h),
# taken at boot whether or not a device attaches, so the count is a build setting of the OS, not of the application.
# USB 2.0 section 4.1.1 assigns addresses 1 to 127; 24 is the count the USB host images were built with.
include_guard(GLOBAL)
set(SUNSTONE_USB_HOST_DEVICES 24 CACHE STRING "USB host device records of an image with the USB class services (1 to 127)")

# Compile the count into the targets that size or check the arena: the OS core, the USB2 host stack and the settings that
# applications inherit. All three must agree, so one setting defines it for every image of a build directory.
function(sunstone_usb_host_devices)
  if(NOT SUNSTONE_USB_HOST_DEVICES MATCHES "^[0-9]+$" OR SUNSTONE_USB_HOST_DEVICES LESS 1 OR
     SUNSTONE_USB_HOST_DEVICES GREATER 127)
    message(FATAL_ERROR "SUNSTONE_USB_HOST_DEVICES is a USB address count, 1 to 127 (USB 2.0 section 4.1.1)")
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
