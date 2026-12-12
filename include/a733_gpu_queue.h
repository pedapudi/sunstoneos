#ifndef SUNSTONE_A733_GPU_QUEUE_H
#define SUNSTONE_A733_GPU_QUEUE_H
#include "a733_gpu_reserved.h"
#include "pvr_compute_queue.h"
#include "pvr_compute_programs.h"
#include "pvr_fw_heap.h"
#include "sunstone_app.h"
#include "umem.h"

/* The job span fits between existing context-switch PDS objects. The WB
 * extent also holds program code, context-switch images and host job records.
 * The uncached variant starts its first job after the timeline cache line. */
#define A733_GPU_QUEUE_JOB_GPU (UINT64_C(0xda00000000) + 0x1e0000u)
#define A733_GPU_QUEUE_PROGRAM_GPU (UINT64_C(0xe000000000) + 0x100000u)
/* Retained static storage, initialized once before scheduling. Context
 * creation acquires table pages in the worker; leases never clear user data. */
struct a733_gpu_queue {
    struct a733_gpu_reserved *firmware;
    struct pvr_fw_heap *heap;
    struct pvr_fw_object allocation;
    struct umem_buf host_memory;
    struct pvr_compute_queue_client live_client;
    /* OS sessions use the unified ledger. Standalone diagnostics supply pools. */
    struct umem *ledger;
    struct umem_buf payload_memory, table_memory;
    struct device_memory_lease payload_lease, firmware_lease, table_lease;
    struct device_memory_extent payload_extent, firmware_extent, table_extent;
    struct pvr_compute_queue component;
    struct pvr_compute_program_config programs;
    struct pvr_compute_program_result program_result;
    struct a733_gpu_vm_memory vm;
    struct pvr_gpu_vm_requirements requirements;
    struct pvr_gpu_mapping *maps;
    unsigned map_count;
    uint64_t *payload_pages;
    size_t job_bytes, program_offset, program_bytes;
    uint64_t firmware_pages[PVR_COMPUTE_QUEUE_OBJECTS];
    /* The application's GPU memory at an address: its bytes and SS_ACCESS_* bits, 0 when the address does not start
     * such memory. The memory outlives the queue (os_large_gpu_lease in apps/os/large.c). */
    int (*lease_of)(const void *context, uint64_t address, uint64_t *bytes, unsigned *access);
    int (*lease_drop)(const void *context, uint64_t address);
    uint32_t owner, stage;
};
struct pvr_compute_queue *a733_gpu_queue_prepare(struct a733_gpu_queue *, struct a733_gpu_reserved *,
    struct pvr_gpu_service *, uint32_t owner,
    int (*lease_of)(const void *, uint64_t, uint64_t *, unsigned *),
    int (*lease_drop)(const void *, uint64_t));
size_t a733_gpu_queue_uncached_bytes(void);
/* Prepare an independent queue on an already powered service. The caller owns
 * the zeroed storage; the worker publishes the heap and flushes translations
 * before admitting any kicks for the new queue. */
struct pvr_compute_queue *a733_gpu_queue_prepare_live(struct a733_gpu_queue *, const struct a733_gpu_queue *,
    struct pvr_fw_heap *);
struct pvr_compute_queue *a733_gpu_queue_alloc_live(struct a733_gpu_queue *, struct pvr_fw_heap *);
int a733_gpu_queue_free_live(struct a733_gpu_queue *);
int a733_gpu_queue_release_live(struct a733_gpu_queue *);
int a733_gpu_queue_create(struct a733_gpu_queue *, const struct gpu_queue_context_config *, uint32_t code_bytes);
int a733_gpu_queue_reopen(struct a733_gpu_queue *);
#endif
