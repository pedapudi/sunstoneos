/* EL3, before secondary cores, EL1 or the NPU run: capture the card DRAM
 * restore decision (0x00086000..0x00086007), the pre-OS boot timeline
 * (0x00086080..0x0008609f), the stage-2 report's timestamps and SD metrics
 * (0x47008200) and the OS EL3 start counter.
 * Preserved across boot0's TOC1 load, RMR_EL3 warm reset and stage 2; clear
 * both SRAM magic words after reading so a later soft reboot into stock boot0
 * cannot inherit stale words. Leave 0x47008200 intact for a733_fault_boot.
 * On bench boots or stock boot0 the card records stay zero. */
#include "a733_card_ddr_decision.h"
#include "a733_cpu_coherence.h"
#include "a733_mmio.h"
#include "boot.h"
#include "boot-timeline.h"

static struct {
    uint64_t ready;
    uint32_t decision;
    uint32_t reserved;
    struct a733_boot_timeline timeline;
} dram_restore;
static unsigned attempted;

static uint64_t sram_read64(uintptr_t addr)
{
    return a733_mmio_read32(addr) | (uint64_t)a733_mmio_read32(addr + 4u) << 32;
}

int board_dram_restore_prepare(uint64_t boot_source, uint64_t deadline, uint64_t retained_stop)
{
    if (attempted) return 0;
    attempted = 1;
    uint64_t el, sctlr;
    __asm__ volatile("mrs %0, CurrentEL\n mrs %1, sctlr_el3" : "=r"(el), "=r"(sctlr));
    if (el != 12 || (sctlr & 5)) return 0;
    uint32_t decision = 0;
    struct a733_boot_timeline *tl = &dram_restore.timeline;
    const volatile struct a733_smp_result *result = (const void *)(uintptr_t)A733_SMP_RESULT_ADDRESS;
    tl->os_start_ticks = result->start_counter;
    if (boot_source == A733_BOOT_SOURCE_CARD) {
        a733_mmio_dsb_sy();
        /* Shared SRAM 0x74000..0xf3fff is readable only while SYSCTRL 0x03000008 bit 1 routes it to the CPU. */
        if (a733_mmio_read32(0x03000008u) & 2u) {
            if (a733_mmio_read32(A733_CARD_DDR_MAILBOX_ADDR) == A733_CARD_DDR_MAGIC) {
                decision = a733_mmio_read32(A733_CARD_DDR_MAILBOX_ADDR + 4u);
                a733_mmio_write32(A733_CARD_DDR_MAILBOX_ADDR, 0u);
            }
            if (a733_mmio_read32(A733_BOOT_TIMELINE_ADDR) == A733_BOOT_TIMELINE_MAGIC) {
                tl->gate_ticks = sram_read64(A733_BOOT_TIMELINE_ADDR + 8u);
                tl->dram_enter_ticks = sram_read64(A733_BOOT_TIMELINE_ADDR + 16u);
                tl->dram_ready_ticks = sram_read64(A733_BOOT_TIMELINE_ADDR + 24u);
                a733_mmio_write32(A733_BOOT_TIMELINE_ADDR, 0u);
            }
        }
        /* Stage-2 report words (struct stage2_report in boot/a733/stage2/loader.c). */
        const volatile uint64_t *stg2 = (const volatile uint64_t *)(uintptr_t)A733_STAGE2_REPORT_ADDR;
        /* Match the loader's watchdog restart tick (the card epoch) and generation
         * to the admitted image before attributing a retained report to this boot. */
        if (stg2[0] == A733_STAGE2_REPORT_MAGIC && stg2[1] == 1 && stg2[2] == 512 &&
            stg2[3] == A733_STAGE2_STATUS_ENTERED && stg2[5] < 2 &&
            stg2[6] == result->generation && stg2[14] == result->epoch) {
            tl->slot = stg2[5];
            tl->generation = result->generation;
            /* Stage 2 saved the gate record in reserved1[22]. A forced
             * boot-once can inherit loop history from an older reset. */
            const uint64_t cold = A733_CARD_FEL_STAGE << 16 | A733_CARD_FEL_RECORD_COLD;
            if ((stg2[46] & ~UINT64_C(0xff)) == cold)
                tl->retained_stop = retained_stop;
            tl->stage2_start_ticks = stg2[8];
            tl->stage2_handoff_ticks = stg2[9];
            tl->sd_timing = stg2[40];
            tl->sd_clock_hz = stg2[41];
            tl->stage2_read_bytes = stg2[43];
            tl->stage2_header_ticks = stg2[48];
            tl->stage2_hash_ticks = stg2[49];
        }
        a733_mmio_dsb_sy();
    }
    dram_restore.decision = decision;
    dram_restore.reserved = 0;
    dram_restore.ready = 1;
    if (a733_cpu_coherence_publish((uintptr_t)&dram_restore, sizeof(dram_restore), deadline) == 1) return 1;
    dram_restore.ready = 0;
    dram_restore.decision = 0;
    return 0;
}

uint32_t board_dram_restore_decision(void)
{
    return dram_restore.ready ? dram_restore.decision : 0u;
}

void board_boot_timeline_ready(uint64_t ticks)
{
    dram_restore.timeline.os_ready_ticks = ticks;
}

int board_boot_timeline(struct a733_boot_timeline *out)
{
    *out = (struct a733_boot_timeline){0};
    if (!dram_restore.ready) return 0;
    *out = dram_restore.timeline;
    return 1;
}
