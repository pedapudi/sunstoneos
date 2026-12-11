#ifndef SUNSTONE_A733_GPU_SPACE_H
#define SUNSTONE_A733_GPU_SPACE_H
/* A GPU address space as a device space of the memory ledger (include/umem.h): every range it maps is a ledger mapping
 * record, so the ledger refuses to free memory while the GPU may reach it (docs/designs/gpu-vulkan-on-board.md, driver
 * gap 2). The tables are a live pvr_gpu_vm_space (include/pvr_gpu_vm.h).
 *
 * An unmap has two halves around an MMU flush. unmap_begin clears the table entries; the GPU's MMU may still hold
 * them, so the record stays. After an MMU flush that the caller started once every unmap_begin had returned, the
 * caller calls flushed; then unmap_end drops the record and the memory can be freed. The caller also flushes before
 * the next kick after a map, as drm/imagination does (pvr_job.c, pvr_mmu_flush_exec). One task calls these at a time. */
#include "pvr_gpu_vm.h"
#include "umem.h"

struct a733_gpu_space {
    struct pvr_gpu_vm_space vm;
    struct umem *ledger;
    uint16_t owner;            /* the ledger owner whose buffers the space may map */
    uint16_t unflushed;        /* 1 from an unmap_begin until flushed */
    uint32_t page_shift, flags;/* the span of the map in progress */
    uint64_t address;
};
/* 1 on success. context receives the 32-byte firmware memory-context record. */
int a733_gpu_space_init(struct a733_gpu_space *, struct umem *, uint16_t owner, const struct pvr_gpu_vm_pages *,
                        void *context);
/* Map [offset, offset + bytes) of the buffer at GPU address `address`, with PVR_GPU_VM_* flags. The buffer must be the
 * owner's and carry a GPU access bit (SS_ACCESS_GPU_READ, include/sunstone_app.h); a writable mapping needs
 * SS_ACCESS_GPU_WRITE. Returns a umem status: UMEM_OK, UMEM_INVALID, UMEM_NOT_OWNED, or UMEM_HW when the tables refuse. */
int a733_gpu_space_map(struct a733_gpu_space *, const struct umem_buf *, uint64_t offset, uint64_t bytes,
                       uint64_t address, uint32_t page_shift, uint32_t flags);
/* For a service-resolved, private kernel PM allocation. A privileged caller
 * must authenticate the VM's BO handle before supplying this backing. */
int a733_gpu_space_map_pm(struct a733_gpu_space *, const struct umem_buf *, uint64_t offset, uint64_t bytes,
                          uint64_t address, uint32_t flags);
int a733_gpu_space_unmap_begin(struct a733_gpu_space *, uint64_t address, uint64_t bytes);
void a733_gpu_space_flushed(struct a733_gpu_space *);
/* UMEM_BUSY until flushed; UMEM_NOT_OWNED when no record of the buffer starts at address. */
int a733_gpu_space_unmap_end(struct a733_gpu_space *, const struct umem_buf *, uint64_t address);
#endif
