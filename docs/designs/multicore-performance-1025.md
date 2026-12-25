# Design: lighter SMP lock, interrupt, time and tick paths

Status is **implemented and host/emulation-tested**. A first board session on port 3-3 (`multicore-performance-1025-session-1`) ran all six runs cleanly with 32 rounds and modeled late-tick behavior, though its cycle criterion failed because all eight cores timed critical sections simultaneously and measured lock contention. The serialized single-core-at-a-time board session (`SUNSTONE_A733_PERF_SESSION`, `platform/a733-smp-cached/perf_session.c`) remains **open**.

These optimizations remove redundant memory barriers, supervisor calls, locks, Software Generated Interrupts (SGIs), and repeated timer interrupts across the FreeRTOS Symmetric Multiprocessing (SMP) patches (`patches/freertos-smp-c.patch`, `patches/freertos-smp-asm.patch`, `patches/freertos-smp-tasks.patch` applied to FreeRTOS-Kernel `97f50c0e`), `runtime/newlib_smp.c`, `platform/a733/counter_clock.c`, and `apps/os/platform.c`. Reference derivations and full tables live in [`docs/evidence/multicore-performance-1025.jsonl`](../evidence/multicore-performance-1025.jsonl) (record `multicore-performance-1025-design-derivations`).

## Optimizations

- **Lock bookkeeping without `DSB SY`.** In `vPortRecursiveLock`, per-lock recursion counts are accessed only by the current lock holder and per-core ownership masks only by that core. Plain `volatile` accesses remove 22 of 24 `DSB SY` barriers per critical-section pair. Acquire/release ordering on the FIFO ticket spinlock ([heterogeneous SMP](smp-heterogeneous.md)) orders recursion counts across holders, matching Linux `queued_spin_lock`.
- **Newlib reentrancy from `TPIDRRO_EL0`.** `__getreent` (`runtime/newlib_smp.c`) reads the current task control block address from bits 47:0 of `TPIDRRO_EL0` (`xTaskGetCurrentTaskHandle`, [SMP port](../smp.md#port-operations-avoid-supervisor-calls-and-shared-lines)) and indexes the embedded reentrancy struct without locking or trapping (falling back to `SVC #118` before the scheduler starts when the register is zero).
- **Lockless counter reads.** `a733_counter_clock_now` (`platform/a733/counter_clock.c`) reads `CNTPCT_EL0` after `ISB` with a dependent dummy load (`LDR XZR`, matching Linux `arch_counter_enforce_ordering`) and converts ticks to microseconds via the per-unit cache-line-aligned fixed-point multiplier in [`include/a733_counter_time.h`](../../include/a733_counter_time.h) without any lock or shared atomic write.
- **Trimmed IRQ exit barriers.** `FreeRTOS_IRQ_Handler` (`portASM.S`) removes three redundant barriers. `MSR DAIFSET, #2` masks IRQs immediately without an `ISB`. `ERET` is itself a context synchronization event so no `DSB SY` or `ISB` precedes it on non-switching exits. On context switches, `portSAVE_CONTEXT` reads `SPSR_EL1`/`ELR_EL1` in program order while kernel locks order cross-core resumes and `portRESTORE_CONTEXT` retains its barrier after `ICC_PMR_EL1`. One `DSB SY` stays before `MSR ICC_EOIR1_EL1` to complete level-interrupt device clears before end-of-interrupt. Per-core SGI counts (`apps/os/platform.c`) use relaxed load/store.
- **Bounded late-tick catch-up.** In `apps/os/platform.c`, the tick handler checks `CNTP_CTL_EL0.ISTATUS` before acting (matching Linux), advances the compare value by one period per tick to stay in phase, re-masks `PSTATE.I` between calls, and processes up to three overdue ticks (`TICK_CALLS_PER_IRQ`, matching Linux `hrtimer_interrupt`) per interrupt so delayed ticks do not trigger back-to-back interrupt storms.
- **Historical wake placement.** The earlier plain FreeRTOS SMP kernel kept same-type idle ties on the calling core (`prvYieldForTask`, `configCORES_SHARE_TYPE`) while preferring an idle A76 over an idle A55. The current partitioned kernel instead places woken tasks by owner ([partitioned scheduler](scheduler-partitioned.md)).

## Emulated figures and verification limits

QEMU x86-64 emulation (`cortex-a55`, record `multicore-performance-1025-emulation-results`) measured instruction reductions across the six changes. Ten-of-ten soak/context trials passed on `cortex-a55` and `cortex-a76`, and contention checks passed under AddressSanitizer, UndefinedBehaviorSanitizer, and ThreadSanitizer (`multicore-performance-1025-correctness-checks`). Because x86-64 emulation does not enforce weak Arm memory ordering, board qualification of barrier placement remains required.

| Operation | Baseline | Optimized |
| --- | --- | --- |
| Critical-section pair (EL1 / EL0 instructions) | 296 / 368 | 274 / 346 |
| Same-core switch to woken task (instructions) | 1,320 | 1,255 |
| Cross-core round trip (EL1, both cores, instructions) | 11,976 | 11,404 |
| `__getreent` (EL1 or EL0 instructions) | 96 | 7 |
| Uncontended counter clock read (instructions) | 69 | 62 |
| Six overdue tick periods (tick IRQs / instructions) | 6 / 5,654 | 2 / 1,848 |

Open work is running the revised serialized board session (`multicore-performance-1025-session-revised`, 32 samples of 64 pairs per core while other cores wait in `WFE`, plus A55/A76 counter skew, SGI/FP progress across all eight cores, and forced late ticks on core 0).
