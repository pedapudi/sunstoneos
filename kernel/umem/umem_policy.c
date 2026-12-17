#include "umem_policy.h"
#include "sunstone_stack_callbacks.h"
#include "umem.h"
#include "a733_device_memory_layout.h"

#define ATTR_MASK (UINT64_C(7) << 2)
#define SLOT1_BASE UINT64_C(0x40000000)
#define BLOCK UINT64_C(0x200000)

int umem_policy_init(struct umem_el1_map *p, const struct umem_cpu_ops *cpu, uint64_t *l1, struct umem_policy_table *kernel_slot1,
                     uint64_t (*split_pages)[512])
{
    if (!p || !cpu || !cpu->store || !cpu->dsb_ish || !cpu->isb || !cpu->tlbi_va_all_asids || !cpu->dc_civac || !l1 || !kernel_slot1 ||
        !kernel_slot1->l2) return -1;
    p->cpu = *cpu;
    p->l1 = l1;
    p->split_pages = split_pages;
    p->split_mask = 0;
    kernel_slot1->base = SLOT1_BASE;
    kernel_slot1->next = 0;
    p->tables = kernel_slot1;
    return 0;
}

void umem_policy_add_table(struct umem_el1_map *p, struct umem_policy_table *t)
{
    t->next = p->tables;
    p->tables = t;
}

int umem_policy_split(struct umem_el1_map *p, unsigned slot)
{
    if (slot < 2 || slot >= 2 + UMEM_POLICY_UPPER_SLOTS || !p->split_pages) return -1;
    unsigned i = slot - 2;
    if (p->split_mask & (1u << i)) return 0;
    uint64_t block = p->l1[slot];
    if ((block & 3) != 1) return -1;                      /* a 1 GiB block */
    uint64_t *page = p->split_pages[i];
    uint64_t base = (uint64_t)slot << 30;
    for (unsigned j = 0; j < 512; ++j) {
        uint64_t attrs = block & ~UINT64_C(0x0000ffffc0000000);       /* every field except the output address */
        SS_STACK_CALL(umem_cpu_ops.store, p->cpu.store)(p->cpu.ctx, &page[j],
            (attrs & ~UINT64_C(3)) | ((base + (uint64_t)j * BLOCK) & UINT64_C(0x0000ffffffe00000)) | 1);
    }
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.store, p->cpu.store)(p->cpu.ctx, &p->l1[slot], 0);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.tlbi_va_all_asids, p->cpu.tlbi_va_all_asids)(p->cpu.ctx, base);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, p->cpu.isb)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.store, p->cpu.store)(p->cpu.ctx, &p->l1[slot], (uint64_t)(uintptr_t)page | 3);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, p->cpu.isb)(p->cpu.ctx);
    p->split[i] = (struct umem_policy_table){page, base, 0};
    umem_policy_add_table(p, &p->split[i]);
    p->split_mask |= 1u << i;
    return 0;
}

int umem_policy_adopt(struct umem_el1_map *p, unsigned slot, uint64_t *page)
{
    if (!p || !page || slot < 2 || slot >= 2 + UMEM_POLICY_UPPER_SLOTS || (p->l1[slot] & 3) != 3) return -1;
    unsigned i = slot - 2;
    if (p->split_mask & (1u << i)) return 0;
    uint64_t base = (uint64_t)slot << 30;
    for (unsigned j = 0; j < 512; ++j)
        if ((page[j] & 3) != 1 || (page[j] & UINT64_C(0x0000ffffffe00000)) != base + (uint64_t)j * BLOCK) return -1;
    p->split[i] = (struct umem_policy_table){page, base, 0};
    umem_policy_add_table(p, &p->split[i]);
    p->split_mask |= 1u << i;
    return 0;
}

static uint64_t *entry_of(struct umem_policy_table *t, uint64_t chunk)
{
    if (chunk < t->base || chunk - t->base >= UMEM_GIB) return 0;
    return &t->l2[(chunk - t->base) / BLOCK];
}

/* Give the chunk's entry in every table the attribute index, break before make. */
static void set_attribute(struct umem_el1_map *p, uint64_t chunk, uint64_t attribute)
{
    /* Break: clear the valid bit of every entry; the other bits stay for the make step. */
    for (struct umem_policy_table *t = p->tables; t; t = t->next) {
        uint64_t *e = entry_of(t, chunk);
        if (e) SS_STACK_CALL(umem_cpu_ops.store, p->cpu.store)(p->cpu.ctx, e, *e & ~UINT64_C(1));
    }
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.tlbi_va_all_asids, p->cpu.tlbi_va_all_asids)(p->cpu.ctx, chunk);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, p->cpu.isb)(p->cpu.ctx);
    /* Make: the same descriptors with the new attribute index. */
    for (struct umem_policy_table *t = p->tables; t; t = t->next) {
        uint64_t *e = entry_of(t, chunk);
        if (e) SS_STACK_CALL(umem_cpu_ops.store, p->cpu.store)(p->cpu.ctx, e, (*e & ~ATTR_MASK) | attribute | 1);
    }
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, p->cpu.isb)(p->cpu.ctx);
}

int umem_policy_convert(void *ctx, uint64_t chunk, unsigned policy)
{
    struct umem_el1_map *p = ctx;
    if (!p || (chunk & (BLOCK - 1)) || policy > UMEM_NC || chunk < SLOT1_BASE ||
        chunk >= (uint64_t)(2 + UMEM_POLICY_UPPER_SLOTS) * UMEM_GIB) return -1;
    unsigned slot = (unsigned)(chunk >> 30);
    if (slot >= 2 && !(p->split_mask & (1u << (slot - 2)))) return -1;   /* an unsplit slot is one block */
    uint64_t want = (uint64_t)(policy == UMEM_NC ? 2 : 1) << 2;
    uint64_t old = (uint64_t)(policy == UMEM_NC ? 1 : 2) << 2;
    /* Every table that maps the chunk must map it as a valid block with the other attribute. */
    unsigned tables = 0;
    for (struct umem_policy_table *t = p->tables; t; t = t->next) {
        uint64_t *e = entry_of(t, chunk);
        if (!e) continue;
        if ((*e & 3) != 1 || (*e & ATTR_MASK) != old ||
            (*e & UINT64_C(0x0000ffffffe00000)) != chunk) return -1;
        ++tables;
    }
    if (!tables) return -1;
    set_attribute(p, chunk, want);
    /* Any core may fill its cache from the chunk for as long as a write-back entry maps it, so the lines are removed
     * once none does. A chunk that becomes write-back has no line: it was cleaned here when it became non-cacheable.
     * A refusal leaves both the descriptors and the ledger's policy unchanged. */
    if (policy == UMEM_NC && SS_STACK_CALL(umem_cpu_ops.dc_civac, p->cpu.dc_civac)(p->cpu.ctx, chunk, BLOCK)) {
        set_attribute(p, chunk, old);
        return -1;
    }
    return 0;
}

/* AP[2], bit 7 of a stage-1 block descriptor: 1 is read-only at every exception level that has access. */
#define AP_READ_ONLY (UINT64_C(1) << 7)
int umem_policy_protect(struct umem_el1_map *p, uint64_t base, uint64_t bytes, int writable)
{
    if (!p || !bytes || ((base | bytes) & (BLOCK - 1)) || base < SLOT1_BASE ||
        base >= (uint64_t)(2 + UMEM_POLICY_UPPER_SLOTS) * UMEM_GIB ||
        bytes > (uint64_t)(2 + UMEM_POLICY_UPPER_SLOTS) * UMEM_GIB - base)
        return -1;
    /* Every block must be mapped as a block before any entry changes. */
    unsigned changes = 0;
    for (uint64_t chunk = base; chunk < base + bytes; chunk += BLOCK) {
        unsigned slot = (unsigned)(chunk >> 30), tables = 0;
        if (slot >= 2 && !(p->split_mask & (1u << (slot - 2)))) return -1;   /* an unsplit slot is one block */
        for (struct umem_policy_table *t = p->tables; t; t = t->next) {
            uint64_t *e = entry_of(t, chunk);
            if (!e) continue;
            if ((*e & 3) != 1 || (*e & UINT64_C(0x0000ffffffe00000)) != chunk) return -1;
            ++tables;
            changes += !(*e & AP_READ_ONLY) != !!writable;
        }
        if (!tables) return -1;
    }
    if (!changes) return 0;
    /* A permission change keeps the output address, attributes and block size, so it needs no break-before-make
     * (Arm ARM D8.16.1); the invalidation makes it take effect on every core. One barrier on each side serves the
     * whole range, because a release runs under the ledger's lock. */
    for (uint64_t chunk = base; chunk < base + bytes; chunk += BLOCK)
        for (struct umem_policy_table *t = p->tables; t; t = t->next) {
            uint64_t *e = entry_of(t, chunk);
            if (e) SS_STACK_CALL(umem_cpu_ops.store, p->cpu.store)(p->cpu.ctx, e,
                                                                    writable ? *e & ~AP_READ_ONLY : *e | AP_READ_ONLY);
        }
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    for (uint64_t chunk = base; chunk < base + bytes; chunk += BLOCK)
        SS_STACK_CALL(umem_cpu_ops.tlbi_va_all_asids, p->cpu.tlbi_va_all_asids)(p->cpu.ctx, chunk);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, p->cpu.dsb_ish)(p->cpu.ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, p->cpu.isb)(p->cpu.ctx);
    return 0;
}
