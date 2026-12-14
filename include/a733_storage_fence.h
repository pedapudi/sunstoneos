#ifndef SUNSTONE_A733_STORAGE_FENCE_H
#define SUNSTONE_A733_STORAGE_FENCE_H
/* The card's write fence: which sectors of the microSD card the OS may write. It is derived from the card itself, the
 * partition table in sector 0 and the card's identity, and from the layout below; nothing delivers it and nothing can
 * widen it.
 *
 * The card's layout (docs/designs/card-boot.md, "Card layout"; boot/a733/stage2/loader.c header_sector and
 * BOOT_AREA_SECTORS):
 *   0                 the partition table
 *   16 ..             the first stage (boot0 and the gate that returns every warm reset to FEL), boot0's parameter region
 *   8192, 16384       the headers of boot slots A and B
 *   32800 .. 40959    the monitor package (TOC1) holding stage 2; its first sector is the TOC1 header
 *   40960 .. 139263   the slots' payloads, placed by the host's allocation record
 *   139264 ..         the FAT32 data partition
 * A write below sector 139264 can make the board unbootable, so the fence's one standing range is the FAT32 partition,
 * and only when it begins at or after that sector. A boot update opens, for its duration, one target's window: its
 * header sector and the payload extent the caller names inside that target's area. The targets are slot A, slot B and
 * the monitor package; nothing opens the partition table or the first stage, whose gate is what returns a board with a
 * failed install to FEL (docs/designs/card-boot.md, failure modes F4 and F7).
 *
 * The fence is a scratch bounds blob (a733_storage_bounds.h, A733_BOUNDS_MAGIC_SCRATCH) bound to the card's CID, so
 * the bounds object that the SD write path already consults on every write command is the one enforcement. */
#include <stddef.h>
#include <stdint.h>

/* The targets of a boot update, and their header sectors in that order: the slot headers (docs/boot-slots.md), and the
 * TOC1 header at the start of the monitor package (tools/prepare-microsd-boot.py PACKAGE_OFFSET, 16,793,600 bytes). */
#define A733_STORAGE_FENCE_SLOT_A 0u
#define A733_STORAGE_FENCE_SLOT_B 1u
#define A733_STORAGE_FENCE_MONITOR 2u
#define A733_STORAGE_FENCE_HEADERS {UINT64_C(8192), UINT64_C(16384), UINT64_C(32800)}
#define A733_STORAGE_FENCE_SLOTS_FIRST UINT64_C(40960)
#define A733_STORAGE_FENCE_FLOOR UINT64_C(139264)
/* The largest fence blob: the header, three write ranges (target header, target payload, partition) and the CID. */
#define A733_STORAGE_FENCE_BYTES (48u + 3u * 16u + 16u)

/* A boot update's window: the target (A733_STORAGE_FENCE_SLOT_A, _SLOT_B or _MONITOR) and its payload extent in sectors. */
struct a733_storage_fence_window {
    unsigned target;
    uint64_t first, sectors;
};
/* 1 when the window names a target and a nonempty payload extent inside its area: A733_STORAGE_FENCE_SLOTS_FIRST ..
 * A733_STORAGE_FENCE_FLOOR - 1 for a slot, the sectors after the TOC1 header up to A733_STORAGE_FENCE_SLOTS_FIRST - 1 for
 * the monitor package. */
int a733_storage_fence_window_valid(const struct a733_storage_fence_window *);
/* The FAT32 partition of the table in sector 0, by the rule the volume's mount uses (fwr_probe): the 0x55 0xaa
 * signature and exactly one entry of type 0x0b or 0x0c, nonempty and inside the card. 1 with *first and *sectors. */
int a733_storage_fence_partition(const uint8_t mbr[512], uint64_t card_sectors, uint64_t *first, uint64_t *sectors);
/* Build the fence for this card: the partition (a733_storage_fence_partition) when it begins at or after
 * A733_STORAGE_FENCE_FLOOR, with the window's two ranges before it when window is not NULL. Returns the blob's length,
 * or 0 when the card gets no fence (no such partition, a partition that reaches below the floor, an invalid window):
 * the card then stays read-only. cid is the card's CID register as the MMC core holds it (four words, bit 127 in
 * word 0 bit 31). */
size_t a733_storage_fence_build(const uint8_t mbr[512], uint64_t card_sectors, const uint32_t cid[4],
                                const struct a733_storage_fence_window *window, uint8_t out[A733_STORAGE_FENCE_BYTES]);
#endif
