/* SPDX-License-Identifier: MIT
 * Shared internal little-endian, physical-page, firmware-feature and
 * common-context helpers for the PowerVR BXM-4-64 MC1 driver. */
#ifndef SUNSTONE_PVR_INTERNAL_H
#define SUNSTONE_PVR_INTERNAL_H
#include "a733_range.h"
#include "pvr_firmware.h"
#include <stddef.h>
#include <stdint.h>

static inline uint16_t pvr_get16(const void *p)
{ const unsigned char *b = p; return (uint16_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8)); }
static inline uint32_t pvr_get32(const void *p)
{ const unsigned char *b = p; return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24); }
static inline uint64_t pvr_get64(const void *p)
{ const unsigned char *b = p; return (uint64_t)pvr_get32(b) | ((uint64_t)pvr_get32(b + 4) << 32); }
static inline void pvr_put16(void *p, uint16_t v)
{ unsigned char *b = p; b[0] = (unsigned char)v; b[1] = (unsigned char)(v >> 8); }
static inline void pvr_put32(void *p, uint32_t v)
{ unsigned char *b = p; b[0] = (unsigned char)v; b[1] = (unsigned char)(v >> 8); b[2] = (unsigned char)(v >> 16); b[3] = (unsigned char)(v >> 24); }
static inline void pvr_put64(void *p, uint64_t v)
{ unsigned char *b = p; pvr_put32(b, (uint32_t)v); pvr_put32(b + 4, (uint32_t)(v >> 32)); }
static inline void pvr_putn(void *p, uint64_t v, unsigned bytes)
{ unsigned char *b = p; for (unsigned i = 0; i < bytes; ++i) b[i] = (unsigned char)(v >> (8 * i)); }

/* Valid 4 KiB 36-bit PA excluding page 0 (BRN 63553) and MIPS boot alias [0x1fc00000, 0x1fc04000). */
static inline int pvr_phys_page36_valid(uint64_t p)
{ return p && !(p & 4095u) && p < (UINT64_C(1) << 36) && !(p >= UINT64_C(0x1fc00000) && p < UINT64_C(0x1fc04000)); }

#define PVR_FW_HEAP_BASE UINT32_C(0xc0000000)
#define PVR_FW_HEAP_END  UINT64_C(0xc1000000)
static inline int pvr_fw_heap_valid(uint32_t address, size_t bytes, unsigned align)
{ return !(address & (align - 1u)) && address >= PVR_FW_HEAP_BASE && (uint64_t)address + bytes <= PVR_FW_HEAP_END; }

/* The firmware assigns page_cat_base_reg_set after the first kick
 * (pvr_rogue_fwif.h, rogue_fwif_fwmemcontext). A context joining a live
 * address space checks the owner's root without reading the register. */
static inline int pvr_fw_vm_record_valid(const unsigned char *vm, uint64_t live_root)
{
    const uint64_t root = pvr_get64(vm);
    if (!pvr_phys_page36_valid(root)) return 0;
    if (live_root ? root != live_root : pvr_get32(vm + 8) != UINT32_MAX) return 0;
    for (unsigned i = 12; i < 32; ++i) if (vm[i]) return 0;
    return 1;
}
static inline void pvr_fw_common_context_fill(unsigned char *p, uint32_t control_fw,
    uint32_t ring_fw, uint32_t state_fw, uint32_t priority, uint32_t dm,
    uint32_t vm_fw, uint32_t context_id, uint32_t process_id)
{
    pvr_put32(p + 0, control_fw); pvr_put32(p + 4, ring_fw); pvr_put32(p + 24, state_fw);
    pvr_put32(p + 32, priority); pvr_put32(p + 60, dm); pvr_put32(p + 104, 30000u);
    pvr_put32(p + 136, vm_fw); pvr_put32(p + 140, context_id); pvr_put32(p + 144, process_id);
}

struct pvr_fw_device_features {
    uint64_t errata, quirks, features_lo, features_hi, slc_line_size;
    unsigned found_mask;
};
static inline int pvr_fw_bit(const unsigned char *p, unsigned i) { return (p[i / 8] >> (i % 8)) & 1; }
/* Decode firmware ABI parameter-bearing feature stream in order. */
static inline int pvr_fw_parse_device_info(const unsigned char *image, const struct pvr_fw_plan *p,
    int strict_two_words, struct pvr_fw_device_features *out)
{
    static const unsigned char values[] = {
        1, 3, 9, 10, 11, 12, 13, 14, 20, 21, 23, 24, 25, 26,
        28, 29, 30, 31, 36, 42, 43, 44, 46, 51, 52, 57, 60, 63, 66, 67, 68};
    const uint32_t *n = p->device_info_counts;
    const unsigned char *info = image + p->device_info_offset, *f = info + 48;
    if (n[0] != 1 || n[1] != 1 || !n[2] || n[2] > 2 || (strict_two_words && n[2] != 2)) return 0;
    if (n[2] == 2 && pvr_get64(f + 8) >> 7) return 0;
    uint64_t errata = pvr_get64(info + 32), quirks = pvr_get64(info + 40);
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
        if (id == 28) { if (value == 1) found |= 1u; else if (strict_two_words) return 0; }
        else if (id == 36) { if (value != 36) return 0; found |= 2u; }
        else if (id == 44) { line = value; found |= 4u; }
        else if (id == 46) { if (value == 16) found |= 8u; else if (strict_two_words) return 0; }
        else if (id == 60) { if (value == 40) found |= 16u; else if (strict_two_words) return 0; }
    }
    if (index != n[3] || !(found & 2u)) return 0;
    if (out) *out = (struct pvr_fw_device_features){
        errata, quirks, pvr_get64(f), n[2] == 2 ? pvr_get64(f + 8) : 0, line, found};
    return 1;
}
#endif
