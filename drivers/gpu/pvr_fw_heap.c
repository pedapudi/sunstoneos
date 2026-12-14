/* A733 MIPS firmware objects. The reference is drm/imagination at the
 * pinned board revision, pvr_fw.c:1181-1223 and pvr_vm_mips.c:164-201,
 * 219-238. The GPU worker batches table publication with its MMU flush. */
#include "pvr_fw_heap.h"
#include "sunstone_stack_callbacks.h"
#include "pvr_internal.h"

#define PAGE PVR_MIPS_PAGE_BYTES
/* pvr_fw_mips.c:14-21 and pvr_fw.c:30-32,893-905 reserve 1 MiB for
 * the MIPS and three 64 KiB firmware configuration areas above the heap. */
#define MAIN_PAGES ((PVR_FW_HEAP_END - PVR_FW_HEAP_BASE - 0x100000 - 3 * 0x10000) / PAGE)
#define LINE_BYTES 64u

int pvr_fw_heap_init(struct pvr_fw_heap *h, struct umem *u, const struct pvr_mips_buffer *table)
{
    if (!h || h->ledger || !u || !u->hooks.maintain || !table || !table->storage.cpu ||
        (uintptr_t)table->storage.cpu % PAGE || table->storage.bytes != PVR_MIPS_TABLE_BYTES ||
        !table->pages || table->page_count != PVR_MIPS_TABLE_BYTES / PAGE) return 0;
    /* Context ID 1 belongs to the compute service. */
    *h = (struct pvr_fw_heap){.ledger = u, .table = table, .last_id = 1};
    return 1;
}

static void dirty(struct pvr_fw_heap *h, unsigned first, unsigned count)
{
    if (!h->end_dirty || first < h->first_dirty) h->first_dirty = first;
    if (first + count > h->end_dirty) h->end_dirty = first + count;
}

static uint32_t pte(uint64_t physical)
{
    return (uint32_t)(physical >> 6) | (PVR_MIPS_UNCACHED << 3) | 7u;
}

static int map(void *space, const struct umem_buf *b, uint64_t offset, uint64_t bytes,
               unsigned prot, uint64_t *address)
{
    struct pvr_fw_heap *h = space;
    (void)offset;
    (void)prot;
    volatile uint32_t *table = h->table->storage.cpu;
    unsigned count = (unsigned)(bytes / PAGE);
    unsigned run = 0;
    for (unsigned page = 0; page < MAIN_PAGES; ++page) {
        run = table[page] ? 0 : run + 1;
        if (run != count) continue;
        unsigned first = page + 1 - count;
        for (unsigned i = 0; i < count; ++i)
            table[first + i] = pte(b->base + (uint64_t)i * PAGE);
        dirty(h, first, count);
        *address = PVR_FW_HEAP_BASE + first * PAGE;
        return UMEM_OK;
    }
    return UMEM_NO_SPACE;
}

/* The worker clears the PTEs and completes the flush before removing their
 * ledger record. The buffer is kernel-private throughout allocation. */
static const struct umem_space_ops mips_space = {.kind = UMEM_SPACE_DEVICE, .map = map};

/* Firmware reserves bit 31 for a failed free-list reconstruction. Upon
 * wrap, skip every still-owned ID, including objects awaiting their flush.
 * The MIPS heap has fewer pages than the namespace has values. */
static uint32_t next_id(struct pvr_fw_heap *h)
{
    for (;;) {
        h->last_id = h->last_id == INT32_MAX ? 2 : h->last_id + 1;
        struct pvr_fw_object *o = h->objects;
        while (o && o->id != h->last_id) o = o->next;
        if (!o) return h->last_id;
    }
}

int pvr_fw_heap_alloc(struct pvr_fw_heap *h, struct pvr_fw_object *o,
                      enum pvr_fw_object_kind kind, void *owner, size_t bytes)
{
    if (!h || !h->ledger || h->publishing || h->failed || !o || o->buffer.cell || !owner ||
        (unsigned)kind > PVR_FW_OBJECT_COMPUTE || !bytes || bytes > MAIN_PAGES * PAGE) return 0;
    struct umem *u = h->ledger;
    /* Firmware objects stay below 4 GiB until a board run starts the firmware with them above it (the MIPS remap and page
     * tables are unproven there, and a failed firmware start recovers only through the watchdog); GPU data has its 36 bits
     * (docs/designs/unified-memory.md, "Each device has one measured width"). */
    const struct umem_request request = {.bytes = bytes, .owner = UMEM_OWNER_KERNEL, .policy = UMEM_NC,
                                         .device_mask = UMEM_DEV_GPU, .phys_max = UINT64_C(1) << 32};
    struct umem_buf b;
    if (umem_alloc(u, &request, &b) != UMEM_OK) return 0;
    uint64_t address;
    void *cpu = u->hooks.phys_to_virt ? SS_STACK_CALL(umem_hooks.phys_to_virt, u->hooks.phys_to_virt)(u->hooks.ctx, b.base) : (void *)(uintptr_t)b.base;
    SS_STACK_TABLE(umem_space_map.map, mips_space, map);
    SS_STACK_TABLE(umem_space_map.unmap, mips_space, unmap);
    if (!cpu || !pvr_phys_page36_valid(b.base) || !pvr_phys_page36_valid(b.base + b.bytes - PAGE) ||
        (b.base < UINT64_C(0x1fc04000) && b.base + b.bytes > UINT64_C(0x1fc00000)) ||
        umem_prepare_step(u, &b, 0) != 1 ||
        umem_map(u, &b, &mips_space, h, 0, b.bytes, UMEM_PROT_READ | UMEM_PROT_WRITE, &address) != UMEM_OK) {
        (void)umem_free(u, &b);
        return 0;
    }
    *o = (struct pvr_fw_object){.next = h->objects, .buffer = b, .cpu = cpu, .owner = owner,
                               .bytes = bytes, .address = (uint32_t)address, .id = next_id(h), .kind = kind};
    h->objects = o;
    return 1;
}

struct pvr_fw_object *pvr_fw_heap_find(struct pvr_fw_heap *h, enum pvr_fw_object_kind kind, uint32_t id)
{
    for (struct pvr_fw_object *o = h ? h->objects : NULL; o; o = o->next)
        if (o->id == id && o->kind == kind && !o->retiring) return o;
    return NULL;
}

int pvr_fw_heap_unmap(struct pvr_fw_heap *h, struct pvr_fw_object *o)
{
    if (!h || h->publishing || h->failed || !o || pvr_fw_heap_find(h, o->kind, o->id) != o) return 0;
    o->retiring = 1;
    return 1;
}

int pvr_fw_heap_publish(struct pvr_fw_heap *h)
{
    if (!h || !h->ledger || h->publishing || h->failed) return 0;
    volatile uint32_t *table = h->table->storage.cpu;
    h->publishing = 1;
    for (struct pvr_fw_object *o = h->objects; o; o = o->next) {
        if (!o->retiring) continue;
        unsigned first = (o->address - PVR_FW_HEAP_BASE) / PAGE;
        unsigned count = (unsigned)(o->buffer.bytes / PAGE);
        for (unsigned i = 0; i < count; ++i) table[first + i] = 0;
        dirty(h, first, count);
    }
    /* The boot table has contiguous CPU mapping but has a PA list. Clean
     * whole CPU cache lines to PoC, addressing each physical page in turn. */
    unsigned start = (h->first_dirty * 4) & ~(LINE_BYTES - 1);
    unsigned end = (h->end_dirty * 4 + LINE_BYTES - 1) & ~(LINE_BYTES - 1);
    while (start < end) {
        unsigned offset = start % PAGE;
        unsigned bytes = end - start < PAGE - offset ? end - start : PAGE - offset;
        if (SS_STACK_CALL(umem_hooks.maintain, h->ledger->hooks.maintain)(h->ledger->hooks.ctx, UMEM_OP_CLEAN,
                                      h->table->pages[start / PAGE] + offset, bytes)) {
            h->failed = 1;
            return 0;
        }
        start += bytes;
    }
    return 1;
}

static int release_objects(struct pvr_fw_heap *h, int stopped)
{
    struct pvr_fw_object **link = &h->objects;
    while (*link) {
        struct pvr_fw_object *o = *link;
        if (!stopped && !o->retiring) {
            link = &o->next;
            continue;
        }
        SS_STACK_TABLE(umem_space_unmap.unmap, mips_space, unmap);
        SS_STACK_TABLE(umem_space_unmap.flush, mips_space, flush);
        SS_STACK_TABLE(umem_space_unmap.quiesced, mips_space, quiesced);
        if (umem_unmap(h->ledger, &o->buffer, &mips_space, h, o->address) != UMEM_OK ||
            umem_free(h->ledger, &o->buffer) != UMEM_OK) {
            h->failed = 1;
            return 0;
        }
        *link = o->next;
        *o = (struct pvr_fw_object){0};
    }
    h->first_dirty = h->end_dirty = h->publishing = h->failed = 0;
    return 1;
}

int pvr_fw_heap_flushed(struct pvr_fw_heap *h)
{
    return h && h->publishing && !h->failed && release_objects(h, 0);
}

int pvr_fw_heap_reset_stopped(struct pvr_fw_heap *h)
{
    return h && h->ledger && release_objects(h, 1);
}
