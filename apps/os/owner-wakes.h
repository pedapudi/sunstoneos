/* Wake counts of the USB host, Type-C and GPIO power owners in the empty-port diagnostic (apps/usb-empty-fail). Each
 * owner adds one for every pass that ends in a wait or a yield, so the difference over a window is the owner's wakes on
 * core 0 in that window. Only the diagnostic's build (SUNSTONE_A733_USB_FAILURE_TEST) counts. */
#ifndef SUNSTONE_OS_OWNER_WAKES_H
#define SUNSTONE_OS_OWNER_WAKES_H
#include <stdatomic.h>
#include <stdint.h>
struct os_usb_owner_wakes { atomic_uint_fast64_t typec, power, host; atomic_uint look; };
extern struct os_usb_owner_wakes os_usb_owner_wakes;
#include "a733_typec.h"
void os_usb_failure_checkpoint(unsigned);
/* Only the provider has a coherent view of the CC pair and the reasons for returning to LOOK. */
static inline void os_usb_observe_look(const struct a733_typec *port)
{
    if(port->state!=A733_TYPEC_LOOK)return;
    unsigned drops=0;
    for(unsigned i=0;i<sizeof(port->dropped)/sizeof(port->dropped[0]);++i)
        if(port->dropped[i])drops|=1u<<i;
    if(!port->wait_irq&&!drops)return;
    atomic_store_explicit(&os_usb_owner_wakes.look,port->cc[0]<<4|port->cc[1]<<6|drops<<8,memory_order_release);
    os_usb_failure_checkpoint(2);
}
/* The typec, power and host counts, the FUSB302 Device ID the provider read (0 before its ID state), then the
 * provider's last CC classification: CC1 in bits 1:0 and CC2 in bits 3:2 (0 open, 1 Rd, 2 Ra), the candidate polarity
 * in bits 5:4 (0 none). The diagnostic reads these without changing the provider. */
void os_usb_empty_observe(uint64_t out[5]);
/* The diagnostic's checkpoints (os_usb_failure_state in apps/os/client.c), the host's state as its stop value would
 * report it, and the port report of an attached device: bytes copied, 0 before the host mounted a device. */
#include <stddef.h>
unsigned os_usb_failure_state(void);
int os_usb_failure_ready(void);
uint32_t os_usb_host_state(void);
size_t os_usb_port_report(void *out,size_t max);
/* The application asks the host owner to seal its inventory after the observation window. */
void os_usb_inventory_request(void);
int os_usb_inventory_ready(void);
const void *os_usb_inventory_result(size_t *bytes);
#endif
