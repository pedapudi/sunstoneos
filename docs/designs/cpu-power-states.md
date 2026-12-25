# Design for CPU idle states and deferred EL3 core power-off

**Status.** `WFI` idle is implemented and host-modeled across all eight cores ([cpu-power.md](../cpu-power.md)). Core 0 single-core `WFI` is qualified on the board, and native OS images run one-shot local timers on all eight cores. All-core hardware idle qualification is open. Core power-off through EL3 is deferred with no current caller.

Section numbers below refer to [performance-architecture.md](../performance-architecture.md). Inspect the evidence records with `tools/evidence.py table cpu-power-states`.

## Idle tasks execute WFI

Every FreeRTOS idle loop calls `a733_cpu_idle()` (`DSB SY` then `WFI`, permitted by section 1.2) through the passive idle hook, with `configIDLE_AFFINITY = 1`, the idle-priority time-slice threshold patch (`patches/freertos-smp-tasks.patch`), and `SCTLR_EL1.nTWI` set in `apps/os/continue.S`. [cpu-power.md](../cpu-power.md) documents those four components and their host measurements.

No EL3 code changes, and the EL3 exception vectors continue treating every Secure Monitor Call (SMC) as a terminal fault. The patched `tasks.c` is built into every SMP image, including `cmake/a733-os.cmake` and the partitioned scheduler fork ([scheduler-partitioned.md](scheduler-partitioned.md#one-shot-local-timers-replace-periodic-scheduler-ticks)).

## Qualified figures

| Figure | Budget | Result | Record in `cpu-power-states.jsonl` |
| --- | --- | --- | --- |
| SGIs to idle secondaries per tick, no ready task | 0 | 0 in 64 ticks (model) | `cpu-power-states-model-budgets` |
| Instructions per idle secondary in window | 0 | 0 (model) | `cpu-power-states-model-budgets` |
| Core 0 timer wake-ups per second (periodic model) | 1,000 | 1,000.7 (model) | `cpu-power-states-model-budgets` |
| Idle loop growth per iteration | At most 6 instructions | 2 instructions | `cpu-power-states-model-budgets` |
| `xTaskIncrementTick` static instructions | One compare | 265 against 241 (24 register instructions replace 7 SGIs and 7 context switches) | `cpu-power-states-model-budgets` |
| Core 0 single-core `WFI` on board | Wake every tick | 1,000 wakes in 1.0 s, longest gap 1.0 ms, active cycles 0.17% | `cpu-power-states-wfi-core0-board` |

Because the host model omits A733 power, cache, and interconnect timing, its figures show executed instructions and sent interrupts alone. On the board, `PMCCNTR_EL0` stops during `WFI`, so active-cycle counts exclude idle time.

## Limitations and open work

1. **All-core hardware idle and wake qualification (`cpu-power-states-all-core-idle-wake`).** Confirm all eight cores entering `WFI` and waking on SGI0 and local one-shot timers under the current OS scheduler, measuring wake bounds and energy savings. The former standalone image (`apps/cpu-runtime-qualification`) was removed in December 2026 without running this case on a board.
2. **Core retention and Power Policy Unit (PPU) states.** Core retention, PPU policy, and GIC hardware wake from `OFF` are undocumented in the A733 manual, and the A733 Trusted Firmware-A (TF-A) port defines no idle states.
3. **Cluster and DSU power-down.** All eight A733 cores share one DynamIQ cluster. Powering down the cluster or DSU requires powering off core 0, which the running OS forbids. L3 partial power-down has no consumer.

## Deferred proposal for EL3 core power-off and power-on

**Why deferred.** No image currently powers a core off and back on during one boot. The power-authority contract assumes the OS issues no Power State Coordination Interface (PSCI) `CPU_OFF` ([power-authority.md](power-authority.md)), and `checks/pmic-tree.py` rejects any appearance of that PSCI function identifier in the source tree. Power savings over `WFI` are unmeasured.

**Trigger to reopen.** Reopening requires all three prerequisites.

1. A named consumer that powers a secondary core off and back on within one boot while running on a core it never powers off.
2. A per-core power or leakage measurement showing clear savings over `WFI` idle.
3. An agreed update to [power-authority.md](power-authority.md) and `checks/pmic-tree.py`.

**Hardware record.** Register sequences, vendor sources, and per-step board status live in record `cpu-power-states-core-power-off-hardware`. First power-on passes on every secondary core through `platform/a733/cpu_start.c`, whereas a second power-on in one boot is unproven. GIC and core power-down sequences pass in startup diagnostics, and warm entry is tested for cold entry alone. None of these paths has run under a live scheduler.

**Design requirements if reopened.**

- **Single state machine.** Only the EL1 per-core state word tracks transitions, with one named writer per transition. Because the EL3 monitor section uses `Device-nGnRnE` memory (`AttrIndx 0` under `MAIR_EL3`), where exclusives and atomics are not guaranteed, EL3 records use plain stores ordered by `DSB` with one writer per word. PSCI `ALREADY_ON` and `ON_PENDING` are omitted.
- **Off request.** The request executes inside the port `SVC` with IRQs masked for the core named by `tpidr_el1`, admitting the request only when the current task is that core's idle task and `ullCriticalNestings[core]` is 0. After storing the request, the owner sends one SGI0 with release ordering to wake the target core from `WFI`.
- **Scheduler exclusion.** Every remote-yield path (`prvYieldCore`, affinity selection, and time-slice checks) skips offline cores. Any displaced task whose affinity includes an offline core runs on an online core within one tick.
- **Interrupt and task admission.** Before requesting power-off, the owner disables every shared peripheral interrupt (SPI) routed to the target core (`GICD_ICENABLER`) and verifies that every task pinned solely to that core is blocked or suspended with no open service window. A build check rejects unconditional SPI routes to any core that can power off.
- **`CPU_OFF` failure recovery.** The target records `OFF` only after `ChildrenAsleep` succeeds. On timeout, EL3 clears `ProcessorSleep`, re-enables the GIC CPU-interface groups, and returns `DENIED`. The `SVC` resumes the saved idle context and restores `ONLINE`. The owner issues `CPU_ON` only after observing `OFF`.
- **Core 0 `CPU_ON` serialization.** EL3 accepts `CPU_ON` only from core 0, matching `a733_cpu_start_init` and serializing callers. EL3 returns not-ready if the target has not yet reached `OFF`, and the EL1 owner retries with a blocking delay. Core 0's worst interrupt-masked SMC span requires an explicit budget row.
- **Warm entry path.** `CPU_ON` stores a warm deadline and epoch in the target's EL3 record. Warm entry checks that deadline for coherence and EL3/EL1 enables, skips cold all-core barriers and mailbox checks, and performs a bounded `WFE` wait for core 0's `POWERED` record and `SEV` before reading `0x07050200 + n * 4`. Both SMC and warm entry select a per-core `SP_EL3` stack, dispatch PSCI IDs before touching `x18`, and preserve registers per the Arm SMC Calling Convention (SMCCC).
- **Unreturned core detection.** Because core 0 keeps feeding WDT0, an unreturned secondary core does not trigger a watchdog reset automatically. The owner must call `board_fail` if `CPU_ON` fails or the target fails to reach `ONLINE` within its bound.
- **Required validation.** Add budget rows for power per core against `WFI`, SGIs per off request (1), and core 0 masked time. Add host tests covering every refusal, `DENIED` recovery, and warm handoff, plus an eight-core QEMU test showing a core in `WFI` powering off after one SGI.
