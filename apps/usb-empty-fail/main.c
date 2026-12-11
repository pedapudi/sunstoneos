/* Check the grant and return. The launcher starts main once the host task waits in ATTACH and the Type-C provider waits
 * on its toggle interrupt (an empty port), or once the host has started its controller on an attachment. When main
 * returns, an empty port gets the owners' wake count for one second, which the launcher fails with (usb_empty_measure in
 * apps/os/application.c); an attached port gets the descriptors of the devices the host mounted, which the launcher
 * finishes with (usb_port_report). Its session grants the USB keyboard (--device usb-keyboard), a 10 s run deadline
 * (--run-us) and a 256-byte result (--result-bytes) for the port report. A four-byte little-endian input declares
 * an inventory observation period in microseconds. The host then finishes with an inventory even if the port is empty. */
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
    if (grant->devices != SS_DEVICE_USB_KEYBOARD || grant->region_count > 1 ||
        (grant->region_count && (!grant->regions || grant->regions[0].bytes != sizeof(uint32_t)))) ss_fail(0x791);
}
