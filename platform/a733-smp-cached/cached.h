#ifndef SUNSTONE_A733_CACHED_H
#define SUNSTONE_A733_CACHED_H
#include "boot.h"
#include "a733_cpu_coherence.h"
#include "a733_cpu_continue.h"
/* One 128-byte record per core, which continue.S reads and writes at fixed offsets (core 8, state 16, error 24, esr 40,
 * far 48, elr 56, sctlr3 64, ttbr3 72) and host tools read as sixteen words. */
struct a733_cached_record {
    uint64_t epoch,core,state,error,redistributor,esr,far,elr;
    uint64_t sctlr3,ttbr3,clusteridr,startup_deadline,reserved[4];
};
/* What EL1 keeps of the EL3 boot, per core: the epoch, the bring-up bound (the contract's startup_deadline,
 * apps/os/admission.c) and the core's GIC redistributor. */
struct a733_cached_runtime {
    uint64_t epoch,startup_deadline,redistributor;
    uint64_t reserved[13];
};
extern volatile struct a733_cached_record a733_cached_records[8];
extern struct a733_cached_runtime a733_cached_runtime[8];
extern uint64_t a733_cached_el3_l1[512],a733_cached_el1_l1[512];
extern unsigned char a733_cpu_el1_stacks[];
/* Primary EL1, caches enabled, all eight cores past the boot barrier and
 * scheduler release still withheld. Available to every native device setup;
 * this ordering check does not establish physical coherence or recovery. */
int a733_smp_device_preparation_admitted(void);
void a733_cached_prepare(uint64_t epoch,uint64_t startup,uint64_t token);
void a733_cached_boot_check(void);
void a733_cached_block_walks(void);
int a733_cached_allow_ns_code(void);
_Noreturn void a733_cached_enter_el1(unsigned core,uint64_t epoch,uint64_t startup,uint64_t rdist);
_Noreturn void a733_cached_el1(unsigned core,uint64_t epoch,uint64_t startup,uint64_t rdist);
_Noreturn void a733_cached_smc(unsigned status,uint64_t detail);
/* SMP builds add the two-core QEMU configuration directory to the include
 * path; A733 images rely on include order to select this platform's file.
 * Every translation unit that includes FreeRTOS.h first checks the result. */
#if defined(configNUMBER_OF_CORES) && configNUMBER_OF_CORES != 8
#error "A733 SMP images require the eight-core FreeRTOSConfig.h"
#endif
#endif
