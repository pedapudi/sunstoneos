#ifndef OS_BOOT_TIMELINE_H
#define OS_BOOT_TIMELINE_H
#include <stdint.h>

/* Zero until the launcher calls the application. */
uint64_t os_application_main_ticks(void);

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
};

#endif
