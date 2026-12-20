/* EL3, before secondary cores, EL1 or the NPU run: capture the card DRAM
 * restore decision (0x00086000..0x00086007), the pre-OS SRAM boot timeline
 * (0x00086080..0x0008609f), stage-2 report timestamps/SD metrics (0x47008200)
 * and the OS EL3 start counter (RESULT->start_counter).
 * Preserved across boot0's TOC1 load, RMR_EL3 warm reset and stage 2; clear
 * both SRAM magic words after reading so a later soft reboot into stock boot0
 * cannot inherit stale words. Leave 0x47008200 intact for a733_fault_boot. */
#include "a733_card_ddr_decision.h"
#include "a733_cpu_coherence.h"
#include "a733_mmio.h"
#include "boot.h"
#include <stdatomic.h>

static struct {
    uint64_t ready;
    uint32_t decision;
    uint32_t reserved;
    struct a733_boot_timeline timeline;
} dram_restore;
static unsigned attempted;
static _Atomic uint64_t os_ready_ticks;

static uint64_t sram_read64(uintptr_t addr)
{
    uint64_t lo = a733_mmio_read32(addr);
    uint64_t hi = a733_mmio_read32(addr + 4u);
    return lo | (hi << 32);
}

static void zero_record(void)
{
    volatile uint64_t *p = (volatile uint64_t *)&dram_restore;
    for (size_t i = 0; i < sizeof(dram_restore) / sizeof(uint64_t); ++i) p[i] = 0;
}

int board_dram_restore_prepare(uint64_t boot_source, uint64_t deadline)
{
    if (attempted) return 0;
    attempted = 1;
    uint64_t el, sctlr;
    __asm__ volatile("mrs %0, CurrentEL\n mrs %1, sctlr_el3" : "=r"(el), "=r"(sctlr));
    if (el != 12 || (sctlr & 5)) return 0;
    zero_record();
    uint32_t decision = 0;
    uint32_t valid = 0;
    const volatile struct a733_smp_result *res =
        (const volatile struct a733_smp_result *)(uintptr_t)A733_SMP_RESULT_ADDRESS;
    if (res->start_counter) {
        dram_restore.timeline.os_start_ticks = res->start_counter;
        valid |= A733_BOOT_TL_OS_START;
    }
    if (boot_source == A733_BOOT_SOURCE_CARD) {
        a733_mmio_dsb_sy();
        /* Shared SRAM 0x74000..0xf3fff is readable only while SYSCTRL 0x03000008 bit 1 routes it to the CPU. */
        if (a733_mmio_read32(0x03000008u) & 2u) {
            if (a733_mmio_read32(A733_CARD_DDR_MAILBOX_ADDR) == A733_CARD_DDR_MAGIC) {
                decision = a733_mmio_read32(A733_CARD_DDR_MAILBOX_ADDR + 4u);
                a733_mmio_write32(A733_CARD_DDR_MAILBOX_ADDR, 0u);
            }
            if (a733_mmio_read32(A733_BOOT_TIMELINE_ADDR) == A733_BOOT_TIMELINE_MAGIC) {
                uint32_t sram_valid = a733_mmio_read32(A733_BOOT_TIMELINE_ADDR + 4u);
                if (sram_valid & A733_BOOT_TL_GATE) {
                    dram_restore.timeline.gate_ticks = sram_read64(A733_BOOT_TIMELINE_ADDR + 8u);
                    valid |= A733_BOOT_TL_GATE;
                }
                if (sram_valid & A733_BOOT_TL_DRAM_ENTER) {
                    dram_restore.timeline.dram_enter_ticks = sram_read64(A733_BOOT_TIMELINE_ADDR + 16u);
                    valid |= A733_BOOT_TL_DRAM_ENTER;
                }
                if (sram_valid & A733_BOOT_TL_DRAM_READY) {
                    dram_restore.timeline.dram_ready_ticks = sram_read64(A733_BOOT_TIMELINE_ADDR + 24u);
                    valid |= A733_BOOT_TL_DRAM_READY;
                }
                a733_mmio_write32(A733_BOOT_TIMELINE_ADDR, 0u);
            }
        }
        /* Stage-2 report in DRAM (0x47008200); left intact for a733_fault_boot. */
        const volatile uint64_t *stg2 = (const volatile uint64_t *)(uintptr_t)A733_STAGE2_REPORT_ADDR;
        if (stg2[0] == A733_STAGE2_REPORT_MAGIC && stg2[3] == A733_STAGE2_STATUS_ENTERED) {
            uint64_t t;
            if ((t = stg2[8]) != 0) {
                dram_restore.timeline.stage2_start_ticks = t;
                valid |= A733_BOOT_TL_STAGE2_START;
            }
            if ((t = stg2[48]) != 0) {
                dram_restore.timeline.stage2_header_ticks = t;
                valid |= A733_BOOT_TL_STAGE2_HEADER;
            }
            if ((t = stg2[49]) != 0) {
                dram_restore.timeline.stage2_read_ticks = t;
                valid |= A733_BOOT_TL_STAGE2_READ;
            }
            if ((t = stg2[50]) != 0) {
                dram_restore.timeline.stage2_hash_ticks = t;
                valid |= A733_BOOT_TL_STAGE2_HASH;
            }
            if ((t = stg2[9]) != 0) {
                dram_restore.timeline.stage2_handoff_ticks = t;
                valid |= A733_BOOT_TL_STAGE2_HANDOFF;
            }
            if (stg2[41] != 0 || stg2[43] != 0) {
                dram_restore.timeline.sd_timing = (uint32_t)stg2[40];
                dram_restore.timeline.sd_clock_hz = stg2[41];
                dram_restore.timeline.stage2_read_bytes = stg2[43];
                valid |= A733_BOOT_TL_STAGE2_SD;
            }
        }
        a733_mmio_dsb_sy();
    }
    dram_restore.decision = decision;
    dram_restore.timeline.valid = valid;
    dram_restore.ready = 1;
    if (a733_cpu_coherence_publish((uintptr_t)&dram_restore, sizeof(dram_restore), deadline) == 1) return 1;
    zero_record();
    return 0;
}

uint32_t board_dram_restore_decision(void)
{
    return dram_restore.ready ? dram_restore.decision : 0u;
}

void board_boot_timeline_ready(uint64_t ticks)
{
    if (!ticks) return;
    uint64_t expected = 0;
    (void)atomic_compare_exchange_strong_explicit(&os_ready_ticks, &expected, ticks,
                                                  memory_order_release, memory_order_relaxed);
}

int board_boot_timeline(struct a733_boot_timeline *out)
{
    if (!out) return 0;
    if (!dram_restore.ready) {
        *out = (struct a733_boot_timeline){0};
        return 0;
    }
    *out = dram_restore.timeline;
    uint64_t ready = atomic_load_explicit(&os_ready_ticks, memory_order_acquire);
    if (ready) {
        out->os_ready_ticks = ready;
        out->valid |= A733_BOOT_TL_OS_READY;
    }
    return 1;
}
