#ifndef SUNSTONE_OS_CPU_RETURN_H
#define SUNSTONE_OS_CPU_RETURN_H
#include <stddef.h>
#include <stdint.h>
#include "a733_board_application.h"
/* The application's NPU retirement wait in ss_finish gives up this many counter ticks (one second) before the supervisor's
 * cutoff, so its failure, which names the unmet conditions, is recorded first. */
#define OS_NPU_RETIREMENT_MARGIN_TICKS UINT64_C(24000000)
/* The shared bound of a stop class whose owners declare none, and of the secondary cores' park. */
#define OS_FAILURE_RETURN_US UINT64_C(3000000)
uint64_t a733_smp_counter(void);
/* The radio owner reports each poll result (apps/os/radio_scan.c). */
struct board_radio;
void os_radio_scan_step(struct board_radio *,int result);
/* The one stop routine (apps/os/cpu-return.c, power-plan D1). A trigger sets the stop and its target; the supervisor
 * steps the registered owners (apps/os/quiesce.c) class by class and ends the boot by the target:
 * REBOOT, REBOOT_USB  the `reboot` and `reboot usb` commands: a system reset with GP2 asking the card gate for one card
 *         boot or for FEL (power-plan D3);
 * THERMAL  a CRITICAL temperature: the CPU close, then reset to FEL as REBOOT_USB;
 * HALT    the `halt` command: owners stop except USB0, the PMIC and thermal. The board waits with the scheduler running
 *         for removal of power, `reboot` or `reboot usb`.
 * TRIAL   ss_card_boot_trial alone requests this target. A clean stop permits one candidate boot.
 * The values are the stop record's target field (bits 2:0 of LAST's detail); 1 was the removed ROM return and 4 the
 * removed finish-time stop. */
enum os_stop_target {
    OS_STOP_NONE=0, OS_STOP_REBOOT=2, OS_STOP_REBOOT_USB=3, OS_STOP_THERMAL=5, OS_STOP_HALT=6, OS_STOP_TRIAL=7
};
/* The EL3 exit status of a resident stop's reset ending (a733_smp_exit_privileged); its detail is the stop record's
 * LAST detail: bits 2:0 the target, bit 3 an owner ran past its bound, bit 4 an owner faulted, bit 5 a secondary core
 * did not park. */
#define OS_STOP_STATUS 6u
#define OS_STOP_DETAIL_OVERRUN 0x8u
#define OS_STOP_DETAIL_FAULT 0x10u
#define OS_STOP_DETAIL_UNPARKED 0x20u
/* With FAULT clear and no result in them, a reset ending's ELR word holds this marker ('STOP'), ESR the owners that
 * faulted or overran (1 << owner, os_quiesce_faulted) and FAR the radio's state word (board_radio_state), or 0. */
#define OS_STOP_RECORD_MAGIC 0x53544f50u
/* Returns 1 when the target changes and wakes the supervisor. A reboot can replace a halt.
 * THERMAL overrides every command. Any task or EL1 context may request a stop. */
int os_stop_request(enum os_stop_target);
enum os_stop_target os_stop_target(void);
/* 1 once the halt has finished stepping its stop classes, even if a class faulted. */
int os_stop_halted(void);
/* 1 during a halt whose required owners have established retirement within the stop bounds. */
int os_stop_snapshot_ready(void);
/* Supervisor pass while a stop runs: steps the stop and renews WDT0 while the current class is inside its bound.
 * Returns 0 when renewal is refused, for the caller's failure exit; the reset ending does not return. */
int os_stop_supervise(void *supervisor);
/* 1 once a stop has begun (its target is set). */
int os_stop_resident(void);
int os_stop_acceptable(enum os_stop_target t);
/* The main task supplies the trial fields before claiming OS_STOP_TRIAL.
 * Core 0 fills the stop fields and publishes one cache line to EL3. */
struct os_stop_record {
    uint32_t magic, faulted, radio, trial_slot;
    uint64_t trial_attempt, trial_key;
};
extern struct os_stop_record os_stop_record;
int os_stop_critical(uint32_t site,uint32_t value,const void *caller);
/* Published before owner requests. Zero until closing is supervised and in a halt's quiet state; otherwise
 * the absolute bound of the class being stepped. */
uint64_t os_stop_deadline_us(void);
int os_stop_requested(void);
int os_cpu_return_clock_done(void);
int os_cpu_quiesce_register(void);
int os_cpu_return_pmic_fault(uint32_t,uint32_t,const void *);
int os_cpu_return_start(void);
void os_cpu_return_pmic(void);
struct a733_cpu_clock;
struct a733_thermal_policy;
#endif
