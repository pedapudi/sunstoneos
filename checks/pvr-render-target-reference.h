/* Reference construction of one render target's records, for the checks that compare the live replay
 * (drivers/gpu/pvr_replay.c) and the Vulkan target sizing (drivers/gpu/pvr_render_target.c) with
 * Mesa's initializers. It is an independent derivation of the same records from the pinned drm/imagination
 * and Mesa sources and is not linked into any image. */
#ifndef SUNSTONE_CHECK_PVR_RENDER_TARGET_REFERENCE_H
#define SUNSTONE_CHECK_PVR_RENDER_TARGET_REFERENCE_H
#include "pvr_render_target.h"
#include "pvr_internal.h"
#include "a733_range.h"
#include <string.h>

#define PVR_RENDER_LOCAL_PAGES 28u
#define PVR_PM_MAX_FREELIST_PAGES ((UINT32_C(1) << 31) / 4096u)
/* Common and data records and the firmware and GPU addresses of one target. Common/free-list records are 8-byte
 * aligned; data records need 64-byte alignment and have the exact sizes of PVR_RENDER_COMMON_BYTES and
 * PVR_RENDER_DATA_BYTES. Every firmware address must belong to the MIPS heap. */
struct pvr_render_target {
    void *common, *data[2];
    uint32_t common_firmware, data_firmware[2], local_firmware, global_firmware;
    uint64_t gpu[PVR_RENDER_REGIONS];
};
#define put32 pvr_put32
#define put64 pvr_put64
static int pvr_render_target_require(const struct pvr_render_profile *p, struct pvr_render_requirements *out)
{
    if (!a733_span_excl_nonempty(p, sizeof(*p)) || !a733_span_excl_nonempty(out, sizeof(*out)) ||
        !a733_extents_disjoint_prechecked((uintptr_t)p, sizeof(*p), (uintptr_t)out, sizeof(*out)) ||
        !p->width || !p->height || p->width > 8192 || p->height > 8192 ||
        p->global_maximum_pages < 28 || p->global_maximum_pages > PVR_PM_MAX_FREELIST_PAGES || (p->global_maximum_pages & 3)) return 0;
    return pvr_render_target_sizes(p->width, p->height, p->global_maximum_pages + PVR_RENDER_LOCAL_PAGES, out);
}

static int pvr_render_target_build(const struct pvr_render_profile *p, const struct pvr_render_target *t)
{
    struct pvr_render_requirements r;
    if (!a733_span_excl_nonempty(t, sizeof(*t)) || !pvr_render_target_require(p, &r)) return 0;
    const void *cpu[] = {t->common, t->data[0], t->data[1]};
    const uint32_t n[] = {88, 384, 384, 64, 64};
    const uint32_t va[] = {t->common_firmware, t->data_firmware[0], t->data_firmware[1],
                          t->local_firmware, t->global_firmware};
    for (unsigned i = 0; i < 5; ++i) {
        if ((va[i] & ((i == 1 || i == 2) ? 63u : 7u)) || va[i] < 0xc0000000u || va[i] > 0xc1000000u - n[i]) return 0;
        for (unsigned j = 0; j < i; ++j) if (va[i] < va[j] + n[j] && va[j] < va[i] + n[i]) return 0;
        if (i < 3) {
            if (!a733_span_excl_nonempty(cpu[i], n[i]) || ((uintptr_t)cpu[i] & (i ? 63 : 7)) ||
                !a733_extents_disjoint_prechecked((uintptr_t)cpu[i], n[i], (uintptr_t)p, sizeof(*p)) ||
                !a733_extents_disjoint_prechecked((uintptr_t)cpu[i], n[i], (uintptr_t)t, sizeof(*t))) return 0;
            for (unsigned j = 0; j < i; ++j) if (!a733_extents_disjoint_prechecked((uintptr_t)cpu[i], n[i], (uintptr_t)cpu[j], n[j])) return 0;
        }
    }
    for (unsigned i = 0; i < PVR_RENDER_REGIONS; ++i) {
        if (!t->gpu[i] || (t->gpu[i] & 4095) || t->gpu[i] > (UINT64_C(1) << 40) - r.allocation[i]) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (t->gpu[i] < t->gpu[j] + r.allocation[j] && t->gpu[j] < t->gpu[i] + r.allocation[i]) return 0;
    }
    unsigned char common[88] = {0}, data[2][384] = {{0}};
    put32(common + 4, (p->width - 1) | (p->height - 1) << 16);
    put64(common + 8, 0x88); put64(common + 16, 0x88);
    put32(common + 28, r.bytes[PVR_RENDER_TPC]);
    put32(common + 32, r.tile_max_x | r.tile_max_y << 12);
    put32(common + 36, r.macro_x * r.macro_y);
    put32(common + 44, r.macro_x << 18); put32(common + 48, r.macro_y << 18);
    /* ISP merge fields are zero for RogueXE with 16-pixel tiles. */
    put32(common + 76, r.region_headers); put32(common + 80, r.macro_x << 16 | r.macro_y);
    for (unsigned i = 0; i < 2; ++i) {
        put64(data[i], t->gpu[PVR_RENDER_MLIST0 + i]); put32(data[i] + 164, t->common_firmware);
        put32(data[i] + 176, t->local_firmware); put32(data[i] + 180, t->global_firmware);
        put64(data[i] + 200, t->gpu[PVR_RENDER_VHEAP]); put32(data[i] + 232, 1);
        put64(data[i] + 240, t->gpu[PVR_RENDER_TPC]);
        put64(data[i] + 256, t->gpu[PVR_RENDER_REGION0 + i]);
    }
    memcpy(t->common, common, sizeof(common));
    for (unsigned i = 0; i < 2; ++i) memcpy(t->data[i], data[i], sizeof(data[i]));
    return 1;
}
#undef put32
#undef put64
#endif
