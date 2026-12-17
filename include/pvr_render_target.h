#ifndef SUNSTONE_PVR_RENDER_TARGET_H
#define SUNSTONE_PVR_RENDER_TARGET_H
#include <stddef.h>
#include <stdint.h>

#define PVR_RENDER_COMMON_BYTES 88u
#define PVR_RENDER_DATA_BYTES 384u
#define PVR_RENDER_DATA_COUNT 2u
/* A733 BVNC 36.56.104.183, one sample/layer, parameter format 2. Dimensions
 * cover 1..8192 pixels. Multisampling/layers require a separate real profile.
 * Sizes describe tile/parameter backing, not an RGBA output or command stream. */
struct pvr_render_profile { uint32_t width, height, global_maximum_pages; };
enum pvr_render_region { PVR_RENDER_VHEAP, PVR_RENDER_TPC,
    PVR_RENDER_MLIST0, PVR_RENDER_MLIST1, PVR_RENDER_REGION0, PVR_RENDER_REGION1,
    PVR_RENDER_REGIONS };
struct pvr_render_requirements {
    uint32_t bytes[PVR_RENDER_REGIONS], allocation[PVR_RENDER_REGIONS];
    uint32_t payload_bytes, macro_x, macro_y, tile_max_x, tile_max_y, region_headers;
};
/* Per-buffer byte counts for a Mesa dataset with these two free lists' total maximum page count. */
int pvr_render_target_sizes(uint32_t width, uint32_t height, uint64_t pages, struct pvr_render_requirements *);
#endif
