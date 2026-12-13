# SPDX-License-Identifier: GPL-2.0-only
# Every image has the USB0 console and its command table (apps/os/console.c); this one links no radio and no SSH.
add_sunstone_application(usb0-hold SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c" TASK_COUNT 0)
add_sunstone_image(sunstone-a733-os-usb0-hold LIFETIME ${os_lifetime} APPLICATION usb0-hold)
