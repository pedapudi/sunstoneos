/* SPDX-License-Identifier: MIT
 * MIPS mapping and boot semantics adapted from pvr_vm_mips.c, pvr_fw_mips.c,
 * pvr_rogue_mips.h, pvr_rogue_cr_defs.h and pvr_device_info.c.
 * Copyright (c) 2023 Imagination Technologies Ltd. See LICENSE.pvr.
 */
#include "pvr_mips.h"
#include "pvr_internal.h"
#include <string.h>

#define HEAP_BASE PVR_FW_HEAP_BASE
#define HEAP_BYTES UINT32_C(0x01000000)
#define PAGE PVR_MIPS_PAGE_BYTES

static struct pvr_mips_object mapping(const struct pvr_fw_plan *p,
                                      const struct pvr_mips_buffer *b,
                                      const struct pvr_mips_object *objects, size_t i)
{
    if (i >= 2) return objects[i - 2];
    return (struct pvr_mips_object){b[i].pages, b[i].page_count,
        i ? p->layouts[3].address : HEAP_BASE, PVR_MIPS_UNCACHED};
}

static int outputs_separate(const struct pvr_fw_buffer outputs[4],
                             const void *input, size_t bytes)
{
    if (!a733_span_excl_nonempty(input, bytes)) return 0;
    for (unsigned i = 0; i < 4; ++i)
        if (!a733_extents_disjoint_prechecked((uintptr_t)outputs[i].cpu, outputs[i].bytes, (uintptr_t)input, bytes)) return 0;
    return 1;
}

int pvr_mips_prepare(const void *image, size_t bytes,
                     const struct pvr_mips_buffer b[3],
                     const struct pvr_mips_object *objects, size_t count,
                     struct pvr_mips_boot *boot)
{
    struct pvr_fw_plan p;
    if (!a733_span_excl_nonempty(b, 3 * sizeof(*b)) || count > PVR_MIPS_MAX_OBJECTS ||
        (count && !a733_span_excl_nonempty(objects, count * sizeof(*objects))) ||
        !a733_span_excl_nonempty(boot, sizeof(*boot)) ||
        !pvr_fw_requirements(image, bytes, PVR_FW_A733_BVNC, &p) ||
        !pvr_fw_parse_device_info(image, &p, 0, NULL)) return 0;

    /* These sections have architectural addresses; they are not arbitrary ELF
     * destinations. Main code/data must start at their allocation origins.
     */
    if (p.layouts[0].address != HEAP_BASE || p.layouts[0].allocation_offset ||
        p.layouts[3].allocation_offset || p.layouts[1].address != 0x9fc02000 ||
        p.layouts[2].address != 0xbfc00000 || p.layouts[4].address != 0xbfc01000 ||
        p.layouts[5].address != 0xcf600000 || p.entry != 0xbfc00001) return 0;
    const unsigned special[] = {1, 2, 4, 5};
    for (unsigned i = 0; i < 4; ++i)
        if (p.layouts[special[i]].allocation_bytes != PAGE) return 0;

    struct pvr_fw_buffer out[4] = {b[0].storage, b[1].storage, b[2].storage,
                                   {boot, sizeof(*boot)}};
    for (unsigned i = 0; i < 4; ++i) {
        if (!a733_span_excl_nonempty(out[i].cpu, out[i].bytes)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (!a733_extents_disjoint_prechecked((uintptr_t)out[i].cpu, out[i].bytes, (uintptr_t)out[j].cpu, out[j].bytes)) return 0;
    }
    if (!outputs_separate(out, image, bytes) ||
        !outputs_separate(out, b, 3 * sizeof(*b)) ||
        (count && !outputs_separate(out, objects, count * sizeof(*objects)))) return 0;
    for (unsigned i = 0; i < 3; ++i) {
        size_t size = i == 2 ? PVR_MIPS_TABLE_BYTES : p.allocation_bytes[i];
        if (b[i].storage.bytes != size || b[i].page_count != size / PAGE ||
            !outputs_separate(out, b[i].pages, b[i].page_count * sizeof(uint64_t))) return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!objects[i].page_count || objects[i].page_count > HEAP_BYTES / PAGE ||
            !outputs_separate(out, objects[i].pages,
                              objects[i].page_count * sizeof(uint64_t))) return 0;
    }

    /* Validate virtual ownership before writing any table or firmware byte. */
    uint32_t mapped = 0;
    for (size_t i = 0; i < count + 2; ++i) {
        struct pvr_mips_object m = mapping(&p, b, objects, i);
        uint64_t size = (uint64_t)m.page_count * PAGE;
        if (m.address < HEAP_BASE || m.address & (PAGE - 1) ||
            (uint64_t)m.address + size > (uint64_t)HEAP_BASE + HEAP_BYTES ||
            (m.cache_policy != PVR_MIPS_UNCACHED && m.cache_policy != PVR_MIPS_WRITE_THROUGH))
            return 0;
        mapped += m.page_count;
        if (mapped > HEAP_BYTES / PAGE) return 0;
        for (size_t j = 0; j < i; ++j) {
            struct pvr_mips_object other = mapping(&p, b, objects, j);
            if (a733_extents_overlap_prechecked(m.address, size, other.address, (uint64_t)other.page_count * PAGE))
                return 0;
        }
    }
    /* Include table backing in physical ownership checks. Allocation size is
     * bounded by 4096 mapped pages plus four table pages. No scratch heap.
     */
    for (size_t i = 0; i < count + 3; ++i) {
        struct pvr_mips_object m = i == count + 2 ?
            (struct pvr_mips_object){b[2].pages, 4, 0, 0} : mapping(&p, b, objects, i);
        for (uint32_t page = 0; page < m.page_count; ++page) {
            uint64_t address = m.pages[page];
            if (!pvr_phys_page36_valid(address)) return 0;
            for (size_t j = 0; j <= i; ++j) {
                struct pvr_mips_object other = j == count + 2 ?
                    (struct pvr_mips_object){b[2].pages, 4, 0, 0} : mapping(&p, b, objects, j);
                uint32_t end = j == i ? page : other.page_count;
                for (uint32_t k = 0; k < end; ++k)
                    if (address == other.pages[k]) return 0;
            }
        }
    }

    uint64_t boot_code = b[0].pages[p.layouts[2].allocation_offset / PAGE];
    uint64_t exceptions = b[0].pages[p.layouts[1].allocation_offset / PAGE];
    uint64_t boot_data = b[1].pages[p.layouts[4].allocation_offset / PAGE];
    uint64_t stack = b[1].pages[p.layouts[5].allocation_offset / PAGE];
    struct pvr_mips_boot result = {36, PVR_MIPS_WRITES, {
        {0x0810, 4, 0x1cf80}, /* Register window and microMIPS boot ISA. */
        {0x0818, 8, 0x1fc00001}, {0x0820, 8, boot_code | 12},
        {0x0858, 8, 1},          {0x0860, 8, boot_code | 12}, /* BRN 63553. */
        {0x0828, 8, 0x1fc01001}, {0x0830, 8, boot_data | 12},
        {0x0838, 8, 0x1fc02001}, {0x0840, 8, exceptions | 12},
        {0x0b50, 8, 0}, {0x08c8, 4, 0}
    }};
    struct pvr_fw_buffer staging[2] = {b[0].storage, b[1].storage};
    if (!pvr_fw_stage(image, bytes, PVR_FW_A733_BVNC, staging)) return 0;
    /* All remaining operations are infallible under the ownership contract. */
    unsigned char *table = b[2].storage.cpu;
    memset(table, 0, PVR_MIPS_TABLE_BYTES);
    for (size_t i = 0; i < count + 2; ++i) {
        struct pvr_mips_object m = mapping(&p, b, objects, i);
        uint32_t entry = (m.address - HEAP_BASE) / PAGE;
        for (uint32_t page = 0; page < m.page_count; ++page)
            pvr_put32(table + 4 * (entry + page), (uint32_t)((m.pages[page] >> 6) | (m.cache_policy << 3) | 7));
    }
    unsigned char *config = (unsigned char *)b[1].storage.cpu + p.layouts[4].allocation_offset;
    pvr_put64(config, stack);
    pvr_put64(config + 8, 0x01800000); /* A733 GPU register resource. */
    for (unsigned i = 0; i < 4; ++i) pvr_put64(config + 16 + i * 8, b[2].pages[i]);
    pvr_put32(config + 48, 12);
    pvr_put32(config + 52, 4);
    pvr_put64(config + 56, 0);
    *boot = result;
    return 1;
}

int pvr_mips_unmap_stopped(const struct pvr_mips_buffer *table,
    const struct pvr_mips_object *objects,size_t count)
{
    if(!a733_span_excl_nonempty(table,sizeof(*table)) ||
       !a733_span_excl_nonempty(table->storage.cpu,PVR_MIPS_TABLE_BYTES) ||
       table->storage.bytes!=PVR_MIPS_TABLE_BYTES || !count || count>PVR_MIPS_MAX_OBJECTS ||
       !a733_span_excl_nonempty(objects,count*sizeof(*objects)) ||
       !a733_extents_disjoint_prechecked((uintptr_t)table->storage.cpu,PVR_MIPS_TABLE_BYTES,(uintptr_t)table,sizeof(*table)) ||
       !a733_extents_disjoint_prechecked((uintptr_t)table->storage.cpu,PVR_MIPS_TABLE_BYTES,(uintptr_t)objects,count*sizeof(*objects)))return 0;
    unsigned char *bytes=table->storage.cpu;
    for(size_t i=0;i<count;++i) {
        const struct pvr_mips_object *o=objects+i;
        if(!o->page_count || o->page_count>PVR_MIPS_TABLE_BYTES/4 ||
           !a733_span_excl_nonempty(o->pages,o->page_count*sizeof(*o->pages)) ||
           !a733_extents_disjoint_prechecked((uintptr_t)table->storage.cpu,PVR_MIPS_TABLE_BYTES,(uintptr_t)o->pages,o->page_count*sizeof(*o->pages)) ||
           (o->cache_policy!=PVR_MIPS_UNCACHED && o->cache_policy!=PVR_MIPS_WRITE_THROUGH) ||
           o->address<UINT32_C(0xc0000000) ||
           (o->address&4095) || (uint64_t)o->address+(uint64_t)o->page_count*4096>UINT64_C(0xc1000000))return 0;
        uint32_t first=(o->address-UINT32_C(0xc0000000))/4096;
        for(unsigned p=0;p<o->page_count;++p) {
            uint32_t value = pvr_get32(bytes + 4 * (first + p));
            if (!pvr_phys_page36_valid(o->pages[p]) || value != ((o->pages[p] >> 6) | (o->cache_policy << 3) | 7)) return 0;
        }
        for(size_t j=0;j<i;++j)if((uint64_t)o->address<(uint64_t)objects[j].address+objects[j].page_count*4096u &&
            (uint64_t)objects[j].address<(uint64_t)o->address+o->page_count*4096u)return 0;
    }
    for(size_t i=0;i<count;++i)memset(bytes+4*((objects[i].address-UINT32_C(0xc0000000))/4096),0,objects[i].page_count*4u);
    return 1;
}
