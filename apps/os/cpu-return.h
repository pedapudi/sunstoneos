#ifndef SUNSTONE_OS_CPU_RETURN_H
#define SUNSTONE_OS_CPU_RETURN_H
#include <stddef.h>
#include <stdint.h>
#include "a733_board_application.h"
/* The returning lifetime (docs/designs/one-os-image.md): every OS image links its code, and EL1 and EL0 code reaches it
 * only when the sealed session's lifetime copy is the returning one (apps/os/sealed.c, readable at EL0). EL3 code tests
 * a733_smp_lifetime instead. */
unsigned board_session_lifetime(void);
static inline int os_returning(void){return board_session_lifetime()==A733_LIFETIME_RETURN;}
#define OS_CPU_RETURN_RESERVE_US UINT64_C(5000000)
/* The application's NPU retirement wait in ss_finish gives up this many counter ticks (one second) before the supervisor's
 * cutoff, so its failure, which names the unmet conditions, is recorded first. */
#define OS_NPU_RETIREMENT_MARGIN_TICKS UINT64_C(24000000)
/* Longest a failure return may take before the failure ends at the watchdog. */
#define OS_FAILURE_RETURN_US UINT64_C(3000000)
uint64_t a733_smp_counter(void);
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
/* The scanning radio station: the radio owner reports each poll result (apps/os/radio_scan.c). */
struct board_radio;
void os_radio_scan_step(struct board_radio *,int result);
#endif
uint64_t os_cpu_return_cutoff(void);
/* The one stop routine (apps/os/cpu-return.c, power-plan D1). A trigger sets the stop and its target; the supervisor
 * steps the registered owners (apps/os/quiesce.c) class by class and ends the session by the target:
 * RETURN  the returning lifetime's terminal (the application's result or a claimed failure);
 * REBOOT, REBOOT_USB  the `reboot` and `reboot usb` commands: a system reset with GP2 asking the card gate for one card
 *         boot or for FEL (power-plan D3);
 * DEADLINE  a bounded resident session's end (its finish time or its application's finish): reset to FEL as REBOOT_USB;
 * THERMAL  a CRITICAL temperature in a resident session: the CPU close, then reset to FEL as REBOOT_USB;
 * HALT    the `halt` command: owners stop except USB0, the PMIC and thermal; secondary cores park; the board waits for
 *         its power to be removed, or for `reboot` or `reboot usb`. */
enum os_stop_target {
    OS_STOP_NONE, OS_STOP_RETURN, OS_STOP_REBOOT, OS_STOP_REBOOT_USB, OS_STOP_DEADLINE, OS_STOP_THERMAL, OS_STOP_HALT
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
/* A resident trigger. 1: taken; 0: refused (a returning session, which ends by its own triggers; a stop already
 * running, except that a halt takes a later REBOOT or REBOOT_USB). Any task or EL1 context; it notifies the supervisor. */
int os_stop_request(enum os_stop_target);
enum os_stop_target os_stop_target(void);
/* 1 once a halt has reached its quiet state. */
int os_stop_halted(void);
/* Resident supervisor pass while a stop runs: steps the stop and renews WDT0 while the current class is inside its
 * bound. Returns 0 when renewal is refused, for the caller's failure exit; the reset ending does not return. */
int os_stop_supervise(void *supervisor);
/* 1 once a stop of the resident lifetime (any target but RETURN) has begun. */
int os_stop_resident(void);
int os_stop_acceptable(enum os_stop_target t);
/* Written by core 0 at EL1 just before the reset ending's call; read by the EL3 stop (apps/os/boot.patch). */
struct os_stop_record { uint32_t magic, faulted, radio, reserved; };
extern struct os_stop_record os_stop_record;
int os_stop_critical(uint32_t site,uint32_t value,const void *caller);
/* Published before owner requests. Zero until closing is supervised and in a halt's quiet state; otherwise
 * the absolute bound of the class being stepped (a returning stop: the shared return bound, clipped to the session's
 * final guard). */
uint64_t os_stop_deadline_us(void);
int os_stop_requested(void);
/* Failure return (docs/designs/failure-return.md). */
int os_cpu_return_failing(void);
int os_cpu_return_prescheduler_requested(void);
int os_cpu_return_failure(uint32_t site,uint32_t value,const void *caller);
/* A service owner whose own wait failed outside a return, with its device still under its control: the failure return is
 * claimed, and the owner keeps running so that its quiesce step stops the device. 1: claimed (or a claimed return is
 * already running); 0: the failure keeps its watchdog ending, and the caller fails the board. */
int os_cpu_return_owner_failure(uint32_t site,uint32_t value,const void *caller);
int os_cpu_return_unexpected_interrupt(unsigned interrupt,const void *caller);
int os_cpu_return_panic(const char *file,unsigned line,const void *caller);
int os_cpu_return_clock_done(void);
int os_cpu_quiesce_register(void);
int os_cpu_return_pmic_fault(uint32_t,uint32_t,const void *);
int os_cpu_return_start(void);
int os_cpu_return_task_privileged(void (*)(void *),void *);
void os_cpu_return_begin(const uint8_t *,size_t);
void os_cpu_return_thermal_done(void);
void os_cpu_return_pmic(void);
void os_cpu_return_supervise(void);
int os_cpu_return_ready(void);
int os_cpu_return_devices_ready(void);
void os_cpu_return_spi_save(void);
int os_cpu_return_spi_restore(void);
struct a733_cpu_clock;
struct a733_thermal_policy;
int os_cpu_return_thermal_ready(void);
uint32_t os_cpu_return_thermal_state(void);
int os_cpu_return_entry_guard(const struct a733_cpu_clock *,const struct a733_thermal_policy *,
    uint64_t,int (*)(void *,uintptr_t,uint32_t *),void *);
/* The last guard refusal: detail << 12 | source line in cpu-return-entry.c;
 * 0 after a guard that did not refuse. */
extern uint32_t os_cpu_return_entry_refusal;
#endif
