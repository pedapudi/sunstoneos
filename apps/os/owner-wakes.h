/* Wake counts of the USB host, Type-C and GPIO power owners in the empty-port diagnostic (apps/usb-empty-fail). Each
 * owner adds one for every pass that ends in a wait or a yield, so the difference over a window is the owner's wakes on
 * core 0 in that window. Only the diagnostic's build (SUNSTONE_A733_USB_FAILURE_TEST) counts. */
#ifndef SUNSTONE_OS_OWNER_WAKES_H
#define SUNSTONE_OS_OWNER_WAKES_H
#include <stdatomic.h>
#include <stdint.h>
struct os_usb_owner_wakes { atomic_uint_fast64_t typec, power, host; atomic_uint look; };
extern struct os_usb_owner_wakes os_usb_owner_wakes;
/* The typec, power and host counts, the FUSB302 Device ID the provider read (0 before its ID state), then the
 * provider's last CC classification: CC1 in bits 1:0 and CC2 in bits 3:2 (0 open, 1 Rd, 2 Ra), the candidate polarity
 * in bits 5:4 (0 none). The launcher reads these; it writes nothing. */
void os_usb_empty_observe(uint64_t out[5]);
/* The diagnostic's checkpoints (os_usb_failure_state in apps/os/client.c), the host's state as its stop value would
 * report it, and the port report of an attached device: bytes copied, 0 before the host mounted a device. */
#include <stddef.h>
unsigned os_usb_failure_state(void);
uint32_t os_usb_host_state(void);
size_t os_usb_port_report(void *out,size_t max);
/* The application asks the host owner to seal its inventory after the observation window. */
void os_usb_inventory_request(void);
int os_usb_inventory_ready(void);
const void *os_usb_inventory_result(size_t *bytes);
#endif
