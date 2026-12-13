# SPDX-License-Identifier: GPL-2.0-only
# The SSH service brings the command table the USB0 console runs (apps/os/console.c); it needs the radio station's
# network code linked (SUNSTONE_A733_OS_RADIO_SCAN), which a session without the radio grant never starts.
if(NOT SUNSTONE_A733_OS_RADIO_SCAN OR NOT TARGET sunstone-a733-os-ssh)
  message(FATAL_ERROR "usb0-hold needs SUNSTONE_A733_OS_RADIO_SCAN=ON and Monocypher (tools/fetch-sources.py monocypher)")
endif()
add_sunstone_application(usb0-hold SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c"
    LIBRARIES sunstone-a733-os-ssh TASK_COUNT 0)
add_sunstone_image(sunstone-a733-os-usb0-hold LIFETIME ${os_lifetime} APPLICATION usb0-hold)
