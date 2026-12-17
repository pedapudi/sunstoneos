#ifndef SUNSTONE_A733_MEMORY_RESERVATIONS_H
#define SUNSTONE_A733_MEMORY_RESERVATIONS_H
#include "device_memory_pool.h"
#include "a733_dma_native.h"
/* The write-back boot pool: at most 2 MiB inside image RAM (4 MiB with the
 * large NPU graph), with the caller's alignment. The OS image links no such
 * pool; its getter takes one page from the ledger (apps/os/device-memory.c).
 *
 * a733_memory_local_prepare() runs preparation once on core 0 at EL1 before
 * the scheduler starts, and a refusal stops the boot. The check makes one
 * write translation per 2 MiB block (identity, Normal write-back, inner
 * shareable) in images whose tables come from
 * platform/a733-smp-cached/memory.c or platform/a733/platform.c and one per
 * page in the others (a733_memory_local_check()); it writes no pool memory.
 * Preparation returns 1 when the image links no pool. The getter makes one
 * acquire load and returns NULL before preparation, after a refusal and when
 * the image links no pool.
 *
 * The pool does not qualify physical capacity, remote-master exclusion,
 * device reachability or bus completion. */
int a733_memory_reservations_prepare(void);
struct device_memory_pool *a733_memory_reservations_init(void);
#endif
