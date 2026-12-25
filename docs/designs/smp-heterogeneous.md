# One cached SMP base, lighter scheduler locks and A55/A76 task placement

Items 1 through 6 of this design (the unified cached eight-core symmetric
multiprocessing (SMP) base, port reductions, per-core cache-line isolation,
Large System Extensions (LSE) first-in, first-out (FIFO) ticket locks, and the
heterogeneous A55/A76 placement header) are **implemented** and run in every
native A733 OS image. Ticket lock behavior is **board-demonstrated** in
[scheduler locks status](../status/scheduler-locks.md). Item 7 (removing
`DSB SY` and `DAIF` brackets from `ICC_PMR_EL1` writes) remains **open**.
Section numbers refer to [performance-architecture.md](../performance-architecture.md).

This design consolidates the A733 SMP port into one patched source tree,
removes supervisor calls and barriers that protect no shared data, and defines
compile-time core masks for the six Cortex-A55 cores (0 to 5) and two
Cortex-A76 cores (6 and 7).

## Data flow and ownership

- **Single build base.** `cmake/a733-smp-cached.cmake` generates the patched
  `port.c`, `portASM.S`, `portmacro.h`, and `tasks.c` (with the partitioned
  scheduler applied via `cmake/scheduler-partitioned.cmake`) for the cached
  eight-core OS core (`cmake/sunstone-os-core.cmake`).
- **Per-core scheduler state.** Each core exclusively owns its critical
  nesting count, interrupt nesting count, yield request, floating-point unit
  (FPU) flag, reschedule-band open mask, and lock-ownership bits inside its own
  64-byte `xPortCoreStates` entry. Only the global compatibility lock words
  (`xPortLocks`) are written by multiple cores.
- **One-time core-type admission.** Boot verification (`valid_report()` in
  `platform/a733/cpu_entry.c` and `a733_cpu_coherence_plan()` in
  `platform/a733/cpu_coherence.c`) confirms `MIDR_EL1` part `0xD05`
  (Cortex-A55) on cores 0 to 5 and part `0xD0B` (Cortex-A76) on cores 6 and 7.
  Once admitted, core type is a fixed function of logical core index and no
  runtime path re-reads `MIDR_EL1`.
- **Image identity.** Changing port patches updates the build identity hash so
  board evidence always binds to the exact compiled port.

## Port changes

Items 1 through 5 eliminate unnecessary instructions while retaining barriers
wherever shared state is synchronized.

1. **Core index and current task in `TPIDRRO_EL0`.** Bits `[47:0]` hold the
   current task control block (TCB) address, bits `[55:48]` hold the logical
   core index, and bit `56` indicates an Exception Level 1 (EL1) task. Because
   `TPIDRRO_EL0` is unknown at reset, entry code (`apps/os/continue.S`) clears
   it before the first kernel call. Context restore writes all three fields,
   and task selection updates the TCB field on its own core. While bits
   `[47:0]` are zero, `ucPortGetCoreID()` and `xTaskGetCurrentTaskHandle()`
   fall back to Supervisor Calls (`SVC`). Once populated, both read
   `TPIDRRO_EL0` with one `MRS` instruction and no interrupt mask, because a
   task's TCB pointer never changes during migration.
2. **Inline EL1 interrupt masking.** `portDISABLE_INTERRUPTS()`,
   `portENABLE_INTERRUPTS()`, `uxPortSetInterruptMask()`, and
   `vPortClearInterruptMask()` test bit `56`. EL1 tasks write `ICC_PMR_EL1`
   inline with `DSB SY` and `ISB SY` (writing the core's reschedule-band open
   mask when leaving the API mask) while leaving `DAIF.I` unchanged so
   pre-scheduler code and interrupt service routines (ISRs) keep their mask
   state. Exception Level 0 (EL0) tasks use `SVC` because restore clears bit
   `56` for them.
3. **Lock-free SGI handler.** `FreeRTOS_SGI_Handler()` takes no locks and
   performs no critical section. Under the partitioned scheduler, interrupt
   exit inspects published owner work directly so empty software-generated
   interrupts (SGIs) trigger no context switch.
4. **Single mask in the tick handler.** On SMP builds, `FreeRTOS_Tick_Handler()`
   uses `ssKernelTickEnter()` and `ssKernelTickExit()` instead of nested
   `portSET_INTERRUPT_MASK_FROM_ISR()` and global ISR lock brackets.
5. **Per-core and per-lock 64-byte cache lines.** `xPortCoreStates` packs each
   core's `ullTaskHasFPUContext`, `ullOwnedLocks`, `ullOpenMask`,
   `ullCriticalNesting`, `ullPortYieldRequired`, and `ullPortInterruptNesting`
   into one 64-byte `PortCoreState_t` line (`patches/freertos-smp-macro.patch`),
   eliminating cross-core false sharing across all per-core port fields.
   `xPortLocks` puts each global lock word and its recursion count on a
   separate 64-byte line. In patched SunstoneOS kernels, `pxCurrentTCBs` also
   gives each core its own 64-byte line
   ([include/sunstone_current_tcb.h](../../include/sunstone_current_tcb.h)).

Items 6 and 7 weaken synchronization barriers ([shared-helpers.md](../shared-helpers.md)).

6. **Acquire/release FIFO ticket locks (implemented).** Global compatibility
   locks reserve a ticket in the high halfword using LSE `LDADDA`, wait with
   `SEVL`/`WFE`/`LDAXRH`, and release the low owner halfword with `STLRH`
   (clearing remote exclusive monitors to wake waiters). Holder-only recursion
   counts and core-only ownership bits use plain loads and stores without
   `DSB`. `-DSUNSTONE_LOCK_TAS_CONTROL=1` (in latency-recorder builds) builds
   the legacy test-and-set control lock.
7. **Priority Mask Register (PMR) writes without `DSB` or `DAIF` bracket (open).**
   Under Arm GICv3 Architecture Specification IHI 0069G §12.1.6, masking writes
   to `ICC_PMR_EL1` are self-synchronizing, and unmasking requires only `MSR`
   followed by `ISB`. `SVC` and `FromISR` handlers already enter with
   `PSTATE.I` set, and `DSB SY` is unnecessary when `ICC_CTLR_ELx.PMHE == 0`
   (which `continue.S` writes to 0, though `PMHE` may be read-as-one/write-ignored
   per §12.2.6, requiring a boot readback check). `GICD_IROUTER` targeted
   routing (`Interrupt_Routing_Mode == 0` in `platform/a733-smp-cached/irq_table.c`)
   provides an independent guard. Current patches still keep `DSB SY` and
   `ISB SY` after every `ICC_PMR_EL1` write until this change is qualified on
   hardware.

Items 1 through 6 live in `patches/freertos-smp-c.patch`,
`patches/freertos-smp-asm.patch`, and `patches/freertos-smp-macro.patch`.

## Interrupts, memory and synchronization

- Cross-core wakes use reschedule SGIs (SGI 0 for commands and SGIs 1 to 3 for
  reschedule bands), local one-shot timers run on PPI 30 by default, and lock
  waiters sleep in `WFE`.
- All scheduler state resides in shared write-back cacheable memory with no
  extra cache maintenance. Physical A55/A76 coherence is verified on the board
  ([a733-smp-cached.md](../a733-smp-cached.md)).
- Each core writes only its own `TPIDRRO_EL0` at EL1.
- SGI transmission keeps `DSB ISHST` before `MSR ICC_SGI1R_EL1`, matching
  Linux `gic_ipi_send_mask`.

## Placement constants

[include/a733_smp_placement.h](../../include/a733_smp_placement.h) defines the
compile-time core masks shared by the OS and application kit.

- `A733_SMP_A55_MASK` is `0x3F` (cores 0 to 5).
- `A733_SMP_APPLICATION_CORE` and `A733_SMP_APPLICATION_WORKER_CORE` are cores
  6 and 7 (the Cortex-A76 pair).
- `A733_SMP_SERVICE_CORE` is core 0, and `A733_SMP_SERVICE_MASK` defaults to
  `1u << 0` (configurable via `SUNSTONE_SERVICE_MASK`, always including core 0
  and only A55 cores).
- `A733_SMP_APPLICATION_MASK` is `A733_SMP_A55_MASK & ~A733_SMP_SERVICE_MASK & ~A733_SMP_DEDICATED_MASK`
  (cores 1 to 5 in default elastic-pool builds, excluding core 0).
- In default elastic-pool mode (`SUNSTONE_A733_ELASTIC_POOL=ON`), heavy
  movable OS owners share the elastic A55 pool (`apps/os/elastic-pool.c`,
  [service-placement.md](service-placement.md)), while lightweight unpinned OS
  tasks default to `A733_SMP_SERVICE_MASK` and unpinned application tasks
  default to `A733_SMP_APPLICATION_MASK` (`os_space_default_affinity` in
  [include/os_space.h](../../include/os_space.h)), further excluding any
  application-declared real-time cores (`ss_rt_cores`).

Preprocessor checks reject any mask outside `configNUMBER_OF_CORES` or any
service/dedicated combination leaving zero A55 cores for applications.
`apps/os/start.c` asserts `OS_RECOGNITION_CORE == A733_SMP_APPLICATION_CORE`
so CMake and headers cannot drift. CPU-B voltage/frequency control lives in the
CPU clock service ([cpu-a76-dvfs.md](cpu-a76-dvfs.md)).

| Hardware fact | Source | Status |
| --- | --- | --- |
| Cores 0 to 5 are `arm,cortex-a55` and cores 6 to 7 are `arm,cortex-a76` | `sun60iw2p1.dtsi` (linux-orangepi `2ac08e8`, pinned), `MIDR_EL1` check at boot | Verified on every start |
| `TPIDRRO_EL0` is read-only at EL0, writable at EL1, unknown at reset | Cortex-A55 TRM B2.2, Arm ARM DDI 0487 | Cleared at entry |
| `LDADDA`/`LDAXRH`/`STLRH` ordering and monitor-clear wake event | Arm ARM DDI 0487 | Used by ticket locks |
| `ICC_PMR_EL1` masking self-synchronizes and Redistributor sees PMR only when `PMHE == 1` (`PMHE` may be RAO/WI) | Arm GICv3 IHI 0069G §12.1.6, §12.2.6 | Cited, item 7 open |

`sources.lock.json` pins Arm ARM DDI 0487 and the Cortex-A76 Technical
Reference Manual.

## Qualified and measured figures (historical pre-partitioned emulation)

The table below preserves the original emulator instruction-count comparison
from `docs/evidence/smp-heterogeneous.jsonl`
(`smp-heterogeneous-port-cost-emulation` and
`smp-heterogeneous-consolidation-bytes`) measured on QEMU and Unicorn before
the partitioned scheduler replaced the stock SMP lock path.

| Operation | Base | Measured | Original target |
| --- | ---: | ---: | --- |
| Critical-section pair, EL1 task (instructions) | 487 | 296 | 100 |
| Critical-section pair, EL0 task (instructions) | 487 | 368 | 180 |
| Current-task read (instructions) | 170 | 11 | 0 `SVC`, `DSB`, `ISB` (met) |
| Same-core switch after notification (instructions) | 2,779 | 1,320 | 800 |
| SGI 0 handler (instructions) | 479 | 15 | 0 `SVC`, `DSB`, `ISB`, locks (met) |
| Tick on core 0 (`SVC`, `DSB`) | 12, 36 | 7, 32 | 0, 18 |
| Cross-core notification round trip, both cores (instructions) | 29,236 | 12,191 | At least 30% below base (achieved 58%) |

## Limitations and open work

- **Direct SGI writes** (removing the remaining 7 `SVC 117` calls from the
  tick in the table above) are now implemented in `vInterruptCore()`
  (`patches/freertos-smp-c.patch`).
- **Per-core `pxCurrentTCBs` and `xPortCoreStates`** are now implemented across
  all patched SunstoneOS kernels (`include/sunstone_current_tcb.h`).
- **Open (item 7).** Removing `DSB SY` and `DAIF` brackets from `ICC_PMR_EL1`
  writes requires checking `ICC_CTLR_EL3.PMHE` readback on the board and
  qualifying an eight-core session with SGI, timer, and floating-point load
  (record `smp-heterogeneous-supervised-session`).
- **Out of scope.** Masking interrupts from EL0 via `SCTLR_EL1.UMA` (which
  switches masking from GIC PMR to `DAIF`), lazy FPU context switching, and
  automatic clock-aware cross-cluster migration remain excluded until a
  measured consumer requires them.
