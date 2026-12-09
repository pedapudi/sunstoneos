/* Check the grant and return. The launcher starts main only after the host task has reached ATTACH and the Type-C
 * provider LOOK; when main returns, it counts the host, Type-C and GPIO power owners' wakes for one second with the port
 * empty and fails with the counts (usb_empty_measure in apps/os/application.c). */
#include "sunstone_app.h"

void usb_empty_fail_main(const struct ss_grant *grant);
void usb_empty_fail_init(void);

void usb_empty_fail_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
    ss_progress_window(2000000);
}
void usb_empty_fail_main(const struct ss_grant *grant)
{
    if (grant->devices != SS_DEVICE_USB_KEYBOARD || grant->region_count) ss_fail(0x791);
}
