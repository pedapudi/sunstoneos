#ifndef SUNSTONE_OS_SD_HW_H
#define SUNSTONE_OS_SD_HW_H
/* The SD0 hardware operations of a write-capable OS image (OS_SD_WRITE). apps/os/large_sd.c builds the platform once
 * and owns its state; apps/os/sd_owner.c runs the single owner task that calls these. Every function must run in the
 * task that called os_sd_open_owner(), which the native adapter requires. */
#include <stddef.h>
#include <stdint.h>
#include "app_large.h"

struct a733_storage_bounds;
#define OS_SD_WRITE_PIECE_SECTORS 256u
#define OS_SD_WRITE_BYTES (OS_SD_WRITE_PIECE_SECTORS * 512u)
/* How long the application's main task may wait for the owner while the supervisor counts it as blocked (sd_owner.c: post
 * and wait_ready). Each bound is the sum of the deadlines and capped waits on the worst path of the owner's work, so a
 * request still unfinished at its bound has passed a step that no deadline ended. The main task then waits on undeclared,
 * and the supervisor stops renewing the watchdog one progress window later. large_sd.c asserts that each term below
 * equals the constant its code uses. The derivation assumes the owner runs when it wakes; time taken from it by tasks of
 * higher priority is not counted.
 *
 * Terms, in microseconds:
 *   OS_SD_PAUSE_US     one sd_pause: a 1 ms one-shot timer, plus the task wake latency, at most 31.5 us on the board
 *                      (docs/status/scheduler.md, scheduler-long-runs-kernel-verdict), rounded up. A loop that checks its
 *                      deadline before each step and pauses between steps ends at most one pause after the deadline.
 *   OS_SD_STEP_US      the owner's work outside every deadline for one request: dispatch, the retirement record, a copy
 *                      of at most 128 KiB into the write buffer, the bounds blob's hashes. Not measured; tens to hundreds
 *                      of microseconds by the sizes involved, so 1 ms is an estimate with room, not a measured limit.
 *   OS_SD_READ_US      the deadline of one read, ACMD13 or loader request attempt (large_sd.c READ_US).
 *   OS_SD_WRITE_US     the deadline of one CMD25 piece attempt (large_sd.c WRITE_US), the driver's own limit. A piece of
 *                      128 KiB crosses the bus in at most 10.5 ms (12.5 MB/s at SDR12, the ladder's lowest mode); the
 *                      rest is the card's busy time, which the SD Physical Layer (4.6.2.2) limits to 250 ms on SDHC
 *                      and 500 ms on SDXC. Whether that limit applies once per piece or once per block of a multiple
 *                      block write is not settled here; an attempt that outlasts 2 s ends in a recoverable timeout.
 *   OS_SD_RECOVER_US   the deadline of one restart, identification and card query (large_sd.c RECOVER_US).
 *   OS_SD_IDENTIFY_US  the deadline of the open's identification and card query (large_sd.c IDENTIFY_US).
 *   OS_SD_PMIC_PAUSES  the open's wait for the PMIC service ends after this many pauses plus one (large_sd.c PMIC_PAUSES).
 *   OS_SD_GIC_TRIES    the cap on the pauses of each wait for the distributor: the mask before a restart or a close
 *                      (sd_irq_mask_settled) and the re-arm after one (irq_resume, os_sd_open_owner).
 *   OS_SD_RECOVERIES   the recovery calls one request makes (large_sd.c: read_blocking and hw_write_piece retry while
 *                      attempt < A733_MMC_RECOVERIES). The ladder (include/a733_mmc_platform.h) restarts at most seven
 *                      times, two per mode through SDR104, SDR50 and SDR25 and one at SDR12, and refuses the eighth call;
 *                      a request therefore makes at most eight attempts, seven restarts and one refused call.
 *   OS_SD_CLOCK_US     the controller's clock update at close, which the close waits for until the platform lifetime:
 *                      250 ms, the board kernel's limit for the same wait (sunxi-mmc-v5p3x.c __sunxi_mmc_do_oclk_onoff,
 *                      mmc_wbclr(..., 250)). An update that takes longer is a controller fault.
 *   OS_SD_BANK_US      the PF bank's report of 3.3 V at close, 10 ms (a733_mmc_platform.c a733_mmc_platform_close).
 *
 * One recovery (recover_blocking): the mask, the restart under its deadline plus one pause, and the re-arm. A refused
 * call costs the mask only. */
#define OS_SD_PAUSE_US UINT64_C(1032)
#define OS_SD_STEP_US UINT64_C(1000)
#define OS_SD_READ_US UINT64_C(500000)
#define OS_SD_WRITE_US UINT64_C(2000000)
#define OS_SD_RECOVER_US UINT64_C(3000000)
#define OS_SD_IDENTIFY_US UINT64_C(5000000)
#define OS_SD_PMIC_PAUSES UINT64_C(10000)
#define OS_SD_GIC_TRIES UINT64_C(100)
#define OS_SD_RECOVERIES UINT64_C(8)
#define OS_SD_CLOCK_US UINT64_C(250000)
#define OS_SD_BANK_US UINT64_C(10000)
#define OS_SD_RECOVERY_US (OS_SD_GIC_TRIES * OS_SD_PAUSE_US + OS_SD_RECOVER_US + OS_SD_PAUSE_US + OS_SD_GIC_TRIES * OS_SD_PAUSE_US)
#define OS_SD_REFUSED_US (OS_SD_GIC_TRIES * OS_SD_PAUSE_US)
/* One read_blocking call: eight attempts, each its deadline plus one pause, seven recoveries and one refused call
 * (26.56 s). The loader's asynchronous read (hw_wait_async, sd_poll) makes its attempts under the same deadline and its
 * recoveries on the same ladder, so it is bounded by the same sum. */
#define OS_SD_READ_WORST_US (OS_SD_RECOVERIES * (OS_SD_READ_US + OS_SD_PAUSE_US) + (OS_SD_RECOVERIES - 1) * OS_SD_RECOVERY_US + OS_SD_REFUSED_US)
/* One hw_write_piece call, the same with the piece's deadline (38.56 s). */
#define OS_SD_WRITE_WORST_US (OS_SD_RECOVERIES * (OS_SD_WRITE_US + OS_SD_PAUSE_US) + (OS_SD_RECOVERIES - 1) * OS_SD_RECOVERY_US + OS_SD_REFUSED_US)
/* The platform's close (os_sd_close_owner_device): the clock update and the bank wait, and one pause after each of the
 * other five steps that return before the close finishes and after each of the two waits (0.267 s). */
#define OS_SD_CLOSE_WORST_US (OS_SD_CLOCK_US + OS_SD_BANK_US + 7 * OS_SD_PAUSE_US)

/* The bound of each request kind (sd_owner.c: request_bound_us). A request posted while the loader may still read waits
 * also for one loader request served ahead of it (OS_SD_BOUND_READ_US), because the owner takes the loader's mailbox first
 * and checks it again within microseconds of finishing a request, before the loader can post its next one.
 *   read (one piece of at most 256 sectors)     one step and one read_blocking                         26.56 s
 *   write, classified write (one piece)         one step and one hw_write_piece                        38.56 s
 *   allocation unit (ACMD13)                    one step and one attempt under the read deadline,
 *                                               no recovery (hw_allocation_unit)                        0.502 s
 *   region, transaction                         one step: no card command                               0.001 s
 *   enable                                      one step, and one read_blocking per backup sector that
 *                                               the blob lists (a scratch blob lists none)              0.001 s + 26.56 s each
 *   close                                       one step, the mask and the platform's close             0.371 s */
#define OS_SD_BOUND_READ_US (OS_SD_STEP_US + OS_SD_READ_WORST_US)
#define OS_SD_BOUND_WRITE_US (OS_SD_STEP_US + OS_SD_WRITE_WORST_US)
/* A run of file data written behind its caller (K_WRITE_RANGE) is a series of write pieces, each with the bound of one write; its bound is one
 * piece's plus each sector's share of a piece's, which reaches a piece's bound more per full piece of the run. */
#define OS_SD_BOUND_WRITE_SECTOR_US ((OS_SD_BOUND_WRITE_US + OS_SD_WRITE_PIECE_SECTORS - 1u) / OS_SD_WRITE_PIECE_SECTORS)
#define OS_SD_BOUND_UNIT_US (OS_SD_STEP_US + OS_SD_READ_US + OS_SD_PAUSE_US)
#define OS_SD_BOUND_STEP_US OS_SD_STEP_US
#define OS_SD_BOUND_BACKUP_SECTOR_US OS_SD_READ_WORST_US
#define OS_SD_BOUND_CLOSE_US (OS_SD_STEP_US + OS_SD_GIC_TRIES * OS_SD_PAUSE_US + OS_SD_CLOSE_WORST_US)
/* The open (wait_ready; os_sd_open_owner_device, then os_sd_open_owner): the PMIC wait, the mask before the platform's
 * baseline, the identification at 3.3 V, and for a card found already at 1.8 V one read, the platform's close and a
 * second identification; then the re-arm. Each identification ends at most one pause after its deadline (47.36 s). The
 * read and the close are counted as in a request, although the interrupt is not on yet. An open that has not finished by
 * then answers 0. */
#define OS_SD_OPEN_BOUND_US ((OS_SD_PMIC_PAUSES + 1) * OS_SD_PAUSE_US + OS_SD_GIC_TRIES * OS_SD_PAUSE_US + \
                             2 * (OS_SD_IDENTIFY_US + OS_SD_PAUSE_US) + OS_SD_READ_WORST_US + OS_SD_CLOSE_WORST_US + \
                             OS_SD_GIC_TRIES * OS_SD_PAUSE_US)

struct os_sd_hw {
    const struct os_large_device *device;       /* the read path of the loader: sync metadata reads and pipelined requests */
    uint64_t sectors;                           /* card capacity */
    unsigned sector_addressed;
    /* ACMD13: the allocation unit in sectors (0 when the card defines none). */
    int (*allocation_unit)(uint32_t *sectors);
    /* Parse the runner-delivered bounds, re-read the listed backup sectors and compare the hash, then bind the writer. */
    int (*enable_writes)(const uint8_t *blob, size_t bytes);
    /* One CMD25 write of 1 to OS_SD_WRITE_PIECE_SECTORS sectors from src, to completion. Returns 1. */
    int (*write_piece)(uint64_t sector, uint32_t count, const uint8_t *src);
    int (*live)(void);
    /* The application's flush buffer (a WORK region in cacheable DRAM, 64-byte aligned): write pieces that lie in it go to the
     * controller without a copy. Once. */
    int (*set_write_region)(uint8_t *base, size_t bytes);
    /* Wait for the loader's submitted read to finish (interrupt or one-shot timer), then leave it for async.poll to take. */
    int (*wait_async)(void);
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
};
/* Open the card in the calling task (it becomes the owner) and return the hardware operations; NULL on failure. */
const struct os_sd_hw *os_sd_open_owner(void);
void os_sd_close_owner(void);
/* The read-only open and close under their write-image names (large_sd.c). */
const struct os_large_device *os_sd_open_owner_device(void);
void os_sd_close_owner_device(void);
#endif
