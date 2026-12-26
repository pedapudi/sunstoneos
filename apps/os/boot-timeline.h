#ifndef OS_BOOT_TIMELINE_H
#define OS_BOOT_TIMELINE_H
#include <stdint.h>
#include "a733_card_fel_gate.h"
#include "sunstone_crumb.h"

/* Zero until the launcher calls the application. */
uint64_t os_application_main_ticks(void);

/* Read before EL3 clears the RTC words. The gate stamps an odd time in TAG
 * after a serving OS resets. A held loop goes to FEL. Only the supervisor
 * on core 0 writes BOARD_STOP, from EL1t or EL1h. FAULT commits the record. */
static inline uint64_t board_read_retained_stop(uint32_t tag, const volatile uint32_t *rtc)
{
    if (tag >> 24 != A733_CARD_LOOP_MAGIC || !(tag & 1)) return 0;
    const uint32_t fault = rtc[SUNSTONE_CRUMB_FAULT / 4];
    if ((fault & ~0x100u) != (SUNSTONE_CRUMB_FAULT_MAGIC << 24 | SUNSTONE_CRUMB_FAIL_LEVEL << 16 | 4u << 8) ||
        rtc[SUNSTONE_CRUMB_ESR / 4] != SUNSTONE_CRUMB_BOARD_STOP) return 0;
    return (uint64_t)rtc[SUNSTONE_CRUMB_ELR / 4] << 32 | rtc[SUNSTONE_CRUMB_FAR / 4];
}

int board_dram_restore_prepare(uint64_t boot_source, uint64_t deadline, uint64_t retained_stop);

/* Counter values (ticks of the 24 MHz system counter) at each boot handover, captured once at EL3 by
 * apps/os/dram-restore.c. Zero means the stage did not record: the counter is never zero at any of them.
 * stage2_hash_ticks is a duration (stage 2 alternates card reads and hashing per chunk), so the card read time is
 * stage2_handoff - stage2_header - stage2_hash. */
struct a733_boot_timeline {
    uint64_t sd_timing; /* meaningful only while sd_clock_hz is nonzero */
    uint64_t gate_ticks;
    uint64_t dram_enter_ticks;
    uint64_t dram_ready_ticks;
    uint64_t stage2_start_ticks;
    uint64_t stage2_header_ticks;
    uint64_t stage2_hash_ticks;
    uint64_t stage2_handoff_ticks;
    uint64_t os_start_ticks;
    uint64_t os_ready_ticks;
    uint64_t stage2_read_bytes;
    uint64_t sd_clock_hz;
    uint64_t slot; /* 0 for A, 1 for B. Valid only with a nonzero generation. */
    uint64_t generation;
    uint64_t retained_stop; /* Earlier supervisor record. It carries no slot or generation. */
};

#endif
