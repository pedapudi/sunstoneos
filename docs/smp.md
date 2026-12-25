# FreeRTOS SMP port and QEMU scheduling models

SunstoneOS runs FreeRTOS in symmetric multiprocessing (SMP) mode, where
multiple CPU cores share one kernel image and schedule tasks concurrently.
Physical A733 hardware already boots and runs all eight cores under this port
with the partitioned scheduler ([CPU status](status/cpu.md),
[scheduler status](status/scheduler.md)). The separate Quick Emulator (QEMU)
targets documented on this page (`smp-kernel-model`, `smp-context-model`, and
`smp8-soak-model`) test the port, context switching, migration, and
synchronization on emulated Cortex-A55 and Cortex-A76 cores without board
hardware.

The port adapts the non-Memory Protection Unit (non-MPU) path of the pinned
[FreeRTOS Cortex-R82 port](https://github.com/FreeRTOS/FreeRTOS-Kernel/tree/97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2/portable/GCC/ARM_CR82).
Dependency revisions and SHA-256 hashes are locked in
[sources.lock.json](../sources.lock.json). CMake applies the project patches
(`patches/freertos-smp-*.patch` and `patches/freertos-partitioned-*.patch`) to
cached copies so the downloaded upstream archive and its MIT license notices
stay unmodified. QEMU startup, interrupt setup, configuration, and linker
scripts live under [platform/qemu-smp](../platform/qemu-smp).

## Startup and exception handling

On `platform/qemu-smp`, core 0 builds shared page tables and initializes the
Generic Interrupt Controller version 3 (GICv3) distributor. Core 0 starts
secondary cores through QEMU's Power State Coordination Interface (PSCI)
`CPU_ON` hypervisor call (`HVC` with `virtualization=off`). Each core sets up
its exception stack, initializes its GICv3 redistributor and CPU interface,
stores its logical core index in `TPIDR_EL1`, and completes a startup barrier
before launching tasks.

In the QEMU SMP models, tasks execute at Exception Level 0 (EL0, unprivileged
mode) and invoke Supervisor Calls (`SVC`) to enter Exception Level 1 (EL1) for
interrupt masking, cross-core interrupts, and yields. (In the integrated A733
OS image, trusted application and service tasks run at EL1 in one address space
as documented in [memory protection](memory-protection.md).) Both privilege
levels read the core index and current task handle directly from `TPIDRRO_EL0`
as described below. Core 0 runs a 1 kHz scheduler time base, and
software-generated interrupts (SGIs) request cross-core scheduling work.

In the QEMU memory map, executable code is mapped read-only at `0x41000000`
and writable data starts at `0x41200000` with execute-never permissions.
Peripherals use device memory attributes, and 128 MiB of RAM uses shared
write-back cacheable attributes. Because the QEMU non-MPU models map all RAM
and peripherals to tasks, they provide no inter-task isolation. Mapping code
read-only satisfies Arm's rule that privileged EL1 code must not execute from
EL0-writable memory
([Arm memory-protection guide](https://developer.arm.com/-/media/Arm%20Developer%20Community/PDF/Learn%20the%20Architecture/Providing%20protection%20for%20complex%20software.pdf)).

The SMP port patches keep task interrupt masking on the GIC Priority Mask
Register (`ICC_PMR_EL1`) so higher-priority interrupts remain unmasked, keep
`DAIF.I` set inside `SVC` handlers until exception return so a context switch
never saves a half-finished supervisor call, enforce hardware memory barriers
(`DMB ISH`) in `portMEMORY_BARRIER()`, and index cores by the platform logical
ID in `TPIDR_EL1`.

## Port operations avoid supervisor calls and shared lines

The port patches (`patches/freertos-smp-c.patch`,
`patches/freertos-smp-asm.patch`, and `patches/freertos-smp-macro.patch`)
eliminate redundant supervisor calls, cross-core false sharing, and
unnecessary barriers.

- **Current task and core ID in `TPIDRRO_EL0`.** Context restore writes the
  resumed task's task control block (TCB) pointer to bits `[47:0]`, the core
  index to bits `[55:48]`, and an EL1-privilege flag to bit `56`. Task
  selection updates `TPIDRRO_EL0` whenever it switches the running task so the
  register stays synchronized with `pxCurrentTCBs`. Both `ucPortGetCoreID()`
  and `xTaskGetCurrentTaskHandle()` read `TPIDRRO_EL0` with one `MRS`
  instruction. Because a task's own TCB pointer never changes during migration,
  reading it needs no interrupt mask.
- **Zero TCB field fallback before first task.** `TPIDRRO_EL0` resets to an
  unknown value, so startup code (`apps/os/continue.S` on A733, reset state in
  QEMU) clears it before any kernel call. While bits `[47:0]` read zero,
  `ucPortGetCoreID()` and `xTaskGetCurrentTaskHandle()` fall back to the
  supervisor-call path, keeping pre-scheduler code safe.
- **Inline EL1 interrupt masking.** `portDISABLE_INTERRUPTS()`,
  `portENABLE_INTERRUPTS()`, `uxPortSetInterruptMask()`, and
  `vPortClearInterruptMask()` test bit `56` of `TPIDRRO_EL0`. EL1 tasks write
  `ICC_PMR_EL1` inline followed by `DSB SY` and `ISB SY` without modifying
  `DAIF` (opening to the core's current reschedule-band mask when unmasking).
  EL0 tasks always keep the `SVC` path because restore clears bit `56` for
  them.
- **One 64-byte cache line per core and per lock.** All per-core port fields
  (`ullTaskHasFPUContext`, `ullOwnedLocks`, `ullOpenMask`,
  `ullCriticalNesting`, `ullPortYieldRequired`, and `ullPortInterruptNesting`)
  live inside one 64-byte-aligned `PortCoreState_t` entry in
  `xPortCoreStates[configNUMBER_OF_CORES]`, removing cross-core false sharing
  across cores. Each global port lock (`eIsrLock` and `eTaskLock`) occupies its
  own 64-byte `PortLock_t` line (`xPortLocks`) with its recursion count. Each
  core's `pxCurrentTCBs` pointer also occupies its own 64-byte line in
  SunstoneOS kernels ([include/sunstone_current_tcb.h](../include/sunstone_current_tcb.h)).
- **Lock-free SGI handler and partitioned tick.** `FreeRTOS_SGI_Handler()`
  takes no locks and sets no yield flag because the partitioned scheduler's
  interrupt-exit path inspects published owner work directly. On SMP builds,
  `FreeRTOS_Tick_Handler()` uses `ssKernelTickEnter()` and `ssKernelTickExit()`,
  removing the global ISR lock from the tick path.

The global port locks (used by public `taskENTER_CRITICAL` compatibility
sections) are first-in, first-out (FIFO) ticket locks built with Arm Large
System Extensions (LSE) atomics (`-march=armv8.1-a+lse`). Acquisition uses
`LDADDA` to reserve a ticket in the upper halfword, waiters sleep in a
`SEVL`/`WFE`/`LDAXRH` loop (avoiding bus spinning until `STLRH` clears the
exclusive monitor and triggers an event), and release increments the low owner
halfword with `STLRH`. For latency attribution comparisons in recorder builds,
`-DSUNSTONE_LOCK_TAS_CONTROL=1` selects the legacy test-and-set spinlock with
explicit `DMB SY`, `DSB SY`, `SEV`, and `ISB`. Board lock qualification is
recorded in [scheduler locks status](status/scheduler-locks.md), and
[multicore-performance-1025.md](designs/multicore-performance-1025.md) holds
the original lock benchmark details. Removing `DSB SY` from `ICC_PMR_EL1`
writes remains open ([heterogeneous SMP design](designs/smp-heterogeneous.md)).

### Measured cost

These QEMU figures predate the partitioned scheduler.

When the port optimizations above were first evaluated on the pre-partitioned
FreeRTOS SMP kernel, a two-core QEMU image counted exact retired instructions
(`INST_RETIRED` under `-icount shift=0`). Both that baseline kernel and its
`checks/smp-port-cost.py` script have since been replaced by the partitioned
scheduler, and the historical records remain archived in
`docs/evidence/multicore-performance-1025.jsonl`. Each single-operation number
is the minimum of 16 samples minus an empty bracket, and the round trip is the
mean of 256 samples.

| Operation | Base | Changed |
| --- | ---: | ---: |
| Critical-section pair, EL1 task | 487 | 296 |
| Critical-section pair, EL0 task | 487 | 368 |
| Current-task read, EL1 or EL0 task | 170 | 11 |
| Notification given to caller and taken | 1,644 | 656 |
| Notification waking a higher-priority task on the same core, to first instruction | 2,779 | 1,320 |
| Cross-core notification round trip, total instructions across both cores | 29,236 | 12,191 |

The cross-core round trip dropped by 58% (meeting the 30% reduction target).
Instruction-model medians on a cached eight-core diagnostic image (since
retired) showed similar reductions per function call.

| Function | Base (instructions, SVC, DSB, ISB) | Changed (instructions, SVC, DSB, ISB) |
| --- | --- | --- |
| `ucPortGetCoreID` | 121, 1, 1, 1 | 5, 0, 0, 0 |
| `FreeRTOS_SGI_Handler` | 479, 2, 24, 12 | 15, 0, 0, 0 |
| `FreeRTOS_Tick_Handler` | 2,071, 12, 36, 23 | 1,667, 7, 32, 15 |
| `vTaskSwitchContext` | 1,747, 10, 47, 24 | 305, 0, 9, 0 |
| `vTaskExitCritical`, EL0 task | 373, 2, 19, 5 | 255, 1, 18, 4 |

QEMU models no inter-core cache coherence or DRAM refills, so emulator
instruction counts measure code-path instruction counts without modeling board cycle latency.

### SGIs leave EL1 code without a supervisor call

`vInterruptCore(ulInterruptID, ucCoreID)` encodes the target with
`portSGI1R_VALUE` (on the A733, `(core << 16) | 1 | (sgi << 24)` to place the
logical core in `Aff1` with target-list bit 0) and reads `TPIDRRO_EL0` once.
When a task has resumed on this core and either bit `56` is set (EL1 task or
handler interrupting one) or `xPortCoreStates[core].ullPortInterruptNesting`
is nonzero (an EL1 handler interrupting an EL0 task), it writes
`ICC_SGI1R_EL1` directly after `DSB ISHST` (adding `ISB SY` for EL1 task
context, while exception return synchronizes ISRs). EL0 tasks and pre-scheduler
code use `SVC 117` because `ICC_SGI1R_EL1` is undefined at EL0 (Arm GICv3
Architecture Specification IHI 0069G §12.2.21).

In the 2026-10-24 emulator comparison on the pre-partitioned tick, adding
direct EL1 SGI writes and affinity-aware time-slice checks eliminated all
unnecessary time-slice SGIs on zero-wake ticks.

| Metric | Base | Changed |
| --- | --- | --- |
| Ticks waking no task (count, median, max instructions, median SVC, DSB, SGIs) | 16, 1,345, 1,667, 5, 28, 5 | 9, 554, 590, 0, 18, 0 |
| Pended ticks (count, median instructions) | 15, 229 | 8, 231 |
| Ticks waking tasks (count, total SGI sends) | 36, 246 | 47, 177 |
| `vInterruptCore` median (instructions, SVC, DSB, ISB) | 161, 1, 2, 1 | 18, 0, 1, 0 |
| SGI handler calls and `vTaskSwitchContext` calls | 407 and 708 | 185 and 480 |

## Each task keeps its own thread pointer

Context save stores `TPIDR_EL0` in the second word of the saved `X30` stack
pair (unused by the upstream port), and context restore reloads it. Exception
entry and exit leave `TPIDR_EL0` untouched because EL1 kernel code does not
use it. When `pxPortInitialiseStack()` builds a task's initial stack,
`prvThreadLocalBlock()` reserves and initializes the task's copy of the
image's `.tdata` and `.tbss` thread-local storage (TLS) template at the top of
the stack following the AArch64 Variant 1 TLS ABI (a 16-byte thread control
block followed by aligned TLS data) and stores the resulting thread pointer in
the initial `TPIDR_EL0` slot. Images with no `thread_local` data allocate zero
extra stack bytes and store 0
([application guide](application-guide.md#one-application-has-many-tasks)).

## Concurrency evidence

`smp-kernel-model` (`checks/smp-kernel.c`) runs four statically allocated
tasks across two emulated cores. A producer pinned to core 0 and a consumer
pinned to core 1 exchange 256 messages of 256 bytes while verifying core
affinity and retaining distinct values in floating-point register `d8` across
blocking delays. Two lower-priority background tasks (one per core) contend on
a mutex to update a shared counter and 32 matching words without voluntary
yields. The check requires ordered, intact messages, preserved `d8` values, at
least 256 ticks, and progress from both background tasks within a 10-second
host timeout.

Three bounded trials passed on 2026-10-16 (ELF SHA-256
`3ed2e5e54051046c85f8c176350631e6f9229aa1670aa82fe93681474d456c0c`, 30,400
bytes code/rodata, 150,880 bytes RAM, archived under
`~/.cache/sunstoneos/evidence/smp-20261016/{final,manifest}.json`).

After configuring the [build environment](build.md), build and run the model.

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" --target smp-kernel-model -j 8
python3 tools/check-smp.py "$cache/build/qemu-virt/smp-kernel-model.elf" \
  --qemu "$cache/host/usr/bin/qemu-system-aarch64"
```

## Register state survives task migration

`smp-context-model` (`checks/smp-context.c`, `checks/smp-context.S`) migrates
two tasks back and forth across two cores for 32 rounds (64 migrations total).
Each task loads distinct test patterns into `x0` through `x30`, all 32 vector
registers `q0` through `q31`, condition flags (`NZCV`), all four floating-point
rounding modes (`FPCR`), and status flags (`FPSR`), while recording its stack
pointer. A controller flips each task's core affinity while patterns are live
and also triggers yield supervisor calls before comparing every register on the
destination core.

One bounded run passed all 64 migrations on 2026-10-16 (ELF SHA-256
`305e611d82e79e34dd23fbbf06057565dcb6dc80c9473cc9fa3e38b7ea5f5547`, 25,720
bytes code/rodata, 181,936 bytes RAM, archived under
`~/.cache/sunstoneos/evidence/smp-context-20261016/`).

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" --target smp-context-model -j 8
python3 tools/check-smp.py "$cache/build/qemu-virt/smp-context-model.elf" \
  --case context --qemu "$cache/host/usr/bin/qemu-system-aarch64" \
  --evidence "$cache/evidence/smp-context-check.json"
```

## Eight emulated cores pass a scheduling soak

`smp8-soak-model` (`checks/smp8-soak.c`) compiles the same port and partitioned
scheduler with `SUNSTONE_SMP_CORES=8` and runs four concurrent workloads.

- A token completes 64 laps around a ring of eight queues (one pinned receiver
  per core), generating cross-core wakeups and SGIs at every hop.
- Every ring hop and mover iteration updates and verifies 16 shared words
  under one mutex.
- Two mover tasks migrate across all eight cores for 32 rounds while retaining
  callee-saved floating-point registers across blocking delays.
- Eight lowest-priority tasks (one pinned per core) loop without yielding and
  verify their core ID and floating-point registers, proving timer and SGI
  preemption on every core.

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" --target smp8-soak-model -j 8
python3 tools/check-smp.py "$cache/build/qemu-virt/smp8-soak-model.elf" \
  --case soak8 --trials 10 --qemu "$cache/host/usr/bin/qemu-system-aarch64" \
  --evidence "$cache/evidence/smp8-soak.json"
```

Ten consecutive trials passed on 2026-10-20, and ten trials each of the soak,
queue, and migration models passed on 2026-10-22 under both `--cpu cortex-a55`
and `--cpu cortex-a76`. Because QEMU runs identical emulated cores with
sequentially consistent memory, these tests verify scheduler and port logic
across eight participants without modeling physical A55/A76 heterogeneity,
weak memory ordering, or cache-line latency.

## Relationship to physical A733 integration

Physical A733 images replace `platform/qemu-smp` with the native cached
eight-core platform (`platform/a733-smp-cached/` and `apps/os/`) and link the
[SMP C/C++ runtime](smp-runtime.md). All eight physical cores now boot, run
application workloads, and support coherent memory and mimus recognition on
the board ([CPU status](status/cpu.md), [mimus status](status/mimus.md)).
Repeated physical startup, longer multi-hour workloads, full interrupt-nesting
qualification, and fault containment remain open board work.
