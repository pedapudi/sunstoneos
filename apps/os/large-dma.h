#ifndef SUNSTONE_LARGE_DMA_H
#define SUNSTONE_LARGE_DMA_H

#include "umem.h"

/* Start with zeroed storage and keep its address stable until drop. A hold
 * reserves the allocation through DMA completion and cache maintenance. */
struct os_large_hold {
    struct umem_buf buffer;
    unsigned access;
};

/* Acquire the allocation containing address. Match the SS_ACCESS_* bits in
 * required. A successful hold publishes the immutable extent and access. */
int os_large_hold(uint64_t address, unsigned required, struct os_large_hold *);
int os_large_drop(struct os_large_hold *);

#endif
