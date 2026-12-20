#ifndef SUNSTONE_SD_BOOT_WRITE_EXTENT_H
#define SUNSTONE_SD_BOOT_WRITE_EXTENT_H
/* Decision logic and header-last write sequence for apps/sd-boot-write-probe.
 * Shared between the AArch64 probe image and the host sanitizer fixture
 * (checks/sd-boot-write-probe.c). */
#include "a733_storage_bounds.h"
#include "probe.h"
#include <stddef.h>
#include <stdint.h>

struct sbw_ops {
    void *context;
    /* Read count sectors starting at first into out (count <= piece_sectors). Returns 1 on success. */
    int (*read)(void *context, uint64_t first, uint32_t count, uint8_t *out);
    /* Write count sectors starting at first from src (count <= piece_sectors). Only called after bind_bounds succeeds. Returns 1 on success. */
    int (*write)(void *context, uint64_t first, uint32_t count, const uint8_t *src);
    /* Bind the verified bounds object to the SD native adapter (a733_mmc_platform_native_bind_bounds). Returns 1 on success. */
    int (*bind_bounds)(void *context, const struct a733_storage_bounds *bounds);
    /* Renew the watchdog during long read/write loops; may be NULL in host tests. */
    void (*progress)(void *context);
    /* Monotonic 24 MHz counter ticks for write/read-back timing; may be NULL in host tests. */
    uint64_t (*ticks)(void *context);
    /* Maximum sectors per read/write transfer (1..256). */
    uint32_t piece_sectors;
};

struct sbw_card {
    uint32_t cid[4];
    uint64_t sectors;
    uint8_t sector_addressed;
};

/* Caller-owned workspace whose lifetime outlives the SD platform binding (the
 * native adapter keeps a pointer to workspace->bounds, which points into
 * workspace->bounds_copy). */
struct sbw_workspace {
    struct a733_storage_bounds bounds;
    uint8_t bounds_copy[SBW_MAX_BOUNDS];
    uint8_t *scratch;   /* at least ops->piece_sectors * 512 bytes */
};

/* Run the complete pre-write validation, backup verification, bounds binding,
 * header-last write, read-back, sector-0 check and read-only FAT32 mount check.
 * Writes the decision and measurement fields into report (caller initializes
 * card/baseline/platform fields). Returns SBW_OK on full success, or the first
 * enum sbw_status error. */
enum sbw_status sbw_execute(const struct sbw_input *input, const struct sbw_card *card,
                            const struct sbw_ops *ops, struct sbw_workspace *ws,
                            struct sbw_report *report);

#endif
