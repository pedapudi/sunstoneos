# Scheduler step timing

Status: implemented and host-tested. Physical results qualify the image
revisions in the evidence records. Scheduler latency targets remain unmet.
[The evidence records](../evidence/scheduler-latency-measurement.jsonl) contain
the predictions, queue outcomes and host-check results.
The CPU latency application records scheduler command, control-drain,
interrupt-exit and lock-wait intervals when `SUNSTONE_SCHED_LATENCY_TRACE` is
enabled. The recorder uses the architectural virtual counter and preserves raw
ticks. The result contains its counter frequency.

## Real-time wake qualification uses local timers

`ret-latency-bar` releases CPU0 from its tick. Each of CPUs 1–7 expires
its own one-tick wait on the local timer while CPUs 4–7 stream memory.
Build both sides of a latency comparison with this release mask (`0x01`).
The precise-wait and NPU fixtures retain mask `0x21` to exercise CPU5's
cross-core notification from CPU0, alongside the local timeout paths.

The `ret-latency-bar` gate recipe uses one L3 way group for CPUs 0–3
and three for CPUs 4–7, and omits IRQ FP saves. A comparison of the
shipped exception settings uses `SUNSTONE_LATENCY_L3_PARTITION=OFF`
and `SUNSTONE_IRQ_FP_UNSAVED=OFF`. In the `top` workload, CPU0 scans
the registry every 10 ms. A comparison that includes CPU0's timer sets
the release mask to `0x00` and keeps the stream mask at `0xf0`. All eight
wake tasks then use the same one-tick delay in both timer modes. The
report times the CPU6 and CPU7 streams from their first sweep to their
last complete sweep. After the load stops, it counts CPU0 timer interrupts
and samples CPU0's scheduler-accounted idle time over 100 ms. In the one-shot
build it also times the masked barrier and WFI path inside that window.
A remote observer reads the running total at both ends without interrupting
CPU0. A change during either read leaves the field unavailable. The interval
includes timestamp overhead and cannot establish clock gating or power. The evidence
records name the timer mode and build configuration for each result.
[Scheduler board records](../evidence/scheduler.jsonl)

For the CPU0 comparison, use the `latency` application with
`SUNSTONE_LATENCY`, `SUNSTONE_SCHED_LATENCY_TRACE` and
`SUNSTONE_LATENCY_SYSINFO_TOP` enabled. Set
`SUNSTONE_LATENCY_TOP_PERIOD_US=10000` and
`SUNSTONE_LATENCY_A76_BYTES_PER_SECOND=0,0` for unpaced streams. Both
values are compiled into the image. Supply no input file. Change only
`SUNSTONE_CPU0_PERIODIC_TICK` between the two builds. Interleave the
pairs in periodic/one-shot, one-shot/periodic, periodic/one-shot order.
Keep all samples, including the first wake after load starts. Compare
each secondary core's largest busy wake across the three runs with its
periodic maximum plus 24 counter ticks at 24 MHz.

## The reference sequence preserves task ownership and interrupt ordering

The FreeRTOS reference is revision
`97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2`, pinned by
[`sources.lock.json`](../../sources.lock.json). Its provenance and MIT license
are recorded in [the source inventory](../sources.md). The cached files are
under `~/.cache/sunstoneos/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2/`.

| Reference file | SHA-256 |
| --- | --- |
| `tasks.c` | `6de295f333f31818de546d6eb72b877c5a6964980f14f80bc1e17b19b7ff9fc4` |
| `portable/GCC/ARM_CR82/port.c` | `a50f39eba3ae851582abe69820a3f99ec3bd36cdbe53e2d33e4c4ddd29339cbe` |
| `portable/GCC/ARM_CR82/portASM.S` | `58d09b6ce2e19189db7e02b278ade9d7cf9a4bbe0411117ebf5cfd0973f1a69c` |

Upstream `vTaskSuspend` enters a critical section, takes the global task and
interrupt locks, removes the task from its scheduling and event lists, and
marks it suspended. It clears notification wait state and requests local
rescheduling or remote eviction before leaving the critical section.

The [partitioned adapter](../../kernel/scheduler/freertos.c) serializes general
control changes through a per-task FIFO. Self-suspension borrows the current
task's execution lifetime and publishes atomic suspension and saved-frame bits
before masking. It leaves no counted reference on a stack that might remain
suspended. Under the mask it changes only the calling task's local queue state
and enters the mandatory saved-frame selection. It drains no control records.
Resume clears logical suspension while preserving the saved-frame bit; only
the owner clears that bit after the frame is saved. Migration and deletion
also require their saved-context acknowledgments.
An existing caller lock defers selection until outer release while preserving
the local invalid state. Its deferred command record covers the local commit;
it does not claim to time the later switch.

General maintenance attempts at most `SS_OWNER_BATCH` records, sixteen in the
default single-pass configuration. A visited bitmap spans the maintenance
entry, so a reissued hint cannot cause another visit in that entry. FIFO,
notification, object and administration acquisition use one nonblocking
attempt. A busy resource parks its record until the matching release signals
it. Parking publishes the pending and parked bits before the resource cookie;
registration then checks the resource again to close a concurrent release.
The record preparation admits API interrupts with both the priority mask and
`DAIF.I` open. Short local queue and object-list commits raise the API mask.
Nested interrupt exits retain their pending work and cannot reenter the owner
or switch its task while preparation is active.

The control unlock signals waiters before reference release or retirement
callbacks. A second event follows that work when present; a record without it
needs only the unlock event. Deferring the first event across callbacks can
strand a waiter, so these events are not combined across records. The
diagnostic timestamps both boundaries. General nonself handle admission and
publication still use the API mask; their FIFO wait has no established
twenty-five-microsecond bound.

The upstream interrupt entry saves general and floating-point registers,
increments nesting, acknowledges the interrupt, and calls the C handler. It
then masks IRQ entry, signals end of interrupt, unwinds nesting, switches tasks
when required, and restores context. The native port adds owner maintenance
after end of interrupt and before selection. Its priority-mask and active-owner
guards exclude reentry. Control preparation opens the API mask between local
commits; the remaining owner queue and deadline work uses the API mask.
A clean interrupt wake can switch directly when a higher-priority task is
already ready and no control, repair, due deadline or expired slice requires
maintenance. Saved-frame selection and its final publication checks still run.
The detailed IRQ trace covers the priority-mask guard, eligibility check and
maintenance or direct-switch decision. It records saved-frame selection
separately. The partitioned SGI handler leaves the yield decision to owner
exit; an empty SGI does not request selection. Existing tick and ISR yield
requests remain valid. An API yield inside a private object section is deferred
until outer release, so port restoration cannot reopen its interrupt lock.

CPU0 alone advances global scheduler time. Its timer handler processes at most
three overdue ticks per hardware interrupt and publishes due-owner work.
It marks local rescheduling directly and sends SGIs only to remote due owners;
it does not call owner maintenance inside the tick. The diagnostic records the
complete C dispatch interval, including the latency workload's wake hook.
That hook admits API interrupts between its eight notifications. Selection
waits for the outer interrupt to finish. Interrupt-exit owner work has separate
timestamps. The A733 interrupt and CPU identity rules
are in [the multicore reference audit](../a733-multicore-reference-audit.md).

## Records retain complete maxima and expose missing observations

Every CPU retains the longest command and the self-suspend with the longest
interval from the mask call to its C selection marker.
General commands record reference, publication, drain and
slice boundaries. Direct self-suspension instead records the unmasked borrowed
reference and publication, then mask admission and local commit, frame save and
C selection. The field named `masked_c_ticks` starts before the mask call and
includes admission; it cannot establish continuous exclusion without a matching
exception-span record. It also excludes recorder finalization and final port
restoration. Separate per-step maxima need not belong to the same command.
The longest drain retains its individual records; the longest interrupt exit
retains its maintenance totals.

The optional exception-span recorder retains API exclusion through the final
software return hook. It includes intervals with `DAIF.I` clear while PMR still
excludes API interrupts. Its generic FromISR close can defer when `DAIF.I` is
set, without a later endpoint when the port opens both masks. A serialized
endpoint when PMR admits API interrupts and I is clear remains required.
Intervals beginning at the batch-end remask cover subsequent masked work.

The application declares storage for sixteen waits per CPU above five
microseconds, sixteen recent interrupt exits and selections per CPU, and 512
CPU0 timer intervals. Overflow counters identify omitted
records; the longest wait is retained independently. These capacities limit
diagnostic storage and do not limit scheduler work. Generation-checked atomic
holder metadata identifies the holder observed when a waiter arrives.
Unmatched releases, competing predecessors and incomplete timer coverage leave
the cause unclassified. A timer overlap establishes observed interference,
without attributing the complete wait to that interrupt.

The aggregate lock wait and the wait inside a masked span use the same
interval. For global and object locks, it begins just before ticket reservation
and ends on acquisition, before the recorder runs. It includes the cost of
taking an uncontended lock. Recursive entries count toward acquisitions
without adding wait samples. Hold time begins at acquisition and includes
the recording work that runs while the caller owns the lock.

The scheduler trace retains the wider task-lock interval, including the
holder snapshot and wrapper work. For the global task lock, its FIFO fields
share the aggregate recorder's timestamps. The masked span includes all
instrumentation between its own entry and exit probes.

Version five links each busy wake to the latest completed selection of its
task before the captured task-entry timestamp, then finds that selection's
interrupt exit. Events after task entry cannot become its selecting event.
The report retains the longest busy wake, fast, slow and unmatched sample
counts, and the number and work of intervening interrupt exits. A missing
required history entry is explicit. An intervening interrupt leaves the wake
unmatched for single-exit attribution while preserving its selecting event.
CPU0's longest wake retains the enclosing window of sixteen IRQs and sixteen
selections, including interrupt IDs, interrupted state and owner intervals.
Atomic generation checks reject overwritten history rows in one bounded copy;
an incomplete copy remains explicit. Only task identity capture uses the API
mask; history copying runs with that mask open.

The application waits until every memory worker is suspended before the wake
tasks freeze their per-CPU recorders. This includes the simultaneous suspends
after memory traffic ends. The final wake-task suspends occur after freezing.
The diagnostic acknowledgment query waits for suspended execution and the
owner-cleared saved-frame bit. A logical task-state query alone cannot
establish that boundary.
The report appends a versioned, aligned tail to the existing latency result;
the diagnostic run has a 128 KiB result capacity.

A release can give a core no sample for two reasons: the previous wake task has not finished (`pending`), or the core
was running a task other than the one the phase measures when the wake task became ready (`not_admitted`; an idle-phase
sample is kept only from an idle core, so that the sample measures the idle wake). The report ends with a drop section
(`struct latency_drop_report`) holding, for each core and phase, the exact count of each reason and the first four
drops, each with its release's counter value, the samples taken so far and, for `not_admitted`, the running task's
handle and name. The releaser notes a drop with three stores to the core's wake slot, a line it writes anyway; the
core's own wake task files it in the report after its next wake. The decoder accepts a missing period that a recorded drop explains, because the kept samples are whole
and the drop is a measurement of what else ran on the core. A pending drop is accepted on the same ground: the
previous wake's own late sample is in the record, so the budget checks see it. A missing period with no recorded drop,
for example a tick that never came or a drop beyond the first four, may be a lost wake that the remaining samples hide,
and still refuses the record.

The timer reads and record copies add work. Instrumented durations include that
cost, and no constant overhead is subtracted. The existing workload takes 64
idle and 128 busy wake samples per CPU. It supports exact observed maxima and
phase percentiles, but cannot establish a 99.99th-percentile bound.

## Per-core PMU windows retain separate event banks

`SUNSTONE_SCHED_PMU` adds counters around saved-frame C selection, a control
record body and CPU0's instrumented tick handler. It owns the PMU exclusively;
legacy span counters, application PMU accounting and control qualification
cannot share this profile. Arming follows the application's top-clock check.
Only the measured EL1 CPU configures or reads its counters. Capability and
configuration checks follow [the CPU PMU interface](../cpu-pmu.md).

The six event counters require two banks. Both contain L1 data refill, L1
instruction refill, L2 refill, data TLB walk and instruction TLB walk. The sixth
counts attributable L3 refill (`0x2a`) in one bank and backend stalls (`0x24`)
in the other. The cycle counter runs at full rate with 64-bit overflow. Core
capability bits identify unsupported events. L3 refill is a core-attributable
event, not a whole-cluster traffic counter.

Each window uses a synchronous stack-object address as its scope. Admission
masks local IRQ entry until the scope and internal sequence are published.
Counter enable follows all capture-state stores. The end entry validates the
core and scope, then masks IRQs across counter freeze and endpoint reads.
It restores the prior IRQ state before its first spill or result store.
A nested rejected scope cannot end the outer window. Rejection
updates no recorder state while the outer counters run, so its count remains
explicitly unavailable.

The report retains the maximum-cycle invocation per core, kind and bank, or an
error sample. Its sample count includes every completed invocation. Banks are
different invocations and are never joined into one sample. Tick windows
alternate banks; other kinds select the bank from the core index. A missing
bank is distinct from an unsupported counter. Raw empty-window references are
retained without automatic subtraction. A blank may span less than one generic
counter tick while still counting CPU cycles.

Selection's trace helpers lie outside its PMU window. Control and tick windows
include their existing latency observers; the new PMU result writes follow
counter freeze. The tick window includes the fixture's notifications and the
production handler. It differs from a wake's remaining handler time after task
readiness. Port restoration and the final mask observer are outside C selection.
Cycle-to-counter ratios have boundary skew and do not establish continuous
frequency between the application's clock checks.

Each pinned wake worker freezes its own PMU recorder before publishing its
parked acknowledgment. The controller acquires all eight acknowledgments before
copying the 11,712-byte report. A snapshot without all freezes or with an active
scope is marked incomplete. The decoder exposes capabilities, overflow, missing
banks, invalid samples and clock ratios without turning their zeros into
measurements.

The idle hook executes `DSB SY; WFI`. Suspend, selection and cross-core
notification contain no cache maintenance or TLB invalidation. The application
space hook may change TTBR0 with an ASID; it issues no TLBI. Boot, terminal
retirement, optional invalidation diagnostics and device DMA maintenance have
separate paths. Source inspection does not establish cache retention in WFI.
CPU0's latency tick has eight possible direct notification targets, the pinned
wake tasks. Other OS waits become ready through deadlines rather than these
eight notification calls.

## Cause capture separates release, barrier and line-transfer costs

`SUNSTONE_LATENCY_CAUSE` tests two explanations for the backend stalls in
CPU0's tick. Under the first, cache lines that other cores own migrate to
CPU0 on each remote release, so cost follows the lines touched and the
line-transfer time. Under the second, a DSB that follows a GIC write waits for
that device write to complete, so cost follows the count of such barriers. The
profile owns the cycle counter exclusively and refuses the scheduler PMU
windows, span PMU recording, PMU accounting, control qualification and
interrupt counting. Each CPU enables its own cycle counter, with EL0 reads
permitted, in its first interrupt after arming.

The capture has three parts.

1. **Tick segments.** Around each of the fixture's eight notifications the
   tick records the release interval, the SGI sub-interval (from the owner
   barrier before the SGI to the end of the SGI write sequence) and the
   interrupt-mask restoration at the end of the notification. Around each
   core's step in the scheduler tick's deadline scan it records the scan
   interval and any SGI that the scan forces. The report retains the
   longest tick in which all eight targets were released, with absolute
   cycle stamps, and keeps per-target counts, totals and maxima for the idle
   and busy phases.
2. **Barrier benchmark.** After the workload stops, CPU0 runs one sample per
   tick of fifteen instruction sequences with IRQs masked: an empty body,
   ISB, DSB ISH, DSB SY, a store alone and followed by each DSB, an
   `ICC_SGI1R_EL1` write alone, followed by each DSB, and followed by ISB and
   each DSB, and an unchanged `ICC_PMR_EL1` write alone and followed by DSB
   SY. Each case has 64 raw samples between ISB-synchronized counter reads.
   SGI cases send the production reschedule SGI to CPU1, and the next sample
   waits until CPU1 has taken it.
3. **Line exchange.** CPU0 passes one write-back cache line back and forth
   256 times with CPU1 (same core type) and with CPU6 (Cortex-A76), after 256
   local store-and-load references. CPU0 times each round trip on its own
   counter; half a round trip estimates one transfer and includes the peer's
   polling. One 250 ms deadline bounds the exchange.

Event counters 0 to 4 count L1 instruction refills (`0x01`), L1 data refills
(`0x03`), L2 data refills (`0x17`), attributable L3 data refills (`0x2a`) and
backend stall cycles (`0x24`) at EL0 and EL1. Each tick segment records their
differences beside its cycle stamps; the counters are 32 bits wide, so every
difference is taken modulo 2^32. The report keeps these differences for the
retained tick and, per phase, sums over complete ticks (all eight releases and
scans): whole tick, each release, each scan, and the remainder outside them.

The report also records, for each core, five registers that the core reads at
EL3 during boot, after it enables EL3 translation: `CLUSTERIDR_EL1` (the DSU
revision), `CLUSTERCFR_EL1`, `CLUSTERPARTCR_EL1` (the L3 partition control),
`CLUSTERTHREADSID_EL1` (the core's scheme ID) and `ACTLR_EL3`, which controls
EL1 access to the cluster registers. The capture writes no register. The
decoder reports a missing capture or cluster registers that differ between
cores; neither refuses the measurement.

The report occupies 16,816 bytes and the exchange report 3,392 bytes; a
64-byte footer gives both offsets. The profile declares a 147,456-byte output
limit to hold them. All recorded intervals are raw: hook
bookkeeping stays inside them, and the benchmark's empty body and an empty
release-hook pair give the overhead references. Every hook is compiled only
when the option is set, so production images carry none of this code.

The cache lines behind each segment come from the eight-core QEMU model.
`tools/qemu-tick-footprint.c` is a QEMU plugin that records CPU0's
instructions and data accesses between the tick hooks, keeping only ticks whose
fixture phase load returns the busy value. `tools/tick-footprint.py` splits each
tick at the release and scan hooks, resolves every data address to its variable
and field through DWARF and every instruction to its source line, and counts the
lines each segment touches first in the tick. It classes lines as operating
system, exception stack, latency fixture or diagnostic. When the busy traffic
evicts the working set between ticks, the first-touch count of a segment
estimates its refills, which the board's event counts then test.

A prediction weights each line by who writes it. A line that another core writes
between ticks refills on every busy tick. A line that only CPU0 touches, such
as its exception stack or its diagnostic state, mostly stays in its caches and
seldom refills. Entry `1794508626388886966-ae6d2457` shows the difference: the
footprint cuts removed mostly lines that other cores write. Scaling each
segment's earlier refills by its ratio of first-touch lines predicted remote
releases of 105,000 to 132,000 summed cycles and an outside segment of 50,000
to 75,000 cycles. The board measured 96,603 and 46,703. Each removed refill
saved about 1,274 cycles, as the 1,268 cycles per refill of entry
`1794504237145636168-9aa4ebd9` predicts. A prediction therefore counts the
lines that other cores write separately and charges one refill to each of them
per tick.

`checks/tick-footprint-budget.py` holds these counts to
`checks/tick-footprint-budget.json`. For CPU0's own release, the largest remote
release, the largest deadline scan and the work outside them, it takes the
largest line count of each structure over the first 240 busy ticks and fails if
any data count exceeds its budget. QEMU runs the model on one host thread with
a fixed instruction count (`-accel tcg,thread=single -icount shift=0,sleep=off`),
so guest time follows the instructions executed, not the host's load. The busy
phase lasts a fixed number of wake samples and spans 2,599 ticks; the check
accepts a trace of 200 ticks or more. Under multi-threaded QEMU, where guest
time was host time, the phase spanned 195 to 370 ticks, and a landing gate kept
only 195. Six runs beside twelve busy host processes kept the same 240 ticks and
the same line counts. Their traces still differ in a few branches, because
QEMU's switch between vCPUs can be advanced by its host-timed main loop. The
plugin reads the executing core from `TPIDR_EL1` once per block, because on one
thread a callback's vCPU argument names the vCPU that translated the block.
Data lines are physical 64-byte lines. Code lines are counted from the start of
each function, so a change that only moves a function leaves its count alone;
the board's placement can add up to one line per function. Code counts follow
the path each wake takes, which varies with the interleaving of the cores, so
they are reported against their budget but do not fail the check.

CPU0's own release normally inserts the woken task straight into CPU0's run
queue. While CPU0 drains control work, or while another core holds the control
gate, the kernel queues the task through `ss_owner_publish` instead, which
touches two more `ssKernelCPUs` lines (the incoming words and the dispatch
word). Under multi-threaded QEMU this happens in about one release in 1,500, so
it decided whether a run passed. The check budgets the two paths separately:
the direct path keeps its budget of 3 `ssKernelCPUs` lines, and the publish
path has its own budget of 5, measured in the two such windows that the gate's
cause model produced. The 24 such windows in a cause
model with streaming confined to CPUs 4 to 7 fit the same budget for every
kernel structure. Before each trace, the check classifies a forced window of
five `ssKernelCPUs` lines and requires that it fits the publish budget only
when it passes through `ss_owner_publish`, and that it exceeds the direct
budget otherwise.

The fixture admits a sample from the target core's own copy of its current
task and of whether that task is an idle task. The core writes both into its
wake slot on every switch (`traceCURRENT_TCB_SET`, with the idle flag from the
kernel), so admission reads neither the core's `pxCurrentTCBs` entry nor the
idle-task handles. CPU0 writes that slot in every release anyway, so the
admission adds no line; the budgets hold no `pxCurrentTCBs` line in any
release.

## The control phase retains enough samples for the requested percentile

`SUNSTONE_LATENCY_CONTROL` adds a control phase to the latency application.
`SUNSTONE_LATENCY_CONTROL_MODE=busy` retains memory traffic and measures local
control interrupts and interrupt-woken tasks on cores 1 through 7 at 1, 2, 4,
8, 10, 4 and 4 kHz. Mode `idle` stops memory traffic and measures only control
interrupts at 10 kHz on all seven cores. The controller waits twenty
milliseconds between progress checks. No ring-consumer task wakes each tick.

Every selected task path requires 10,000 accepted samples. Control paths
require 10,001 entries, providing 10,000 period-error samples. The runtime
preserves missed periods, notification errors and incomplete counts. An error
stops collection; all writers acknowledge stop and all measurement tasks
suspend before the application snapshots results and freezes mask recording.
The outer control IRQ wrapper consumes its owned PPIs before the base latency
wrapper, which continues to record CPU0's scheduler timer.

The aligned control tail occupies 17,536 bytes. Without scheduler tracing the
complete report occupies 81,408 bytes; with the declared version-five tracing
capacities it occupies 131,072 bytes. The run has 131,072 result bytes and a
fifteen-second run budget (`SUNSTONE_LATENCY_RUN_US`). Control qualification rejects PMU
accounting and per-span PMU recording.

The decoder validates identities, sample totals, histogram endpoints and
shutdown acknowledgments. It compares deadline-to-task-start latency at the
99.99th percentile with ten microseconds, and recorded mask and task-lock
maxima with twenty-five microseconds. Handler-entry delay, handler-to-task gap
and control-period jitter remain separate distributions. A result that meets
those recorded targets does not qualify startup, omitted exception work or
final-image repeatability. The restore-span flag identifies the optional
software exception interval; its entry-save prefix and post-timestamp
observer, temporary restore and exception-return work remain outside that
measurement. Physical busy sampling and matched idle-jitter runs with and
without tickless idle remain unqualified.

## Startup and workload use distinct timing boundaries

Version five carries restore-span build metadata in the upper two bits of its
tick-capacity header word; the lower 32 bits retain the capacity and the middle
bits are reserved. The validity bit distinguishes an explicit OFF value from
an older header with unknown metadata. With restore spans enabled, the startup
endpoint follows the return observer's bookkeeping and excludes the timestamp
store, final temporary register restoration and exception return. With restore
spans disabled, it remains the port restore marker. The decoder checks this
metadata against a control tail when present and keeps an older version-five
endpoint conditional when no build metadata is available.

Version four marks the primary CPU immediately before it sets the
scheduler-running flag. Assembly records each core's first context restoration
immediately before restoring the final register pair, changing stack selection
and returning from the exception. The primary start marker is the common
origin; other cores' start markers remain zero. The interval includes timer
setup and secondary readiness. The final stores, register restore and exception
return remain outside the measured interval, so it is a lower bound on masking
after the scheduler starts. Earlier report versions mark port entry and restore
entry and have a narrower scope.

Top CPU clocks are established later by the scheduled clock and thermal
services. The application verifies CPU-L 1794 MHz at 1000 mV and CPU-B 2002 MHz
at 1050 mV before and after its workload. Those checks do not establish the
clock conditions of earlier startup intervals. The approved transition sequence
is in [the CPU clock reference](../cpu-clock.md#a-transition-orders-voltage-and-frequency).
