#ifndef SUNSTONE_A733_RADIO_PLATFORM_NATIVE_H
#define SUNSTONE_A733_RADIO_PLATFORM_NATIVE_H
#include "a733_radio_platform.h"
#include "device_memory_pool.h"
struct a733_platform_locks;
/* A buffer the radio's CMD53 transfers use. */
struct a733_radio_dma_region { uint8_t *base; size_t bytes; };
#define A733_RADIO_DMA_REGIONS 4u
struct a733_radio_platform_native {
    struct a733_radio_platform_ops operations;
    struct a733_platform_locks *locks;
    void *owner_task,*admission_cookie;
    int (*admit)(void *,const struct a733_radio_platform_config *,const struct a733_clock_token *);
    int (*extension)(void *,const struct a733_radio_platform_config *,const struct a733_clock_token *);
    void *extension_cookie;
    unsigned initialized;
    /* Descriptor DMA (a733_radio_platform_native_dma): the buffers it may move, and the descriptor list's lease. */
    struct a733_radio_dma_region dma_regions[A733_RADIO_DMA_REGIONS];
    unsigned dma_region_count;
    struct device_memory_lease dma_lease;
};
/* Pure address filtering. SDC0/SDC2/storage apertures, PM2, parents, supplies
 * and shared fabric gates cannot be written through this adapter. SDC1's IDMAC
 * registers (DMAC 0x80, DLBA 0x84, IDST 0x88, IDIE 0x8c) are open to the radio
 * owner, which moves CMD53 data by descriptor DMA. */
static inline int a733_radio_platform_native_address(uintptr_t a,unsigned writing)
{
    if(a&3)return 0;
    if(a>=UINT32_C(0x04021000)&&a<=UINT32_C(0x04021300)) {
        switch(a-UINT32_C(0x04021000)) {
        case 0:case 4:case 8:case 0xc:case 0x10:case 0x14:case 0x18:case 0x1c:
        case 0x30:case 0x38:case 0x40:case 0x5c:case 0x80:case 0x84:case 0x88:case 0x8c:case 0x100:case 0x104:
        case 0x140:case 0x144:case 0x200:return 1;
        case 0x20:case 0x24:case 0x28:case 0x2c:case 0x3c:case 0x300:return !writing;
        /* Transferred byte counts (card to FIFO, FIFO to memory) and the IDMAC's current descriptor, read for a
         * request's timeout record (a733_radio_platform.c host_timeout_capture). */
        case 0x48:case 0x4c:case 0x90:return !writing;
        default:return 0;
        }
    }
    if(a==UINT32_C(0x02002d10)||a==UINT32_C(0x02002d1c))return 1;
    if(a>=UINT32_C(0x02002000)&&a<UINT32_C(0x02004000)) {
        switch(a-UINT32_C(0x02002000)) {
        case 0:case 0xa0:case 0xa8:case 0xac:case 0x500:case 0x580:case 0x588:
        case 0x59c:case 0x5c0:case 0x5e0:case 0x1908:case 0x1988:return !writing;
        default:return 0;
        }
    }
    if(a==UINT32_C(0x07090160))return !writing;
    /* GPIO_POW_MOD_SEL/VAL and SGPIO_POW_MOD_SEL/VAL: read-only pad power words. */
    if(a==UINT32_C(0x02000040)||a==UINT32_C(0x02000048)||a==UINT32_C(0x07025340)||a==UINT32_C(0x07025348))return !writing;
    if(a==UINT32_C(0x03400198))return 1; /* INTID194 disable word. */
    return !writing&&(a==UINT32_C(0x03400000)||a==UINT32_C(0x03400118)||
        a==UINT32_C(0x03400218)||a==UINT32_C(0x03400318));
}
/* No MMIO. owner_task is the real lifetime FreeRTOS TaskHandle_t. Same common
 * register lock as pin/clock/GIC writers; actual shared PMIC provider is separate. */
int a733_radio_platform_native_init(struct a733_radio_platform_native *,
    struct a733_platform_locks *,void *owner_task,
    int (*admit)(void *,const struct a733_radio_platform_config *,const struct a733_clock_token *),void *);
/* Before the scheduler starts, once: move SDC1's CMD53 data by descriptor DMA. Each region is whole 64-byte lines of
 * identity-mapped, write-back, inner-shareable memory below 16 GiB, checked here through the page tables; cache
 * maintenance accepts only buffers inside them. The descriptor list is taken from the Normal non-cacheable boot pool
 * and never released: a request that faulted can leave the IDMAC holding it. Sets operations.dma and dma_sync. */
int a733_radio_platform_native_dma(struct a733_radio_platform_native *,
    const struct a733_radio_dma_region *,unsigned count);
/* Before the scheduler starts, add one admission that must also accept after
 * the first one does. A client that adds the Bluetooth wake extension to a
 * platform built by another owner authenticates that extension here, as the
 * platform's admission contract requires. */
int a733_radio_platform_native_extend(struct a733_radio_platform_native *,
    int (*admit)(void *,const struct a733_radio_platform_config *,const struct a733_clock_token *),void *);
#endif
