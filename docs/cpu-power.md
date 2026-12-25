# Idle cores wait in WFI

**Status.** Implemented and host-modeled across all eight cores in the cached runtime. Single-core Wait For Interrupt (`WFI`) is qualified on the board (`cpu-power-states-wfi-core0-board` in [cpu-power-states.jsonl](evidence/cpu-power-states.jsonl)). Core 0 one-shot idle timer wakes are measured on port 3-1 ([status/latency.md](status/latency.md#cpu0-one-shot-timer-wakes)). All-core idle residency, energy savings, and EL3 core power cycling remain open. The standalone qualification image (`apps/cpu-runtime-qualification`) was removed in December 2026 without running the all-core idle case on a board.

Design context and the deferred EL3 core power-off proposal live in [designs/cpu-power-states.md](designs/cpu-power-states.md). View the structured evidence table with `tools/evidence.py table cpu-power-states`.

## Mechanism

Each core in `platform/a733-smp-cached/FreeRTOSConfig.h` runs one FreeRTOS idle task. When no application or service task is ready on a core, its idle loop executes `DSB SY` followed by `WFI` through `a733_cpu_idle()` in [a733_cpu_power.h](../include/a733_cpu_power.h). `WFI` stops instruction execution until an interrupt becomes pending for that core.

- **Cross-core wakeup (SGI0).** When another core makes a task ready for an idle core, the scheduler sends software-generated interrupt 0 (SGI0) because a core running its idle task is preemptible by any task.
- **Local timer (PPI30).** Native OS images program a local one-shot timer on each core ([scheduler-partitioned.md](designs/scheduler-partitioned.md#one-shot-local-timers-replace-periodic-scheduler-ticks)). Core 0 also wakes on an SGI when a deleted task is ready for reclamation. Legacy periodic-tick builds wake core 0 every 1 ms on private peripheral interrupt 30 (PPI30).

Four configuration pieces make idle `WFI` safe and quiet across eight cores.

- **Idle hook.** `FreeRTOSConfig.h` sets `configUSE_PASSIVE_IDLE_HOOK` to 1 and maps `vApplicationPassiveIdleHook` to `a733_cpu_idle`. In a multicore FreeRTOS build, the kernel calls the passive hook from both `prvIdleTask` (active idle) and `prvPassiveIdleTask`, so one inline definition covers all eight cores without a separate object file or a double `WFI`.
- **Idle affinity.** `configIDLE_AFFINITY` is 1, pinning idle task `n` to core `n`. The active idle task that reclaims self-deleted tasks therefore stays on core 0 and never sleeps indefinitely on a quiet secondary core.
- **Time-slice threshold.** Stock FreeRTOS yields a core on every tick whenever its priority list holds more than one ready task. Because all eight idle tasks sit on the idle-priority list, stock ticks sent SGI0 to every idle secondary core. `patches/freertos-smp-tasks.patch` raises the idle-priority yield threshold to `configNUMBER_OF_CORES`, matching `prvIdleTask`. An application task at idle priority still receives time slices because the list then exceeds eight entries.
- **EL0 `WFI` enable.** Although current OS tasks run at EL1 (`platform/a733-smp-cached/FreeRTOSConfig.h`), `apps/os/continue.S` sets `SCTLR_EL1.nTWI` (bit 16) beside `nTWE` so any task running at EL0 can execute `WFI` without trapping to EL1 with exception class `0x01` (Arm DDI0616A.a, section E3.2). `SCR_EL3.TWI` and `HCR_EL2.TWI` are already 0.

No EL3 code changes. `WFI` preserves interrupt masks, Generic Interrupt Controller (GIC) state, redistributor power state, and core caches.

## Host instruction-model measurements

The archived host model (`cpu-power-states-model-budgets` in [cpu-power-states.jsonl](evidence/cpu-power-states.jsonl)) executed an eight-core periodic-tick image where one task per secondary core blocked on a notification while core 0 slept for 64 ticks, then woke every secondary task on its own core.

| Metric | Integration base | With idle `WFI` and patch | Budget |
| --- | --- | --- | --- |
| SGIs to idle secondaries per tick, no ready task | 4.5 (295 in 66 ticks) | 0 (0 in 64 ticks) | 0 |
| Instructions per idle secondary in the 64-tick window | 329,000 to 598,000 (spin) | 0 | 0 |
| Instructions on core 0 in the window | 463,508 | 70,551 (about 1,100 per tick) | None |
| Core 0 timer wake-ups per second | 1,000 | 1,000 | 1,000 |
| Instructions per idle-loop iteration | 3 passive, 4 active | 5 passive, 6 active (`DSB SY`, `WFI`) | At most 6 added |
| Static instructions in `xTaskIncrementTick` | 241 | 265 | One list-length compare |

In the base image, core 0 wrote the end marker two ticks late (66 ticks), and spinning secondaries occasionally delayed handling a pending yield request past the next tick, reducing the average below seven SGIs per tick. The compiler unrolled the eight-core time-slice loop in `xTaskIncrementTick`, adding three register instructions (`CMP`, `MOV`, `CSINC`) per core with no extra memory accesses. Those 24 instructions per tick replace seven cross-core SGIs and seven context switches on an idle system.

Removing `nTWI` caused the first EL0 `WFI` to trap and halt the model run. Applying the idle hook without the time-slice patch kept waking idle cores on every tick, causing kernel lock contention that made a secondary task miss its eight-tick completion bound.

## Limits and board evidence

The instruction model simulates interrupt delivery and instruction execution without modeling A733 power draw, cache timing, or interconnect latency. Board evidence so far covers two narrower cases.

- **Single-core `WFI` on core 0.** Record `cpu-power-states-wfi-core0-board` measured 1,000 wakes in 1.0 s with a 1.0 ms maximum gap and 0.17% active cycles (`PMCCNTR_EL0` stops during `WFI`).
- **One-shot local timers on CPU0.** On port 3-1, switching CPU0 from periodic ticks to one-shot timers reduced quiet-window timer interrupts from 100 to 11 through 13 per 100 ms ([status/latency.md](status/latency.md#cpu0-one-shot-timer-wakes)).

All-core physical `WFI` wake qualification under the current partitioned scheduler, wake-latency bounds, energy savings, EL3 core power cycling, core retention, and cluster or DSU power-down remain open.
