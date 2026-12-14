#ifndef SUNSTONE_A733_BOARD_APPLICATION_H
#define SUNSTONE_A733_BOARD_APPLICATION_H
#include <stdint.h>
#include <stddef.h>
/* The lifetimes of the board images. The OS image has one, run until stopped, whose word is the resident one
 * (apps/os/admission.c); the returning word remains for the stop path's code that still tests it. */
enum a733_lifetime { A733_LIFETIME_SUPERVISED=1, A733_LIFETIME_RESIDENT=2, A733_LIFETIME_RETURN=3 };
extern unsigned a733_smp_lifetime;
uint64_t a733_smp_result_magic(void);
/* The integrated OS image (apps/os) has one contract magic and one result magic (platform/a733-smp-cached/boot.h gives
 * the contract's layout; apps/os/admission.c the terms). The contract carries everything the OS is told at its start:
 * there is no session behind it. */
#define A733_OS_CONTRACT_MAGIC UINT64_C(0x415337334f534331)
#define A733_OS_RESULT_MAGIC UINT64_C(0x415337334f535231)
/* The stage-2 loader's names until it writes the OS contract above (boot/a733/stage2/loader.c). */
#define A733_OS_RESIDENT_CONTRACT_MAGIC UINT64_C(0x415337334f524331)
#define A733_OS_RESIDENT_RESULT_MAGIC UINT64_C(0x415337334f525231)
/* The contract's startup interval, from armed_at to startup_deadline, as the launchers write it (stage 2, the bench
 * launcher, the QEMU board); EL3 admission requires exactly one second (apps/os/admission.c). */
#define A733_BOARD_STARTUP_SECONDS 1u
#endif
