#ifndef SUNSTONE_OS_DMA_OPEN_H
#define SUNSTONE_OS_DMA_OPEN_H
#include <stdint.h>

/* Secure EL3 opens DMA0 for the OS before any core enters EL1 (apps/os/dma-open.c). Zero is success; a nonzero value
 * is the stop detail. os_dma_open_restore closes it again for the return to the boot ROM, a path no boot takes now; it
 * goes with that path's code (apps/os/return-runtime.patch). */
unsigned os_dma_open_check(void);
unsigned os_dma_open_prepare(uint64_t deadline);
unsigned os_dma_open_restore(uint64_t deadline);
#endif
