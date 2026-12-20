/* EL3, before secondary cores, EL1 or the NPU run: capture the card DRAM
 * restore decision written by boot0 into shared SRAM (0x00086000..0x00086007).
 * Preserved across boot0's TOC1 load, RMR_EL3 warm reset and stage 2; clear
 * the SRAM magic after reading so a later soft reboot into stock boot0 cannot
 * inherit a stale word. On bench boots or stock boot0 the record stays zero. */
#include "a733_card_ddr_decision.h"
#include "a733_cpu_coherence.h"
#include "a733_mmio.h"
#include "boot.h"

static struct {
    uint64_t ready;
    uint32_t decision;
    uint32_t reserved;
} dram_restore;
static unsigned attempted;

int board_dram_restore_prepare(uint64_t boot_source, uint64_t deadline)
{
    if (attempted) return 0;
    attempted = 1;
    uint64_t el, sctlr;
    __asm__ volatile("mrs %0, CurrentEL\n mrs %1, sctlr_el3" : "=r"(el), "=r"(sctlr));
    if (el != 12 || (sctlr & 5)) return 0;
    uint32_t decision = 0;
    if (boot_source == A733_BOOT_SOURCE_CARD) {
        a733_mmio_dsb_sy();
        /* Shared SRAM 0x74000..0xf3fff is readable only while SYSCTRL 0x03000008 bit 1 routes it to the CPU. */
        if (a733_mmio_read32(0x03000008u) & 2u) {
            if (a733_mmio_read32(A733_CARD_DDR_MAILBOX_ADDR) == A733_CARD_DDR_MAGIC) {
                decision = a733_mmio_read32(A733_CARD_DDR_MAILBOX_ADDR + 4u);
                a733_mmio_write32(A733_CARD_DDR_MAILBOX_ADDR, 0u);
            }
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
