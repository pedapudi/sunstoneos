/* Wake counts of the USB host, Type-C and GPIO power owners in the empty-port diagnostic (apps/usb-empty-fail). Each
 * owner adds one for every pass that ends in a wait or a yield, so the difference over a window is the owner's wakes on
 * core 0 in that window. Only the diagnostic's build (SUNSTONE_A733_USB_FAILURE_TEST) counts. */
#ifndef SUNSTONE_OS_OWNER_WAKES_H
#define SUNSTONE_OS_OWNER_WAKES_H
#include <stdatomic.h>
#include <stdint.h>
struct os_usb_owner_wakes { atomic_uint_fast64_t typec, power, host; };
extern struct os_usb_owner_wakes os_usb_owner_wakes;
/* The typec, power and host counts, then the FUSB302 Device ID the provider read (0 before its ID state). The
 * application reads these; it writes nothing. */
void os_usb_empty_observe(uint64_t out[4]);
#endif
