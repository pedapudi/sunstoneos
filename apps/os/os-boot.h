#ifndef SUNSTONE_OS_BOOT_H
#define SUNSTONE_OS_BOOT_H
#define OS_BOOT_RECORD_BYTES 200
#ifndef __ASSEMBLER__
/* The boot record: the words of the admitted contract that the OS reads after EL3 (apps/os/admission.c). EL3 writes it
 * once, into the image's read-only data block, and flushes it; EL1 can read it and cannot write it.
 * - boot_source: A733_BOOT_SOURCE_CARD (stage 2 started the image from the card) or A733_BOOT_SOURCE_BENCH (the runner
 *   started it over FEL). It decides where a watchdog reset goes (apps/os/watchdog.c) and which block device holds the
 *   volume (apps/os/storage.c).
 * - epoch, generation: this boot's identity in host frames, results and driver handoffs.
 * - armed_at, watchdog_mode: when WDT0 was last restarted before the OS, in counter ticks, and its mode word (0xb1, 16 s,
 *   from the card's gate; 0x41, 4 s, from the runner). The OS never re-arms WDT0 (docs/designs/card-boot.md, rule 2), so
 *   the supervisor's first renewal is due before armed_at plus that interval.
 * - volume_base, volume_bytes: the bench boot's FAT32 image in DRAM; zero from the card.
 * - bench_sd_write: the runner's approved CID and capacity, or zero when no BENCH write was approved.
 * - slot, card_sectors, trial: stage 2's card identity and verified slot headers.
 *   A zero unit disables trial requests. A zero attempt disables confirmation. */
#include <stdint.h>
#include "boot.h"
#include "a733_card_trial.h"
struct os_boot {
    uint64_t boot_source, epoch, generation, armed_at, watchdog_mode, volume_base, volume_bytes;
    uint64_t ready;
    struct a733_bench_sd_write bench_sd_write;
    uint64_t slot, card_sectors;
    struct a733_card_trial trial;
};
_Static_assert(sizeof(struct os_boot) == OS_BOOT_RECORD_BYTES, "boot record flush size");
/* The record. EL3 admission writes every word before any EL1 code runs, so nothing here reads it earlier. The loaders write
 * only file bytes (a card boot copies the extents of docs/boot-slots.md), so its section holds whatever the DRAM held before. */
const struct os_boot *os_boot(void);
static inline int os_boot_bench_sd_matches(const struct os_boot *boot, const uint32_t cid[4],
                                           uint64_t sectors, unsigned sector_addressed)
{
    const struct a733_bench_sd_write *proof = &boot->bench_sd_write;
    return boot->boot_source == A733_BOOT_SOURCE_BENCH && sector_addressed &&
           proof->sectors && proof->sectors == sectors && proof->cid[0] == cid[0] &&
           proof->cid[1] == cid[1] && proof->cid[2] == cid[2] && proof->cid[3] == cid[3];
}
/* WDT0's interval for a mode word the admission accepts, in counter ticks. */
static inline uint64_t os_boot_watchdog_ticks(uint64_t mode){return (mode==0xb1?16u:4u)*UINT64_C(24000000);}
/* The first WDT0 expiry after the handoff, in counter ticks. */
static inline uint64_t os_boot_first_expiry(void)
{const struct os_boot *b=os_boot();return b->armed_at+os_boot_watchdog_ticks(b->watchdog_mode);}
#endif
#endif
