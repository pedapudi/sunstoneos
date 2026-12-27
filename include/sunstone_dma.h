#ifndef SUNSTONE_DMA_H
#define SUNSTONE_DMA_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The first application task to open the service owns both reserved pages
 * through retirement, including across close and reopen. Keep that task
 * alive until retirement or OS stop on failure. Open, fill, submit,
 * wait for completion, inspect the result and reap before reuse. Keep both
 * pages untouched from the first submit until ss_dma_complete returns 1.
 * Close before retirement. Calls return 1 on success, 0 while pending
 * (retry the same operation and arguments), and -1 on refusal or failure. */
struct ss_dma_buffers { void *source, *destination; uint32_t bytes, reserved; };
int ss_dma_open(struct ss_dma_buffers *out);
/* Copy bytes from source + src_offset to destination + dst_offset. Both
 * ranges must be nonempty and fit their pages. The rest of the destination
 * stays unchanged. Success acknowledges submission, before completion. */
int ss_dma_submit(uint32_t src_offset, uint32_t dst_offset, uint32_t bytes);
int ss_dma_complete(void);
/* After a pending call, wait to an absolute ss_counter_ticks()/24 deadline
 * (UINT64_MAX for no deadline). Returns 1 to retry the same operation,
 * 0 on timeout or -1 on failure. A timeout neither cancels the operation
 * nor grants access to the buffers. */
int ss_dma_wait_until(uint64_t until_us);
int ss_dma_reap(void);
int ss_dma_close(void);
int ss_dma_retire(void);
/* Advisory owner counters, sampled independently with atomic loads. They do
 * not grant buffers or prove hardware completion. waiting is the worker's
 * indefinite-wait intent; retired is the complete class retirement proof,
 * including its pool bootstrap, not only the service worker's stop.
 * Main and the task that opened the service may query these counters
 * after admission and before quiesce. Only main may query after retirement.
 * Returns 1 copied, 0 refused; refusal leaves out unchanged. No device I/O. */
struct ss_dma_owner_stats {
    uint64_t waits,wakes,idle_us,idle_notifications,idle_timeouts,deadline_expiries,irqs;
    uint32_t waiting,retired;
};
#ifdef __cplusplus
static_assert(sizeof(struct ss_dma_owner_stats)==64,"DMA owner statistics geometry");
#else
_Static_assert(sizeof(struct ss_dma_owner_stats)==64,"DMA owner statistics geometry");
#endif
int ss_dma_owner_stats(struct ss_dma_owner_stats *out);
#ifdef __cplusplus
}
#endif
#endif
