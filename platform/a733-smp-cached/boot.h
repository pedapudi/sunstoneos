#ifndef SUNSTONE_A733_SMP_BOOT_H
#define SUNSTONE_A733_SMP_BOOT_H
#include <stdint.h>
/* A resident image runs without a terminal deadline. The stage-2 loader, not
 * the FEL host, produces its contract after arming the watchdog. It has its
 * own magic numbers, so a FEL contract can never admit a resident image or
 * the reverse. No other contract or result in the tree uses them. */
#ifdef SUNSTONE_A733_RESIDENT
#define A733_SMP_CONTRACT_MAGIC UINT64_C(0x4153373352434e31)
#define A733_SMP_RESULT_MAGIC UINT64_C(0x4153373352525331)
#endif
#ifndef A733_SMP_CONTRACT_MAGIC
#define A733_SMP_CONTRACT_MAGIC UINT64_C(0x4153373343414331)
#endif
#ifndef A733_SMP_RESULT_MAGIC
#define A733_SMP_RESULT_MAGIC UINT64_C(0x4153373343525331)
#endif
/* Resident contracts set the diagnostic deadline to this value: the interrupt
 * path's deadline stop then never fires, and only the watchdog bounds a hang. */
#define A733_SMP_NO_DEADLINE UINT64_MAX
#define A733_SMP_COUNTER_HZ UINT64_C(24000000)
#define A733_SMP_CONTRACT_ADDRESS UINT64_C(0x42004000)
#define A733_SMP_RESULT_ADDRESS UINT64_C(0x42000000)
/* Host publishes magic last, after the immutable contract and image. The image
 * copies this record before mutation; no field authorizes arbitrary MMIO/code.
 * Proof of watchdog/FEL qualification and exclusive ownership stays external.
 * Version 1 requires reserved[] zero. The large-memory image requires version 2:
 * reserved[] = {layout ID, DRAM reservation ID, WB start, WB end, NC start, NC end}.
 * Host qualification must bind real DRAM and remote-firmware exclusion evidence
 * to these linked ranges, build ID, epoch, generation and watchdog lease.
 * A nonzero reservation ID alone supplies no physical qualification. */
struct a733_smp_contract {
    uint64_t magic, version, bytes, epoch, generation, inverse_generation;
    uint8_t build_id[32];
    uint64_t armed_at, startup_deadline, diagnostic_deadline, expires_at;
    uint64_t lease, watchdog_mode, watchdog_configuration, watchdog_output;
    uint64_t fel_flag, redirect_flag, redirect_entry, alternate_flag;
    /* The OS image names the first three words (apps/os/admission.c): boot_source is 1 from the card (stage 2 wrote the
     * contract) and 2 from the bench (the runner wrote it over FEL); volume_base and volume_bytes give the bench boot's
     * FAT32 image in DRAM, both zero from the card, whose FAT32 partition is the volume. The standalone images use
     * reserved[] for their own session binding. */
    union { uint64_t reserved[6];
            struct { uint64_t boot_source, volume_base, volume_bytes, reserved_os[3]; }; };
};
#define A733_BOOT_SOURCE_CARD UINT64_C(1)
#define A733_BOOT_SOURCE_BENCH UINT64_C(2)
struct a733_smp_result {
    uint64_t magic, epoch, generation, stage, status, detail, start_counter;
    uint64_t completed_mask, end_counter, reserved[7];
};
struct a733_smp_core_result {
    uint64_t task_rounds, background_progress, sgis, failure, ticks, reserved[11];
};
extern struct a733_smp_core_result a733_smp_core_results[8];
extern const unsigned char a733_smp_build_id[32];
int a733_smp_contract_valid(const struct a733_smp_contract *, uint64_t now);
int a733_smp_power_address(unsigned core, uintptr_t address, int write);
uint64_t a733_smp_counter(void);
_Noreturn void a733_smp_stop(unsigned status, uint64_t detail);
void a733_smp_primary_el1(void);
#endif
