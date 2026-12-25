#ifndef SUNSTONE_OS_SD_HW_H
#define SUNSTONE_OS_SD_HW_H
/* The SD0 hardware operations of the OS image. apps/os/large_sd.c builds the platform once
 * and owns its state; apps/os/sd_owner.c runs the single owner task that calls these. Every function must run in the
 * task that called os_sd_open_owner(), which the native adapter requires. */
#include <stddef.h>
#include <stdint.h>
#include "fat32_ro.h"

struct a733_storage_bounds;
/* The card as the owner reads it: synchronous reads in absolute sectors, up to OS_SD_READ_SECTORS.
 * buffer_sectors limits write pieces. */
struct os_sd_device {
    struct fat32_device sync;
    uint32_t buffer_sectors;
};
#include "device_memory_pool.h"
#include "sunxi_mmc.h"

/* Runtime reads and writes use the negotiated clock. These constants also
 * bound the main task's wait using the largest local chain, the slowest admitted 3.3 V mode (400 MHz divided
 * by 32 in the module and then two in the card clock), and one rounding microsecond per block. */
#define OS_SD_PAUSE_US UINT64_C(1032)
#define OS_SD_STEP_US UINT64_C(1000)
#define OS_SD_SECTORS ((DEVICE_MEMORY_PAGE / SUNXI_SMHC_DMA_DESCRIPTOR_BYTES - 1u) * (SUNXI_MMC_DMA_SEGMENT / 512u))
/* A write needs one descriptor per sector. Reads reuse the same list
 * with 4 KiB segments and a final zero slot. Only the bounce buffer grows. */
#ifndef OS_SD_READ_SECTORS
#define OS_SD_READ_SECTORS OS_SD_SECTORS
#endif
_Static_assert(OS_SD_READ_SECTORS > 0 && OS_SD_READ_SECTORS <= 8192u, "SD reads must fit in 4 MiB");
_Static_assert(SUNXI_MMC_DMA_SLOTS(OS_SD_READ_SECTORS * 512u) <= OS_SD_SECTORS + 1u, "SD read chain exceeds descriptor allocation");
#define OS_SD_STAGING_BYTES ((OS_SD_READ_SECTORS > OS_SD_SECTORS ? OS_SD_READ_SECTORS : OS_SD_SECTORS) * 512u)
#define OS_SD_SLOWEST_CLOCK_HZ (400000000u / 32u / 2u)
#define OS_SD_DATA_BLOCK_CLOCKS (SUNXI_MMC_BLOCK_BYTES * 8u / 4u + SUNXI_SD_BLOCK_OVERHEAD_CLOCKS)
#define OS_SD_WIRE_BLOCK_MAX_US ((UINT64_C(1000000) * OS_SD_DATA_BLOCK_CLOCKS + OS_SD_SLOWEST_CLOCK_HZ - 1u) / OS_SD_SLOWEST_CLOCK_HZ)
#define OS_SD_READ_US(n) (SUNXI_SD_READ_ACCESS_US + (n) * OS_SD_WIRE_BLOCK_MAX_US + OS_SD_PAUSE_US)
#define OS_SD_WRITE_BLOCK_US (SUNXI_SD_WRITE_BUSY_US + OS_SD_WIRE_BLOCK_MAX_US)
#define OS_SD_WRITE_STOP_US (SUNXI_SD_WRITE_BUSY_US + OS_SD_PAUSE_US)
#define OS_SD_WRITE_US (OS_SD_WRITE_STOP_US + OS_SD_SECTORS * OS_SD_WRITE_BLOCK_US)
/* Preserve the opening allowance of 10,001 one-millisecond waits.
 * Only the PMIC start uses the absolute budget. The supervisor includes dispatch slack. */
#define OS_SD_PMIC_STEPS UINT64_C(10001)
#define OS_SD_PMIC_WAIT_US (OS_SD_PMIC_STEPS * OS_SD_STEP_US)
#define OS_SD_GIC_TRIES UINT64_C(100)
/* Two attempts per mode, from SDR104 down to SDR12. The last failure
 * refuses recovery. A successful request resets the same-mode retry. */
#define OS_SD_RECOVERIES (2u * 4u)
#define OS_SD_CLOCK_US UINT64_C(250000)
#define OS_SD_BANK_US UINT64_C(10000)

#if defined(SUNSTONE_A733_OS_SD_SDR104_200) && SUNSTONE_A733_OS_SD_SDR104_200
#define OS_SD_SDR104_200 1u
#else
#define OS_SD_SDR104_200 0u
#endif

/* An identification can try SDR104 and SDR50. The 200 MHz qualification
 * allows a third sweep and one more stopped-clock change to retune SDR104
 * at 150 MHz. A sweep's longest path (sunxi_mmc.c:tune_advance) is one
 * CMD19 at each delay, then twenty at each delay of the chosen 12-delay
 * run, which its first failure ends, then twenty at each delay again. A
 * failed attempt ends its delay with one recovery: up to RESET_TRIES
 * tries of two waits each (reset, then clock update). A hung attempt
 * takes one attempt's time. The software checks their timeouts on the
 * next owner wake. The controller budget uses the vendor's 250 ms
 * controller clock limit for two waits in restart (reset and clock
 * stop), three in cold setup (reset and two clock updates), and two waits
 * for each of four possible changes through SDR104, SDR25, SDR50 and
 * back to SDR25. */
#define OS_SD_TUNE_COMMAND_US (SUNXI_MMC_TUNING_COMMAND_US + OS_SD_PAUSE_US)
#define OS_SD_TUNE_RECOVERY (2u * SUNXI_MMC_TUNING_RESET_TRIES)
#define OS_SD_SWEEP_US ((SUNXI_MMC_TUNING_DELAYS * (1u + OS_SD_TUNE_RECOVERY) + \
                         SUNXI_MMC_TUNING_WINDOW * SUNXI_MMC_TUNING_REPEATS + OS_SD_TUNE_RECOVERY + \
                         SUNXI_MMC_TUNING_DELAYS * (SUNXI_MMC_TUNING_REPEATS + OS_SD_TUNE_RECOVERY)) * OS_SD_TUNE_COMMAND_US)
#define OS_SD_RECOVER_US (SUNXI_SD_INIT_US + SUNXI_SD_INIT_POLL_US + (2u + OS_SD_SDR104_200) * OS_SD_SWEEP_US + (2u + 3u + 2u * (4u + OS_SD_SDR104_200)) * OS_SD_CLOCK_US)
#define OS_SD_IDENTIFY_US (OS_SD_RECOVER_US + OS_SD_BANK_US + OS_SD_CLOCK_US)
#define OS_SD_RECOVERY_US (OS_SD_GIC_TRIES * OS_SD_PAUSE_US + OS_SD_RECOVER_US + OS_SD_PAUSE_US + OS_SD_GIC_TRIES * OS_SD_PAUSE_US)
#define OS_SD_REFUSED_US (OS_SD_GIC_TRIES * OS_SD_PAUSE_US)
#define OS_SD_READ_WORST(n) (OS_SD_RECOVERIES * (OS_SD_READ_US(n) + OS_SD_PAUSE_US) + (OS_SD_RECOVERIES - 1) * OS_SD_RECOVERY_US + OS_SD_REFUSED_US)
/* The open and fence read one sector. Keep their existing supervision
 * allowance independent of the file transfer setting. */
#define OS_SD_READ_WORST_US OS_SD_READ_WORST(OS_SD_SECTORS)
#define OS_SD_BOUND_FILE_READ_US (OS_SD_STEP_US + OS_SD_READ_WORST(OS_SD_READ_SECTORS))
#define OS_SD_WRITE_FIXED_US (OS_SD_RECOVERIES * (OS_SD_WRITE_STOP_US + OS_SD_PAUSE_US) + (OS_SD_RECOVERIES - 1) * OS_SD_RECOVERY_US + OS_SD_REFUSED_US)
#define OS_SD_WRITE_WORST_US (OS_SD_WRITE_FIXED_US + OS_SD_RECOVERIES * OS_SD_SECTORS * OS_SD_WRITE_BLOCK_US)
#define OS_SD_PROGRESS_READ_US (2u * (OS_SD_READ_US(OS_SD_READ_SECTORS) + OS_SD_PAUSE_US) + OS_SD_RECOVERY_US)
#define OS_SD_PROGRESS_WRITE_US (2u * (OS_SD_WRITE_US + OS_SD_PAUSE_US) + OS_SD_RECOVERY_US)
#define OS_SD_CLOSE_WORST_US (OS_SD_CLOCK_US + OS_SD_BANK_US + 7u * OS_SD_PAUSE_US)

#define OS_SD_BOUND_READ_US (OS_SD_STEP_US + OS_SD_READ_WORST_US)
#define OS_SD_WRITE_RECHECK_US (SUNXI_SD_WRITE_BUSY_US / 2u)
/* A sample can fall inside a block. Allow the rest of that block, one
 * busy interval, the next block, and the delay to observe it on the owner
 * timer. Allow one wake each for the owner and caller. */
#define OS_SD_WRITE_PROGRESS_US (SUNXI_SD_WRITE_BUSY_US + OS_SD_WRITE_RECHECK_US + 2u * (OS_SD_WIRE_BLOCK_MAX_US + OS_SD_PAUSE_US))
#define OS_SD_BOUND_WRITE_US (OS_SD_STEP_US + OS_SD_WRITE_PROGRESS_US)
#define OS_SD_BOUND_UNIT_US (OS_SD_STEP_US + SUNXI_SD_READ_ACCESS_US + 2u * OS_SD_PAUSE_US + OS_SD_WIRE_BLOCK_MAX_US)
#define OS_SD_BOUND_STEP_US OS_SD_STEP_US
#define OS_SD_BOUND_CLOSE_US (OS_SD_STEP_US + OS_SD_GIC_TRIES * OS_SD_PAUSE_US + OS_SD_CLOSE_WORST_US)
#define OS_SD_OPEN_BOUND_US (OS_SD_PMIC_STEPS * OS_SD_PAUSE_US + OS_SD_GIC_TRIES * OS_SD_PAUSE_US + \
                             2 * (OS_SD_IDENTIFY_US + OS_SD_PAUSE_US) + OS_SD_READ_WORST_US + OS_SD_CLOSE_WORST_US + \
                             OS_SD_GIC_TRIES * OS_SD_PAUSE_US)

struct os_sd_hw {
    const struct os_sd_device *device;
    uint64_t sectors;                           /* card capacity */
    unsigned sector_addressed;
    const uint32_t *cid;                        /* the card's CID register, four words, as the MMC core holds it */
    /* ACMD13: active and largest allocation units in sectors (0 when undefined). */
    int (*allocation_unit)(uint32_t *sectors, uint32_t *boot_unit);
    /* Whether the boot policy permits binding or using a write fence for this identification. */
    int (*write_admitted)(void);
    /* Bind the write path to the card's fence (include/a733_storage_fence.h), which the owner built from the card's own
     * partition table: once. Until it succeeds no write command leaves the controller. */
    int (*fence)(const uint8_t *blob, size_t bytes);
    /* Replace the bound fence with another for the same card: a slot update's window opening or closing. */
    int (*fence_renew)(const uint8_t *blob, size_t bytes);
    /* One CMD25 through the registered chain, from src to completion. Returns 1. */
    int (*write_piece)(uint64_t sector, uint32_t count, const uint8_t *src);
    int (*live)(void);
    /* The application's flush buffer (a WORK region in cacheable DRAM, 64-byte aligned): write pieces that lie in it go to the
     * controller without a copy. Once. */
    int (*set_write_region)(uint8_t *base, size_t bytes);
    /* Time the owner has spent asleep in the interrupt and timer waits of a transfer, and how many times it woke there. */
    uint64_t (*owner_sleep_us)(void);
    uint64_t (*owner_wakes)(void);
    /* Handler entries per core, those taken while the owner was not ready, and the waits for the interrupt that ended on the recheck timer
     * instead (an anomaly: the interrupt did not wake the owner). */
    void (*irq_counts)(uint32_t entries[8], uint32_t *stray, uint32_t *recheck);
    /* Restore the clock, the pins and the rail leases; the card is not used afterwards. */
    void (*close)(void);
    /* True only after native close and descriptor release both succeeded. */
    int (*closed)(void);
    int (*release_write_region)(uint8_t *base, size_t bytes);
};
/* Open the card in the calling task (it becomes the owner) and return the hardware operations; NULL on failure. */
const struct os_sd_hw *os_sd_open_owner(void);
void os_sd_close_owner(void);
/* Owner-only update after a write advances or enters bounded recovery. */
void os_sd_write_progress(uint64_t allowance_us);
/* The binding's open, which the owner runs (large_sd.c). */
const struct os_sd_device *os_sd_open_owner_device(void);
/* Wake the SD0 opener when PMIC readiness or terminal failure is published while it waits. */
void os_sd_pmic_ready(void);
#endif
