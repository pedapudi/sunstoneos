/* A GPU address space as a device space of the memory ledger (include/a733_gpu_space.h). */
#include "a733_gpu_space.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_app.h"

/* The ledger calls map outside its lock with the span that a733_gpu_space_map stored; the table edit happens here, so
 * a record exists only for entries that were written. */
static int space_map(void *ctx, const struct umem_buf *b, uint64_t offset, uint64_t bytes, unsigned prot, uint64_t *address)
{
    struct a733_gpu_space *s = ctx;
    (void)prot;
    const struct pvr_gpu_mapping m = {s->address, b->base + offset, bytes, s->page_shift, s->flags};
    if (!pvr_gpu_vm_map(&s->vm, &m)) return UMEM_HW;
    *address = s->address;
    return UMEM_OK;
}
/* The record alone: unmap_begin clears the entries before the MMU flush, and the address may carry a newer mapping by
 * the time the record goes. */
static int record_only(void *ctx, uint64_t address, uint64_t bytes) { (void)ctx; (void)address; (void)bytes; return UMEM_OK; }
static int space_quiesced(void *ctx) { return !((struct a733_gpu_space *)ctx)->unflushed; }
static const struct umem_space_ops ops = {UMEM_SPACE_DEVICE, space_map, record_only, 0, space_quiesced};

int a733_gpu_space_init(struct a733_gpu_space *s, struct umem *ledger, uint16_t owner, const struct pvr_gpu_vm_pages *pages,
                        void *context)
{
    if (!s || !ledger || !owner) return 0;
    *s = (struct a733_gpu_space){.ledger = ledger, .owner = owner};
    return pvr_gpu_vm_space_init(&s->vm, pages, context, PVR_GPU_VM_CONTEXT_BYTES);
}
static int map_owned(struct a733_gpu_space *s, uint16_t owner, const struct umem_buf *b, uint64_t offset, uint64_t bytes,
                       uint64_t address, uint32_t page_shift, uint32_t flags)
{
    struct umem_extent e;
    if (!s || !s->ledger || !b) return UMEM_INVALID;
    const int d = umem_describe(s->ledger, b, &e, 0);
    if (d) return d == UMEM_STALE ? UMEM_NOT_OWNED : d;
    const int write = !(flags & PVR_GPU_VM_READ_ONLY);
    if (e.owner != owner) return UMEM_NOT_OWNED;
    if (!(e.access & (SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE)) || (write && !(e.access & SS_ACCESS_GPU_WRITE)))
        return UMEM_INVALID;
    s->address = address; s->page_shift = page_shift; s->flags = flags;
    uint64_t mapped;
    SS_STACK_TABLE(umem_space_map.map, ops, map);
    SS_STACK_TABLE(umem_space_map.unmap, ops, unmap);
    const int r = umem_map(s->ledger, b, &ops, s, offset, bytes, UMEM_PROT_READ | (write ? UMEM_PROT_WRITE : 0), &mapped);
    /* The buffer was freed while the tables were edited: no kick has run since, so clearing the entries suffices. */
    if (r == UMEM_NOT_OWNED && !pvr_gpu_vm_unmap(&s->vm, address, bytes)) return UMEM_HW;
    return r;
}
int a733_gpu_space_map(struct a733_gpu_space *s, const struct umem_buf *b, uint64_t offset, uint64_t bytes,
                       uint64_t address, uint32_t page_shift, uint32_t flags)
{
    return s ? map_owned(s, s->owner, b, offset, bytes, address, page_shift, flags) : UMEM_INVALID;
}
int a733_gpu_space_map_pm(struct a733_gpu_space *s, const struct umem_buf *b, uint64_t offset, uint64_t bytes,
                          uint64_t address, uint32_t flags)
{
    struct umem_extent e;
    if (!s || !s->ledger || !b || !(flags & PVR_GPU_VM_FW_PROTECT) ||
        umem_describe(s->ledger, b, &e, 0) || e.policy != UMEM_NC ||
        e.access != (SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE)) return UMEM_INVALID;
    return map_owned(s, UMEM_OWNER_KERNEL, b, offset, bytes, address, 12, flags);
}
int a733_gpu_space_unmap_begin(struct a733_gpu_space *s, uint64_t address, uint64_t bytes)
{
    if (!s || !pvr_gpu_vm_unmap(&s->vm, address, bytes)) return UMEM_INVALID;
    s->unflushed = 1;
    return UMEM_OK;
}
void a733_gpu_space_flushed(struct a733_gpu_space *s) { if (s) s->unflushed = 0; }
int a733_gpu_space_unmap_end(struct a733_gpu_space *s, const struct umem_buf *b, uint64_t address)
{
    if (!s || !s->ledger || !b) return UMEM_INVALID;
    if (s->unflushed) return UMEM_BUSY;
    SS_STACK_TABLE(umem_space_unmap.unmap, ops, unmap);
    SS_STACK_TABLE(umem_space_unmap.flush, ops, flush);
    SS_STACK_TABLE(umem_space_unmap.quiesced, ops, quiesced);
    return umem_unmap(s->ledger, b, &ops, s, address);
}
