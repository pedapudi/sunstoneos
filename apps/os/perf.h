#ifndef SUNSTONE_OS_PERF_H
#define SUNSTONE_OS_PERF_H
/* High and low performance modes in the integrated OS image
 * (docs/designs/performance-modes.md, docs/performance-modes.md). */
#include <stdint.h>
/* USB0 operation 8. The request's flags byte is the command: 0 report, 1 read
 * back, 2 switch. A switch names the mode in offset bits 9:8 (1 high, 2 low)
 * and the blocks in bits 4:0 (bit 0 CPU-L, 1 CPU-B, 3 GPU, 4 NPU) and the
 * boot's epoch in the generation field. The answer is the report alone,
 * without the 64-byte frame header. */
#define OS_PERF_OP 8u
#define OS_PERF_REPORT_MAGIC UINT32_C(0x4d465250) /* "PRFM" */
#define OS_PERF_REPORT_BYTES 192u
#define OS_PERF_SELECTION_MASK UINT32_C(0x31f)
enum { OS_PERF_REPORT, OS_PERF_READ, OS_PERF_SWITCH };
/* USB0's answer to the request it carries. */
enum { OS_PERF_ANSWER_REPORT, OS_PERF_ANSWER_ACCEPTED, OS_PERF_ANSWER_BUSY, OS_PERF_ANSWER_STALE };
/* Little-endian, 192 bytes. answer and number are USB0's; every other field
 * is the thermal task's last publication. accepted and completed are command
 * numbers, which USB0 assigns from 1; the boot switch carries none. state is
 * 1 during boot, an active command or terminal failure. Each block's mhz and mv are the
 * last read-back programmed values; stopped marks a gated clock. */
struct os_perf_block { uint32_t target_mhz, target_mv, mhz, mv; };
struct os_perf_report {
    uint32_t magic, version, bytes, sequence;
    uint64_t epoch, generation;
    uint32_t answer, number, accepted, completed;
    uint32_t state, command, result, reason;
    uint32_t failed_block, boot_mode, mode, bin;
    uint32_t reserved0, owned, read_ok, stopped;
    struct os_perf_block block[5];
    uint32_t blocks, mode_requested, elapsed_us, reserved;
};
_Static_assert(sizeof(struct os_perf_report)==OS_PERF_REPORT_BYTES,"OS performance report geometry");
/* The image's boot mode (1 high, 2 low), which the link check records. */
/* The performance-mode service is on when the chip's speed bin has performance modes, and its boot mode is the high one
 * (1). os_cpu_perf_modes (apps/os/cpu.c) answers from the clock record that the thermal start read. */
int os_cpu_perf_modes(void);
int os_perf_enabled(void);
unsigned os_perf_boot_mode(void);
/* Thermal task only. A boot phase, active engine or posted command needs the short owner retry. */
int os_perf_busy(void);
struct a733_cpu_clock;
struct a733_thermal_policy;
/* Thermal task, in os_cpu_clock_step after each driver burst, with that
 * burst's result: one bounded service step. Returns 1 once the boot switch
 * has finished, 0 before. A negative result closes the command slot for
 * this boot. Only an isolated accelerator fault leaves CPU cooling and
 * clock close available. */
enum { OS_PERF_ACCEL_FAULT = -2, OS_PERF_CLOCK_FAULT = -1 };
int os_perf_step(struct a733_cpu_clock *, const struct a733_thermal_policy *, int burst);
/* The failure record's value word after os_perf_step failed (apps/os/cpu.c): bit 31 set, 2:0 the burst's driver
 * result, 3 the service's failed flag, 8:4 the engine's retained blocks, 11:9 its failed block (5 none), 13:12 the
 * snapshot's request stage, 15:14 the service phase (boot wait, boot read, boot switch, serve), 17:16 the engine phase
 * (idle, apply, release, read), 20:18 the last PMIC answer, 23:21 the last rail ledger answer, 27:24 the statement that
 * set the failed flag (0 none, 1 time read, 2 snapshot unanswered at its deadline, 3 snapshot refused, 4 reap, 5 rail
 * release, 6 NPU retune failed, 7 NPU retune unanswered, 8 GPU), 29:28 the rail index of the last snapshot (DCDC5,
 * DCDC3, DCDC4, DCDC2), 30 a CPU transition was in flight. Decoded by tools/a733-crumbs.py. */
uint32_t os_perf_fault_word(int burst);
/* USB0 task: answers one operation 8 request that passed the framing rules. */
void os_perf_usb(unsigned command, uint32_t selection, uint64_t epoch, uint8_t out[OS_PERF_REPORT_BYTES]);
#include "a733_perf_mode.h"
int os_gpu_perf_ready(void);
#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
uint64_t os_gpu_perf_epoch(void);
#endif
int os_gpu_perf_owner(void);
enum a733_perf_status os_gpu_perf_action(enum a733_perf_action,uint32_t,uint64_t,int,struct a733_perf_point *);
#endif
