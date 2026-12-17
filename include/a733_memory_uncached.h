#ifndef SUNSTONE_A733_MEMORY_UNCACHED_H
#define SUNSTONE_A733_MEMORY_UNCACHED_H
#include "device_memory_pool.h"

/* The Normal non-cacheable boot pool. It is one optional 2 MiB block,
 * 0x41c00000..0x41e00000, with the caller's alignment.
 * OS USB-class images obtain their backing from the unified ledger at boot,
 * sized by SUNSTONE_USB_HOST_DEVICES: 8 MiB for 24 devices, 14 MiB for 127. USB and retained
 * JPEG buffers keep separate child leases in that kernel-owned NC extent.
 *
 * Preparation and the getter behave as for the write-back pool. The check
 * accepts identity, Normal non-cacheable, outer or inner shareable, and
 * initializes the pool as non-cacheable, so acquire runs no clean.
 * Preparation returns 1 when the image links no uncached pool.
 *
 * For the linked block both EL1 and EL3 tables map the pool non-cacheable from their first
 * installation, so no cacheable alias exists. No attribute change,
 * remote-user exclusion or RAM-capacity discovery is supplied there. The OS
 * ledger instead converts wholly free chunks before granting its backing. */
int a733_memory_uncached_prepare(void);
struct device_memory_pool *a733_memory_uncached_init(void);
#endif
