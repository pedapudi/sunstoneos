/* Host check of the card's write fence (drivers/storage/a733_storage_fence.c) through the bounds object that the SD
 * write path consults (drivers/storage/a733_storage_bounds.c): what the fence admits is exactly what a write command
 * may touch. Every case builds the fence from a partition table, as the SD0 owner does (apps/os/sd_owner.c
 * fence_build), binds it as apps/os/large_sd.c hw_fence does, and probes the edges with a733_storage_bounds_allows. */
#include "a733_storage_bounds.h"
#include "a733_storage_fence.h"
#include "sunstone_storage.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define FLOOR A733_STORAGE_FENCE_FLOOR
#define CARD UINT64_C(61067264)                    /* a 31.1 GB card's sectors */
static const uint32_t cid[4] = {0x27504853u, 0x44333247u, 0x12000002u, 0x9d014c47u};
static const uint32_t other[4] = {0x6d4a7f01u, 0x53443634u, 0x47200062u, 0x00a6832eu};

static void put32(uint8_t *p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i)); }
static void table(uint8_t m[512], unsigned entry, uint8_t type, uint32_t first, uint32_t sectors)
{
    m[446 + 16 * entry + 4] = type;
    put32(m + 446 + 16 * entry + 8, first); put32(m + 446 + 16 * entry + 12, sectors);
    m[510] = 0x55; m[511] = 0xaa;
}
/* Build and bind; 1 when the card got a fence. */
static int fence(struct a733_storage_bounds *b, uint8_t blob[A733_STORAGE_FENCE_BYTES], const uint8_t m[512], uint64_t card,
                 const struct a733_storage_fence_window *w)
{
    memset(b, 0, sizeof *b);
    size_t n = a733_storage_fence_build(m, card, cid, w, blob);
    if (!n) return 0;
    assert(n <= A733_STORAGE_FENCE_BYTES);
    assert(a733_storage_bounds_parse(b, blob, n) && a733_storage_bounds_verify(b, NULL, NULL));
    assert(a733_storage_bounds_card_is(b, cid) && !a733_storage_bounds_card_is(b, other));
    return 1;
}
/* Nothing below `first` or at or past `end` is writable, in any length, and everything inside is. */
static void edges(const struct a733_storage_bounds *b, uint64_t first, uint64_t end)
{
    assert(a733_storage_bounds_allows(b, first, 1) && a733_storage_bounds_allows(b, end - 1, 1));
    assert(a733_storage_bounds_allows(b, first, end - first));
    assert(!a733_storage_bounds_allows(b, first - 1, 1) && !a733_storage_bounds_allows(b, first - 1, 2));
    assert(!a733_storage_bounds_allows(b, end, 1) && !a733_storage_bounds_allows(b, end - 1, 2));
    assert(!a733_storage_bounds_allows(b, first, end - first + 1) && !a733_storage_bounds_allows(b, first, 0));
    /* The boot area: the table, boot0, both slot headers, TOC1, the slots' payloads up to the floor. */
    static const uint64_t boot[] = {0, 16, 256, 2048, 8192, 16384, 24496, 32800, 40960, 49152, 65536, 98304, 139263};
    for (unsigned i = 0; i < sizeof boot / sizeof boot[0]; ++i)
        if (boot[i] < first) assert(!a733_storage_bounds_allows(b, boot[i], 1));
    /* A range that wraps or spans from the boot area into the partition. */
    assert(!a733_storage_bounds_allows(b, UINT64_MAX, 2) && !a733_storage_bounds_allows(b, 0, end));
}

int main(void)
{
    struct a733_storage_bounds b;
    uint8_t blob[A733_STORAGE_FENCE_BYTES], m[512];
    uint64_t first, sectors;
    _Static_assert(A733_STORAGE_FENCE_FLOOR == 139264, "the card layout");
    assert(SS_CARD_SLOT_A == A733_STORAGE_FENCE_SLOT_A &&
           SS_CARD_SLOT_B == A733_STORAGE_FENCE_SLOT_B && SS_CARD_MONITOR == A733_STORAGE_FENCE_MONITOR);

    /* The cards' layout: one FAT32 partition from the floor to the card's end. */
    memset(m, 0, sizeof m); table(m, 0, 0x0c, (uint32_t)FLOOR, (uint32_t)(CARD - FLOOR));
    assert(a733_storage_fence_partition(m, CARD, &first, &sectors) && first == FLOOR && sectors == CARD - FLOOR);
    assert(fence(&b, blob, m, CARD, NULL) && b.writes == 1);
    edges(&b, FLOOR, CARD);
    /* The object refuses a fence blob that changed after it was bound, so a stray store cannot widen it. */
    blob[48] ^= 1; assert(!a733_storage_bounds_allows(&b, FLOOR, 1)); blob[48] ^= 1; assert(a733_storage_bounds_allows(&b, FLOOR, 1));

    /* A partition above the floor, in another entry, type 0x0b. */
    memset(m, 0, sizeof m); table(m, 2, 0x0b, 200000, 1000000);
    assert(fence(&b, blob, m, CARD, NULL));
    edges(&b, 200000, 1200000);
    assert(!a733_storage_bounds_allows(&b, FLOOR, 1));       /* between the floor and the partition: not the volume's */

    /* A partition that begins one sector below the floor, at the old 2048 and at 0: no fence, the card is read-only. */
    static const uint32_t low[] = {(uint32_t)FLOOR - 1, 2048, 40960, 1};
    for (unsigned i = 0; i < 4; ++i) {
        memset(m, 0, sizeof m); table(m, 0, 0x0c, low[i], 1000000);
        assert(a733_storage_fence_partition(m, CARD, &first, &sectors) && !fence(&b, blob, m, CARD, NULL));
        assert(!a733_storage_bounds_allows(&b, FLOOR, 1) && !a733_storage_bounds_allows(&b, low[i], 1));
    }
    /* No table signature; no entry; an entry of another type; two FAT32 entries; an empty one: no fence. */
    memset(m, 0, sizeof m); table(m, 0, 0x0c, (uint32_t)FLOOR, 1000); m[511] = 0; assert(!fence(&b, blob, m, CARD, NULL));
    memset(m, 0, sizeof m); m[510] = 0x55; m[511] = 0xaa; assert(!fence(&b, blob, m, CARD, NULL));
    static const uint8_t types[] = {0x07, 0x83, 0x0e, 0x06, 0xee, 0x00};
    for (unsigned i = 0; i < sizeof types; ++i) {
        memset(m, 0, sizeof m); table(m, 0, types[i], (uint32_t)FLOOR, 1000); assert(!fence(&b, blob, m, CARD, NULL));
    }
    memset(m, 0, sizeof m); table(m, 0, 0x0c, (uint32_t)FLOOR, 1000); table(m, 1, 0x0c, 300000, 1000); assert(!fence(&b, blob, m, CARD, NULL));
    memset(m, 0, sizeof m); table(m, 0, 0x0c, (uint32_t)FLOOR, 0); assert(!fence(&b, blob, m, CARD, NULL));
    /* A partition that ends one sector past the card: no fence; one that ends at the card's last sector: a fence. */
    memset(m, 0, sizeof m); table(m, 0, 0x0c, (uint32_t)FLOOR, (uint32_t)(CARD - FLOOR + 1)); assert(!fence(&b, blob, m, CARD, NULL));
    memset(m, 0, sizeof m); table(m, 0, 0x0c, 0xfffffff0u, 0x20); assert(!fence(&b, blob, m, CARD, NULL));
    memset(m, 0, sizeof m); table(m, 0, 0x0c, (uint32_t)FLOOR, (uint32_t)(CARD - FLOOR)); assert(fence(&b, blob, m, CARD, NULL));
    /* An unbound object admits nothing. */
    struct a733_storage_bounds empty = {0};
    assert(!a733_storage_bounds_allows(&empty, FLOOR, 1) && !a733_storage_bounds_allows(NULL, FLOOR, 1));

    /* A boot update of slot B: its header and its payload extent open beside the partition, and nothing else does. */
    uint8_t open[A733_STORAGE_FENCE_BYTES], shut[A733_STORAGE_FENCE_BYTES];
    const struct a733_storage_fence_window w = {1, 90112, 49152, 8192};
    size_t n = a733_storage_fence_build(m, CARD, cid, &w, open);
    assert(n == A733_STORAGE_FENCE_BYTES && a733_storage_bounds_renew(&b, open, n) && b.writes == 3);
    assert(a733_storage_bounds_allows(&b, 16384, 1) && !a733_storage_bounds_allows(&b, 16383, 1) && !a733_storage_bounds_allows(&b, 16385, 1) &&
           !a733_storage_bounds_allows(&b, 16384, 2));
    assert(!a733_storage_bounds_allows(&b, 8192, 1));                     /* slot A's header stays shut */
    assert(a733_storage_bounds_allows(&b, 90112, 49152) && a733_storage_bounds_allows(&b, 139263, 1) && !a733_storage_bounds_allows(&b, 90111, 1) &&
           !a733_storage_bounds_allows(&b, 139263, 2));                   /* the payload does not run on into the partition */
    assert(!a733_storage_bounds_allows(&b, 0, 1) && !a733_storage_bounds_allows(&b, 16, 1) && !a733_storage_bounds_allows(&b, 32800, 1) &&
           !a733_storage_bounds_allows(&b, 40960, 1));
    assert(a733_storage_bounds_allows(&b, FLOOR, CARD - FLOOR));
    /* Closing the window leaves the partition alone. */
    n = a733_storage_fence_build(m, CARD, cid, NULL, shut);
    assert(n && a733_storage_bounds_renew(&b, shut, n) && b.writes == 1);
    assert(!a733_storage_bounds_allows(&b, 16384, 1) && !a733_storage_bounds_allows(&b, 90112, 1));
    edges(&b, FLOOR, CARD);
    /* The monitor package: the TOC1 header at 32800 and the rest of the package after it, up to the slots' area. */
    const struct a733_storage_fence_window toc = {A733_STORAGE_FENCE_MONITOR, 32801, 8159, 16384};
    n = a733_storage_fence_build(m, CARD, cid, &toc, open);
    assert(n == A733_STORAGE_FENCE_BYTES && a733_storage_bounds_renew(&b, open, n) && b.writes == 3);
    assert(a733_storage_bounds_allows(&b, 32800, 1) && a733_storage_bounds_allows(&b, 32801, 8159) && !a733_storage_bounds_allows(&b, 32799, 1) &&
           !a733_storage_bounds_allows(&b, 40960, 1) && !a733_storage_bounds_allows(&b, 32800, 8161));
    assert(!a733_storage_bounds_allows(&b, 0, 1) && !a733_storage_bounds_allows(&b, 16, 1) && !a733_storage_bounds_allows(&b, 8192, 1) &&
           !a733_storage_bounds_allows(&b, 16384, 1) && !a733_storage_bounds_allows(&b, 24576, 1));
    n = a733_storage_fence_build(m, CARD, cid, NULL, shut);
    assert(n && a733_storage_bounds_renew(&b, shut, n) && b.writes == 1);
    edges(&b, FLOOR, CARD);
    /* Windows that are refused: no target 3; a payload outside its target's area (a slot's below 40960 or reaching the floor's
     * far side, the monitor's over its own header or into the slots' area), empty or wrapping. */
    static const struct { unsigned target; uint64_t first, sectors; } bad[] = {{3, 90112, 16}, {0, 40959, 16}, {0, 139263, 2}, {0, 139264, 1}, {0, 90112, 0},
        {1, 8192, 1}, {0, 0, 1}, {0, 90112, UINT64_MAX}, {0, UINT64_MAX, 2}, {2, 90112, 16}, {2, 32800, 2}, {2, 32801, 8160},
        {2, 40960, 1}, {2, 16, 480}, {2, 32801, 0}, {2, 0, 1}};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        const struct a733_storage_fence_window window = {bad[i].target, bad[i].first, bad[i].sectors, 8192};
        assert(!a733_storage_fence_build(m, CARD, cid, &window, open));
    }
    struct a733_storage_fence_window slot = {0, 40960, 139264 - 40960, 8192};
    assert(fence(&b, open, m, CARD, &slot) && a733_storage_bounds_allows(&b, 8192, 1));
    /* With 8 MiB units each slot owns two whole units. Neither the old header
     * nor the unit that overlaps the partition can be opened for a slot. */
    slot.unit = 16384;
    assert(!a733_storage_fence_build(m, CARD, cid, &slot, open));
    for (unsigned i = 0; i < 2; ++i) {
        slot.target = i;
        slot.first = i ? 98304 : 65536;
        slot.sectors = 32768;
        assert(fence(&b, open, m, CARD, &slot));
        assert(a733_storage_bounds_allows(&b, i ? 16384 : 49152, 1));
        assert(!a733_storage_bounds_allows(&b, 8192, 1) && !a733_storage_bounds_allows(&b, i ? 49152 : 16384, 1));
        assert(a733_storage_bounds_allows(&b, slot.first, slot.sectors));
        ++slot.sectors;
        assert(!a733_storage_fence_build(m, CARD, cid, &slot, open));
        slot.sectors = 1;
        --slot.first;
        assert(!a733_storage_fence_build(m, CARD, cid, &slot, open));
    }
    slot = (struct a733_storage_fence_window){0, 65537, 1, 16384};
    assert(a733_storage_fence_build(m, CARD, cid, &slot, open));
    slot.unit = 0;
    assert(!a733_storage_fence_build(m, CARD, cid, &slot, open));
    slot.unit = 24576;
    assert(!a733_storage_fence_build(m, CARD, cid, &slot, open));
    assert(fence(&b, shut, m, CARD, NULL));
    /* A renewal cannot move the object to another card or to a blob that is not a fence. */
    n = a733_storage_fence_build(m, CARD, other, NULL, open);
    assert(n && !a733_storage_bounds_renew(&b, open, n) && a733_storage_bounds_card_is(&b, cid));
    memcpy(open, shut, sizeof open); memcpy(open, A733_BOUNDS_MAGIC, 8);
    assert(!a733_storage_bounds_renew(&b, open, n));
    open[8] = 2; memcpy(open, A733_BOUNDS_MAGIC_SCRATCH, 8);              /* two write ranges is not a fence form */
    assert(!a733_storage_bounds_renew(&b, open, n + 16));
    edges(&b, FLOOR, CARD);
    /* An unbound object cannot be renewed into a bound one. */
    assert(!a733_storage_bounds_renew(&empty, shut, n) && !a733_storage_bounds_allows(&empty, FLOOR, 1));
    puts("PASS storage fence: the partition from the floor, read-only below it, and one boot target's window at a time");
    return 0;
}
