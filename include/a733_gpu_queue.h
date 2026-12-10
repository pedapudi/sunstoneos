#ifndef SUNSTONE_A733_GPU_QUEUE_H
#define SUNSTONE_A733_GPU_QUEUE_H
#include "a733_gpu_reserved.h"
#include "pvr_compute_queue.h"
#include "pvr_compute_programs.h"
#include "sunstone_app.h"
#include "umem.h"

/* The job span starts after the context-switch PDS programs in the first
 * 2 MiB region of the PDS heap. Do not let it leave that region. The WB
 * extent also holds program code, context-switch images and host job records.
 * The uncached variant places its job span after the timeline's cache line. */
#define A733_GPU_QUEUE_JOB_GPU (UINT64_C(0xda00000000) + 0x1e0000u)
#define A733_GPU_QUEUE_JOB_WINDOW ((UINT64_C(2) << 20) - (A733_GPU_QUEUE_JOB_GPU & ((UINT64_C(2) << 20) - 1)))
#define A733_GPU_QUEUE_PROGRAM_GPU (UINT64_C(0xe000000000) + 0x100000u)
#define A733_GPU_QUEUE_PROGRAM_IMAGE_PAGES 18u
#define A733_GPU_QUEUE_MAPS (GPU_QUEUE_LEASES + 2u + PVR_PROGRAM_REGIONS)
/* Retained static storage, initialized once before scheduling. Context
 * creation acquires table pages in the worker; leases never clear user data. */
struct a733_gpu_queue {
    struct a733_gpu_reserved *firmware;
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
    struct pvr_gpu_mapping maps[A733_GPU_QUEUE_MAPS];
    uint64_t payload_pages[A733_GPU_QUEUE_PROGRAM_IMAGE_PAGES];
    size_t job_bytes, program_offset, program_bytes;
    uint64_t firmware_pages[PVR_COMPUTE_QUEUE_OBJECTS];
    /* The application's GPU memory at an address: its bytes and SS_ACCESS_* bits, 0 when the address does not start
     * such memory. The memory outlives the queue (os_large_gpu_lease in apps/os/large.c). */
    int (*lease_of)(uint64_t address, uint64_t *bytes, unsigned *access);
    uint32_t owner, stage;
};
struct pvr_compute_queue *a733_gpu_queue_prepare(struct a733_gpu_queue *, struct a733_gpu_reserved *,
    struct pvr_gpu_service *, uint32_t owner, int (*lease_of)(uint64_t address, uint64_t *bytes, unsigned *access));
int a733_gpu_queue_create(struct a733_gpu_queue *, const struct gpu_queue_context_config *, uint32_t code_bytes);
int a733_gpu_queue_reopen(struct a733_gpu_queue *);
#endif
