# Scheduler step timing

The scheduler latency tracer and its performance-counter profiles are
implemented and tested on the host. Physical board results qualify the specific
image revisions recorded in
[the scheduler latency evidence](../evidence/scheduler-latency-measurement.jsonl).
The 10 µs task-wake target and 25 µs masked-span target remain open under full
load.

When built with `SUNSTONE_SCHED_LATENCY_TRACE=ON`, the CPU latency application
(`apps/latency/`) records scheduler command durations, control-drain passes,
interrupt exits, and lock-wait intervals. All timestamps read the AArch64
architectural virtual counter (`CNTVCT_EL0`) and store raw counter ticks
alongside the hardware counter frequency (24 MHz on the A733) so host decoders
convert ticks without rounding loss.

## Real-time wake qualification uses local timers

In the `ret-latency-bar` recipe, CPU0 releases its own wake task from the
scheduler tick, while CPUs 1 to 7 expire their own one-tick waits on their
local physical timers (Private Peripheral Interrupt 30, PPI 30) while CPUs 4 to
7 stream memory (`SUNSTONE_LATENCY_RELEASE_MASK=0x01`,
`SUNSTONE_LATENCY_STREAM_MASK=0xf0`). Both sides of a wake comparison must use
the same release mask. The precise-wait and neural processing unit (NPU)
fixtures keep release mask `0x21` so CPU0 also exercises a cross-core
notification to CPU5 alongside the local timeout paths.

The `ret-latency-bar` gate recipe enables one 256 KiB DynamIQ Shared Unit (DSU)
L3 way group for CPUs 0 to 3 (`SUNSTONE_LATENCY_L3_PARTITION=ON`) and omits
floating-point (FP) register saves on interrupt request (IRQ) entry
(`SUNSTONE_IRQ_FP_UNSAVED=ON`). Comparing the shipped exception defaults sets
both `SUNSTONE_LATENCY_L3_PARTITION=OFF` and `SUNSTONE_IRQ_FP_UNSAVED=OFF`.

In the `top` workload (`SUNSTONE_LATENCY_SYSINFO_TOP=ON`), CPU0 scans the
system-information registry every 10 ms. Comparing CPU0's periodic timer
against its one-shot timer sets `SUNSTONE_LATENCY_RELEASE_MASK=0x00` and keeps
`SUNSTONE_LATENCY_STREAM_MASK=0xf0`, so all eight wake tasks use the same
one-tick delay in both timer modes. The workload report times the CPU6 and CPU7
memory streams from their first sweep to their last complete sweep. After the
load stops, it counts CPU0 timer interrupts and samples CPU0's
scheduler-accounted idle time over a 100 ms quiet window. In the one-shot
build, it also measures elapsed time in the masked barrier and
wait-for-interrupt (WFI) path during that window. A remote observer reads the
running total at both ends without interrupting CPU0, marking the field
unavailable if CPU0 modifies it during either read. Because that interval
includes timestamp overhead, it measures software idle accounting without measuring
hardware clock gating or electrical power. Each evidence entry in
[the scheduler board records](../evidence/scheduler.jsonl) names its timer mode
and build flags.

To reproduce the CPU0 timer comparison, configure the `latency` application
with `SUNSTONE_LATENCY=ON`, `SUNSTONE_SCHED_LATENCY_TRACE=ON`, and
`SUNSTONE_LATENCY_SYSINFO_TOP=ON`. Compile in
`SUNSTONE_LATENCY_TOP_PERIOD_US=10000` and
`SUNSTONE_LATENCY_A76_BYTES_PER_SECOND=0,0` for unpaced streams, and supply no
input file. Toggle only `SUNSTONE_CPU0_PERIODIC_TICK` between the two builds.
Run three interleaved pairs in periodic/one-shot, one-shot/periodic, and
periodic/one-shot order. Retain every sample, including the first wake after
load begins, and compare each secondary core's worst busy wake across the three
runs against its periodic maximum plus 24 counter ticks (1 µs at 24 MHz).

## The reference sequence preserves task ownership and interrupt ordering

The pinned upstream FreeRTOS Kernel revision is
`97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2`, locked in
[`sources.lock.json`](../../sources.lock.json). Its provenance and MIT license
are documented in [the source inventory](../sources.md). Cached files live
under `~/.cache/sunstoneos/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2/`.

| Reference file | SHA-256 |
| --- | --- |
| `tasks.c` | `6de295f333f31818de546d6eb72b877c5a6964980f14f80bc1e17b19b7ff9fc4` |
| `portable/GCC/ARM_CR82/port.c` | `a50f39eba3ae851582abe69820a3f99ec3bd36cdbe53e2d33e4c4ddd29339cbe` |
| `portable/GCC/ARM_CR82/portASM.S` | `58d09b6ce2e19189db7e02b278ade9d7cf9a4bbe0411117ebf5cfd0973f1a69c` |

Upstream `vTaskSuspend` enters a critical section, acquires the global task and
interrupt locks, removes the task from scheduling and event lists, clears its
notification wait state, and requests local rescheduling or remote eviction
before leaving the critical section.

The [partitioned scheduler adapter](../../kernel/scheduler/freertos.c) replaces
that global sequence with per-owner ownership. General control operations
serialize through a per-task first-in, first-out (FIFO) ticket lock.
Self-suspension borrows the running task's execution lifetime and atomically
publishes suspension and saved-frame bits before raising the interrupt mask, so
no counted reference stays on a suspended stack. Under the API mask, it updates
only the calling task's local queue state and enters saved-frame task selection
without draining unrelated control records. Resuming clears logical suspension
while preserving the saved-frame bit, which only the owning CPU clears after
saving the frame. Migration and deletion require matching saved-context
acknowledgments. If the caller already holds a lock, selection is deferred
until the outer release while local invalid state stays marked, and the
deferred command record covers only the local commit.

General maintenance processes at most `SS_OWNER_BATCH` records (16 in the
default configuration) per pass. A per-pass visited bitmap prevents a reissued
hint from triggering a second visit in the same entry. FIFO, notification,
object, and administration lock acquisitions during maintenance use one
nonblocking try-lock attempt. A busy resource parks its control record until
the matching release signals it. Parking publishes pending and parked bits
before storing the resource pointer, then rechecks the resource to close any
concurrent release race. Control preparation opens both the Generic Interrupt
Controller (GIC) Priority Mask Register (PMR) and `DAIF.I` so ordinary API
interrupts can run between short masked local commits. Nested interrupt exits
preserve pending work and skip owner reentry while preparation is active.

When a control record unlocks, it signals waiting FIFO contenders before
running reference release or retirement callbacks. A second wake event runs
only when those callbacks execute, because deferring the first event across
callbacks could strand a waiter. The tracer timestamps both boundaries. General
non-self handle admission and publication still raise the API mask, and their
FIFO wait has no established 25 µs upper bound.

Upstream interrupt entry saves general and floating-point registers, increments
interrupt nesting, acknowledges the interrupt, calls the C handler, masks IRQ
entry, signals end of interrupt, unwinds nesting, switches tasks if requested,
and restores context. The partitioned port inserts owner maintenance between
end of interrupt and task selection, guarded by the interrupted PMR value and
an active-owner flag against reentry. Control preparation opens the API mask
between local commits while local queue and deadline work holds the API mask.
A clean interrupt wake can jump straight to saved-frame selection when a
higher-priority task is already ready and no control work, object repair, due
deadline, or expired time slice needs maintenance. The detailed IRQ trace
records the PMR guard, eligibility check, maintenance or direct-switch
decision, and saved-frame selection separately. The partitioned
software-generated interrupt (SGI) handler leaves yielding to owner exit so an
empty SGI triggers no switch. An API yield inside a private object section is
deferred until outer release so port restoration cannot reopen that lock early.

CPU0 advances global scheduler time when local timers are absent or when
`SUNSTONE_CPU0_PERIODIC_TICK=ON`. Its periodic tick handler processes at most
three overdue ticks per hardware interrupt and publishes due work, marking
local rescheduling directly and sending SGIs only to remote owners with due
work. The tracer records the complete C tick dispatch interval including the
latency workload's wake hook, which opens API interrupts between its eight
notifications. Interrupt-exit owner work carries separate timestamps. A733
interrupt and CPU identity contracts are documented in
[the multicore reference audit](../a733-multicore-reference-audit.md).

## Records retain complete maxima and expose missing observations

Each CPU retains its longest general command and its longest self-suspension
measured from the mask call to the C task-selection marker. General commands
log reference, publication, drain, and time-slice boundaries. Direct
self-suspension logs unmasked borrowed reference and publication, then mask
admission, local commit, frame save, and C selection. Because `masked_c_ticks`
starts just before the mask call and excludes recorder finalization and final
assembly restoration, continuous hardware exclusion requires a matching
exception-span record. Separate per-step maxima can come from different
commands. Each CPU also retains the individual records of its longest control
drain and the maintenance totals of its longest interrupt exit.

When `SUNSTONE_LATENCY_RESTORE_SPANS=ON` is enabled, the exception-span
recorder extends API-mask tracking through the final software return hook in
assembly, capturing windows where `DAIF.I` is clear while PMR still masks API
interrupts. A generic `FromISR` close can defer when `DAIF.I` is set if no
later endpoint runs before the port opens both masks, so a serialized endpoint
when both PMR and `DAIF.I` admit API interrupts remains necessary. Spans
starting at a batch-end remask cover the subsequent masked work.

Each CPU allocates fixed diagnostic storage for 16 lock waits exceeding 5 µs
(`SS_SCHED_TRACE_WAITS`), 16 recent interrupt exits and task selections
(`SS_SCHED_TRACE_HISTORY`), and 512 CPU0 timer intervals
(`SS_SCHED_TRACE_TICKS`). Overflow counters record any omitted entries while
retaining the global maximum independently, so diagnostic storage bounds never
alter scheduler behavior. Generation-checked atomic holder metadata identifies
the lock holder observed on arrival. Unmatched releases, competing
predecessors, or overflowed timer tables leave a wait unclassified to avoid
guessing its cause. An overlapping timer interrupt proves observed interference
without blaming the entire wait on that interrupt.

Aggregate lock-wait counters and masked-span lock waits measure the same
interval, from just before ticket reservation to acquisition before recorder
bookkeeping runs. Uncontended acquisitions are included, while recursive
re-entries increment acquisition counts without adding wait samples. Hold time
starts at acquisition and includes recording overhead incurred while holding
the lock. The scheduler trace captures the wider task-lock wrapper interval
including holder snapshots, sharing timestamps with the aggregate recorder's
FIFO fields for the global task lock.

Trace format version 5 links each busy wake to the latest completed selection of
its task before task entry, then matches that selection to its interrupt exit.
Events after task entry are excluded. The report keeps the longest busy wake,
counts of fast, slow, and unmatched samples, and counts and durations of
intervening interrupt exits. Any missing history row is marked explicitly, and
an intervening interrupt marks single-exit attribution unmatched while keeping
the selecting event. CPU0's longest wake retains an enclosing window of 16
interrupts and 16 selections with interrupt IDs, interrupted state, and owner
intervals. Atomic generation checks discard overwritten history rows in one
bounded copy, marking incomplete copies explicitly. Only task-identity capture
holds the API mask, while history copying runs unmasked.

The workload waits until every memory-streaming worker is suspended (including
simultaneous post-traffic suspends) before the wake tasks freeze their per-CPU
recorders. The diagnostic acknowledgment query requires both suspended
execution state and an owner-cleared saved-frame bit, because logical task
state alone can precede the frame save. The trace appends a versioned,
64-byte-aligned tail to the base latency report within the 128 KiB
(`131,072`-byte) traced result limit.

A release can fail to produce a wake sample for two recorded reasons. Either
the previous wake task has not finished (`LATENCY_DROP_PENDING`), or the core
was running a task outside the phase's admitted set when the wake became ready
(`LATENCY_DROP_UNADMITTED`, for example a non-idle task during the idle phase).
The report ends with `struct latency_drop_report`, recording exact counts for
each core, phase, and reason plus the first four drop events per slot (counter
value, sample index, and the running task's handle and name for unadmitted
releases). The releaser marks drops in the target core's wake slot (a cache
line it already writes) and the wake task logs them on its next wake. The
decoder accepts a missing period explained by a recorded drop because kept
samples remain intact and late pending wakes are still measured, while any
unexplained missing period fails validation.

All recorded durations are raw and include counter-read and bookkeeping
overhead with no constant subtraction. The default workload collects 64 idle
and 128 busy samples per CPU, supporting exact maxima and phase comparisons, while
99.99th-percentile qualification requires longer runs.

## Per-core PMU windows retain separate event banks

Setting `SUNSTONE_SCHED_PMU=ON` wraps saved-frame C selection, each control
record body, and CPU0's instrumented tick handler with Arm Performance
Monitoring Unit (PMU) counter windows. This option requires exclusive PMU
ownership and conflicts with `SUNSTONE_LATENCY_PMU`, `SUNSTONE_PMU_ACCOUNT`,
`SUNSTONE_PMU_RESULT`, `SUNSTONE_LATENCY_CONTROL`, and `SUNSTONE_IRQ_COUNT`.
Counters arm only after the application confirms top CPU clocks, and each
Exception Level 1 (EL1) core configures and reads only its own counters per
[the CPU PMU interface](../cpu-pmu.md).

Because six event counters are available, measurements split across two banks.
Both banks count L1 data refills (`0x03`), L1 instruction refills (`0x01`), L2
refills (`0x17`), data translation lookaside buffer (TLB) walks (`0x34`), and
instruction TLB walks (`0x35`). The sixth counter records attributable L3
refills (`0x2a`) in bank 0 and backend stall cycles (`0x24`) in bank 1. The
cycle counter runs at full CPU clock with 64-bit overflow tracking. Hardware
capability registers (`PMCEID0_EL0`, `PMCEID1_EL0`) flag unsupported events.
Attributable L3 refill counts core-attributed refills and excludes total cluster
traffic.

Each PMU window identifies itself using the address of a stack-local scope byte
so no live cookie spills to the stack after counters start. Admission masks
local IRQ entry until the scope and sequence are published, then enables
counters. Ending a window validates core and scope, masks IRQs across counter
freeze and reads, and restores IRQ state before writing results. A rejected
nested scope cannot close its parent window and writes no counter state, so
nested rejection counts stay explicitly unavailable.

The 11,712-byte report (`struct ss_sched_pmu_report`) keeps the highest-cycle
invocation per core, window kind, and bank alongside total completed
invocations. Banks come from distinct invocations and are never merged into one
sample. Tick windows alternate banks while other window kinds select a bank
from the core index. Empty-window blank measurements are stored raw without
subtraction, and a blank window can complete in less than one 24 MHz counter
tick while still accumulating CPU cycles. Selection trace helpers run outside
the selection PMU window, while control and tick windows include existing
latency observers. Port restoration and final mask hooks lie outside C
selection. Each pinned wake worker freezes its PMU recorder before publishing
its parked acknowledgment, and the controller verifies all eight freezes before
snapshotting the report.

The idle hook executes `DSB SY; WFI`. Suspend, selection, and cross-core
notification issue no cache maintenance or TLB invalidation. Boot, terminal
retirement, optional TLB diagnostics, and device direct memory access (DMA)
use separate paths. Source inspection alone cannot verify hardware cache
retention across WFI.

## Cause capture separates release, barrier and line-transfer costs

`SUNSTONE_LATENCY_CAUSE=ON` distinguishes cache-line migration from other cores
and Data Synchronization Barrier (`DSB`) stalls after GIC register writes as
candidate causes of backend stalls in CPU0's periodic tick. It owns
the PMU cycle counter exclusively and excludes `SUNSTONE_SCHED_PMU`,
`SUNSTONE_LATENCY_PMU`, `SUNSTONE_PMU_ACCOUNT`, `SUNSTONE_PMU_RESULT`,
`SUNSTONE_LATENCY_CONTROL`, and `SUNSTONE_IRQ_COUNT`. Each CPU enables its
cycle counter (with Exception Level 0 read access) on its first interrupt after
arming.

The capture comprises three measurements.

1. **Tick segments.** Around each of the workload's eight notifications, the
   tick records total release cycles, the SGI sub-interval (from the pre-SGI
   barrier through the SGI register write), and the interrupt-mask restore
   tail. Around each core's deadline scan step, it records scan cycles and any
   forced SGI. The report retains the longest complete tick (all eight targets
   released) with absolute cycle stamps plus per-target counts, sums, and
   maxima for idle and busy phases.
2. **Barrier microbenchmark.** After the workload ends, CPU0 collects 64 raw
   samples per case (one per tick with IRQs masked) across 15 instruction
   sequences (`SS_CAUSE_CASES`), covering an empty body, `ISB`, `DSB ISH`,
   `DSB SY`, a store alone and with each DSB, `ICC_SGI1R_EL1` writes (alone,
   with DSB, and with ISB plus DSB, targeting CPU1 and waiting for CPU1's
   receipt between samples), and unchanged `ICC_PMR_EL1` writes alone and with
   `DSB SY`.
3. **Cache-line exchange.** After 256 local store-load references, CPU0 bounces
   one write-back cache line 256 times with CPU1 (same A55 cluster) and 256
   times with CPU6 (Cortex-A76), timing each round trip within a 250 ms
   deadline. Half a round trip estimates one transfer including peer polling.

Five 32-bit event counters record L1 instruction refills (`0x01`), L1 data
refills (`0x03`), L2 data refills (`0x17`), attributable L3 data refills
(`0x2a`), and backend stall cycles (`0x24`) at EL0 and EL1, taking modular
differences modulo 2^32 for each segment and summing complete ticks per phase.

Each core also captures nine DSU registers at EL3 boot before any partition
write (`CLUSTERIDR_EL1`, `CLUSTERCFR_EL1`, `CLUSTERPARTCR_EL1`,
`CLUSTERTHREADSID_EL1`, `ACTLR_EL3`, `CLUSTERPWRSTAT_EL1`,
`CLUSTERACPSID_EL1`, `CLUSTERSTASHSID_EL1`, and `CLUSTERTHREADSIDOVR_EL1`),
plus four partition write/readback words when `SUNSTONE_LATENCY_L3_PARTITION`
is active (`struct ss_latency_cause_dsu`).

The cause report (`struct ss_latency_cause_report`) occupies 17,328 bytes, the
line-exchange report occupies 3,392 bytes, and a 64-byte footer records their
offsets. The base cause profile reserves a 147,456-byte result limit, with
additional space added automatically for optional cause sections
(`SUNSTONE_LATENCY_SERVICE_CYCLES` adds 32,768 bytes,
`SUNSTONE_LATENCY_BAND_SWITCH` adds 4,096 bytes,
`SUNSTONE_LATENCY_WAKE_SEGMENTS` adds 65,536 bytes, `SUNSTONE_LATENCY_NPU` adds
4,096 bytes, and `SUNSTONE_LATENCY_NC` adds 4,096 bytes). All hooks compile out
when disabled so production images include none of this code.

### QEMU cache-line footprint tracking and budgets

Cache-line attribution uses the eight-core Quick Emulator (QEMU) model with
`tools/qemu-tick-footprint.c`, a Tiny Code Generator (TCG) plugin that logs
CPU0's instruction and data accesses between tick hooks during busy ticks.
`tools/tick-footprint.py` splits each tick at release and scan hooks, maps
data addresses to variables and fields via DWARF debug metadata, maps code
addresses to source lines, and counts distinct 64-byte lines first touched in
each segment across operating system, exception stack, fixture, and diagnostic
classes.

Predictions separate lines written by other cores between ticks (which miss to
DRAM on every busy tick) from lines touched only by CPU0 (which usually stay in
CPU0's private caches). In board record `1794508626388886966-ae6d2457`, scaling
earlier refill counts by first-touch ratios predicted 105,000 to 132,000 summed
cycles for remote releases and 50,000 to 75,000 cycles outside releases and
scans, and the board measured 96,603 and 46,703 cycles (saving about 1,274
cycles per removed refill, matching the 1,268 cycles per refill from record
`1794504237145636168-9aa4ebd9`).

`checks/tick-footprint-budget.py` enforces per-structure data line ceilings
from `checks/tick-footprint-budget.json` across the first 240 busy ticks using
single-threaded QEMU with deterministic instruction counting
(`-accel tcg,thread=single -icount shift=0,sleep=off`). The busy phase spans
2,599 ticks and requires at least 200 traced ticks. The plugin reads the
executing core from `TPIDR_EL1` once per translation block because
single-threaded TCG callbacks report the virtual CPU that translated the block,
which can differ from the executing CPU. Code line counts are computed relative to each function
start so unrelated layout shifts do not invalidate them, and are reported
without failing the check.

CPU0's own release normally inserts its wake task directly into CPU0's runqueue
(budgeted at 3 `ssKernelCPUs` lines). When CPU0 is draining controls or another
core holds the control gate, it routes through `ss_owner_publish` instead
(budgeted at 5 `ssKernelCPUs` lines). The budget check tracks both paths
separately and verifies its classifier on a forced five-line window before
checking the trace. Because each core records its running task handle and idle
flag in its own wake slot via `traceCURRENT_TCB_SET`, sample admission adds no
extra cache line and touches no `pxCurrentTCBs` line.

## The control phase retains enough samples for the requested percentile

`SUNSTONE_LATENCY_CONTROL=ON` appends a control phase to the latency workload.
With `SUNSTONE_LATENCY_CONTROL_MODE=busy`, memory streaming continues while
cores 1 to 7 run local control interrupts and interrupt-woken tasks at 1, 2, 4,
8, 10, 4, and 4 kHz. With `SUNSTONE_LATENCY_CONTROL_MODE=idle`, memory traffic
stops and all seven secondary cores run 10 kHz control interrupts only. The
controller checks progress every 20 ms with no per-tick ring consumer.

Each selected task path collects 10,000 accepted samples, and each control
interrupt path collects 10,001 entries to yield 10,000 period-error intervals.
Missed periods, notification errors, and incomplete counts halt collection,
wait for all writers to acknowledge stop, and suspend measurement tasks before
snapshotting results and freezing mask recording. The outer control IRQ wrapper
(`runtime/control_irq.c`) handles its owned PPIs before forwarding other
interrupts to the base latency wrapper (`runtime/latency_irq.c`), which
continues recording CPU0's scheduler timer.

The 64-byte-aligned control tail occupies 17,536 bytes. The full report takes
81,408 bytes without scheduler tracing and fits inside the 131,072-byte limit
with version-5 tracing enabled, within a 15-second run budget
(`SUNSTONE_LATENCY_RUN_US=15000000`). Control builds reject `SUNSTONE_LATENCY_PMU`
and `SUNSTONE_PMU_ACCOUNT`.

The host decoder validates identities, sample counts, histogram bounds, and
shutdown acknowledgments, comparing p99.99 deadline-to-task-start latency
against 10 µs and mask and task-lock maxima against 25 µs while reporting
handler-entry delay, handler-to-task gap, and period jitter separately.
Meeting those recorded targets does not qualify startup, uninstrumented
exception tails, or multi-boot repeatability. When `SUNSTONE_LATENCY_RESTORE_SPANS`
is active, entry-save prologues, post-timestamp observer work, final temporary
register restores, and `eret` remain outside the recorded software interval.

## Startup and workload use distinct timing boundaries

In trace format version 5, the `ticks_capacity` header word stores build
metadata in its upper two bits while keeping capacity in the low 32 bits and
zeros in bits 32 to 61. Bit 63 (`SS_SCHED_TRACE_CONFIG_KNOWN`) confirms valid
metadata, and bit 62 (`SS_SCHED_TRACE_RESTORE_SPANS`) indicates whether
restore-span instrumentation was enabled. With restore spans on, the startup
endpoint follows the return observer's bookkeeping and excludes the timestamp
store, final temporary register restore, and exception return. With restore
spans off, it ends at the port restore marker.

Version 4 marks the primary CPU immediately before setting `xSchedulerRunning`,
while assembly records each core's first context restore just before restoring
the final register pair, switching stack selection, and returning from the
exception. The primary start timestamp is the shared origin (other cores' start
stamps stay zero), so the interval covers timer setup and secondary readiness
while forming a lower bound on total post-start masking.

Top CPU operating points are applied later by the scheduled clock and thermal
services. The application verifies CPU-L at 1,794 MHz (1,000 mV) and CPU-B at
2,002 MHz (1,050 mV) before and after its workload. Those checks apply only to the
workload window after clocks reach their top operating points. The approved voltage and
frequency sequence is in
[the CPU clock reference](../cpu-clock.md#a-transition-orders-voltage-and-frequency).
