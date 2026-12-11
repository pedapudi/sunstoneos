/* SPDX-License-Identifier: MIT
 * HWRT, free-list and command fields follow pvr_hwrt.c, pvr_free_list.c,
 * pvr_job.c and pvr_queue.c of drm/imagination and the firmware ABI headers
 * (pvr_rogue_fwif.h, pvr_drm.h). Copyright (c) 2023 Imagination Technologies
 * Ltd. See LICENSE.pvr.
 */
#include "pvr_replay.h"
#include "pvr_internal.h"
#include "pvr_job_stream.h"
#include <string.h>

#define VA_LIMIT (UINT64_C(1) << 40)
static uint64_t page_round(uint64_t n) { return (n + PVR_REPLAY_PAGE - 1) & ~(uint64_t)(PVR_REPLAY_PAGE - 1); }
struct pvr_replay_buffer pvr_replay_buffer_at(const void *package, uint32_t i)
{
    const unsigned char *p = package;
    const unsigned char *r = p + pvr_get32(p + 12) + (size_t)i * PVR_REPLAY_RECORD_BYTES;
    return (struct pvr_replay_buffer){pvr_get64(r), pvr_get64(r + 8), pvr_get64(r + 16), pvr_get32(r + 24)};
}
/* The span [address, address + bytes) lies inside one buffer. */
static int inside(const void *package, uint32_t count, uint64_t address, uint64_t bytes)
{
    for (uint32_t i = 0; i < count; ++i) {
        struct pvr_replay_buffer b = pvr_replay_buffer_at(package, i);
        if (address >= b.address && bytes <= b.bytes && address - b.address <= b.bytes - bytes) return 1;
    }
    return 0;
}
static int free_list_valid(const void *package, uint32_t count, const struct pvr_replay_free_list *f)
{
    /* The rules of drm/imagination's free_list_create_kernel_structure, with
     * its alignment of four pages and of 16 bytes for the list. */
    return f->initial && f->initial <= f->maximum && f->grow <= f->maximum && f->threshold <= 100 &&
        !((f->initial | f->maximum | f->grow) & 3) && (f->initial < f->maximum ? f->grow != 0 : f->grow == 0) &&
        !(f->address & 15) && inside(package, count, f->address, 4 * (uint64_t)f->maximum);
}
/* The geometry and both fragment jobs name the same target. For a BXM
 * stream without extensions, the first stream word is its full length. */
static int read_job(enum pvr_job_kind kind, int partial, const unsigned char **next, const unsigned char *end,
                    void *command, size_t capacity)
{
    const unsigned char *p = *next;
    if ((size_t)(end - p) < 12) return 0;
    const uint32_t flags = pvr_get32(p), bytes = pvr_get32(p + 4);
    if (bytes > (size_t)(end - p - 4) || !!(flags & PVR_JOB_PARTIAL_RENDER) != partial ||
        !pvr_job_stream_decode(kind, flags, p + 4, bytes, command, capacity)) return 0;
    *next = p + 4 + bytes;
    return 1;
}
int pvr_replay_parse(const void *package, uint64_t bytes, struct pvr_replay_package *out)
{
    const unsigned char *p = package;
    if (!p || !out || bytes < PVR_REPLAY_HEADER_BYTES || memcmp(p, "SSVKRP01", 8)) return 0;
    const uint32_t version = pvr_get32(p + 8), header = pvr_get32(p + 12);
    if ((version != 1 && version != 2) || (version == 1 && header != 1488) ||
        header < PVR_REPLAY_HEADER_BYTES || header > bytes) return 0;
    struct pvr_replay_package r = {0};
    r.buffers = pvr_get32(p + 16); r.image_buffer = pvr_get32(p + 20); r.image_offset = pvr_get32(p + 24);
    r.row_pitch = pvr_get32(p + 28); r.width = pvr_get32(p + 32); r.height = pvr_get32(p + 36);
    if (!r.buffers || r.buffers > (bytes - header) / PVR_REPLAY_RECORD_BYTES) return 0;
    uint64_t at = page_round(header + (uint64_t)r.buffers * PVR_REPLAY_RECORD_BYTES), last = 0;
    for (uint32_t i = 0; i < r.buffers; ++i) {
        const unsigned char *q = p + header + (size_t)i * PVR_REPLAY_RECORD_BYTES;
        struct pvr_replay_buffer b = pvr_replay_buffer_at(p, i);
        /* Contents follow one another on whole pages; GPU addresses rise. */
        if (b.offset != at || !b.bytes || b.bytes > bytes || b.offset > bytes - b.bytes ||
            (b.address & (PVR_REPLAY_PAGE - 1)) || b.address >= VA_LIMIT ||
            page_round(b.bytes) > VA_LIMIT - b.address || (i && b.address < last) ||
            (b.flags & ~7u) || pvr_get32(q + 28)) return 0;
        at = b.offset + page_round(b.bytes); last = b.address + page_round(b.bytes);
    }
    if (at > page_round(bytes)) return 0;
    r.end = at;
    r.callstack = pvr_get64(p + 40);
    for (unsigned i = 0; i < PVR_REPLAY_SWITCH_WORDS; ++i) r.switch_registers[i] = pvr_get64(p + 48 + 8 * i);
    struct pvr_replay_free_list *lists[] = {&r.global, &r.local};
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned char *f = p + 232 + 24 * i;
        *lists[i] = (struct pvr_replay_free_list){pvr_get64(f), pvr_get32(f + 8), pvr_get32(f + 12),
            pvr_get32(f + 16), pvr_get32(f + 20)};
        if (!free_list_valid(p, r.buffers, lists[i])) return 0;
    }
    memcpy(r.hwrt, p + 280, sizeof(r.hwrt));
    if (version == 1) {
        memcpy(r.geometry, p + 416, sizeof(r.geometry));
        memcpy(r.partial_render, p + 528, sizeof(r.partial_render));
        memcpy(r.fragment, p + 1008, sizeof(r.fragment));
    } else {
        const unsigned char *job = p + PVR_REPLAY_HEADER_BYTES, *end = p + header;
        if (!read_job(PVR_JOB_GEOMETRY, 0, &job, end, r.geometry, sizeof(r.geometry)) ||
            !read_job(PVR_JOB_FRAGMENT, 1, &job, end, r.partial_render, sizeof(r.partial_render)) ||
            !read_job(PVR_JOB_FRAGMENT, 0, &job, end, r.fragment, sizeof(r.fragment)) || job != end) return 0;
    }
    /* The two lists of one dataset never overlap (free lists are distinct
     * objects in drm/imagination). */
    if (r.global.address < r.local.address + 4 * (uint64_t)r.local.maximum &&
        r.local.address < r.global.address + 4 * (uint64_t)r.global.maximum) return 0;
    const unsigned char *h = r.hwrt;
    const uint32_t width = pvr_get32(h + 88), height = pvr_get32(h + 92);
    if (r.image_buffer >= r.buffers || !r.width || !r.height || r.width > 8192 || r.height > 8192 ||
        width != r.width || height != r.height || pvr_get32(h + 96) != 1 || pvr_get32(h + 100) != 1 ||
        r.row_pitch < 4 * r.width || (r.row_pitch & 3) || (r.image_offset & 3)) return 0;
    struct pvr_replay_buffer image = pvr_replay_buffer_at(p, r.image_buffer);
    const uint64_t image_bytes = (uint64_t)r.row_pitch * r.height;
    if (image_bytes > image.bytes || r.image_offset > image.bytes - image_bytes ||
        !r.callstack || (r.callstack & 63) || !inside(p, r.buffers, r.callstack, 8)) return 0;
    /* The tail pointer cache, vheap table and each target's mlist and region
     * headers lie in buffers. The rtc and macrotile array are zero on this
     * core, as Mesa leaves them; drm/imagination passes all of them through. */
    if (!pvr_get32(h + 8) || !inside(p, r.buffers, pvr_get64(h), pvr_get32(h + 8))) return 0;
    const unsigned required[] = {16, 32, 48, 56, 72}, optional[] = {24, 40, 64};
    for (unsigned i = 0; i < sizeof(required) / sizeof(*required); ++i)
        if (!inside(p, r.buffers, pvr_get64(h + required[i]), 8)) return 0;
    for (unsigned i = 0; i < sizeof(optional) / sizeof(*optional); ++i)
        if (pvr_get64(h + optional[i]) && !inside(p, r.buffers, pvr_get64(h + optional[i]), 8)) return 0;
    /* The kernel's fields arrive zero from the recording. */
    if (pvr_get32(r.geometry + 4) || pvr_get64(r.geometry + 84) || pvr_get32(r.partial_render + 4) ||
        pvr_get32(r.fragment + 4)) return 0;
    *out = r; return 1;
}
void pvr_replay_hwrt(const struct pvr_replay_package *r, uint32_t common_fw, uint32_t local_fw,
    uint32_t global_fw, unsigned char common[88], unsigned char data[2][384])
{
    pvr_hwrt_records(r->hwrt, common_fw, local_fw, global_fw, common, data);
}
void pvr_hwrt_records(const unsigned char a[PVR_REPLAY_HWRT_ARGS_BYTES], uint32_t common_fw, uint32_t local_fw,
    uint32_t global_fw, unsigned char common[88], unsigned char data[2][384])
{
    const uint32_t width = pvr_get32(a + 88), height = pvr_get32(a + 92);
    /* 16 by 16 pixel tiles; parameter format 2: macrotiles of a multiple of
     * 2 x 2 tiles, aligned to a tile group (hwrt_init_common_fw_structure). */
    const uint32_t tiles_x = (width + 15) / 16, tiles_y = (height + 15) / 16;
    const uint32_t mtile_x = (tiles_x + 7) / 8 * 2, mtile_y = (tiles_y + 7) / 8 * 2;
    const uint32_t tile_max_x = (tiles_x + 1) / 2 * 2 - 1, tile_max_y = (tiles_y + 1) / 2 * 2 - 1;
    memset(common, 0, 88);
    pvr_put32(common + 4, (width - 1) | (height - 1) << 16);         /* screen_pixel_max */
    /* One sample at the pixel centre, eight sixteenths on each axis, also
     * when flipped (get_cr_multisamplectl_val). */
    pvr_put64(common + 8, 0x88); pvr_put64(common + 16, 0x88);
    pvr_put32(common + 24, pvr_get32(a + 12));                             /* tpc_stride */
    pvr_put32(common + 28, pvr_get32(a + 8));                              /* tpc_size */
    pvr_put32(common + 32, tile_max_x | tile_max_y << 12);                 /* te_screen */
    pvr_put32(common + 36, mtile_x * mtile_y);                             /* mtile_stride */
    /* teaa (40) stays zero for one sample. */
    pvr_put32(common + 44, mtile_x << 18); pvr_put32(common + 48, mtile_y << 18); /* te_mtile1, 2 */
    /* isp_merge lower x, y, upper x, y, scale x, y from the arguments, which
     * order them lower x, y, scale x, y, upper x, y. */
    pvr_put32(common + 52, pvr_get32(a + 104)); pvr_put32(common + 56, pvr_get32(a + 108));
    pvr_put32(common + 60, pvr_get32(a + 120)); pvr_put32(common + 64, pvr_get32(a + 124));
    pvr_put32(common + 68, pvr_get32(a + 112)); pvr_put32(common + 72, pvr_get32(a + 116));
    pvr_put32(common + 76, pvr_get32(a + 128));                            /* rgn_header_size */
    pvr_put32(common + 80, mtile_x << 16 | mtile_y);                       /* isp_mtile_size */
    for (unsigned i = 0; i < 2; ++i) {
        unsigned char *d = data[i];
        memset(d, 0, 384);
        pvr_put64(d, pvr_get64(a + 32 + 24 * i));                          /* pm_mlist */
        pvr_put32(d + 164, common_fw);
        pvr_put32(d + 176, local_fw); pvr_put32(d + 180, global_fw);
        pvr_put64(d + 200, pvr_get64(a + 16));                             /* vheap table */
        pvr_put32(d + 232, 1);                                             /* rta_ctl.max_rts: one layer */
        pvr_put64(d + 240, pvr_get64(a));                                  /* tail pointers */
        pvr_put64(d + 248, pvr_get64(a + 40 + 24 * i));                    /* macrotile array */
        pvr_put64(d + 256, pvr_get64(a + 48 + 24 * i));                    /* region headers */
        pvr_put64(d + 264, pvr_get64(a + 24));                             /* rtc */
    }
}
/* Ready pages are held back for growth: the threshold's share of the
 * pages, at most grow_pages, in fours (calculate_free_list_ready_pages). */
static uint32_t ready_share(const struct pvr_replay_free_list *f, uint32_t pages)
{
    uint32_t ready = (uint32_t)((uint64_t)pages * f->threshold / 100);
    if (ready > f->grow) ready = f->grow;
    return ready & ~3u;
}
void pvr_replay_free_list(const struct pvr_replay_free_list *f, uint32_t id,
    unsigned char record[PVR_REPLAY_FREE_LIST_BYTES], uint32_t *first)
{
    const uint32_t ready = ready_share(f, f->initial);
    const uint32_t current = f->initial - ready;
    memset(record, 0, PVR_REPLAY_FREE_LIST_BYTES);
    pvr_put64(record, f->address);
    pvr_put64(record + 8, (f->address + 4 * (uint64_t)(f->maximum - current)) & ~UINT64_C(15));
    pvr_put32(record + 16, current - 1);
    pvr_put32(record + 20, f->maximum); pvr_put32(record + 24, f->grow);
    pvr_put32(record + 28, current); pvr_put32(record + 40, id); pvr_put32(record + 48, ready);
    *first = f->maximum - f->initial;
}
void pvr_replay_commands(const struct pvr_replay_package *r, uint32_t hwrt, uint32_t timeline, uint32_t frame,
    unsigned char geometry[PVR_REPLAY_GEOMETRY_BYTES], unsigned char partial[PVR_REPLAY_FRAGMENT_BYTES],
    unsigned char fragment[PVR_REPLAY_FRAGMENT_BYTES])
{
    memcpy(geometry, r->geometry, PVR_REPLAY_GEOMETRY_BYTES);
    memcpy(partial, r->partial_render, PVR_REPLAY_FRAGMENT_BYTES);
    memcpy(fragment, r->fragment, PVR_REPLAY_FRAGMENT_BYTES);
    pvr_put32(geometry + 4, hwrt); pvr_put32(partial + 4, hwrt); pvr_put32(fragment + 4, hwrt);
    pvr_put32(geometry + 84, timeline); pvr_put32(geometry + 88, frame - 1);
}
uint32_t pvr_replay_grow(const struct pvr_replay_free_list *f, uint32_t firmware, uint32_t available,
    uint32_t *active, uint32_t *ready, uint32_t *start, unsigned char response[PVR_CCB_COMMAND_BYTES])
{
    /* The firmware has consumed the ready pages before it asks: all active
     * pages are current until the growth holds a share back again. */
    uint32_t delta = 0;
    *ready = 0;
    if (f->grow && *active <= f->maximum && f->grow <= f->maximum - *active && f->grow <= available) {
        /* New pages go below the ones in use (pvr_free_list_insert_node_locked). */
        *start = f->maximum - *active - f->grow;
        *active += f->grow; delta = f->grow;
        *ready = ready_share(f, *active);
    }
    memset(response, 0, PVR_CCB_COMMAND_BYTES);
    pvr_put32(response, PVR_CCB_MAGIC | 110u);
    pvr_put32(response + 8, firmware); pvr_put32(response + 12, delta);
    pvr_put32(response + 16, *active); pvr_put32(response + 20, *ready);
    return delta;
}
