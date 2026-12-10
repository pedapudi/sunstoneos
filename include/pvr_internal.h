/* SPDX-License-Identifier: MIT
 * Shared internal little-endian, physical-page, firmware-feature and
 * common-context helpers for the PowerVR BXM-4-64 MC1 driver.
 */
#ifndef SUNSTONE_PVR_INTERNAL_H
#define SUNSTONE_PVR_INTERNAL_H

#include "a733_range.h"
#include "pvr_firmware.h"
#include <stddef.h>
#include <stdint.h>

static inline uint16_t pvr_get16(const void *p)
{
    const unsigned char *b = p;
    return (uint16_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8));
}
static inline uint32_t pvr_get32(const void *p)
{
    const unsigned char *b = p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}
static inline uint64_t pvr_get64(const void *p)
{
    const unsigned char *b = p;
    return (uint64_t)pvr_get32(b) | ((uint64_t)pvr_get32(b + 4) << 32);
}
static inline void pvr_put16(void *p, uint16_t v)
{
    unsigned char *b = p;
    b[0] = (unsigned char)v;
    b[1] = (unsigned char)(v >> 8);
}
static inline void pvr_put32(void *p, uint32_t v)
{
    unsigned char *b = p;
    b[0] = (unsigned char)v;
    b[1] = (unsigned char)(v >> 8);
    b[2] = (unsigned char)(v >> 16);
    b[3] = (unsigned char)(v >> 24);
}
static inline void pvr_put64(void *p, uint64_t v)
{
    unsigned char *b = p;
    pvr_put32(b, (uint32_t)v);
    pvr_put32(b + 4, (uint32_t)(v >> 32));
}
static inline void pvr_putn(void *p, uint64_t v, unsigned bytes)
{
    unsigned char *b = p;
    for (unsigned i = 0; i < bytes; ++i) b[i] = (unsigned char)(v >> (8 * i));
}

/* Valid 4 KiB physical page within BXM-4-64 MC1 36-bit physical bus, excluding
 * page 0 (BRN 63553) and the 16 KiB MIPS boot alias window [0x1fc00000, 0x1fc04000). */
static inline int pvr_phys_page36_valid(uint64_t p)
{
    return p && !(p & 4095u) && p < (UINT64_C(1) << 36) &&
           !(p >= UINT64_C(0x1fc00000) && p < UINT64_C(0x1fc04000));
}

/* Firmware heap window [0xc0000000, 0xc1000000). */
#define PVR_FW_HEAP_BASE UINT32_C(0xc0000000)
#define PVR_FW_HEAP_END  UINT64_C(0xc1000000)

static inline int pvr_fw_heap_valid(uint32_t address, size_t bytes, unsigned align)
{
    return !(address & (align - 1u)) && address >= PVR_FW_HEAP_BASE &&
           (uint64_t)address + bytes <= PVR_FW_HEAP_END;
}

/* Validate a 32-byte firmware VM context record (catalogue PA + UINT32_MAX + 20 zero bytes). */
static inline int pvr_fw_vm_record_valid(const unsigned char *vm)
{
    if (!pvr_phys_page36_valid(pvr_get64(vm)) || pvr_get32(vm + 8) != UINT32_MAX) return 0;
    for (unsigned i = 12; i < 32; ++i) if (vm[i]) return 0;
    return 1;
}

/* Populate a 152-byte FWCOMMONCONTEXT header for DM 2 (GEOM), 3 (FRAG), or 4 (CDM). */
static inline void pvr_fw_common_context_fill(unsigned char *p, uint32_t control_fw,
    uint32_t ring_fw, uint32_t state_fw, uint32_t priority, uint32_t dm,
    uint32_t vm_fw, uint32_t context_id, uint32_t owner_id)
{
    pvr_put32(p + 0, control_fw);
    pvr_put32(p + 4, ring_fw);
    pvr_put32(p + 24, state_fw);
    pvr_put32(p + 32, priority);
    pvr_put32(p + 60, dm);
    pvr_put32(p + 104, 30000u); /* Firmware hardware-recovery limit in ms. */
    pvr_put32(p + 136, vm_fw);
    pvr_put32(p + 140, context_id);
    pvr_put32(p + 144, owner_id);
}

struct pvr_fw_device_features {
    uint64_t errata;
    uint64_t quirks;
    uint64_t features_lo;
    uint64_t features_hi;
    uint64_t slc_line_size;
    unsigned found_mask;
};

static inline int pvr_fw_bit(const unsigned char *p, unsigned i)
{
    return (p[i / 8] >> (i % 8)) & 1;
}

/* Decode the firmware ABI parameter-bearing feature stream in order so absent
 * earlier features cannot shift PHYS_BUS_WIDTH or SLC line size. */
static inline int pvr_fw_parse_device_info(const unsigned char *image, const struct pvr_fw_plan *p,
    int strict_two_words, struct pvr_fw_device_features *out)
{
    static const unsigned char values[] = {
        1, 3, 9, 10, 11, 12, 13, 14, 20, 21, 23, 24, 25, 26,
        28, 29, 30, 31, 36, 42, 43, 44, 46, 51, 52, 57, 60, 63, 66, 67, 68
    };
    const uint32_t *n = p->device_info_counts;
    const unsigned char *info = image + p->device_info_offset;
    const unsigned char *f = info + 48;
    if (n[0] != 1 || n[1] != 1 || !n[2] || n[2] > 2 || (strict_two_words && n[2] != 2)) return 0;
    if (n[2] == 2 && pvr_get64(f + 8) >> 7) return 0; /* 71 known feature bits. */
    uint64_t errata = pvr_get64(info + 32);
    uint64_t quirks = pvr_get64(info + 40);
    if (!(errata & (UINT64_C(1) << 9))) return 0; /* BRN 63553 required. */
    if (strict_two_words && ((errata >> 12) || (quirks >> 8))) return 0;
    const unsigned char *params = f + n[2] * 8;
    unsigned index = 0, found = 0;
    uint64_t line = 0;
    for (unsigned i = 0; i < sizeof(values); ++i) {
        unsigned id = values[i];
        if (id / 64 >= n[2] || !pvr_fw_bit(f, id)) continue;
        if (index == n[3]) return 0;
        uint64_t value = pvr_get64(params + index++ * 8);
        switch (id) {
        case 28: if (value == 1) found |= 1u; else if (strict_two_words) return 0; break;
        case 36: if (value != 36) return 0; found |= 2u; break;
        case 44: line = value; found |= 4u; break;
        case 46: if (value == 16) found |= 8u; else if (strict_two_words) return 0; break;
        case 60: if (value == 40) found |= 16u; else if (strict_two_words) return 0; break;
        }
    }
    if (index != n[3] || !(found & 2u)) return 0;
    if (out) {
        out->errata = errata;
        out->quirks = quirks;
        out->features_lo = pvr_get64(f);
        out->features_hi = n[2] == 2 ? pvr_get64(f + 8) : 0;
        out->slc_line_size = line;
        out->found_mask = found;
    }
    return 1;
}

#endif
