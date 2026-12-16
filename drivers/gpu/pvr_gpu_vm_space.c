/* SPDX-License-Identifier: MIT
 * A GPU address space edited range by range, as drm/imagination's pvr_vm_map
 * and pvr_vm_unmap edit a context's page tables (pvr_vm.c, pvr_mmu.c). The
 * table formats are those of pvr_gpu_vm_build (drivers/gpu/pvr_gpu_vm.c).
 * Copyright (c) 2023 Imagination Technologies Ltd. for the semantics adapted
 * from pvr_mmu.c; see LICENSE.pvr for retained terms.
 */
#include "pvr_gpu_vm.h"
#include "pvr_internal.h"
#include <string.h>

#define VA_LIMIT (UINT64_C(1) << 40)
#define PA_LIMIT (UINT64_C(1) << 36)
#define TABLE_BYTES 4096u
#define REGION (UINT64_C(1) << 21)

static int size_code(uint32_t shift)
{
    switch (shift) {
    case 12: return 0; case 14: return 1; case 16: return 2;
    /* BRN 71317 on the pinned A733 BVNC excludes larger data pages. */
    case 18: return 3;
    default: return -1;
    }
}
static uint64_t leaf_flags(uint32_t f)
{
    return ((uint64_t)(f & 7) << 1) | (f & PVR_GPU_VM_FW_PROTECT ? UINT64_C(1) << 62 : 0) | 1;
}
static unsigned char *page(const struct pvr_gpu_vm_space *s, uint64_t physical)
{ return s->pages.cpu(s->pages.ctx, physical); }

/* The directory entry of the region that holds address, or 0 when its catalogue entry is invalid. */
static unsigned char *directory_entry(const struct pvr_gpu_vm_space *s, uint64_t address)
{
    uint32_t c = pvr_get32(page(s, s->root) + (address >> 30) * 4);
    return c & 1 ? page(s, (uint64_t)(c >> 1 << 1) << 8) + ((address >> 21) & 511) * 8 : NULL;
}
/* The leaf entry of address, and the region's page shift, or 0 when no leaf table maps the region. */
static unsigned char *leaf_entry(const struct pvr_gpu_vm_space *s, uint64_t address, uint32_t *shift)
{
    const unsigned char *d = directory_entry(s, address);
    if (!d || !(pvr_get64(d) & 1)) return NULL;
    const uint64_t e = pvr_get64(d);
    *shift = 12 + 2 * (uint32_t)((e >> 1) & 3);
    return page(s, e & ~(uint64_t)(TABLE_BYTES - 1)) + ((address & (REGION - 1)) >> *shift) * 8;
}
static int leaf_empty(const struct pvr_gpu_vm_space *s, const unsigned char *d)
{
    const unsigned char *leaf = page(s, pvr_get64(d) & ~(uint64_t)(TABLE_BYTES - 1));
    for (unsigned i = 0; i < TABLE_BYTES; i += 8) if (pvr_get64(leaf + i) & 1) return 0;
    return 1;
}
static uint64_t new_table(struct pvr_gpu_vm_space *s)
{
    const uint64_t p = s->pages.get(s->pages.ctx);
    if (!pvr_phys_page36_valid(p)) return 0;
    unsigned char *cpu = page(s, p);
    memset(cpu, 0, TABLE_BYTES);
    if (!s->pages.publish(s->pages.ctx, cpu, TABLE_BYTES)) return 0;
    ++s->table_pages;
    return p;
}
static int put_published(struct pvr_gpu_vm_space *s, unsigned char *at, uint64_t value, unsigned bytes)
{
    pvr_putn(at, value, bytes);
    return s->pages.publish(s->pages.ctx, at, bytes);
}

int pvr_gpu_vm_space_init(struct pvr_gpu_vm_space *s, const struct pvr_gpu_vm_pages *pages,
                          void *context, size_t context_bytes)
{
    if (!s || !pages || !pages->get || !pages->cpu || !pages->publish ||
        context_bytes != PVR_GPU_VM_CONTEXT_BYTES || !a733_span_excl_nonempty(context, context_bytes)) return 0;
    *s = (struct pvr_gpu_vm_space){.pages = *pages};
    if (!(s->root = new_table(s))) return 0;
    memset(context, 0, PVR_GPU_VM_CONTEXT_BYTES);
    pvr_put64(context, s->root);
    pvr_put32((unsigned char *)context + 8, UINT32_MAX);
    return 1;
}

/* Every page of the span must be unmapped and lie in a region whose leaf table, if any, has the span's page size or
 * maps nothing. The check runs before any write, so a refusal leaves the tables as they were; table pages that a
 * refused provider call follows stay linked and empty. */
int pvr_gpu_vm_map(struct pvr_gpu_vm_space *s, const struct pvr_gpu_mapping *m)
{
    if (!s || !s->root || !m) return 0;
    const int code = size_code(m->page_shift);
    const uint64_t step = UINT64_C(1) << (m->page_shift & 63);
    if (code < 0 || !m->bytes || ((m->address | m->physical | m->bytes) & (step - 1)) ||
        m->address >= VA_LIMIT || m->bytes > VA_LIMIT - m->address || !pvr_phys_page36_valid(m->physical) ||
        m->bytes > PA_LIMIT - m->physical || (m->flags & ~15u)) return 0;
    for (uint64_t off = 0; off < m->bytes; off += step) {
        const unsigned char *d = directory_entry(s, m->address + off);
        if (!d || !(pvr_get64(d) & 1)) continue;
        uint32_t shift;
        const unsigned char *e = leaf_entry(s, m->address + off, &shift);
        if (shift != m->page_shift ? !leaf_empty(s, d) : (pvr_get64(e) & 1)) return 0;
    }
    /* Link the missing tables first: a provider that runs out leaves only empty tables linked, and no page mapped. */
    for (uint64_t off = 0; off < m->bytes; off += step) {
        const uint64_t address = m->address + off;
        unsigned char *c = page(s, s->root) + (address >> 30) * 4;
        if (!(pvr_get32(c) & 1)) {
            const uint64_t t = new_table(s);
            if (!t || !put_published(s, c, (t >> 8) | 1, 4)) return 0;
        }
        unsigned char *d = directory_entry(s, address);
        if (!(pvr_get64(d) & 1)) {
            const uint64_t t = new_table(s);
            if (!t || !put_published(s, d, t | ((uint64_t)code << 1) | 1, 8)) return 0;
        }
    }
    for (uint64_t off = 0; off < m->bytes; off += step) {
        const uint64_t address = m->address + off;
        unsigned char *d = directory_entry(s, address);
        const uint64_t de = pvr_get64(d);
        if (((de >> 1) & 3) != (uint64_t)code && !put_published(s, d, (de & ~(uint64_t)6) | ((uint64_t)code << 1), 8))
            return 0;
        uint32_t shift;
        unsigned char *e = leaf_entry(s, address, &shift);
        if (!put_published(s, e, (m->physical + off) | leaf_flags(m->flags), 8)) return 0;
    }
    return 1;
}

/* Every page of [address, address + bytes) must be mapped, at a page size whose pages the range covers whole. */
int pvr_gpu_vm_unmap(struct pvr_gpu_vm_space *s, uint64_t address, uint64_t bytes)
{
    if (!s || !s->root || !bytes || (address & 4095) || (bytes & 4095) || address >= VA_LIMIT ||
        bytes > VA_LIMIT - address) return 0;
    for (int write = 0; write < 2; ++write)
        for (uint64_t at = address; at < address + bytes;) {
            uint32_t shift;
            unsigned char *e = leaf_entry(s, at, &shift);
            if (!e) return 0;
            const uint64_t step = UINT64_C(1) << shift;
            if (!write && (!(pvr_get64(e) & 1) || (at & (step - 1)) || address + bytes - at < step)) return 0;
            if (write && !put_published(s, e, 0, 8)) return 0;
            at += step;
        }
    return 1;
}

int pvr_gpu_vm_translate(const struct pvr_gpu_vm_space *s, uint64_t address, uint64_t *entry)
{
    uint32_t shift;
    const unsigned char *e = s && s->root && address < VA_LIMIT ? leaf_entry(s, address, &shift) : NULL;
    if (!e || !(pvr_get64(e) & 1)) return 0;
    if (entry) *entry = pvr_get64(e);
    return 1;
}
