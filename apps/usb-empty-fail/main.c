/* The empty-port USB diagnostic: the application returns at once and the launcher measures (apps/os/application.c,
 * SUNSTONE_A733_USB_FAILURE_TEST). The launcher starts main once the host task waits in ATTACH and the Type-C provider
 * waits on its toggle interrupt (an empty port), or once the host has started its controller on an attachment. When
 * main returns, an empty port gets the owners' wake count for one second, which the launcher fails with
 * (usb_empty_measure); an attached port gets the descriptors of the devices the host mounted, which the launcher
 * finishes with (usb_port_report, a 256-byte result). The input file /input/observation, four little-endian bytes,
 * names an inventory observation period in microseconds; the launcher then finishes with an inventory even if the port
 * is empty. */
#include "sunstone_app.h"

void usb_empty_fail_main(void);
void usb_empty_fail_init(void);
/* The port report and the inventory exceed the fixed 48-byte record. The launcher builds the port report in 256 bytes;
 * the inventory (apps/os/client.c os_usb_inventory_result, version 2) is the 1580-byte device inventory, the found-state
 * entry count and up to 1400 eight-byte found-state entries. */
const uint32_t ss_result_bytes = 1580 + 4 + 1400 * 8;

void usb_empty_fail_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    ss_progress_window(2000000);
}
void usb_empty_fail_main(void)
{
}
