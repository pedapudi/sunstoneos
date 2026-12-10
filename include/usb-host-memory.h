/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB_HOST_MEMORY_H
#define SUNSTONE_USB_HOST_MEMORY_H

#include <stddef.h>
#include <string.h>

#if __STDC_HOSTED__
#include <stdlib.h>
static inline void *usb_host_alloc(size_t bytes) { return malloc(bytes); }
static inline void usb_host_free(void *memory) { free(memory); }
#else
/* Existing owner allocator. The OS supplies ledger-backed storage. The
 * freestanding diagnostic uses the same FreeRTOS heap as its radio owner. */
void *sunstone_net_memory(size_t bytes);
void sunstone_net_memory_release(void *memory);
static inline void *usb_host_alloc(size_t bytes) { return sunstone_net_memory(bytes); }
static inline void usb_host_free(void *memory)
{ if(memory)sunstone_net_memory_release(memory); }
#endif

static inline void *usb_host_zalloc(size_t bytes)
{
    void *memory=usb_host_alloc(bytes);
    if(memory)memset(memory,0,bytes);
    return memory;
}

#endif
