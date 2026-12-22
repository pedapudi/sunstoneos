#ifndef SUNSTONE_OS_DMA_INTERNAL_H
#define SUNSTONE_OS_DMA_INTERNAL_H
/* Internal direct interface between the shared DMA0 owner (apps/os/dma.c) and
 * the I2S0 audio path (apps/os/audio.c), which run on the same core-0 task
 * so channel 0 (I2S0 RX or TX) and channel 1 (RAM copy) share DMA0 INTID 143 with
 * zero cross-task IPC and no callback tables. */
#include <stddef.h>
#include <stdint.h>
#include "device-owner.h"
#include "aarch64_device_memory.h"

#define DMA0_CH_AUDIO 0u
#define DMA0_CH_COPY  1u

/* Channel interrupt enables (A733 Manual 13.1.7.17):
 * cyclic: package end (bit 1) | timeout (bit 3);
 * finite: queue end (bit 2) | timeout (bit 3). */
#define DMA0_IRQ_CYCLIC UINT32_C(10)
#define DMA0_IRQ_FINITE UINT32_C(12)

/* Synchronous device-owner op dispatched into apps/os/audio.c. */
enum { DMA_OP_AUDIO_CAPTURE_OPEN = 1u };

extern struct os_owner os_dma_owner;

/* Owner-task-only DMA0 controller and channel helpers (apps/os/dma.c). */
int os_dma0_ensure(void);
int os_dma0_is_failed(void);
int os_dma0_ch_claim(unsigned ch, uint32_t *saved_desc);
int os_dma0_ch_release(unsigned ch, uint32_t saved_desc);
int os_dma0_ch_submit(unsigned ch, uint64_t desc_pa, uint32_t irq_mask, int cyclic);
int os_dma0_ch_stop(unsigned ch, uint32_t saved_desc);
int os_dma0_ch_check_active(unsigned ch, uint32_t *pending_out);
void os_dma0_ch_ack(unsigned ch, uint32_t pending);
uint32_t os_dma0_ch_rd(unsigned ch, unsigned offset);
uint64_t os_dma0_pa(const void *p);
int os_dma0_cache(enum aarch64_cache_op op, const void *base, size_t bytes);
void os_dma0_barrier(void);

/* Any-task wakeup of the shared DMA0/audio owner task. */
void os_dma0_notify(void);

/* Direct hooks called by apps/os/dma.c's owner task into apps/os/audio.c. */
int os_audio_dispatch(unsigned op, void *arg);
void os_audio_owner_step(int irq_event, int *active_out, uint64_t *deadline_out);
int os_audio_has_pending_work(void);
void os_audio_owner_stop(void);
int os_audio_quiesce_requested(void);
void os_audio_on_dma_fault(void);
#endif
