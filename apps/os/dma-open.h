#ifndef SUNSTONE_OS_DMA_OPEN_H
#define SUNSTONE_OS_DMA_OPEN_H
#include <stdint.h>

/* Secure EL3 opens DMA0 for the OS before any core enters EL1, and in the returning lifetime closes it again after EL1
 * has retired it (apps/os/dma-open.c). Zero is success; a nonzero value is the stop detail. The calls make no MMIO when
 * the OS does not own DMA0 (os_dma_owned: the returning I2S fixture's lifetime). */
unsigned os_dma_open_check(void);
unsigned os_dma_open_prepare(uint64_t deadline);
unsigned os_dma_open_restore(uint64_t deadline);
#endif
