/* The card's write fence (include/a733_storage_fence.h): pure functions of the partition table, the card's size and its
 * identity. checks/storage-fence.py runs them on the host against every edge. */
#include "a733_storage_fence.h"
#include "a733_storage_bounds.h"
#include <string.h>

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put64(uint8_t *p, uint64_t v) { for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i)); }

static const uint64_t headers[3] = A733_STORAGE_FENCE_HEADERS;

int a733_storage_fence_window_valid(const struct a733_storage_fence_window *w)
{
    if (!w || w->target > A733_STORAGE_FENCE_MONITOR || !w->sectors) return 0;
    const int monitor = w->target == A733_STORAGE_FENCE_MONITOR;
    const uint64_t low = monitor ? headers[A733_STORAGE_FENCE_MONITOR] + 1 : A733_STORAGE_FENCE_SLOTS_FIRST;
    const uint64_t high = monitor ? A733_STORAGE_FENCE_SLOTS_FIRST : A733_STORAGE_FENCE_FLOOR;
    return w->first >= low && w->first < high && w->sectors <= high - w->first;
}

int a733_storage_fence_partition(const uint8_t mbr[512], uint64_t card_sectors, uint64_t *first, uint64_t *sectors)
{
    if (!mbr || !first || !sectors || mbr[510] != 0x55 || mbr[511] != 0xaa) return 0;
    unsigned found = 0;
    uint64_t base = 0, count = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *e = mbr + 446 + 16 * i;
        if (e[4] == 0x0b || e[4] == 0x0c) { base = le32(e + 8); count = le32(e + 12); ++found; }
    }
    /* base and count are 32-bit fields, so their sum cannot wrap 64 bits. */
    if (found != 1 || !count || base + count > card_sectors) return 0;
    *first = base; *sectors = count;
    return 1;
}

size_t a733_storage_fence_build(const uint8_t mbr[512], uint64_t card_sectors, const uint32_t cid[4],
                                const struct a733_storage_fence_window *window, uint8_t out[A733_STORAGE_FENCE_BYTES])
{
    uint64_t first, sectors;
    if (!cid || !out || !a733_storage_fence_partition(mbr, card_sectors, &first, &sectors)) return 0;
    /* A partition that begins below the floor lies over the boot area or the slots: no part of it is writable, because a
     * volume that can write some of its sectors and not others cannot keep itself consistent. */
    if (first < A733_STORAGE_FENCE_FLOOR) return 0;
    if (window && !a733_storage_fence_window_valid(window)) return 0;
    const uint32_t ranges = window ? 3u : 1u;
    memset(out, 0, A733_STORAGE_FENCE_BYTES);
    memcpy(out, A733_BOUNDS_MAGIC_SCRATCH, 8);
    out[8] = (uint8_t)ranges;                      /* write ranges, little-endian u32; no backup ranges, a zero digest */
    uint8_t *p = out + 48;
    if (window) {
        put64(p, headers[window->target]); put64(p + 8, 1); p += 16;
        put64(p, window->first); put64(p + 8, window->sectors); p += 16;
    }
    put64(p, first); put64(p + 8, sectors); p += 16;
    for (unsigned i = 0; i < 4; ++i) { p[4 * i] = (uint8_t)(cid[i] >> 24); p[4 * i + 1] = (uint8_t)(cid[i] >> 16); p[4 * i + 2] = (uint8_t)(cid[i] >> 8); p[4 * i + 3] = (uint8_t)cid[i]; }
    return (size_t)(p + 16 - out);
}
