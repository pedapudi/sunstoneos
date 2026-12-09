/* Check the grant and return. The launcher starts main once the host task waits in ATTACH and the Type-C provider waits
 * on its toggle interrupt (an empty port), or once the host has started its controller on an attachment. When main
 * returns, an empty port gets the owners' wake count for one second, which the launcher fails with (usb_empty_measure in
 * apps/os/application.c); an attached port gets the descriptors of the devices the host mounted, which the launcher
 * finishes with (usb_port_report). */
#include "usb_empty_fail-app.h"

void usb_empty_fail_main(const struct ss_grant *grant)
{
    if (grant->devices != SS_DEVICE_USB_KEYBOARD || grant->region_count) ss_fail(0x791);
}
