# Partitioned FreeRTOS scheduling with topology-driven placement

Finite board runs cover the owner scheduler, control interrupts, unmasked
task-lock waits, per-object locks and one-shot local timers. Host models
exercise wakes and publications. Heterogeneous placement and scheduler
reservations remain open.

Each CPU owns its scheduling state. A task, queue, semaphore, mutex, event group,
stream buffer, notification or timer API call keeps its FreeRTOS signature and
semantics. Drivers keep direct ISR-to-task notifications. The application kit
adds topology queries and work splitting. The fork is the kernel of every SMP
image; the SMP port's tick and interrupt exit call it directly.

The [reviewed research](scheduler-research.md) ranks removal of shared scheduler
ownership first. ghOSt contributes sequence-tagged observations, validated remote
commands and interrupt coalescing. Linux contributes queued activation and
target-side work. These mechanisms execute inside the kernel; no policy-agent
task sits between a caller and local dispatch.

## Qualified figures

All figures are maxima over finite board runs on port 3-3 at the approved CPU
operating points, with the recorded mimus recognition (eight workers, exact
output) as the load. They are observations, not worst-case bounds. Each row
points to a record in [the scheduler evidence](../evidence/scheduler.jsonl).

| Result | Figure | Record |
| --- | --- | --- |
| Control path (interrupt above the API mask), 10 kHz with Mimus and without the four streaming workers | Over 1 254 587 periods, maximum wake latency 3.6 µs, p99.99 3.0 µs and maximum jitter 3.4 µs | `scheduler-owner-exit-guard-validation` |
| Task path (woken task) wake latency, 1, 2 and 4 kHz | maximum 23.5 to 31.5 µs, p99.99 19.7 to 24.5 µs; the 10 µs target is not met | `scheduler-long-runs-kernel-verdict`, `scheduler-task-path-wake-tail` |
| Model cost of the interrupts | 0.02 to 0.06 percent of recognition time per kHz | `scheduler-robot-target-results` |
| Fork against global kernel, recognition time | 110.394 against 110.853 ms over a 25 s soak | `scheduler-long-runs-kernel-verdict` |
| Longest masked span under the mimus load | 33 µs (fork), 31 µs (stock); 82 to 96 percent of every span above 5 µs is lock wait | `1793601476379926752-0c3dd3cd`, `1793602023862614320-8f9bd37f` |
| Unmasked task-lock wait | halves the time in long masked spans; recognition time +0.14% (stock), +0.97% (fork) | `1793603800991531488-e4485ccd` |
| Idle pull on the default fork | 3939 to 6722 pulls per 25 s; recognition time unchanged | `1793617020998598953-a6ecdfc1` |

## Acceptance compares each live stage with the unmodified kernel

Acceptance requires no shared scheduler-state lock for local wake or context switch (an uncontended local notification path also takes no object lock). It also requires loaded
ready-to-running p99 below 10 µs and workload mask and lock-wait maxima below 25 µs, recorded as p50, p99 and maximum per CPU and phase. Further requirements are correct immediate preemption
including publication concurrent with priority lowering and WFI entry; no scheduler timer interrupt without a deadline or equal-priority slice competitor; and eight-core QEMU soak, linked-kernel stress and exact mimus recognition after each live stage. Last, a measured capacity ratio, weighted-versus-equal splitting and
big-pinned-versus-unpinned latency at the vendor top points. Observed maxima are not
worst-case proofs, and every analytic bound names its admission assumptions. The
task path misses its 10 µs target, and the capacity, splitting and idle-wakeup items
are open.

## A forked mechanism preserves the public APIs and static storage

The pinned upstream kernel is `97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2`.
Reproducible patches are the fork boundary; downloaded upstream source stays in
the cache. Owned code lives under `kernel/scheduler/`. The partitioned patches
apply to a generated source tree that already carries the SMP patches
(`cmake/scheduler-partitioned.cmake`). Each routed API's body is its route alone;
the generated `tasks.c` keeps no upstream body, scheduler list helper or
task-creation path that the routes replace.

| Source | Change | Preserved contract |
| --- | --- | --- |
| `patches/freertos-partitioned-tasks.patch`, `-api.patch` | Replace the global ready and delayed lists with owner operations; route remote control; convert every blocking and priority-change path | Task handles, priority numbering, affinity APIs, notification semantics, static task allocation |
| `patches/freertos-partitioned-objects.patch` | Use per-object locks for queues, event groups and stream buffers, with owner wake publication | API signatures, ISR restrictions, queue data ordering, timeout results |
| `patches/freertos-partitioned-layout.patch` | Extend internal layouts and the matching `StaticTask_t`, `StaticQueue_t`, `StaticEventGroup_t`, `StaticStreamBuffer_t` | Static allocation sizes are checked; the TCB stack pointer stays first |
| `patches/freertos-partitioned-port-asm.patch` | Owner entry and exit at interrupt exit; local interrupt exclusion | Context frame, SIMD/FPU save policy, EL0/EL1 paths, current-task register ABI |
| `platform/a733-smp-cached/` | Dispatch the reschedule SGI and PPI30 to the local owner | Existing startup and restoration contracts |
| `include/FreeRTOSConfig.h` | Fork feature selection and image priority range | 1 ms `TickType_t` units, preemption and reserved OS priorities |

No Linux GPL implementation is copied into the mechanism. The fork retains
upstream MIT notices. [The source inventory](scheduler-research-sources.json)
records provenance and licenses of the research references.

The native OS sizes its task storage from the tasks it links and grows it at
run time, so memory alone bounds the number of tasks an application creates
with `xTaskCreate`. Linked service contributions, application declarations and
one idle task per CPU give the boot count; the slot count starts at the power
of two that holds twice it. When registration finds no free slot, the creating task
doubles the slot count (`ssKernelGrow`): it maps the new slots' entries of every
slot-indexed array, makes their descriptors closed, and stores the new count
under administration. The arrays never move, so no CPU holds a stale pointer:
at boot the OS reserves one virtual interval below the system stacks, laid out
for the most slots memory can hold, and maps zeroed pages under it as the count
grows (`apps/os/large.c`, `os_scheduler_owner_commit`). Every array in that
interval is indexed by slot, so the storage grows linearly with the count:
about 1.7 KiB per slot in the all-services image, 842 bytes of task, control
and registry state and 115 bytes on each of the eight CPUs. The limit is the
first power of two whose storage reaches the ledger's free memory; on a 4 GiB
board that is about two million slots, and the tasks' own TCBs and stacks run
out of memory long before it. The outbox entry's slot bits are sized for the
limit at boot, so an entry written before a growth decodes after it; above
2,048 slots the entries are 32 bits wide. The registry's table is a sequence of blocks: the boot block,
then one block for each doubling, each with its own home slot for a handle, so
a growth moves no key and a task registered at boot is still found in one
line. A lookup visits the blocks in order, so each block takes keys up to half
its slots: a lookup that misses a block ends at a zero key after a few lines.
The boot block is therefore twice the boot count. A retired tombstone that
ends its run returns to zero with the retired tombstones before it, since no
mapped key's chain crosses a zero; without that, tasks created and deleted in
turn would fill the blocks with tombstones and grow the table without more
tasks. The scans over slot bitmaps read the current count, so their cost follows
the tasks that exist, not the limit: the publication scan of a critical-section
exit is 7 instructions and one store per 64 slots, and an object wake's waiter
scan 6 instructions and one atomic swap per 64 slots (instruction counts of the
all-services image). A fixed count of 16,384 slots would cost 1,792 and
1,536 instructions with 256 atomic swaps on every flush and wake; at the boot
count of the all-services image (128 slots) each is two words. The standalone
models, which have no growing storage, admit as many tasks as their slots hold.
A deleted task keeps its slot charged until all owners acknowledge its
outstanding references and cleanup finishes. The standalone diagnostic
profiles supply their own static reservation. Compile-time checks compare
internal and public static-object size and
alignment, TCB stack-pointer offset zero, port current-task and FPU offsets, and
cache-line alignment of ticket fields and notification words. Optional
configurations whose API branches are not converted (MPU wrappers, tickless
idle, stats formatting) are compile errors. Every task has at most one blocking
deadline. Each owner heap has room for every registered task because any of
their waits may migrate to that owner. Slice expiry and the software timer
service's next wake are separate local candidates.

## CPU topology is immutable data; observed operating state is separate

The scheduler consumes a validated topology view at boot. SoC data holds CPU
identity, domains and caches. Board data selects admitted CPUs, reserved CPUs
and default task masks. Online state, observed identity and applied operating
point are separate runtime records.

| Data | Fields and units | Owner and validation |
| --- | --- | --- |
| CPU identity | Logical ID, full MPIDR affinity, MIDR, physical-core and SMT-sibling IDs | SoC description; each CPU's captured MPIDR and MIDR is compared with its entry slot |
| Capacity | Relative capacity, fastest admitted physical core = 1024; provenance, workload, confidence | Calibration record; unknown is explicit and never becomes an A76/A55 MHz ratio |
| Performance domain | Member CPUs, clock and rail domain, OPPs for the observed bin, applied OPP | SoC description references the clock owner's tables and readback |
| Energy | Per-OPP power with units and provenance; unknown permitted | Energy placement stays disabled without valid costs |
| Cache | Level, type, size, line size, sharing CPU mask | Checked against CLIDR and CCSIDR observations |
| Interrupt eligibility | Device-IRQ-capable mask and excluded targets | Interrupt controller and board policy; full affinity for GIC routing |
| Board policy | Admitted, reserved, default service and application masks | `drivers/board/orangepi_zero3w.c` |

The A733 record is `platform/a733/cpu_topology.c`: six A55 and two A76 CPUs in one
DynamIQ cluster with private L1/L2 and a shared DSU L3. CPU-L and CPU-B have
distinct clock domains; CPU-L and DSU share DCDC5 and CPU-B uses DCDC3. A55 slots
are 0 to 5 and A76 slots 6 and 7, with the core index in MPIDR Aff1. See
[identity and cache evidence](../cpu-coherence.md), [clock and rail ownership](cpu-top-opp.md)
and [routing](../cpu-continue.md). A queued qualification captures logical ID,
MPIDR, MIDR and cache geometry on all eight CPUs before capacity results are
interpreted. Synthetic symmetric and three-cluster tables select the same
generic algorithms. SMT siblings are not added as independent throughput without
a shared-resource calibration.

For bin vf0400 the top points are CPU-L 1794 MHz, CPU-B 2002 MHz and DSU
1274 MHz. Placement reads `include/a733_cpu_clock.h` and `apps/os/cpu.c`; it never
writes PLL, PMIC or thermal state. The scheduler does not yet use this table for
placement (see Open work); the application kit exposes it.

## Per-core runqueues have one writer and constant-time selection

Each cache-line-aligned `ss_sched_cpu` (`struct ssKernelCPU`) contains:

- Eight FIFO ready lists, an eight-bit ready bitmap and the current task.
- Local interrupt exclusion and preemption depth and pending-reschedule state.
- A wake mailbox (an inbox line, one outbox line per source CPU, a spill bitmap
  and a consumed-count line), a separate remote-control mailbox and lifetime
  acknowledgments.
- A deadline heap sized to the task registry, its next compare, a slice deadline and local
  accounting timestamps.

The structure is laid out in cache lines by writer. Owner-only state (ready
lists, current task, detached batches, cursors) shares no line with state other
CPUs write (the wake mailbox, control mailbox, and the slice and next-deadline
snapshots that CPU0's tick reads). Compile-time assertions
enforce the grouping. A masked scheduler entry then misses only on lines its own
work needs; with the A733's caches cold after a 1 MiB sweep, each avoidable miss
adds about a DRAM access to a span that the 25 µs bound limits.

Only that CPU's task or IRQ scheduler entry changes its ready lists, current task
or deadline heap, with local API interrupts masked. No remote CPU writes a list
link. Running tasks are absent from the ready FIFO. An interrupted current task
returns to the head of its priority unless it yields or uses up a slice, when it
joins the tail. A newly ready task joins the tail. Selection takes CLZ of the
nonzero bitmap, then removes one list head.

Time slicing runs only while a non-idle task has a local equal-priority
competitor. The quantum is 1 ms. Higher-priority preemption does not wait for a
slice. An idle task has no slice deadline and executes WFI. The first implementation
calls fixed-priority selection directly; a policy interface is added when EDF/CBS
has a consumer and an admission test.

## Each source CPU writes its own outbox, so a remote wake reads no owner-written line

A remote wake reads and writes only lines that the owner never writes. Each
owner has these mailbox lines:

- An inbox line written only by other parties: for each of the eight source
  CPUs a 16-bit count of the hints it has published and its copy of the
  owner's consumed count; a spill count; and the control path's request count
  and gate copy (see the control mailbox below).
- An outbox per source CPU, written only by that source. Its 32 entries hold
  the task slot and priority. It occupies one cache line when the declared
  geometry fits 16-bit entries and two lines when it needs 32-bit entries.
- A spill bitmap with one bit per task slot and priority, for hints that find
  their outbox full.
- A consumed-count line written only by the owner.

A publisher, with local API interrupts masked so that each source has one
writer, writes the entry at its count modulo 32 and release-stores the count
plus one. It reads the owner's consumed count only when its own copy says the
outbox is full; the owner releases that count after reading the entries below
it, so the publisher overwrites only entries the owner has read. When the
outbox is still full the publisher release-ORs the slot bit into the spill
bitmap and then release-increments the spill count. Every publication then
sends an SGI.

On each entry the owner acquire-loads the inbox counts, reads the new entries
of each source whose count moved and ORs them into its local detached set, and
exchanges the spill bitmap only when the spill count moved. The bit precedes
the count, so an owner that sees the count sees the bit. A hint is a
level-triggered request to inspect authoritative state; it carries no
generation and cannot authorize activation. Repeated notifications coalesce in
the detached set; their values and counts remain in the notification object.

Under streaming load on other cores the owner's private lines leave the
caches, and a publication that read them would wait for DRAM. The inbox and
outbox lines are written by the publisher, so the copy that serves the owner's
read stays in the publisher's cache. Producer instructions are bounded: no
retry loop, allocation or node reclamation.

Priority FIFO order is the owner's enqueue order; publications from different
remote CPUs have no total order among themselves. Within a detached word the
owner uses a rotating slot cursor so no slot number has permanent preference.

Native AArch64 publication requires LSE atomics for the spill path
(`ID_AA64ISAR0_EL1.Atomic`; the build uses `-march=armv8.1-a+lse` and rejects
LL/SC retry loops). Host
fixtures use native lock-free atomics. An architecture without bounded native
word read-modify-write needs a separately reviewed publication primitive.

Each owner keeps detached words in a local pending set until processed. The
cursor spans the registry at each priority. Fresh publications merge without
resetting the cursor, so a continuously replenished earlier word cannot
overtake an unvisited word. A priority change republishes a hint at the new
priority and forces an owner command and SGI, including for detached work.

One entry activates at most sixteen tasks (`SS_OWNER_BATCH`), merging new
hints between activations so higher-priority work goes first. On batch completion it
dispatches the highest ready task and posts one local continuation SGI if
unprocessed hints remain. It completes IRQ exit and restores interrupts between
batches. It never runs lower-priority application work while known
higher-priority activation remains. At a fixed priority a slot already pending at
a sweep's start is inspected within the number of registry slots divided
by sixteen and rounded up, plus
higher-priority admitted work; an urgent slot has a finite activation bound only
with a stated higher-priority arrival bound. Ready-to-running time starts at
publication, including inbox processing. A self-SGI storm fails admission.

## Every publication sends an SGI, so no handshake reads owner state

1. The waker updates the notification or wins the blocked-wait transition.
2. The waker publishes the hint to its outbox (or the spill bitmap), then
   completes `DSB ISHST` and writes the target's SGI.
3. The owner's exception entry takes the SGI after the hint is visible, merges
   it and inspects a bounded batch. An SGI already pending at the GIC is taken
   after the hint is visible as well, so coalesced SGIs lose no hint.
4. Before committing dispatch the owner checks the inbox counts and its
   detached set. Remaining work forces another entry; this check spares the
   exception round trip and does not carry the wake guarantee.

```text
waker: n = published[self] (own count)
       if n - limit[self] >= 32: limit[self] = acquire_load(consumed[self])
       if n - limit[self] < 32:
           outbox[self][n % 32] = slot | priority << slot_bits
           release_store(published[self], n + 1)
       else:
           release_OR(spill[priority], slot_bit); release_add(spilled, 1)
       DSB ISHST; send target SGI

owner: for each source s: n = acquire_load(published[s])
           detach entries taken[s] .. n - 1; taken[s] = n
           release_store(consumed[s], n)
       if acquire_load(spilled) changed: exchange spill words with zero
       inspect a bounded batch, merging again before each inspection
```

A waker could skip the SGI when the target already has one pending or runs a
task that the published one cannot preempt. Learning either requires reading a
line the owner writes. On the board (latency-cause entries
`1794642926946693792-c3a22eb5` and `1794644716545175948-2ce0b5a1`, CPU0 at
1794 MHz) the SGI costs CPU0 258 to 262 cycles on average per release to CPUs
2 to 7, at most 366. Reading a line that a streaming owner wrote since CPU0's
last read misses to DRAM, at 1,139 to 1,217 cycles per refill. The SGI is needed
in two cases. A secondary in WFI has no other wake source, because
secondaries take no timer interrupt. A task that preempts the running one
waits, without the SGI, for that task's next kernel entry, and a compute loop
need not make one. An SGI that cannot preempt costs the owner one service pass,
959 to 1,279 cycles at the median plus exception entry and exit, and falls on
the target, not on the waker. An SGI that arrives while one is already pending
at the GIC costs the owner nothing more.

### Reschedule bands: the GIC holds publications that cannot preempt

The A733 and QEMU use per-band reschedule SGIs. Board entry
`1794686856094584863-be2b6699` measured the masks-on and masks-off paths.
The full latency prediction was inconclusive. The PMR microbenchmark
measured 18 cycles for the write and 34 with `DSB SY; ISB`.

Task priorities 0 to 3 use band 1, 4 and 5 use band 2, and 6 and above
use band 3 (`kernel/scheduler/bands.h`). The image's priority count covers
the standard levels and the highest priority declared by the application.
The owner selects from a single 32-bit bitmap. A
publication for a task of band b sends SGI b. The three band SGIs take the
three lowest usable GIC priority levels, band 1 lowest. While a core runs a
task of band b, its open mask, the `ICC_PMR_EL1` value it holds outside the
API mask, is the priority of SGI b - 1; band 1 and the idle task open every
priority. The GIC therefore delivers every publication of the running band and
above, and keeps a lower band's publication pending until the core's band
falls. A task of priority 7 must preempt a running task of priority 6, so the
mask cannot be the priority of the running band's own SGI, which would hold
publications of the same band.

| Interrupt | A733, Non-secure view | QEMU |
| --- | --- | --- |
| API mask | 0xb0 | 0x98 |
| SGI 0, tick (PPI 30), device interrupts | 0xb0 | 0x98 (SGI 0, tick); 0xd8 (devices) |
| SGI 1, SGI 2, SGI 3 | 0xe0, 0xd0, 0xc0 | 0xf0, 0xe8, 0xe0 |
| Open mask in band 1, 2, 3 | 0xff, 0xe0, 0xd0 | 0xff, 0xf0, 0xe8 |

SGI 0 carries every reason other than a publication: owner commands, the
control count, migration and yield. A service continuation, and the check for
pending work at selection, signal with the band of the highest pending hint,
or with SGI 0 when commands, controls or repairs are due.

A held publication is for a task that could not preempt, and it waits for the
band to fall. If the task's affinity holds a core that is idle at the
publication, waiting is a loss: the work could run now. The publisher then reads
the owner's open mask after the hint is visible, and when the mask holds the
task's band SGI it sends SGI 0 as well. The owner's service pass queues the
task, and idle pull (series D) moves it to the idle core. A task that no idle
core may run keeps waiting, and no band mask is weakened. A core that goes idle
after the publication does not trigger this; it is served only once the owner
has queued the task. `checks/scheduler-partitioned-qemu.c` runs the case (a
band-1 task with cores 1 to 3 in its affinity, ready while core 1 runs a band-2
task and cores 2 and 3 idle, and a band-1 task pinned to core 1 that must still
wait).

The core's open mask lives in its `xPortCoreStates` line (offset 16, stored
XOR 0xff so that a zero line opens every priority), the line whose FPU
indicator the context restore already reads. Selection writes it after it
stores the selected task, and a priority change of the running task writes it
again. Every task-level path that leaves the API mask writes the core's current
open mask: the context restore, the enable and unmask supervisor calls and
`vPortClearInterruptMask`, where a restore value above the API mask is replaced
by the open mask. A priority change inside a task's masked region can move the
band after the value was saved.

The interrupt-level restores, `vPortClearInterruptMaskFromISR` and the owner's
interrupt exit, write the saved value and read no open mask. Inside an
interrupt the band changes only through a selection, or through a priority
change of the running task, which requests a reschedule. Either way the
interrupt exit reaches the context restore, which writes the open mask, before
the interrupted task runs. With preemption disabled the old band's mask stays
until the deferred yield, and the selection there reads every pending hint
whether or not its SGI was delivered. CPU0's busy tick therefore reads no
`xPortCoreStates` line (`checks/tick-footprint-budget.py`), and the bands add
one store to the core's own line per selection.
The cost of the `ICC_PMR_EL1` write itself (the cause bench's cases 16 and 17,
one with the barriers the port uses and one without) is measured by the
stage-2 board run.

Every device interrupt sits at the API level, above every band mask, so a band
mask holds no device interrupt. On the A733 the route tables store 0xd8, which
reads 0xb0 at Non-secure EL1: thermal (INTID 71), USB2 and xHCI host
completion (187, in images with `SUNSTONE_BOARD_USB2_IRQ`; the host is polled
otherwise), NPU (97), SD (193), headset UART (35), radio SDIO (194), DMA0 and
audio (143), GPU (95), I2C (43 to 46 and 237), RTC (228) and ISP0 (149, 153
and 161). The deadline timer (PPI 27) and the tick (PPI 30) are written at the
API level; a Non-secure write of 0xd8 would read 0xd0, the band-3 mask. The
crypto engine, video unit and G2D are polled and enable no interrupt. The
control interrupt class (stored 0xa0) sits above the API mask.
`checks/scheduler-bands.py` checks these rules on the values `bands.h` yields
for both platforms and on every route table in the source.

Each A733 core enables SGIs 0 to 3 (`SS_SCHEDULER_SGI_BITS`,
`platform/a733-smp-cached/continue.c`). The returning image's capture disables
and drains every one of them with the tick before it requires the core's SGI
and PPI enables and pending bits to read zero
(the returning runtime and its patch, deleted on 2026-12-13 with the returning lifetime).
A capture that disabled SGI 0 alone parked every core until the watchdog reset
the board (entry `1794685533239173548-a5db9331`); `checks/os-cpu-return.py`
models the enables and pending bits the band image leaves.
The final check and WFI occur with `DAIF.I` masking IRQ entry and the GIC
priority mask admitting the reschedule interrupt, so a pending eligible IRQ
prevents indefinite sleep.

GIC SGI target-list bits address Aff0 within a common higher-affinity tuple. A733
CPUs differ in Aff1, so delivery to several CPUs takes several SGI writes.
Completion before an SGI uses the port's `DSB ISHST` ordering plus the required
system-register synchronization ([A733 SGI contract](../cpu-continue.md)).

## Object state and owner state have separate locks and linearization points

| State | Writer and protection | Permitted takers |
| --- | --- | --- |
| Local ready links, bitmap, current task, timeout heap | Owner CPU with local API IRQ exclusion | Owner task or IRQ scheduler entry only |
| Incoming activation bits and dispatch word | Release/acquire atomics | Any publishing CPU; the owner consumes |
| Queue, semaphore, mutex metadata and event waiters | The object's hashed FIFO lock slot (`ssKernelObjectEnter`) | Calling task or permitted ISR |
| Event-group bits and stream-buffer metadata | Same as queues | API callers; documented single-producer/consumer restrictions apply |
| Notification value and state | One-CAS fast transaction, then gated FIFO fallback on conflict | Calling task or permitted ISR; uncontended local wake takes no shared lock |
| Task wait state, generation, owner | Atomic packed state; owner commands arbitrate control changes | Waker claims a wait outcome; owner changes placement and lifetime |
| Registry, creation and deletion, public global suspend gate | Separate administration lock (`ssKernelAdminNext`/`Serving`) and acknowledged owner commands | Task slow paths; never normal wake or switch |
| Public `taskENTER_CRITICAL` | Recursive application lock plus local interrupt exclusion | Existing application and driver callers |
| Scheduler time and deadline sampling | Once the architectural counter epoch is published, CPU0 samples its own deadlines and CPUs 1–7 use their local timers. Before the epoch the global tick advances time and checks each owner. | Each owner's timer interrupt |

Object acquisition masks API-capable local interrupts before joining the FIFO, so
an ISR never waits on a lock held by the task it interrupted. Waiting and
ownership are non-preemptive. Waiters use SEVL/WFE with an acquire owner check;
release publishes ownership, completes the store before SEV and preserves the
check-to-WFE event-register protocol. Non-API high-priority interrupts never take
these locks. Nesting follows a checked lock order, and no object lock is held while
waiting for an owner acknowledgment. Each lock has a 32-bit ticket allocator and
serving counter on separate cache lines; outstanding tickets stay below half the
counter range. MCS locks are reserved for a demonstrated coherence bottleneck.

### Every notification action uses one atomic transaction protocol

Each notification slot is one aligned 64-bit word: value bits 0 to 31, FreeRTOS
state bits 32 to 33 (NOT_WAITING, WAITING, RECEIVED), completed-wait latch bit 34,
fallback-registration count bits 35 to 41, reserved bits 42 to 63 zero. The task's
owner wait record holds the full 64-bit wait generation and the active
notification index.

Every caller pins the permanent task descriptor, masks local API IRQs and loads
the word with acquire semantics. If the registration count is zero it computes
the transition and attempts exactly one acquire-release CAS; success is the
linearization point, and a failed CAS enters the FIFO path without retrying. The
FIFO path registers with one acquire-release LSE add to the count field, which
invalidates older zero-count snapshots and excludes later fast transactions. The
ticket owner uses one release add to replace the payload and remove its
registration. Only the ticket owner can change the payload, so the difference
between the new and old payloads is independent of concurrent registrations.
The owner then advances the serving ticket and signals SEV. A producer that
completed a wait publishes the wake hint while it still holds the task
reference. At most one non-preemptive caller per CPU participates, so eight
CPUs cannot overflow the seven-bit count. Nested calls on one slot and calls
from non-API interrupts are forbidden.

| Operation | Transaction |
| --- | --- |
| Give, set bits, overwrite, no action | Apply the action and set RECEIVED in one matched payload transaction; old WAITING also sets the completed-wait latch and requests owner inspection |
| No overwrite | Fail if the matched state is RECEIVED; otherwise replace the value and set RECEIVED (and the latch from WAITING) |
| State clear or value-bit clear | Apply the upstream transform, preserve the latch, return the old result |
| Wait entry, index setup, timeout, suspension, deletion | Always gated: inspect, clear and test state and commit the owner wait intent atomically with other slot callers |
| Wait completion | Gated consumption, decrement or bit clearing and the final timeout-boundary check, preserving upstream return values |

A successful WAITING-to-RECEIVED change sets the completed-wait latch in the same
CAS, so scheduler readiness survives later clears. Gated wait entry completes the
prior wait, clears the old latch, installs the new wait record and deadline, and
publishes WAITING and the local block intent before opening the gate. The owner
checks the latch and pending work before physically switching away. A timeout
gates the slot first: the latch wins readiness even if a later caller cleared
RECEIVED; otherwise RECEIVED or a qualifying count wins; otherwise timeout changes
WAITING to NOT_WAITING and closes that generation. The returning API still
performs the upstream final state test. A fast producer holds a descriptor
reference across snapshot, CAS and hint; task-incarnation reuse waits for
reference retirement, and wait-generation wrap requires complete reference and
deadline retirement.

Public global scheduler suspension keeps the upstream semantics through a slow
administration gate with states OPEN, ACQUIRING, HELD and RELEASING, holder
task and incarnation, nesting count and epoch. The winner publishes ACQUIRING
and sends checkpoint requests; each owner finishes its bounded local section,
acknowledges at IRQ exit or scheduler entry and defers dispatch for that epoch
while continuing timer capture and control processing. Resume publishes
RELEASING, drains pending work and releases the token; `xTaskResumeAll` reports
whether it yielded. The gate never waits for a task to run, and a global call's
duration depends on every owner's checkpoint bound, so it is measured apart from
ordinary scheduling. Internal queue and timeout code does not call public
global suspension.

### Control publication has fixed storage and does not drop ISR requests

Each permanent task descriptor holds desired control state, a request sequence,
the owner-applied sequence and separate reference and transfer records. A
per-task control ticket serializes general priority, affinity, suspend, delete
and abort changes. Self-suspension instead borrows the current execution
lifetime and publishes atomic suspension and saved-frame obligations before
the kernel raises the API mask. Its masked path cancels the caller's local
state, saves the frame and selects a replacement without draining controls.
Resume preserves the frame obligation until the owner acknowledges it.
Publishing a general composite request is one
release store followed by a hint and SGI; requests for the same desired state
coalesce, and deletion is absorbing for its incarnation. Storage cannot fill
because publication overwrites state instead of allocating command entries.
Operations that need synchronous adoption wait for the owner-applied sequence
with interrupts enabled and no object or control lock held. ISR APIs never wait
for owner progress: they commit logical state under bounded protection, publish a
hint and return the local-yield indication. A command issued inside a critical
section is waited for after the section ends, when the caller may already run on
another CPU. Its record stays with the CPU that issued it, one record per
target (`struct ssKernelObligations`): the target's slot and incarnation, the
latest command sequence, and the earliest section exit on that CPU that waits
for it. A caller waits for every record of its CPU up to its own exit, so
section exits on one CPU complete in order: its own commands, and earlier
exits' commands on that CPU that are not yet adopted. Exactly per caller would
need a set of targets per caller, `n` bits for each of `n` tasks at worst; in
order per CPU, the records grow with the task count. The added waits are for
commands already published, which owners adopt without the waiter's help,
except an adoption deferred while its target runs another task's destructor
(freeing a TCB, a stack and the C library's per-task state). A waiter holding a
lock that such a destructor takes would wait for it; the per-caller wait had
that exposure for its own targets only. Only an exit that issued a waited
command waits at all.

Per-transition rules follow from these. Creation initializes stack and TCB outside
shared exclusion, then registers the descriptor and release-publishes the initial
READY request; failure returns NULL and unwinds TLS, port, stack and TCB. Delay and
timeout helpers install or remove the owner deadline and wait generation, and keep
absolute deadlines across repeated waits. A remote task-context suspend waits for
off-CPU acknowledgment with no lock held, and an ISR resume returns immediately.
A priority setter waits for adoption outside locks, and a raise republishes pending
hints and sends an SGI. Affinity changes commit the eligible mask, then run the
acknowledged transfer; the current task cannot return on an excluded CPU. Delete
closes admission, marks DEAD, forces owner eviction and retires references before
cleanup; a self-delete never returns. Abort delay closes the blocked generation
under the object protocol and publishes the outcome.

Priority repair updates the effective priority, the object's waiter order, the
owner ready bucket, detached pending work and the urgent-SGI decision. Mutex
donation is published without taking a reverse-ranked task-control lock while the
mutex is held, and owner repair reads committed donation records without waiting
for the donor. Enabled paths exist in the build; timers, event groups, stream and
message buffers, priority APIs and abort-delay have additional builds with their
flags enabled, and an unbuilt API is not claimed converted. No internal path holds
an object lock while invoking a synchronous owner wait.

## Permanent descriptors and references make stale hints harmless

Task descriptors and wake mailbox storage never move or disappear. A
descriptor has a task-incarnation number, TCB pointer, admission state and an
atomic reference count, all on one 64-byte line. The descriptor table is also
the handle table: a multiplicative hash of the handle selects its home slot,
registration takes the first free slot on the linear probe chain from there, and
each descriptor's key holds the handle while it is mapped. A lookup without a
collision therefore reads one line, the target's descriptor, before it pins.
Object waiters hold references; selecting an event waiter
transfers its reference to the publisher before the object lock is released, and
publishing releases it after the hint and any SGI.

A notification or control caller increments the reference count before reading
mutable task state, executes `DMB ISH`, then acquire-checks admission and
incarnation. A closed descriptor is not dereferenced. As upstream, the caller must
hold a valid task handle. Deletion closes admission with release semantics,
executes a store-to-load barrier, detaches object references and waits (with IRQs
enabled and no object lock) for admitted publishers to retire. After the count
reaches zero every owner drains its live bits, detached sets and control
references and acknowledges that incarnation; only then can the TCB and stack be
reused and the descriptor reopen with a new incarnation. The final reference
release executes `DMB ISH` before checking closed admission and notifying the
retirement coordinator; without it the closer can see a remaining reference while
the releaser sees open admission, and no event wakes reclamation.

Hints are not outcomes. An owner acquire-checks the authoritative wait state
under the object's protocol, and only the owner changes a blocked wait to ready.
Already-ready, dead and still-waiting tasks ignore stale hints. A stale bit can
reveal a valid newer completed wait but cannot invent a completion.

## Wake, block and timeout races have one outcome per wait generation

A task has separate placement state (OWNED, TRANSFERRING or CLOSED, with owner and
epoch), execution state (RUNNING, READY, BLOCKING, BLOCKED, SUSPENDED, DEAD) and
wait state (generation, reason, completion). Notification arrival uses the slot
word; other objects serialize outcomes under their object lock. Migration
preserves these outcomes.

- **Local wake:** Update the object, establish the wait completion, cancel the
  local timeout and enqueue directly; if it outranks the current task, select on
  local IRQ or critical exit. An uncontended notification-give uses one CAS.
- **Remote wake:** Under the object protocol remove the selected waiter, mark its
  generation complete and transfer its reference to the publisher. Release object
  protection before the bounded hint and SGI. The owner validates the state,
  cancels the timeout and enqueues once.
- **Block:** The owner installs PREPARING under object protection, rechecks the
  condition, installs the event waiter and local deadline, then commits BLOCKED
  before releasing protection and selecting. A producer arriving after gate release
  but before the physical switch makes the owner's final check cancel the switch,
  or its pending SGI causes immediate reentry. No list has two writers.
- **Timeout:** The owner claims TIMED_OUT only if the same generation remains
  BLOCKED, takes object protection, rechecks the generation and condition and
  detaches the event waiter. API success can still require another condition check.
- **Yield:** Put the current task at the tail of its local priority and select
  locally; no SGI or shared lock.
- **Delay:** Compute an absolute counter deadline, install it in the local heap,
  block locally and program the earliest compare. `vTaskDelayUntil` keeps its phase
  and wrap semantics in 1 ms units.

Timed blocking and indexed cancellation traverse at most
`floor(log2 N)` heap levels for an admitted task count `N`.

Task deletion marks DEAD, cancels local links, detaches object waiters and
collects owner and publication acknowledgments before slot reuse or stack cleanup;
it is a slow path. A task running a destructor defers its own destructive control
requests; releasing its cleanup shield requests owner service once. Cleanup
removes the closed handle mapping before freeing recyclable memory while reserving
the old descriptor slot, so a new task can map the same address to another slot;
completion generations survive slot reuse, and static construction rejects a
buffer whose old cleanup is pending. Every latched scheduler fault records the
first transition, task slot, owner, generation and command inputs.

Queue wakes are retry permission, not a reservation: a woken task rechecks the
queue under its object lock and can reblock with a new generation while keeping
its absolute API deadline. Queue reset changes its generation and revalidates
waiters. Event-group completion captures the bits and clear-on-exit decision for
the selected generation, and all selected tasks observe that captured result.

## Migration is an acknowledged transfer, not a remote ready-list edit

An explicit affinity update changes eligibility and posts a transfer request. The
old owner validates the epoch, stops an executing task at a safe scheduler
boundary, snapshots wait outcome and timeout under the wait object's protocol,
detaches local links and release-publishes TRANSFERRING. It keeps forwarding
responsibility for that epoch and every admitted producer. The destination
acquire-validates the control record (incarnation, old and new epochs, wait state,
accounting, absolute timeout, off-CPU acknowledgment), adopts the task once, arms
any live timeout and release-publishes the new owner and epoch; that store is the
placement linearization point. It checks authoritative completion before choosing
READY or BLOCKED and acknowledges adoption. No CPU executes the task before the
old owner's off-CPU acknowledgment, and no masked interval spans an
acknowledgment wait. Cancellation or rejection returns ownership through the
same protocol.

A lifetime-pinned publisher samples the route, registers with one acquire-release
RMW on one of two participant banks (each combining closure and a count in one
word), executes a DMB and validates the sampled word. It makes one attempt; a
rejection broadcasts an epoch-neutral activation hint to all admitted owners.
The source closes its old bank before detachment; TRANSFERRING prevents an early
hint from reinserting the task on either queue. Destination adoption restores
owner-local state before release-publishing the next route, so validation rejects
a snapshot that spans two transfers. After the closed bank reaches zero, the
source checks its hints and acknowledges the epoch. An old-epoch publisher's hint
is forwarded to the current owner. Migration epochs and incarnations cannot wrap
while a corresponding reference exists.

Every task has one owner. Creation chooses the allowed core with the fewest
assigned tasks, ties to the lowest index (`ssKernelLoad`). Priority guarantees are
local to the owner: an unpinned task's allowed mask is eligibility for explicit or
idle-pull migration, not a global highest-priority-everywhere guarantee. Admission
rejects a partition assignment whose promised workload cannot fit. An
interrupt-bound task stays pinned while its device has an active job; changing its
CPU masks the source, drains completions, reroutes, publishes the new consumer and
unmasks, in device-specific owners. Migration cost includes private L1/L2 refills,
shared-L3 hits and transfer coordination; no constant cache-cost guess becomes an
admission bound.

## Idle pull moves a waiting task to an idle eligible CPU

A task that waits behind a running task of equal or higher priority can move to an
idle CPU its affinity allows. Each owner publishes `pull_targets`, the union of the
affinity masks of its queued tasks (at most eight entries per priority), and a
global bitmap marks the CPUs that run only their idle task. At the end of a service
entry an owner that keeps its current task takes each target that is idle or has
asked (`pull_requests`), picks the highest-priority waiting task that may run
there and has no move pending, and publishes a move control. The control holds one
destination per task until the owner starts the transfer, and refuses a second one,
so each waiter gets one idle CPU and the next waiter is offered the next. The ordinary acknowledged transfer detaches the
task and the target adopts it; no CPU edits a foreign queue. A CPU that selects its
idle task sets its idle bit and asks each owner whose targets include it, with one
coalesced bit and one SGI. A task that would preempt the running one is not pulled,
and neither is one while its core's current task is blocking, suspending or
deleted. Placement moves with the task; an affinity change moves it back.
Each queue link carries a copy of its task's affinity, written with the task's
own, so the scan reads only the links. When no queued task may move, as on a core
whose tasks are all pinned, the pass reads neither its current task's records
nor the global idle bitmap.
All-idle systems exchange no balancing timer events or periodic IPIs, and a
rejection waits for a real candidate event rather than retrying.

A pinned task (affinity of one CPU) never moves; the real-time task set stays
pinned. `SS_PULL_MOVES_PER_PASS` (`SUNSTONE_PULL_MOVES_PER_PASS`, default 0, unlimited) caps the
transfers one pass starts; the cap shortens the pull pass but not the control
drains, so it stays off. Idle pull is on in the default fork. A missed pull is a
performance defect: a ready migratable task can wait behind a running task on its
own core while an allowed core idles. It cannot lose or duplicate a task, move a
pinned task, break an affinity mask or invert priority. The linked test fixtures
turn it off (`SS_KERNEL_TEST_NO_IDLE_PULL`). The cost of a missed pull is
unmeasured.

## Robot control sets the requirement: bounded worst-case response

SunstoneOS runs quadruped and biped robots with several cameras and lidar.
Real-time response ranks above throughput. Targets: worst-case wake latency of
the highest-priority task at most 10 µs; jitter of the control period at most 5% of the period (12.5 µs at 4 kHz, 5 µs at 10 kHz); no deadline miss under the full load; the model workload within 2% of its run alone. The primary rate is 4 kHz and
the stretch rate 10 kHz. A kernel is chosen if it meets the real-time targets at its
highest rate and keeps the model within 2%; among those the higher control rate wins,
then the higher model throughput. Measurements report the maximum and the 99.99th
percentile, never means. With a 5 µs jitter bound at 10 kHz, any masked or
preemption-disabled section over 5 µs is a defect.

A task woken by an interrupt runs after four delays: the interrupt waits while the
core has API-level interrupts masked, the entry and wake path run, the scheduler
selects the task, and the context switch completes. The first term is the largest
and is bounded below by the longest masked span of any kernel path on that core. On
the A733 with the memory system saturated, a span is set by dependent DRAM
refills: 94 to 98 percent of the cycles of the longest spans are backend stalls (about 35 refills at 0.5 µs each). The same spans take 2.5 to 5.5 µs with the
memory system idle. Two levers follow: shorten and split the masked sections, and
run the hardest path in an interrupt above the API mask. Fork and stock spans,
the sweeps, the lock-wait split and the task-path measurements are in the records
`scheduler-partitioned-robot-requirement`, `scheduler-robot-target-results` and
`scheduler-task-path-wake-tail`.

Intervals with `PSTATE.I` set on the control core decide the control path's latency,
in instructions:

- Interrupt entry to the C handler: 64 (33 register stores).
- Interrupt exit after the handler: about 70, with one `DSB SY`.
- Yield supervisor call: 187 in the handler; the tail takes at most 3.7 µs.
- Mask and unmask supervisor calls: 9 to 25 each, with two `DSB SY` and two `ISB`.
- `uxPortSetInterruptMaskFromISR` and its clear counterpart: seven each, with two `DSB SY`.

The last three are open for shortening. On the measured load the largest control
latency per soak is 3.3 to 3.7 µs, from the compute kernel's own memory stalls.

## Control interrupts above the API mask do not wait for kernel spans

Every kernel span is masked at the API priority, so an interrupt above that priority
is not delayed by any of them. The control class is the stored priority
`A733_GIC_CONTROL_STORED` of `include/a733_gic_priority.h`, numerically below the API
floor. `checks/scheduler-control-class.py` checks the view rules (which Non-secure
writes store which value, which values the raised mask lets through, that a read
then write keeps the value) and that the handler source calls no kernel function
and holds no priority literal.

The [latency workload](scheduler-latency-measurement.md#the-control-phase-retains-enough-samples-for-the-requested-percentile)
reserves both timers on cores 1 through 7 with `SUNSTONE_LATENCY_CONTROL`.
Each core arms its timers on SGI0. The virtual timer handler (PPI 27)
measures entry delay and period jitter in four-tick histogram bins.
It advances the compare from the previous deadline to avoid drift.
In the busy workload the physical timer (PPI 30) runs at the API floor,
offset by half a period, and wakes a pinned priority 5 task.
CPU0 retains its scheduler timers.

## Waiting for the task lock with the mask open

Most of every long masked span is queueing for the task lock with the interrupt mask
already raised. `uxPortSetInterruptMask`, `vTaskEnterCritical` and `vTaskSuspendAll`
therefore wait first and mask second. `runtime/lock_prewait.c` (`SUNSTONE_LOCK_PREWAIT`,
default off) wraps them at link time, with no protected patch change. The wrapper
reads the task lock's ticket word and, while more than one core holds or waits for
it, sleeps in `WFE` with the mask open, then calls the real function, which masks
and takes a ticket as before.

Rules. Most kernel callers on the OS image are EL0 tasks, which reach the mask
through a supervisor call and cannot read it. An EL0 task therefore waits when its core's
critical nesting count is zero and it does not hold the task lock; an EL1 task waits
when the priority mask is open and `DAIF.I` is clear. The mask reads back in the
Non-secure view (`include/a733_gic_priority.h`: the 0xff written reads back as
0xf0), so open means above the API mask, the test the port uses. An interrupt
handler, a nested critical section, a `FromISR` path and an EL0 task inside a
critical section go straight to the real function; the wrapper never lowers a mask.
A core that already holds the task lock, as a task does while it has suspended the
scheduler, does not wait. The wait takes no ticket and no lock, so an interrupt that
arrives during it runs normally. A waiter cannot take a ticket with the mask open:
an interrupt that switches tasks would leave the new task queued behind a ticket
held by a descheduled one. The wait is limited to 100 µs, checked only when an event
wakes the core, so a wait behind a long holder can last as long as the holder. After
the limit the caller masks and queues regardless, so the total wait is the limit
plus a ticket queue of at most seven holders. A burst of cores can all see the lock
nearly free and queue together, so the masked wait shrinks but remains.

## The owner exit work must not run after an interrupt above the API mask

The patched outermost interrupt exit calls `ssKernelOwnerIRQExit`. It returns 2
when the interrupted PMR excludes API interrupts or control preparation is
active. The assembly exit then neither runs maintenance nor selects a task;
pending work remains for the next ordinary maintenance entry. The active guard
also protects preparation that admits ordinary API interrupts. CPU0's tick
advances time and publishes due-owner work without calling owner maintenance.

### The mask guard leaves the owner work running after ordinary interrupts

The guard relies on `ICC_PMR_EL1` retaining the interrupted context's mask at
owner entry. A handler using the FromISR mask pair restores that value before
return. An eligible higher-priority local wake can proceed directly to saved-frame
selection when no control, object repair, due deadline or expired slice requires
maintenance. Otherwise the exit runs one service pass. The partitioned SGI
handler leaves selection to this decision; an empty SGI requests no switch.
Owner counters and the [step recorder](scheduler-latency-measurement.md) expose
the guard, service and selection paths. Optional list-integrity and stack checks
retain FreeRTOS corruption detection.

<a id="the-owner-exit-work-runs-under-the-api-mask-with-interrupts-open"></a>

### Control preparation opens both interrupt masks

The service raises PMR for local queue work and clears `PSTATE.I`. Control
preparation opens PMR as well, admitting ordinary interrupts between local
commits. FIFO, notification, object and administration acquisition each use one
nonblocking attempt. A busy record parks until its resource release signals
it. A visited bitmap spans the maintenance entry and limits it to sixteen
distinct attempts (`SS_OWNER_BATCH`); a reissued hint waits for the next entry.
Selection skips control preparation and object timeout work. Incoming-wake
drain and the dispatch check still run before the saved frame is selected.

Most maintenance entries find no control request: unperturbed, 97.6% of the
openings in the objects model and 75% in the partitioned model admitted no
work. Before it raises the mask, the entry reads the CPU's inbox line: a copy
of the gate phase, which every gate transition stores into each inbox before its
SGIs, and a count of the requests made pending and not parked on that CPU, which
each such publication increments after setting its bit. When the gate is open and
the count equals the one the CPU last checked, the entry returns at once without
reading the pending and parked words. A changed count reads them; if no request
is due the count is recorded, since every request counted at that load is
visible to the words read after it. The service pass's own pending test uses
the same count. A request published after the test is still taken.
Every publication that makes a request pending and not parked on a CPU sends
that CPU an SGI after the bit is visible (a hint, or a parked waiter's
release), except a current task's own suspension, which enters the owner
immediately. The SGI enters the owner at the next point where the mask opens,
and that entry drains the request. The perturbation sweep's `control-open`
site delays both the empty return and the open batch. On QEMU, counted per
guest core, the median service entry falls from 1,081 to 656 instructions in
the objects model and from 1,271 to 770 in the partitioned model, and the
median control drain from 504 to 79 and from 549 to 92. On the board, under
streaming load, the empty return took 895 to
1,791 cycles on CPUs 4, 5 and 7 when it read the pending, parked and gate lines,
against 127 to 143 on CPUs 0 to 3 (evidence entry for run 2ce0b5a1).

Nested interrupt exits leave pending work intact while preparation is active.
The outer exit sets `PSTATE.I` before restoring PMR so an ordinary interrupt
cannot enter an unfinished outer return. The control unlock signals FIFO
waiters before lifetime callbacks. A second event follows those callbacks only
when they run; deferring the unlock event across records can strand a waiter.

These work counts do not establish time bounds. The instrumented workload
retains control records costing 7.667 to 47 µs and an owner C exit of 71.792 µs.
The sixteen-record batch cost remains unqualified, and masked work after
preparation still exceeds the 25 µs budget. The [timing records](../evidence/scheduler-latency-measurement.jsonl)
qualify these observations and the recorder's coverage limits.

## Per-object locking replaces the global locks for queues, event groups and stream buffers

Status: host-tested; the code is on branch `work/sched-tasklock-1102` and is not in
this tree, which keeps the global locks.

### Object locks: queues, event groups and stream buffers lock their own object

Every queue, event group and stream buffer section locks the object it works on and no other lock. A section that took the two global locks (the task lock and the interrupt lock) would make operations on unrelated objects queue behind each other with the interrupt mask raised, which is what the per-object locks avoid. No build option or code path selects the global locks for these sources.

Mechanism. An object hashes, by its address, to one of 64 slots (`SS_OBJECT_SLOTS`). Each slot has a task-side ticket lock T and an interrupt-side ticket lock I, the roles of the two global locks:

| Section | Holds | Mask |
| --- | --- | --- |
| Critical section of an object source (`taskENTER_CRITICAL`) | T and I of the slot | raised |
| Suspension of an object source (`vTaskSuspendAll`), across the blocking path | T of the slot | open |
| `FromISR` section | I of the slot | raised |
| Walk of an event group's waiter list (`xEventGroupSetBits`, `vEventGroupDelete`) | T of the slot for the walk; I of the slot for one waiter at a time | raised while I is held |
| Owner timing out or repairing a waiter | I of the slot recorded when the waiter blocked | raised |
| Priority donation (`xTaskPriorityInherit` and its inverse) | the donation lock, a leaf | raised |
| A caller's loan to the owner it waits for (`ss_kernel_lend`, `ss_kernel_lend_end`, and its end at the caller's deletion; [scheduler-realtime.md](scheduler-realtime.md#an-owner-serves-at-its-callers-priority)) | the donation lock, a leaf | raised |

The slot needs no field in the object, so `StaticQueue_t` and its siblings keep their layout. A task that blocks on an event list records the slot (`event_slot`) under the object's lock; the owner that later times the waiter out takes I of that slot, so it excludes the senders and receivers of the same object and nothing else. The insertion into the event list holds I of the slot as well. Without it, a waiter placing itself on a list under T alone would race with the owner of another waiter of that list, which removes its item under I alone.

Object sections cover the kernel objects' own data. The queue, event group, stream buffer and timer sources, and the per-task fields that only their own API writes, use them:

| Source | Lock key | Notes |
| --- | --- | --- |
| Queue, semaphore, mutex, event group, stream buffer, message buffer | the object | Blocking waits hold T of the slot with the mask open. |
| Timer fields: auto-reload flag, active flag, identifier | the timer | The timer API reads and writes them under the lock; the service task updates the status byte without it. |
| Task fields: application tag, task number, thread-local-storage pointers, the snapshot that `vTaskGetInfo` reads | the task control block | Each is written only by its own API; the snapshot only reads. |
| A task's event-list item value (`uxTaskResetEventItemValue`) | the slot the task last waited on | The same I that the waker and the owner use when they edit the item. |

Invariants.

- **Lock order.** Global locks, then at most one task-side slot and one interrupt-side slot per CPU (nesting is on the same object or one in the same slot, asserted), then the donation lock. No section waits for an owner acknowledgment while holding a lock; commands and publications defer to the outermost release, as before.
- **No lost or duplicated task.** A waiter leaves an event list by exactly one of two paths: the waker's `xTaskRemoveFromEventList` or `vTaskRemoveFromUnorderedEventList` under the object's T and I, or the owner's timeout, abort or detach under the same slot's I. The outcome compare-and-swap that arbitrates them, the wait generation, the pins and the deferred publication are unchanged. The interrupt-side lock of the slot orders list edits (insert, remove, priority reorder) against each other.
- **No priority inversion.** Locks are FIFO tickets, so a holder is never overtaken. Donation and its removal still hold the donation lock across the read-modify-write of the donated priority and the mutex count, and publish the repair at the outermost release. A mutex shares a slot with other objects only as a longer queue, never with an unbounded wait: every holder runs a bounded section.
- **Affinity masks.** Placement, publication, migration and idle pull are untouched; the change adds no path that moves or queues a task.
- **Event-driven.** Waiting is `WFE` on the ticket, release is `SEV`; there is no polling and no tick dependency.
- **Idle.** The idle task is still `wfi`; the change adds nothing to its path.

An event group's waker walks the waiter list: it reads an item and its successor, tests the item's wait bits, may remove the item, and moves to the successor. Under T alone, the owner of a waiter could time that waiter out, under I, between the read and the use; the walk then removed an item that had already left the list and whose list reference had been released. The walk therefore reads a waiter and decides on it under I, and it reads the next waiter only after it takes I again. The queue sources remove only the head of a waiter list, each time inside a critical section or a `FromISR` section, so they already hold I. Stream buffers and task notifications keep no waiter list, and the timer service's lists hold timers, which no owner edits. Queue sets are refused at compile time: a member queue would wake the set's waiters under the member's slot, while the set's owner times them out under the set's slot.

`xEventGroupSetBits` keeps its place in the list with a cursor: a list item on the walker's stack, linked into the list but counted in no length and owned by no task. Under I, the walker reads the waiter after the cursor, moves the cursor past it, tests its bits and wakes it if they match; then it releases I and takes it again before the next waiter. An owner that times out, aborts or detaches a neighbour of the cursor while I is free unlinks that neighbour with the ordinary list removal, which relinks the cursor. No waiter joins the list during the walk, because joining takes T, which the walker holds throughout. Owner repair re-sorts only ordered lists, and an event group's list is unordered, so no sorted insert compares against the cursor. `vEventGroupDelete` needs no cursor: it removes the first waiter under I, releases I, and repeats until the list is empty.

The cost of the walk was counted on QEMU (instructions per guest core, attributed by the core-index register) and converted to cycles from cache-line counts. The cycle figures are estimates until a board run measures them.

- **Lock hold per waiter.** The walker's own instructions under I are 15 to 32 for a waiter that does not match and up to 132 for one that it wakes, inside 114 instructions that raise the mask and take I and 150 that release I and open the mask. A waiter that does not match costs about one cache line, the next waiter's item, which the cursor link writes. A woken waiter costs about five (its item and task record, the outcome word, the neighbours it unlinks and the owner CPU's current task), and the lock's line adds one when another CPU took I since the last release. At the measured costs of a line transfer between cores (142.5 to 153.5 cycles) and of an L3 refill while other cores stream (about 1,670 cycles), and at one cycle per instruction outside the line transfers, a hold costs at most about 1,300 cycles (0.7 µs at 1794 MHz) on idle caches and about 10,400 cycles (5.8 µs) under streaming.
- **Interrupt latency.** The walking CPU takes API-level interrupts between waiters, so the walk delays an interrupt by at most one hold: about 0.7 µs on idle caches and 5.8 µs under streaming, for 4 waiters and for 119. A CPU that needs I of the same slot, to time out a waiter or to run a `FromISR` section, waits for at most one hold for each CPU queued ahead of it. With I held across the walk, the same figures were 1.7 µs and about 19 µs for 4 waiters, and 50 µs and 550 µs for 119.
- **Walk under T.** The release and retake cost 264 instructions per waiter, including two supervisor calls that write the priority mask with barriers. A walk that wakes all 119 waiters therefore executes about 47,000 instructions under T, against about 16,000 with I held across the walk. With its 595 lines at the costs above, it holds T for about 136,000 cycles (76 µs) on idle caches and about 1,050,000 cycles (585 µs) under streaming. The walker's CPU defers preemption for that long, and tasks that use an object of the same slot wait for it. The cursor bounds interrupt latency and the hold of I; it does not bound the hold of T. This bound is accepted while event groups have a few waiters each, and needs a design that also releases T between waiters if a workload puts more than a few waiters on one event group.

The admitted task count bounds the walk. The idle tasks and the walking
caller contribute no waiters.

The perturbation sweep of `checks/scheduler-control-linked.py` delays the walk between two waiters, with I free and the cursor parked (site `object-walk` in `kernel/scheduler/perturb.h`), in `scheduler-objects-qemu`, where one task on CPU0 sets bits for waiters on CPUs 4 and 5 that time out after two ticks. All three delays (300, 1,000 and 3,000 loop turns) pass. A walk that instead reads the next waiter before it releases I and uses it after it takes I again fails at 1,000 and 3,000 turns on the waker's assertion that it still holds the waiter's list reference, the same failure as a walk under T alone.

Host check (`scheduler-objects-qemu`, eight cores on the instruction counter). Phase 1 holds the lock of one queue open inside its critical section until six other cores have each completed twenty operations on queues of their own, or a budget of the holder's loop iterations runs out. It counts operations and iterations, not time. If the queues shared a lock, the other cores could not run, the budget would run out on all 40 holds and the check would fail; with object locks none runs out. Phase 2 mixes producers, consumers with one-tick timeouts, interrupt-level senders on every core, a mutex with inheritance, an event group, a stream buffer and a counting semaphore, and checks that no message is lost, duplicated or reordered and that the mutex excludes. Its waits are liveness bounds, 4 times the slowest value measured over every perturbation site and delay, and they, its polling interval and the interrupt-level senders' period scale with an injected delay; the message and event-group counts must reach a quarter of the fewest measured. The linked-kernel check and the other emulator cases (kernel, concurrent, soak, yield, storm, heap, runtime) pass with the change.

### Sections that keep the global locks

The public critical-section API (`taskENTER_CRITICAL`, `taskENTER_CRITICAL_FROM_ISR` and their exits, as `vTaskEnterCritical` and `vTaskEnterCriticalFromISR`) takes the two global locks and does not exclude object sections. The kernel takes no application lock inside an object section, and the order is global locks first, then one slot. These users remain:

| User | What the section protects | Why it keeps the global locks | To convert it |
| --- | --- | --- | --- |
| Driver and application critical sections (the DMA, GPU and NPU services, the board, RTC, UART, SPI, PCIe, I2S, ISP and thermal applications, the OS application and large-load code, the deadline table, the C-library lock pool, the latency recorder; 124 sections in 44 files) | Device state, request slots and tables owned by the caller, and interrupt-handler metadata. Several enclose a kernel call (a queue send or a task notification) so that a slot reservation and its publication are one transition. | The data is not kernel-object state, so no object lock can stand for it, and the interrupt handlers that share it need a lock that also masks interrupts on all cores. Object sections nest inside these sections, which the lock order allows. | Give each driver its own lock, or make its state lock-free with a single publication. This is driver work, not scheduler work. |
| The timer source's one-time initialisation (`prvCheckForValidListAndQueue`) | The timer lists and the creation of the timer queue. | It runs once, at the first timer creation or at scheduler start. Creating the queue enters the queue's own section inside it, and a CPU holds at most one slot at a time, so the enclosing section cannot be an object section. | Create the timer queue in a step that runs before any other CPU or task can create a timer, and drop the lock. |
| The timer service task's suspension (`prvProcessTimerOrBlockTask`) | The service task's sample of the time and its decision to block. | The task lock is global, not per object: timer callbacks run under the suspension when the tick count wraps, and a callback may call any object's API, so the suspension cannot be tied to the slot of one object. The OS images build without the timer service. | Run the callbacks outside the suspension, then key the suspension on the timer queue. |
| The public scheduler suspension (`vTaskSuspendAll`, `xTaskResumeAll`), used by the heap allocator and the C library's allocator lock | The heap's free list, and a stop of scheduling on every CPU while the holder runs. | It is the scheduler's own gate: every CPU's owner acknowledges it before the holder continues, so allocator calls serialize against each other and stop task switches. It is not an object lock. | Replace the allocator's exclusion with its own lock, so that an allocation no longer stops the other CPUs. |

The scheduler's own state does not use the global locks. Ready lists, deadlines, the registry and the control queues belong to one owner per CPU, and other CPUs reach them by publishing a command that the owner applies; the suspension gate above is the one place where all owners stop together. Replacing them is a redesign of the owner protocol and is not part of the object locks.



## Capacity hints guide placement without weakening priorities or affinity

Status: open. Placement today follows creation order (fewest assigned tasks) and
affinity masks; the topology table is not an input.

Task attributes will add a class (latency-critical, throughput, background,
interrupt-bound), an allowed CPU mask, a migratable flag and an estimated demand in
fastest-core capacity units. Defaults preserve existing affinity and priority
behavior; hints never authorize a disallowed CPU or let lower-priority work preempt
a higher-priority local task. Initial placement chooses the fastest eligible
available capacity for heavy, latency-critical and throughput work. Background and
housekeeping work prefer LITTLE capacity when deadlines and measured energy support
it. Interrupt-bound work prefers its consuming IRQ's eligible core, and reserved
CPUs are excluded. When all eligible CPUs are busy, deterministic least-load
placement uses normalized declared demand; admission is a separate contract.

Accounting reads the generic counter at task transitions and IRQ entry and exit,
without a periodic utilization tick. An execution EWMA per task is optional; static
application estimates bootstrap placement. Neither PELT-like tracking nor a scalar
capacity ratio predicts every integer, SIMD and cache workload, and PMU-based
classification waits for a demonstrated need. The clock owner supplies effective
applied rates and thermal restrictions; unknown transition state invalidates
rate-normalized estimates. Only background placement may compare LITTLE execution
against BIG race-to-idle, and only with valid energy costs. A continuously running
task whose demand changes is reconsidered at the next IRQ or accounting boundary,
hint update or idle pull; there is no hidden periodic utilization sampler.

## Applications query topology and split parallel work proportionally

Status: implemented and qualified on the board for the maximum-weight split;
effective-capacity splitting is open. `include/sunstone_app.h` and
`include/sunstone_cpu_topology.h` declare:

```c
int ss_cpu_topology(struct ss_cpu_info *out, size_t capacity, size_t *count);
int ss_work_split(uint64_t units, uint64_t cpu_mask, uint32_t quantum,
                  struct ss_work_range *out, size_t capacity, size_t *count);
```

`ss_cpu_info` reports logical CPU, affinity, microarchitecture, physical and SMT
relationships, cache and domain IDs, maximum and effective capacity and validity
flags; the immutable snapshot identifies its calibration and operating-point epoch.
The syscall copies a bounded table and inner compute loops retain the result. The
board table holds the top operating point only, so `ss_work_split_max()` (maximum
weights) works and `ss_work_split()` needs effective-capacity data.

The split helper assigns aligned initial ranges in proportion to effective
capacity. Ranges are half-open `[begin, end)`. Full quanta are distributed by
integer largest remainder with CPU ID as the tie-break; only the final range may
hold a shorter tail; no unit is omitted or assigned twice; empty ranges are
permitted when units are fewer than workers. Insufficient output capacity returns
the required count without writing partial ranges; arithmetic overflow and an empty
eligible mask return an error. Zero or unknown capacity returns an explicit
uncalibrated result and callers may split equally. Optional dynamic chunking uses a
bounded atomic next-chunk index in application-owned storage. A later operating-point
change makes the estimate stale without invalidating ranges. The OS supplies
topology and integer ranges; the application chooses kernels, tensor tiles and
numerical ordering, and no application header enters the OS.
`SUNSTONE_A733_CPU_TOPOLOGY` (default off) selects the topology build.

## One-shot local timers replace periodic scheduler ticks

The A733 OS uses a one-shot physical timer (`CNTP`, PPI30) on every core.
At boot the platform publishes the architectural counter value that corresponds
to the initial FreeRTOS tick and the number of counter periods per tick.
Each CPU derives tick time from the elapsed counter periods. Software timers
run in the timer-service task, which blocks until a command or its next expiry.

Each CPU programs its earliest task deadline or time-slice boundary into its
local timer. A time slice is armed only while a running task has a ready peer
at the same priority. At EL1 with interrupts masked, `ssKernelTimerFinish`
enforces the timer invariant at two return boundaries: the end of task
selection (`ssKernelSwitch`) and the end of a serviced interrupt exit that does
not switch tasks (`ssKernelOwnerIRQExit`). When returning to an idle task on
any CPU, `ssKernelTimerSync` reads `CNTP_CTL_EL0` and `CNTP_CVAL_EL0` directly
instead of trusting the software shadow (`cpu->timer_armed`). When a deadline
or slice exists, `CNTP_CVAL_EL0` holds the earliest compare,
`CNTP_CTL_EL0.ENABLE` is set and `CNTP_CTL_EL0.IMASK` is clear; when neither
exists, `CNTP_CTL_EL0.ENABLE` is clear. Hardware drift therefore cannot leave a
sleeping CPU without an alarm, and matching registers skip writes and `ISB`.
When returning to a non-idle task, `ssKernelTimerFinish` uses the software
shadow (`ssKernelTimerArmCached`), skipping register reads when the compare
matches and taking an inline zero-call fast path when no deadline or slice
exists and the timer is already stopped.

Service passes (`ssKernelServiceOnce`) expire due deadlines during task
selection as well as outside it, because selection runs only with preemption
enabled (`preempt == 0`) and without local object or notification locks held. A
mandatory frame save for a task that has already blocked or suspended therefore
expires due deadlines and switches to the woken task in one exception. Empty
deadline heaps skip the expiry block before any trace hook runs.

The local timer interrupt handler (`ss_kernel_local_timer_irq`) disables
`CNTP_CTL_EL0` and sets the software shadow to `UINT64_MAX`. Ordinary interrupt
exits then expire due work and update the timer before returning to a task.
When preemption deferral, a control drain, or a global checkpoint postpones
interrupt-exit service (or a task-context adoption inserts a deadline), the
owner sets a per-CPU `timer_deferred` flag, which the next timer update clears.
Three task-context paths call `ssKernelTimerRequest`: time-slice updates
(`ssKernelSliceRefresh`), releasing the final preemption or object hold when
`timer_deferred` is set (`ssKernelLockExitTail`), and finishing a task-context
control drain when `timer_deferred` is set (`ssKernelControlDrain`). At EL1
that helper updates the timer directly. At EL0, where `CNTKCTL_EL1.EL0PTEN`
blocks timer access, it requests SGI0 whenever the required compare is earlier
than the software shadow (including any deadline after a stopped timer), and
the SGI0 exit enforces the invariant at EL1. A postponed compare waits for the
existing alarm to fire and re-synchronize.

The CPU0 idle task reclaims deleted tasks in task context. The final retiring
owner publishes cleanup work after the task has no remaining owner or lifetime
references, and signals CPU0 with SGI0 when it adds work to an empty cleanup
word. The CPU0 idle task runs at EL1t. It masks IRQ entry using `PSTATE.I`
while it checks for cleanup work and ready peers at idle priority. Before `WFI`
it runs `ssKernelTimerSync` against hardware `CNTP_CTL_EL0` and `CNTP_CVAL_EL0`,
and services any deadline that is already due. Secondary CPUs run their passive
idle tasks at EL0t and enter `WFI` after task selection or a serviced interrupt
exit has run `ssKernelTimerSync`. The GIC can signal a pending IRQ during the
masked idle check. The pending IRQ wakes `WFI`, and the idle task then unmasks
IRQ entry. [Arm Critical Interrupt Prioritization, page 7](https://documentation-service.arm.com/static/5ed6547eca06a95ce53f9321#page=7).

`sunstone_deadline_wait_until()` retains a cache-line record for each registered
owner. On a core with a local timer, `ss_kernel_notify_take_until()` puts the
wait on that core's deadline heap using the counter value as its key. With a
periodic CPU0 tick or before the counter epoch is published, the wait publishes
its slot for the CPU0 virtual-timer compare (PPI27).

`SUNSTONE_CPU0_PERIODIC_TICK=ON` retains the 1 ms CPU0 tick for comparisons.
Control-interrupt builds and selected latency diagnostics also retain it.
With local timers enabled, each core reads elapsed time from the
architectural counter even when CPU0 receives periodic interrupts. The
port's `xTaskIncrementTick()` checks for due work on CPU0. Time advances
through idle and while interrupts are masked. `xTaskCatchUpTicks()` services
overdue local waits and slices. The counter already includes the elapsed
ticks, so the call leaves the clock and deadline keys unchanged. Other
cores service their own compares.

Control measurements (`SUNSTONE_LATENCY_CONTROL`) and QEMU timer tests
(`SUNSTONE_TIMER_PPI_CHECK`) reserve the secondary timers. Without local
timers, CPU0 advances the software tick count and checks all cores for
expired deadlines and slices. On this clock, `xTaskCatchUpTicks()` adds
the supplied tick count and signals every core to check for due work.
The [QEMU OS clock check](../../checks/qemu-clock-api.py) exercises explicit
advances and software timer restart across 2³² ticks.

The AArch64 port uses 64-bit ticks. The [one-shot idle check](../../checks/scheduler-idle-timer-qemu.c)
checks a timeout across rollover of the low 32 bits and wakes an overdue
waiter after a missed alarm. The partitioned scheduler rejects FreeRTOS
`configUSE_TICKLESS_IDLE`.

On a notification timeout the owner finishes the wait before it makes the
task ready. This applies to precise deadlines and the tick timeouts of
`ulTaskNotifyTake` and `xTaskNotifyWait`. The task returns the saved result
without masking interrupts again.

For a blocked wait of the current generation, the owner tries one atomic
compare-and-swap on the notification word. It changes WAITING to
NOT_WAITING only if the value, completion latch and gate count are all zero.
A successful timeout takes no ticket and needs no event to release other
ticket holders. A later notification stays pending for the next wait.

On a mismatch the owner takes the FIFO gate. A notification that won before
expiry leaves its completion latch set even if another caller clears the
value. The gated path also preserves any retained bits of a state wait.
Suspension and abort cancel the deadline. The task then finishes its wait
under the mask when it resumes. Deletion cancels the deadline with the task.


## Primitive bounds include waiting, copying and holder progress

Let `S_r,c` be the maximum service time of object `r` on CPU `c`, including allowed
IRQ interference and release. With one outstanding internal request per CPU and
FIFO non-preemptive acquisition, `wait_r <= sum over other c of S_r,c`; with at
most eight CPUs and a uniform bound `S_r`, wait is at most `7 S_r` and exclusion at
most `8 S_r` ([MSRP assumptions](scheduler-research.md#locking-bounds-depend-on-progress-rules-and-workload-contracts)).
The sum applies to non-nested locks; where task control or mutex priority repair
nests locks the bound includes the complete wait and service of each nested lock.
Object-to-control reverse nesting is forbidden.

| Primitive | Bound and remaining obligation |
| --- | --- |
| Local ready operation, uncontended local notification-give | No shared-lock wait; bounded local instructions plus admitted higher-priority IRQ interference |
| Remote activation publication | One native release RMW plus the status and SGI handshake; coherence latency is measured |
| Queue send and receive, semaphore | FIFO bound with item-copy bytes in `S_r`; bulk copy outside a lock needs a separately proved reservation protocol |
| Notification conflict, compound owner operation | Per-slot FIFO bound after one failed fast CAS or direct gated admission |
| Event-group set, stream-buffer completion | FIFO bound with actual bytes and awakened-waiter count; wake-many is `O(k)` for `k` wakeups |
| Local application mutex | Priority inheritance (simplified upstream semantics) limits inversion only under admitted critical-section, nesting and arrival bounds |
| Cross-core application mutex | The metadata FIFO does not bound sleeping ownership; a hard bound needs a declared critical-section contract and a cross-core progress protocol |
| Global critical and suspend compatibility | Caller duration plus checkpoint and IRQ bounds; excluded from the 25 µs promise and measured separately |
| Migration and deletion | Bounded command storage and checkpoints; completion takes acknowledgments and has its own slow-path deadline |

The latency-qualified queue class uses at most 64 copied bytes per operation and
sixteen selected wakeups per batch; larger valid objects are supported but need their
own service bounds. For short internal locks, `8 S_r` plus local bookkeeping must fit
in 25 µs. WFE reduces active waiting but does not remove the waiting CPU's
non-preemptive blocking.

## Masked-span cost follows dependent cache-line refills

Instruction budgets for the owner paths are provisional until linked-code counts and
board samples replace them: ready enqueue or remove at most 64 retired instructions,
pick or yield 96, untimed local notification-give 160 before an optional switch.
Remote wake, mailbox merge (nine inbox loads, plus at most 32 entries per source and
16 spill words), timed block, timeout,
migration and context switch are counted on the linked path. no host check
reports every interrupt-masked span of the CPU latency workload on eight emulated
cores as scheduler atomic stores, read-modify-writes and atomic loads; the counts
do not convert to time because the emulator has no cache misses.
`SUNSTONE_LATENCY_PMU` adds instructions retired, cycles, L1D and L2D refills, and
backend stall cycles inside each core's longest masked spans; the counters are read
only. On the board, spans of 17 to 30 µs retire 770 to 2100 instructions with 20 to 60 L1D refills and 25 to 50 cycles per instruction. `STALL_BACKEND` is 94 to 98% of
their cycles (59 to 68% on core 3's critical section) while eight cores stream 1 MiB
sweeps. No host trace counts the barriers, SGI writes and exception instructions per
span, and whether any span contains a Device or non-cacheable access is open. A service entry with two `DSB SY` and 35 L1D refills stalls about
33 000 cycles, 0.5 µs per refill if the refills serialize behind a saturated DRAM,
whereas the barrier drain alone would need about 8 µs per `DSB`; the refill reading
fits better. Spans therefore shorten with fewer distinct lines per entry or
overlapped fetches. On the native non-MPU port with a full FP frame,
notification expiry prefetches the saved context of a queued higher-priority
task before the outgoing frame save on IRQ exit. The hint changes no
selection or synchronization rule. [Mixed-load timing](../status/latency.md#control-work-under-sustained-load)
covers a shared A76 core. The masked-span values are in the records
`scheduler-partitioned-masked-span-instruction-mix`, `1793591168258054823-33d41fe5`
and `1793593624607852116-12606140`. PMU instrumentation compiles out when disabled.

## Wake-path cache footprint and core-class placement

Under memory contention, wake latency scales with the number of distinct
64-byte instruction and data cache lines touched from IRQ vector entry to
`eret`. When private caches or the shared L3 miss to DRAM, each line adds one
refill latency. The scheduler structures and code layout therefore minimize
both line count and cross-core line sharing on the wake path:

- **Per-CPU hot state (`struct ssKernelCPU`).** The hot control fields touched
  on every interrupt exit (`yield_tail`, `control_open_mask`, `service_depth`,
  `preempt_depth`, `irq_drained`, `slice_active`, `idle_marked`,
  `control_seen_dirty`, `pull_targets_local`, `object_repair_count`,
  `deadline_count`, `timer_armed`, and `reschedule`) occupy one 64-byte cache
  line, enforced by compile-time assertions.
- **Owner runqueue line 0 (`struct ss_owner`).** `current`, `ready_bitmap`, the
  highest-priority FIFO (`ready_by_rank[0]`, priority 7), `taken[8]`, and
  `spilled_seen` share line 0 of `struct ss_owner`. On AArch64, the inbox check
  reads the eight 16-bit source counts as two 64-bit acquire loads, and a
  single-hint cross-core wake bypasses the detached-bitmap and cursor arrays.
- **Task hot lines (`struct ssKernelTask`).** `ready` (32 bytes), `generation`,
  `notify_wait`, and the owner-private wake flags (`wait_kind`, `notify_index`,
  `off_cpu`, `detach_pending`, `offcpu_wait`, `dead`, `suspended`, `hot_flags`)
  fit in one 64-byte owner line. `deadline`, `notify_value`, and
  `notify_finished` sit on the adjacent 64-byte line, so untimed wakes never
  touch the deadline line and `SS_TASK_PREEMPT_DISABLED` avoids reading a third
  TCB line on context switch.
- **Deadline heap root (`struct ss_deadline_heap`).** Embedding a cached `root`
  pointer in the heap header lets a single-entry local timer expiry complete
  without touching the `entries[]` array.
- **No duplicate service or shared-line scans on clean wakes.**
  `ssKernelOwnerIRQExit` runs `ssKernelServiceFromIRQ` directly (without
  task-level mask/unmask wrappers) and sets `cpu->irq_drained`, so
  `ssKernelSwitch` skips a second `ssKernelService()` pass and skips
  `ssKernelRegistry.descriptor` refcount pinning. `control_seen` is cleared
  lazily only when remote controls are present, and `ssKernelCheckpoint` checks
  the inbox gate copy before reading `ssKernelControl.gate_phase`.
  `ssKernelMakeReady` reads `ready.affinity` when no remote control is pending.
  `ssKernelPullServe` skips ready-queue and shared pull-target scans when
  `!migratable_queued && !pull_targets_local`, and `ssKernelPullIdle` avoids
  `ssKernelIdleMask` on busy cores via `cpu->idle_marked`.
  `ssKernelSliceRefresh` returns early when a reschedule is pending or no ready
  peer exists at the current priority.
- **Contiguous wake code (`.text.wake`).** Hot wake functions carry
  `SS_WAKE_HOT` (`kernel/scheduler/wake_hot.h`), which places them contiguously
  at a 64-byte boundary at the start of `.text` (`platform/qemu-smp/link.ld`,
  `platform/qemu-os/link.ld`, and `apps/os/sealed-link.patch`). Cold branches
  (control drains, spill merges, heap sift loops, and continuations) carry
  `SS_WAKE_COLD`.

### Checked wake footprint budget

`checks/wake-footprint-budget.py` runs `latency-local-model` under QEMU on one
TCG thread with fixed instruction counting (`-icount shift=0,sleep=off`) and
traces every distinct 64-byte instruction and data line from IRQ vector entry
(PPI30 or SGI) to `eret` across three wake paths. Diagnostic hooks are excluded.
Any growth in total production data lines, per-structure data lines, unbudgeted
data structures, or function-relative production code lines fails the check
against `checks/wake-footprint-budget.json`:

| Wake path | Core and IRQ | Production I-lines (rel / phys) | Production D-lines (total / non-stack) | Production instructions |
| --- | --- | ---: | ---: | ---: |
| `timer_expiry` | CPU 4, PPI 30 | 90 / 95 | 61 / 17 | 1,230 |
| `cross_core` | CPU 5, SGI 3 | 92 / 97 | 65 / 18 | 1,225 |
| `idle_exit` | CPU 1, PPI 30 from WFI | 91 / 96 | 63 / 19 | 1,237 |

Of the remaining production data lines, 44 to 47 are stack lines from the
exception and task SIMD/FP context frames (`configUSE_TASK_FPU_SUPPORT = 2`,
`SUNSTONE_IRQ_FP_UNSAVED = OFF`). The per-CPU port fields
(`ullCriticalNesting`, `ullPortYieldRequired`, and `ullPortInterruptNesting`)
sit alongside `ullPortTaskHasFPUContext`, `ullPortOpenMask`, and the idle
counters inside the 64-byte-aligned `PortCoreState_t xPortCoreStates[]` array,
removing cross-core false sharing on interrupt entry, exit, and critical
sections.

### Core-class placement and L3 partitioning

Code and data footprint reduction bounds the number of cache lines a wake can
miss on, but cannot prevent a memory-streaming task on the same core from
evicting that core's private L1 and L2 caches between wakes. Applications that
need bounded wake latency declare their real-time cores with `ss_rt_cores`
([include/sunstone_rt.h](../../include/sunstone_rt.h)) and pin real-time and
bulk workers onto disjoint cores
([separating real-time tasks from bulk memory work](../application-guide.md#separating-real-time-tasks-from-bulk-memory-work)):

- **Quiet real-time cores** run only pinned real-time tasks (single-core mask
  `SS_CORE(n)`), with default application tasks, movable OS services, and
  background drivers kept off `ss_rt_core_mask()`. Their private L1/L2 caches
  retain the wake working set between interrupts.
- **Bulk memory cores** run streaming producers and consumers pinned to
  `ss_bulk_core_mask()` (or a subset of it), excluding core 0 and all declared
  real-time cores.
- **DSU L3 partitioning** derives the number of 256 KiB four-way groups from
  the measured wake footprint (`97` instruction lines plus `65` data lines per
  quiet core) plus `ss_rt_cores.working_set_bytes`
  ([include/a733_rt_partition.h](../../include/a733_rt_partition.h)). EL3 sets
  `CLUSTERPARTCR_EL1` (`0x1E` for 4 RT ways and 12 bulk ways, `0x3C` for 8 / 8,
  `0x78` for 12 / 4) and `CLUSTERTHREADSID_EL1 = 1` on quiet cores (core 0 and
  declared real-time cores) and `0` on bulk cores, clearing both on every exit.
- **Registry reporting** exposes `rt/partition` and
  `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}` through
  `apps/os/obs-devices.c` so applications, MicroPython, and the shell (`rt`)
  read the active partition state and measured per-class bounds.

The measured values are in
[the real-time scheduler design](scheduler-realtime.md#board-measurement).

## EDF/CBS is a second-stage policy with explicit admission

Status: open. After per-core fixed priority, object locks, migration and one-shot
timing are qualified, per-core EDF constant-bandwidth servers add reservations with
runtime, relative deadline and period. Exhaustion stops the server until its
one-shot replenishment, with accounting from the counter at transitions. The band
sits below the highest fixed-priority emergency and IRQ work and above ordinary
background work. Admission subtracts bounded higher-band demand, interrupts, object
blocking and scheduler overhead from each CPU's calibrated capacity; migrating a
reservation needs destination admission. Budget accounting and mutex inheritance
must state whose runtime is charged. GRUB reclaiming and proxy execution are later
options ([EDF/CBS research](scheduler-research.md#linux-distributes-state-but-still-uses-runqueue-locks)).

## Validation exercises ownership transitions and hardware completion

Host-tested: `kernel/scheduler/model/` holds an executable TLA+ abstraction of the
wake protocol with per-CPU publication buffers, per-location coherence, acquire
observations and DMB store-to-load constraints. It explores publication,
PREPARING and BLOCKED races, timeout winners, dispatch lowering, pending-SGI
clearing and idle entry with two producers and one owner, migration with a second
owner, and generation reuse, and checks exactly one activation. Negative models
that remove a barrier, reference or winner check must produce a lost-wakeup or
unsafe-reuse trace. Linked-kernel stress (`checks/scheduler-kernel-*.c`,
`checks/scheduler-partitioned-qemu.c`, `scheduler-yield-qemu.c`) runs real task,
notification, queue, event and timer APIs on eight concurrently executing QEMU cores. It forces wakes during block commit, timeout and remote priority changes, migrates permitted tasks and deletes and recreates static tasks while publications are outstanding. Assertions detect duplicate running ownership and
non-owner link writes. These establish properties of finite abstractions, not Arm
instruction correctness or latency bounds.

Each live board stage records an image hash, revision, queue entry, exact output and
normal return, with idle and loaded ready-to-running and IRQ-to-task p50, p99 and
maximum, lock acquisitions per operation, every lock's wait and hold, context
switch, mask duration and idle wakeups per CPU. The CPU0 periodic tick is the
idle-power baseline. Capacity calibration runs the identical fixed integer and SIMD
kernel on each CPU at the vendor top points, normalizes the fastest to 1024 and
retains workload-specific ratios. Energy per job is reported only if the power-supply
app exposes calibrated power and sampling bandwidth; voltage alone does not give
energy.

## Open work

1. Task-path wake latency to the 10 µs target (99.99th percentile 19 to 26 µs at 1, 2
   and 4 kHz). The gap from handler to task start carries the tail: control drains
   and idle-pull transfers of 5 to 17 µs and task switches up to 11 µs. Shorten the
   wake path (fewer supervisor calls and barriers, no owner pass before the switch,
   bounded drain work per exit). Isolate local mask admission, dispatch and
   recorder finalization costs. Qualify the complete bounded control batch and
   explain the CPU0 wake regression; earlier runs lack interrupt identities.
2. Bound compatibility sections that retain the global locks. Per-object locks
   are implemented and close the event-list race without an established
   task-path latency improvement.
3. Run five soaks of the global-lock images with the notification change to isolate
   its 4 kHz improvement from the per-object locks.
4. Repeat the A76 task-path soak and measure recognition time with the task path on
   those cores.
5. Control-path long runs (10^6 periods) at 1 to 8 kHz; only 10 kHz has them.
6. Bound the owner work per interrupt exit, and shorten the yield supervisor call,
   the mask supervisor calls and the FromISR mask pair.
7. Allow a task to abort a queue lock wait with interrupts enabled. Measure
   control-period jitter with local timers available on the control cores.
8. Sweep the eight-core soak for masked spans (the 95 to 206 µs stock spans seen
   there did not recur under the mimus load).
9. Idle pull: fix the missed pull or measure it on against off on the board.
10. Capacity hints with topology-driven placement, effective-capacity
    work splitting, EDF/CBS reservations, and the capacity, weighted-split,
    pinned-versus-unpinned and idle-wakeup measurements of the acceptance list.
    Heterogeneous placement lacks physical qualification.

## Design review

Two independent reviews (correctness; performance and progress) approve staged
implementation. Neither approval establishes physical timing. [The review
inventory](scheduler-partitioned-reviews.json) pins their reports; research accuracy
review is recorded in [the research document](scheduler-research.md).
