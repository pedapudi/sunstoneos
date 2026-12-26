# Partitioned FreeRTOS scheduling with topology-driven placement

Finite board runs cover the per-core owner scheduler, above-mask control
interrupts, optional unmasked task-lock prewaiting, per-object locking, and
one-shot local timers. Host models and Quick Emulator (QEMU) checks exercise
wake protocols, publication ordering, and migration races. Heterogeneous
capacity-driven placement and Earliest Deadline First / Constant Bandwidth
Server (EDF/CBS) reservations remain open.

In stock FreeRTOS symmetric multiprocessing (SMP), all cores share one set of
ready lists protected by global task and interrupt spinlocks. In the
partitioned fork, each CPU exclusively owns its own ready queues, running task,
and deadline heap. Every FreeRTOS task, queue, semaphore, mutex, event group,
stream buffer, notification, and software timer API keeps its standard
signature and semantics. Device drivers retain direct interrupt service routine
(ISR) to task notifications. The application kit adds read-only CPU topology
queries and proportional work splitting. Every SMP image in SunstoneOS compiles
this fork, and the SMP port's timer and interrupt exit paths invoke it
directly.

[The reviewed research](scheduler-research.md) ranks eliminating shared
scheduler locks first. From ghOSt, this design adapts sequence-tagged
observations, validated remote commands, and interrupt coalescing. From Linux,
it adapts queued remote activation and target-side work draining. Every
mechanism runs directly inside the kernel with no policy-agent task sitting
between a caller and local dispatch.

## Qualified figures

All figures below are observed maxima or means over finite board runs on port
3-3 at the approved top CPU operating performance points (OPPs), running
recorded mimus speech recognition (eight workers, exact output) as load. They
are observed finite-run measurements and do not establish analytical worst-case bounds. Each row
cites its record in [the scheduler evidence](../evidence/scheduler.jsonl).

| Result | Figure | Record |
| --- | --- | --- |
| Control path (interrupt above the API mask), 10 kHz with mimus and without the four streaming workers | Over 1,254,587 periods, maximum wake latency 3.6 µs, p99.99 3.0 µs, maximum jitter 3.4 µs | `scheduler-owner-exit-guard-validation` |
| Task path (woken task) wake latency at 1, 2, and 4 kHz | Maximum 23.5 to 31.5 µs, p99.99 19.7 to 24.5 µs (10 µs target unmet) | `scheduler-long-runs-kernel-verdict`, `scheduler-task-path-wake-tail` |
| Model cost of control interrupts | 0.02% to 0.06% of recognition time per kHz | `scheduler-robot-target-results` |
| Partitioned fork against global-lock kernel, recognition time | 110.394 ms versus 110.853 ms over a 25 s soak | `scheduler-long-runs-kernel-verdict` |
| Longest masked span under mimus load | 33 µs (fork), 31 µs (stock). Lock waiting accounts for 82% to 96% of spans above 5 µs | `1793601476379926752-0c3dd3cd`, `1793602023862614320-8f9bd37f` |
| Optional unmasked task-lock prewait | Halves time in long masked spans. Recognition time changes by +0.14% (stock) and +0.97% (fork) | `1793603800991531488-e4485ccd` |
| Idle pull on default fork | 3,939 to 6,722 transfers per 25 s with unchanged recognition time | `1793617020998598953-a6ecdfc1` |

## Acceptance compares each live stage with the unmodified kernel

Acceptance sets five measurable bars for the partitioned scheduler.

1. Local wake and context switch acquire no shared scheduler-state lock, and
   an uncontended local notification takes no shared object lock.
2. Loaded ready-to-running p99 stays below 10 µs and workload interrupt-mask
   and lock-wait maxima stay below 25 µs, reported as p50, p99, and maximum
   per CPU and phase.
3. Immediate higher-priority preemption holds even across concurrent priority
   lowering and wait-for-interrupt (WFI) entry.
4. No scheduler timer interrupt fires on a core without an armed deadline or
   an equal-priority time-slice peer.
5. Eight-core QEMU soak tests, linked-kernel stress tests, and exact mimus
   speech recognition pass after each live stage, alongside measured A76/A55
   capacity ratios, weighted-versus-equal splitting, and big-pinned-versus-unpinned
   latency at vendor top operating points.

Observed maxima provide empirical evidence and never prove hard worst-case
bounds without explicit admission assumptions. The task wake path currently
misses the 10 µs bar, and dynamic capacity placement and hardware idle-power
measurements remain open.

## A forked mechanism preserves the public APIs and static storage

The pinned upstream FreeRTOS Kernel commit is
`97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2`. Reproducible patches form the fork
boundary while downloaded upstream source stays untouched in the local cache.
SunstoneOS-owned scheduler code lives under `kernel/scheduler/` (`owner.c`,
`notification.c`, `deadline.c`, `freertos_registry.c`, `freertos_control.c`,
and `freertos.c`, which the patched `tasks.c` includes directly).
`cmake/scheduler-partitioned.cmake` applies the partitioned patches on top of
the SMP-patched FreeRTOS sources. Each routed API delegates solely to the
partitioned adapter, leaving no unused upstream scheduler list helpers active
on routed paths.

| Source | Change | Preserved contract |
| --- | --- | --- |
| `patches/freertos-partitioned-tasks.patch`, `patches/freertos-partitioned-api.patch` | Replace global ready and delayed lists with per-core owner operations, remote control routing, and converted blocking and priority paths | Task handles, priority numbering, core affinity APIs, notification semantics, static task allocation |
| `patches/freertos-partitioned-objects.patch` | Replace global critical sections in `queue.c`, `event_groups.c`, `stream_buffer.c`, and `timers.c` with per-object locks and owner wake publication | API signatures, ISR rules, FIFO message ordering, timeout results |
| `patches/freertos-partitioned-layout.patch` | Extend internal layouts and matching `StaticTask_t`, `StaticQueue_t`, `StaticEventGroup_t`, and `StaticStreamBuffer_t` definitions | Compile-time size and alignment checks, task control block (TCB) stack pointer at offset zero |
| `patches/freertos-partitioned-port-asm.patch` | Call owner maintenance at interrupt exit with local interrupt exclusion | Context frame layout, SIMD/floating-point unit (FPU) save rules, Exception Level 0/1 (EL0/EL1) paths, `TPIDRRO_EL0` current-task ABI |
| `platform/a733-smp-cached/` | Dispatch reschedule software-generated interrupts (SGIs) and Private Peripheral Interrupt 30 (PPI 30) to the local owner | Existing startup and restoration contracts |
| `include/FreeRTOSConfig.h` | Select fork options and image priority count | 1 ms `TickType_t` ticks, preemption, reserved OS priority ranges |

No GPL Linux kernel code is copied into the fork, and upstream FreeRTOS MIT
notices stay intact. [The source inventory](scheduler-research-sources.json)
records provenance and licenses for all research inputs.

### Dynamic task-table growth in native OS images

In native OS builds (`SUNSTONE_IMAGE_TASK_COUNTS=1`), task capacity scales dynamically with
available memory without a small fixed compile-time cap. Linked service
contributions (`SS_LINKED_TASKS`), application declarations, and one idle task
per core give the initial boot task count, and the scheduler starts with the
power-of-two slot count holding at least twice that boot count.

When task registration finds no free slot, the creating task calls
`ssKernelGrow()` to double the slot count. At boot, the OS reserves one
contiguous virtual address range below the system stacks sized for the maximum
slot count that free RAM can hold (`apps/os/large.c`,
`os_scheduler_owner_commit`). Doubling maps zeroed pages into that reserved
range, initializes the new descriptors as closed, and publishes the doubled
slot count under the administration lock. Because the arrays never relocate,
concurrent CPUs never hold stale pointers. Each slot uses about 1.7 KiB in the
all-services image (842 bytes of shared task, control, and registry state plus
115 bytes per CPU across eight CPUs). On a 4 GiB board, tasks exhaust RAM for
stacks and TCBs long before reaching the roughly two-million-slot virtual
limit.

Outbox entry slot widths are chosen at boot from the maximum reachable slot
count so entries published before growth decode cleanly afterward (16-bit
entries up to 2,048 slots at default priority count, 32-bit entries above
that). The handle registry consists of a sequence of hash blocks (the boot
block plus one block per doubling), so doubling never moves existing keys and
boot-registered tasks still resolve in one cache line. Each block accepts keys
up to half its slots so missed lookups terminate quickly at a zero key. When a
retired tombstone sits immediately before a zero key, `ss_kernel_handle_retire`
reclaims that trailing run of retired tombstones back to zero so repeated task
creation and deletion cannot exhaust hash blocks.

Bitmap scans stop at the current live slot count instead of scanning the
virtual maximum. On the all-services image, a critical-section exit
publication scan executes 7 instructions and 1 store per 64 slots, and an
object wake's waiter scan executes 6 instructions and 1 atomic swap per 64
slots (two words at the 128-slot boot count). Standalone emulator models without
virtual growth admit up to their static slot table size. Deleted tasks retain
their slot until every CPU acknowledges reference retirement and cleanup
finishes.

Compile-time `_Static_assert` checks verify matching internal and public static
object sizes and alignments, TCB stack-pointer offset zero, port offsets, and
64-byte cache-line isolation of hot fields. Unconverted optional FreeRTOS
features (`portUSING_MPU_WRAPPERS`, `configUSE_TICKLESS_IDLE`, and
`configUSE_STATS_FORMATTING_FUNCTIONS`) fail at compile time. Every task holds
at most one blocking deadline, and each CPU's deadline heap scales to the full
registered task count because any task can migrate onto that core.

## CPU topology is immutable data, observed operating state is separate

The scheduler and application kit consume a validated immutable topology table
at boot (`include/sunstone_cpu_topology.h`, `kernel/scheduler/topology.c`).
System-on-chip (SoC) data records CPU identities, performance domains, and
cache sharing. Board data supplies admitted, reserved, service, and
application core masks (`drivers/board/orangepi_zero3w.c`). Runtime online
state, hardware register observations, and active operating points stay in
separate runtime structures.

| Data | Fields and units | Owner and validation |
| --- | --- | --- |
| CPU identity | Logical ID, full `MPIDR_EL1` affinity, `MIDR_EL1`, physical-core ID, simultaneous multithreading (SMT) sibling mask | SoC table verified against each CPU's captured `MPIDR_EL1` and `MIDR_EL1` |
| Capacity | Relative capacity normalized to fastest admitted physical core = 1,024, with provenance, workload, and validity flags | Calibration record. Unknown capacity stays explicit and never uses an A76/A55 MHz ratio |
| Performance domain | Member CPUs, clock ID, rail ID, OPP table ID | References clock owner OPP tables via `opp_frequency_hz` |
| Energy | Per-OPP frequency (Hz) and power (µW) with provenance | Optional. Energy placement stays disabled without measured costs |
| Cache | Level (1 to 3), type, size in bytes, line size, sharing CPU mask | Checked against architectural `CLIDR_EL1` and `CCSIDR_EL1` observations |
| Interrupt eligibility | Device-IRQ-capable core mask | Interrupt controller and board policy with full GIC affinity routing |
| Board policy | Admitted, reserved, default service, and application masks | `drivers/board/orangepi_zero3w.c` |

The A733 table (`platform/a733/cpu_topology.c`) describes six Cortex-A55 cores
(logical IDs 0 to 5, capacity 285, private 32 KiB L1I, 32 KiB L1D, 128 KiB L2)
and two Cortex-A76 cores (logical IDs 6 and 7, capacity 1,024, private 64 KiB
L1I, 64 KiB L1D, 256 KiB L2) in one DynamIQ cluster sharing a 1 MiB L3 cache,
with logical core index encoded in `MPIDR_EL1` `Aff1`. CPU-L and CPU-B have
independent clock domains, while CPU-L and the DynamIQ Shared Unit (DSU) share
regulator rail DCDC5 and CPU-B uses DCDC3
([identity and cache evidence](../cpu-coherence.md),
[clock and rail ownership](cpu-top-opp.md),
[routing](../cpu-continue.md)). For speed bin `vf0400`, top operating points
are 1,794 MHz (CPU-L), 2,002 MHz (CPU-B), and 1,274 MHz (DSU). Topology code
reads `include/a733_cpu_clock.h` and `apps/os/cpu.c` read-only and never
writes PLL, power management integrated circuit (PMIC), or thermal registers.
The scheduler itself does not yet place tasks using capacity weights (see
[Open work](#open-work)), while the application kit exposes topology queries
and work splitting.

## Per-core runqueues have one writer and constant-time selection

Each 64-byte-aligned per-CPU scheduler record (`struct ssKernelCPU`, embedding
`struct ss_owner`) holds four groups of state.

- `SS_OWNER_PRIORITIES` first-in, first-out (FIFO) ready lists (8 levels by
  default, up to 32 when an application raises `SUNSTONE_TASK_PRIORITY_MAX`), a
  32-bit `ready_bitmap`, and a pointer to the `current` running task.
- Local preemption depth, object/critical-section nesting depths, open
  reschedule-band mask, timer shadow, and pending-reschedule flags.
- A remote wake mailbox (an inbox line, one outbox per publishing CPU, a spill
  bitmap, and a consumed-count line), a remote-control mailbox, and lifetime
  acknowledgment state.
- A binary min-heap of deadlines sized to the task registry, a time-slice
  deadline, and local accounting state.

Fields are grouped into 64-byte cache lines by writer and checked by
`_Static_assert`. Owner-only state (ready queues, `current`, detached bitmaps,
cursors) shares no cache line with lines written by remote CPUs (inbox,
outboxes, control mailbox) or read by remote ticks (`slice_deadline`,
`pull_targets`). Minimizing shared lines keeps DRAM refills low when other
cores stream memory.

Only the owning CPU's task-level or interrupt-level scheduler entry mutates its
ready lists, `current` pointer, or deadline heap, always with local API
interrupts masked. No remote CPU ever edits another core's list links. The
running task is removed from its ready FIFO while executing. A preempted task
returns to the head of its priority FIFO, whereas a task that yields or
exhausts its 1 ms time slice joins the tail. Newly ready tasks join the tail.
Selection runs in `O(1)` time by counting leading zeros (`__builtin_clz`) on
the 32-bit `ready_bitmap` and popping the head of that priority's FIFO.

Time slicing arms only while a non-idle running task has at least one ready
peer at the same priority. Higher-priority preemption takes effect immediately
without waiting for a slice boundary. Idle tasks never arm a slice and execute
`WFI`.

## Each source CPU writes its own outbox, so a remote wake reads no owner-written line

When core A wakes a task owned by core B, reading any cache line written by
core B would trigger a cache-line transfer or DRAM refill under streaming load.
The wake mailbox (`kernel/scheduler/owner.h`, `owner.c`) avoids reading
owner-written lines on the common path using four structures per owner.

- **Inbox line (`struct ss_owner_inbox`, 64 bytes).** Written only by remote
  publishers and control updaters. Holds eight 16-bit `published[s]` counters
  (one per source CPU `s`), each source's cached `limit[s]` copy of the owner's
  consumed count, a 32-bit `spilled` counter, the control path's `control`
  request count, and its copy of the global `gate` phase.
- **Per-source outbox (`struct ss_owner_outbox`).** One 32-entry ring buffer
  per source CPU, written exclusively by that source. Each entry packs task
  slot and priority (one 64-byte line for 16-bit entries, two lines for 32-bit
  wide entries).
- **Spill bitmap (`spill[priority][word]`).** One bit per task slot and
  priority, used only if a source's 32-entry outbox fills up.
- **Consumed-count line (`consumed[8]`).** Written exclusively by the owner
  after draining a source's outbox entries.

With local API interrupts masked (giving each source CPU a single writer), a
publisher writes its entry at `published[s] % 32` and release-stores
`published[s] + 1`. It acquire-loads the owner's `consumed[s]` only when its
cached `limit[s]` indicates a full outbox. If the outbox remains full, it
release-ORs the slot bit into `spill[priority]` and release-increments
`spilled`. Every publication then issues `DSB ISHST` and sends an SGI.

On entry, the owner reads all eight `published` counts (packed into two 64-bit
`LDAR` loads on AArch64). On the fast path where exactly one source published
one hint and no detached or spilled hints exist (`take_single_hint`), the owner
consumes that single entry directly without touching the detached bitmap or
cursor arrays. Otherwise, it merges new outbox entries into its local
`detached` bitmap, release-stores `consumed[s]`, and atomically exchanges
`spill` words with zero only when `spilled` changed. Because the spill bit is
published before `spilled` increments, seeing the incremented count guarantees
seeing the bit.

Hints are level-triggered requests to inspect authoritative task state and never
authorize activating a task on their own. Repeated wakes coalesce automatically
in the detached set while notification payloads stay intact in the notification
object. Producer work is strictly bounded with zero retry loops or dynamic
allocation. Native AArch64 builds require Large System Extensions (LSE) atomics
(`-march=armv8.1-a+lse`) and reject load-link/store-conditional (LL/SC) retry
loops.

Within each priority, the owner advances a rotating slot cursor across
`detached` words so continuously republished low-index slots cannot starve
higher-index slots. One drain pass inspects at most `SS_OWNER_BATCH` (16)
tasks, merging fresh hints between inspections so higher-priority arrivals
always preempt lower-priority work. If unprocessed hints remain after 16
inspections, the owner dispatches the highest ready task and posts a local
continuation SGI at the highest pending hint's band after completing IRQ exit.
A priority raise republishes a hint at the new priority and sends an urgent
control SGI.

## Every publication sends an SGI, so no handshake reads owner state

Sending an SGI unconditionally avoids reading any cache line written by the
owner CPU.

1. The waker updates the notification or wins the blocked-wait transition.
2. The waker writes the hint to its outbox (or spill bitmap), executes
   `DSB ISHST`, and writes the target core's SGI register (`ICC_SGI1R_EL1`).
3. The owner's interrupt entry handles the SGI after the hint is visible,
   merges pending hints, and inspects up to 16 tasks. Coalesced SGIs pending at
   the GIC lose no hints because the owner drains all published entries.
4. Before committing context switch, the owner rechecks inbox counts and
   detached bits to handle late arrivals without another exception round trip.

```text
waker: n = published[self]
       if n - limit[self] >= 32: limit[self] = acquire_load(consumed[self])
       if n - limit[self] < 32:
           outbox[self][n % 32] = slot | (priority << slot_bits)
           release_store(published[self], n + 1)
       else:
           release_OR(spill[priority], slot_bit)
           release_add(spilled, 1)
       DSB ISHST
       send target SGI

owner: for each source s:
           n = acquire_load(published[s])
           detach entries taken[s] .. n - 1
           taken[s] = n
           release_store(consumed[s], n)
       if acquire_load(spilled) changed:
           exchange spill words with zero
       inspect up to 16 hints, merging again before each inspection
```

Board cause measurements (`1794642926946693792-c3a22eb5` and
`1794644716545175948-2ce0b5a1` on CPU0 at 1,794 MHz) explain why skipping SGIs
by inspecting owner state loses under streaming load. An SGI write costs CPU0
258 to 262 cycles on average (at most 366), whereas reading one dirty line from
a streaming core misses to DRAM at 1,139 to 1,217 cycles per refill. An
already-pending SGI coalesces at the GIC for free, and an SGI is required both
to wake a core in `WFI` and to preempt a compute loop immediately.

<a id="reschedule-bands-the-gic-holds-publications-that-cannot-preempt"></a>

### Reschedule bands hold publications that cannot preempt in the GIC

Both the A733 and QEMU enable per-band reschedule SGIs (`configSS_BAND_SGIS=1`,
`kernel/scheduler/bands.h`). Board record `1794686856094584863-be2b6699`
measured masks-on versus masks-off paths (inconclusive on full latency) and
timed the Priority Mask Register (PMR) microbenchmark at 18 cycles for
`MSR ICC_PMR_EL1` alone and 34 cycles with `DSB SY; ISB`.

Task priorities map to three reschedule bands, with priorities 0 to 3 in band 1,
priorities 4 and 5 in band 2, and priorities 6 and above in band 3. A wake
publication for a task in band `b` sends SGI `b`. The three band SGIs occupy
the three lowest usable GIC priority levels (band 1 lowest). While a core runs
a task in band `b`, its open PMR value (held outside the API mask) equals the
priority of SGI `b - 1`, while band 1 and idle open all priorities (`0xff`).
The GIC hardware therefore delivers publications at the running band and above
while holding lower-band publications pending until the core drops to a lower
band. Allowing the running band's own SGI ensures a priority-7 task can still
preempt a running priority-6 task immediately.

| Interrupt | A733 (Non-secure EL1 view) | QEMU |
| --- | --- | --- |
| API mask | `0xb0` | `0x98` |
| SGI 0, tick (PPI 30), device interrupts | `0xb0` | `0x98` (SGI 0, tick), `0xd8` (devices) |
| SGI 1, SGI 2, SGI 3 | `0xe0`, `0xd0`, `0xc0` | `0xf0`, `0xe8`, `0xe0` |
| Open mask in bands 1, 2, 3 | `0xff`, `0xe0`, `0xd0` | `0xff`, `0xf0`, `0xe8` |

SGI 0 sits at the API level and carries every non-publication signal (owner
commands, control updates, migration, yield, and cleanup). Continuations signal
at the highest pending hint's band, or SGI 0 when commands or repairs are due.

If a lower-band publication would be held on a busy core while another core in
the woken task's affinity mask is idle, the publisher checks the owner's open
mask after publishing the hint and sends SGI 0 as well so the owner can queue
the task and let idle pull move it to the idle core. Pinned tasks that cannot
move stay held without weakening any band mask.
`checks/scheduler-partitioned-qemu.c` tests both cases.

Each core stores its open mask (XOR `0xff`, so zero means open all) at offset
16 of its 64-byte `xPortCoreStates` line. Task selection and priority changes
of the running task update it. Every task-level path leaving the API mask
writes the core's current open mask, while interrupt-level restores write their
saved mask (because any band change inside an ISR requests a switch and passes
through context restore). All device interrupts, PPI 30 (tick), and PPI 27
(deadline timer) sit at the API priority level above every band mask, and
control interrupts (`A733_GIC_CONTROL_STORED` `0xa0`) sit above the API mask.
`checks/scheduler-bands.py` validates every route table against these rules.
Each A733 core enables SGIs 0 through 3 (`SS_SCHEDULER_SGI_BITS` in
`platform/a733-smp-cached/continue.c`), and shutdown/park paths cover all four
SGIs (`checks/os-cpu-return.py`).

Because each A733 CPU carries its logical index in `MPIDR_EL1` `Aff1` with
`Aff0 == 0`, one GIC `ICC_SGI1R_EL1` write targets one CPU at a time, ordered
by `DSB ISHST` ([A733 SGI contract](../cpu-continue.md)).

## Object state and owner state have separate locks and linearization points

| State | Writer and protection | Permitted takers |
| --- | --- | --- |
| Local ready links, bitmap, `current`, deadline heap | Owner CPU with local API IRQ mask | Owner task or IRQ scheduler entry only |
| Wake mailbox counts, outboxes, spill bitmap | Release/acquire atomics | Any publishing CPU writes, owner consumes |
| Queue, semaphore, mutex metadata and event waiters | Hashed per-object FIFO lock slot (`ssKernelObjectSectionEnter`) | Calling task or permitted ISR |
| Event-group bits and stream-buffer metadata | Hashed per-object FIFO lock slot | API callers under standard single-producer/consumer rules |
| Notification value and state | Single-CAS fast path with gated FIFO fallback on contention | Calling task or permitted ISR (no shared lock on uncontended local wake) |
| Task wait state, generation, owner | Atomic packed state plus per-task control FIFO | Waker claims wait outcome, owner changes placement and lifetime |
| Handle registry, task create/delete, global suspend gate | Administration ticket lock (`ssAdmin`) and acknowledged owner commands | Task slow paths, never ordinary wake or context switch |
| Public `taskENTER_CRITICAL` | Recursive global port ticket locks plus local API IRQ mask | Existing application and driver callers |
| Scheduler time and deadline sampling | Counter-derived clock after epoch publication, local PPI 30 per core (CPU0 periodic tick only when configured) | Each owner's timer interrupt |

Object lock acquisition masks local API interrupts before joining the FIFO so
an ISR can never deadlock behind a task it interrupted on the same core.
Waiters spin with `SEVL`/`WFE` and an acquire check, while release stores the
next serving ticket before `SEV`. Non-API control interrupts never acquire
kernel locks. Lock nesting obeys a strict checked order, and no object lock is
ever held across an owner acknowledgment wait.

### Every notification action uses one atomic transaction protocol

Each task notification slot (`kernel/scheduler/notification.c`) packs its
entire state into one 64-bit aligned word.

- Bits 0 to 31 hold the 32-bit notification value.
- Bits 32 to 33 hold the FreeRTOS state (`NOT_WAITING`, `WAITING`, or
  `RECEIVED`).
- Bit 34 holds the sticky completed-wait latch (`SS_NOTIFICATION_COMPLETED`).
- Bits 35 to 41 hold the 7-bit fallback-gate registration count (at most one
  non-preemptive caller per CPU across eight CPUs cannot overflow 7 bits).
- Bits 42 to 63 are zero.

To update a slot, a caller pins the permanent task descriptor, masks local API
interrupts, and acquire-loads the 64-bit word. If the registration count is
zero, it computes the new payload and tries one acquire-release compare-and-swap
(CAS). Success linearizes the operation immediately. If the registration count
is nonzero or the CAS fails, the caller enters the FIFO fallback without
retrying. It atomically increments the registration count (invalidating any
concurrent zero-count fast snapshots), takes a FIFO ticket, updates the payload
while serving, and subtracts the registration unit plus the old-minus-new
payload difference in one release `LDADD`/atomic-sub instruction before
advancing the serving ticket and issuing `SEV`.

| Operation | Transaction |
| --- | --- |
| Give, set bits, overwrite, no action | Apply value update and set `RECEIVED` in one atomic transition. If prior state was `WAITING`, set the completed-wait latch and publish a wake hint |
| No overwrite | Fail immediately if prior state is `RECEIVED`. Otherwise overwrite value, set `RECEIVED`, and set latch if `WAITING` |
| Clear state or clear value bits | Apply transform while preserving the completed-wait latch and return prior result |
| Wait entry, index setup, timeout, suspend, delete | Always gated so wait intent, latch clear, and deadline installation commit atomically against concurrent producers |
| Wait completion | Gated consumption, decrement or bit clear, and final timeout-boundary check preserving FreeRTOS return values |

Setting the sticky completed-wait latch in the same CAS that transitions
`WAITING` to `RECEIVED` guarantees that readiness survives any subsequent state
clear. Gated wait entry clears the old latch, installs the wait generation and
deadline, and sets `WAITING` before releasing the gate. Before switching away,
the owner rechecks the latch and pending hints. On timeout, the owner takes the
gate (or uses a single-CAS fast timeout when value, latch, and registration
count are all zero) so a winning notification always beats expiry.

Public global scheduler suspension (`vTaskSuspendAll` / `xTaskResumeAll`) uses
a slow administration gate (`OPEN`, `ACQUIRING`, `HELD`, `RELEASING`). The
acquirer sends checkpoint SGIs, and each CPU acknowledges at its next bounded
local boundary while deferring task switches and continuing timer and control
handling. Internal queue and timeout operations never call global suspension.

### Control publication has fixed storage and does not drop ISR requests

Each permanent task descriptor carries desired control state, a request
sequence number, an owner-applied sequence number, and migration/reference
records (`kernel/scheduler/freertos_control.c`). A per-task control ticket
serializes priority, affinity, suspend, delete, and abort changes.
Self-suspension avoids allocating a counted reference on a suspended stack by
borrowing the running task's execution lifetime, atomically setting suspension
and saved-frame bits before masking, updating local queue state, and entering
saved-frame selection directly. Resume clears logical suspension while keeping
the saved-frame bit until the owner clears it after saving context.

General control updates overwrite desired state under the per-task ticket and
send a coalescing hint and SGI, so fixed storage can never overflow even under
repeated ISR calls. Synchronous task-context callers wait for the applied
sequence with interrupts enabled and no locks held. ISR callers return
immediately with a local-yield flag. Commands issued inside a critical section
record per-CPU obligations (`struct ssKernelObligations`, one slot per target
task) waited out after the outer critical section ends, scaling linearly with
task count instead of quadratically.

Every task lifecycle transition follows these rules. Creation allocates and
initializes TCB and stack before taking shared locks, unwinding completely on
failure. Priority raises republish hints and force an SGI. Affinity updates
commit eligibility and execute an acknowledged transfer so the calling task
cannot resume on an excluded core. Deletion closes admission, marks `DEAD`,
evicts the task, and waits for all references and owner drains before freeing
storage. Mutex priority donation and caller priority lending update committed
donation/lent fields under a leaf donation lock, and owner repair reads those
fields without reversing lock order.

## Permanent descriptors and references make stale hints harmless

Task descriptors (`struct ss_owner_descriptor`, 64 bytes each) and wake
mailboxes never move or get freed. Each descriptor packs reference count,
admission flag, incarnation number, TCB pointer, retirement callback, and the
handle registry's lookup key onto one cache line. The descriptor table doubles
as an open-addressed multiplicative hash table keyed by `TaskHandle_t` so an
uncollided lookup touches one cache line before pinning.

Any caller accessing a task by handle increments `references`, executes
`DMB ISH`, and acquire-checks that `admission` is open and `incarnation`
matches. Closed descriptors are never dereferenced. Deletion release-closes
`admission`, executes `DMB ISH`, detaches object waiters, and waits unmasked
for `references` to reach zero and every CPU to drain its live and detached
hints before freeing TCB/stack memory or reopening the slot with a new
incarnation. On the final reference release, `ss_owner_put()` also executes
`DMB ISH` before checking closed admission and waking the retirement
coordinator, closing the classic store-buffer race where both sides miss the
retirement wakeup.

Hints never authorize activation on their own. Only the owning CPU inspects
authoritative wait state and transitions a blocked task to ready, so stale
hints for already-ready, dead, or still-waiting tasks are harmless.

## Wake, block and timeout races have one outcome per wait generation

Each task separates placement state (`OWNED`, `TRANSFERRING`, or `CLOSED`),
execution state (`RUNNING`, `READY`, `BLOCKED`, `SUSPENDED`, or `DEAD`), and
wait state (generation, wait kind, and outcome).

- **Local wake.** Update the object, establish wait completion, cancel the
  local deadline, and enqueue directly. An uncontended local notification give
  needs one CAS.
- **Remote wake.** Remove the waiter under the object lock, mark its generation
  complete, transfer its descriptor pin to the publisher, release the object
  lock, and publish the bounded hint plus SGI. The owner validates state,
  cancels the timeout, and enqueues once.
- **Block.** Install `PREPARING` under object protection, recheck the
  condition, link the waiter and local deadline, commit `BLOCKED`, release the
  object lock, and select. Any concurrent wake before the physical switch
  either cancels the switch at the final check or triggers immediate SGI
  reentry.
- **Timeout.** Claim `TIMED_OUT` only if the current generation is still
  `BLOCKED`, acquire object protection, recheck generation and condition, and
  unlink the event waiter.
- **Yield.** Move the current task to the tail of its local priority FIFO and
  select locally with no SGI or shared lock.
- **Delay.** Compute an absolute counter deadline, insert into the local
  min-heap (`O(log N)` for `N` registered tasks), block locally, and arm the
  earliest hardware compare. `vTaskDelayUntil` preserves phase and wraparound
  in 1 ms units.

Queue wakes grant permission to retry under the object lock so a woken task
rechecks queue occupancy and reblocks with its original absolute deadline if
another consumer took the item first. Event-group completion captures the
matched bits and clear-on-exit decision for the selected wait generation so all
woken waiters observe the same result. A task running a destructor defers
destructive controls on itself via `cleanup_shield`. Unmapping removes a closed
handle before freeing TCB memory so a newly allocated task at the same address
can bind to a fresh slot while the old slot finishes retirement.

## Migration is an acknowledged transfer, not a remote ready-list edit

Changing a task's core affinity updates its allowed mask and triggers a
three-phase acknowledged transfer (`kernel/scheduler/freertos_control.c`).

1. **Detach (phase 1).** The old owner closes the current routing epoch bank,
   stops the task at a safe scheduler boundary, snapshots wait state and
   absolute deadline under object protection, unlinks local queues, and
   publishes `TRANSFERRING` while continuing to forward late hints for the old
   epoch.
2. **Adopt (phase 2).** The destination owner validates the transfer record
   (incarnation, epochs, wait state, deadline, off-CPU acknowledgment), adopts
   local links and any live deadline, reopens the next routing bank, and
   release-publishes the new owner and epoch (the placement linearization
   point).
3. **Retire old epoch (phase 3).** Once all old-epoch publishers release their
   bank pins and the old owner finishes a fresh inbox drain, the destination
   ends old-epoch forwarding and returns the slot to phase 0.

Publishers sample the routing word (`epoch | owner`) and register in one of two
alternating participant banks (`route_readers[epoch & 1]`) with a single
acquire-release atomic add, a `DMB`, and one re-validation of the routing word.
On mismatch, the publisher broadcasts an epoch-neutral hint instead of retrying
a closed bank. No CPU ever executes a task before its old owner acknowledges
that its context frame is saved off-CPU, and no masked interval ever spins
waiting for a remote acknowledgment.

At creation, a task is assigned to the allowed core with the lowest
`ssKernelLoad` count (breaking ties by lowest core index). Priority ordering is
enforced locally on each owning core, while an unpinned affinity mask marks
eligibility for explicit migration or idle pull. Interrupt-bound tasks stay
pinned while their device has active work.

## Idle pull moves a waiting task to an idle eligible CPU

When a ready task waits behind a running task of equal or higher priority and
its affinity mask allows other cores, idle pull can move it to an idle core.
Each owner publishes `pull_targets` (the union of affinity masks across at most
eight queued tasks per priority), and `ssKernelIdleMask` tracks CPUs currently
running only their idle task.

At the end of a service pass, an owner that keeps its current task checks
`pull_targets` against idle cores and pending `pull_requests`, picks the
highest-priority eligible queued task with no move pending, and sets a single
pending destination in its control record (`move_to_plus_one`). Transfer then
uses the standard acknowledged migration protocol so no CPU ever edits a remote
ready queue. When a CPU selects its idle task, it sets its bit in
`ssKernelIdleMask` and sends one coalesced request bit plus SGI to any owner
whose `pull_targets` includes it. Because each ready link caches its task's
affinity mask, cores whose tasks are all pinned skip reading `ssKernelIdleMask`
entirely. Idle systems exchange zero periodic balancing timers or IPIs.

Pinned single-core tasks (including real-time control tasks) never move.
`SS_PULL_MOVES_PER_PASS` (`SUNSTONE_PULL_MOVES_PER_PASS`, default 0 for
unlimited) caps transfers started per service pass.

Intervals with `PSTATE.I` masked on a control core determine the upper floor on
above-mask control interrupt latency, measured in instructions on the linked
port.

- Interrupt entry to the C handler takes 64 instructions (33 register stores).
- Interrupt exit after the handler takes about 70 instructions with one
  `DSB SY`.
- The yield supervisor call executes 187 instructions in its handler (tail at
  most 3.7 µs).
- Mask and unmask supervisor calls execute 9 to 25 instructions each with two
  `DSB SY` and two `ISB`.
- `uxPortSetInterruptMaskFromISR` and `vPortClearInterruptMaskFromISR` execute
  7 instructions each with two `DSB SY`.

Under mimus load, observed control latency reaches 3.3 to 3.7 µs per soak,
dominated by the compute workload's own memory stalls
(records `scheduler-partitioned-robot-requirement`,
`scheduler-robot-target-results`, and `scheduler-task-path-wake-tail`).

## Control interrupts above the API mask do not wait for kernel spans

Kernel critical sections mask interrupts at the API priority floor
(`portMAX_API_PRIORITY_MASK`), so interrupts assigned a higher GIC priority
(numerically smaller value, `A733_GIC_CONTROL_STORED` in
`include/a733_gic_priority.h`) preempt kernel spans immediately.
`checks/scheduler-control-class.py` verifies the GIC Non-secure priority view
rules and confirms that control interrupt handlers invoke no FreeRTOS kernel
APIs and hardcode no priority literals.

In [the latency control workload](scheduler-latency-measurement.md#the-control-phase-retains-enough-samples-for-the-requested-percentile)
(`SUNSTONE_LATENCY_CONTROL=ON`), cores 1 to 7 reserve both architectural
timers. SGI 0 arms both timers: the virtual timer (PPI 27) runs above the API
mask to measure entry delay and period jitter in four-tick bins while advancing
its comparator from the prior deadline to prevent drift, and in busy mode the
physical timer (PPI 30) runs at the API floor offset by half a period to wake a
pinned priority-5 task. CPU0 keeps its scheduler timers.

## Waiting for the task lock with the mask open

Because most long masked spans come from waiting on the global task ticket lock
after raising PMR, optional `SUNSTONE_LOCK_PREWAIT=ON` (`runtime/lock_prewait.c`,
default off) wraps `uxPortSetInterruptMask`, `vTaskEnterCritical`, and
`vTaskSuspendAll` at link time. Before masking, the wrapper reads the task
lock's ticket word and sleeps in `WFE` (armed by `LDAXR`) while more than
`SUNSTONE_PREWAIT_DEPTH` (default 1) cores hold or wait for the lock, then tail-calls
the real function to mask and take a ticket in FIFO order.

Prewaiting applies only when interrupts are open and the caller does not
already hold the task lock (for EL1 tasks, `ICC_PMR_EL1 > portMAX_API_PRIORITY_MASK`
and `DAIF.I` clear; for EL0 tasks, `ullCriticalNesting == 0`). Interrupt
handlers, nested critical sections, `FromISR` calls, and scheduler-suspension
holders bypass the prewait. Because the prewait takes no ticket, incoming
interrupts run normally without risking a descheduled ticket holder. Waiting is
capped at `SUNSTONE_PREWAIT_US` (default 100 µs), checked on wake events, after
which the caller masks and queues normally.

## The owner exit work must not run after an interrupt above the API mask

At the outermost interrupt exit, patched assembly calls `ssKernelOwnerIRQExit`.
If the interrupted context's PMR already masked API interrupts or control
preparation is active on this core, `ssKernelOwnerIRQExit` returns `2`. The
assembly exit then skips both maintenance and task selection, leaving pending
work for the next ordinary maintenance entry. CPU0's periodic tick advances
time and publishes due work without invoking owner maintenance inside the tick.

### The mask guard leaves the owner work running after ordinary interrupts

The reentry guard relies on `ICC_PMR_EL1` holding the interrupted context's
mask at owner entry, preserved by `FromISR` mask pairs. If a higher-priority
local task is already ready and no control work, object repair, due deadline,
or expired slice is pending, owner exit proceeds directly to saved-frame task
selection (`fast` exit). Otherwise it runs one maintenance pass. The
partitioned `FreeRTOS_SGI_Handler` performs no yield of its own so an empty SGI
never forces a switch.

<a id="the-owner-exit-work-runs-under-the-api-mask-with-interrupts-open"></a>

### Control preparation opens both interrupt masks

During maintenance, local queue mutations raise PMR while leaving `PSTATE.I`
clear, and control preparation opens PMR as well so ordinary API interrupts can
preempt between short local commits. Maintenance tries each FIFO, notification,
object, administration or donation lock once. A busy lock parks the request
until release. Retirement ends any loan the task made while a cleanup shield
deferred deletion, before queuing the task for destruction. A per-pass
visited bitmap caps distinct control attempts at 16 (`SS_OWNER_BATCH`). Task
selection itself skips control preparation and object timeout scans while still
draining incoming wake hints.

Most maintenance entries find no pending control work (97.6% in the QEMU
objects model and 75% in the partitioned model). Before raising PMR,
`ssKernelControlPending()` compares the core's inbox `control` counter and
`gate` copy against its cached `control_checked` value. When the gate is open
and the count matches, it returns immediately without reading the `pending` or
`parked` bitmaps. On QEMU, this cut median service entries from 1,081 to 656
instructions (objects model) and 1,271 to 770 instructions (partitioned model),
and cut median control drains from 504 to 79 and 549 to 92 instructions. On the
board under streaming load (record `2ce0b5a1`), an empty return that had to
read the pending, parked, and gate lines cost 895 to 1,791 cycles on CPUs 4, 5,
and 7 versus 127 to 143 cycles on CPUs 0 to 3.

Nested interrupt exits preserve pending work while preparation runs, and the
outer exit sets `PSTATE.I` before restoring PMR so an ordinary interrupt cannot
reenter an unfinished return. Control unlock wakes FIFO waiters before running
lifetime callbacks, issuing a second event only if callbacks execute. Because
observed control records still reach 7.667 to 47 µs and one owner C exit
reached 71.792 µs under instrumentation, the 16-record batch and masked tail
still exceed the 25 µs budget ([timing records](../evidence/scheduler-latency-measurement.jsonl)).

## Per-object locking replaces the global locks for queues, event groups and stream buffers

Per-object locking is implemented and active in every partitioned SMP build
(`patches/freertos-partitioned-objects.patch`, verified on eight-core QEMU and
board runs).

### Object locks: queues, event groups and stream buffers lock their own object

Every queue, semaphore, mutex, event group, stream buffer, message buffer, and
timer object section locks only its own hashed slot instead of the global task
and interrupt locks, allowing unrelated objects on different cores to proceed
in parallel.

Each object address hashes to one of 64 slots (`SS_OBJECT_SLOTS`). Each slot
owns a task-side FIFO ticket lock `T` and an interrupt-side FIFO ticket lock
`I`. Because the slot requires no field inside the object struct,
`StaticQueue_t`, `StaticEventGroup_t`, and `StaticStreamBuffer_t` preserve
their upstream ABI layouts. A task blocking on an event list stores the slot
index (`event_slot`) under the object's lock so any owner timing out or
repairing that waiter acquires `I` of that exact slot.

| Section | Holds | API mask |
| --- | --- | --- |
| Object critical section (`ssKernelObjectSectionEnter`) | `T` and `I` of the slot | Raised |
| Object blocking suspension (`ssKernelObjectSuspendOn`) | `T` of the slot | Open |
| Object `FromISR` section | `I` of the slot | Raised |
| Event-group waiter walk (`xEventGroupSetBits`, `vEventGroupDelete`) | `T` of the slot for the walk, `I` of the slot per waiter | Raised while `I` is held |
| Owner timing out or repairing a blocked waiter | `I` of the task's recorded `event_slot` | Raised |
| Mutex priority donation (`xTaskPriorityInherit` / disinherit) and caller priority lending (`ss_kernel_lend` / `ss_kernel_lend_end`) | Leaf donation lock | Raised |

Per-object locks protect all kernel object metadata plus per-task fields
written only by their own APIs (application tag, task number, thread-local
storage pointers, `vTaskGetInfo` snapshots, and `uxTaskResetEventItemValue`).

Key lock invariants hold across all object paths.

- **Strict lock order.** Global locks first, then at most one task-side object
  slot and one interrupt-side object slot per CPU (nested holds assert the same
  slot), then the leaf donation lock. No lock is held while waiting for an
  owner acknowledgment.
- **Single waiter removal.** A blocked waiter leaves its event list exactly
  once, either via a waker holding `T` and `I` or via owner timeout/abort/detach
  holding `I`, arbitrated by the wait generation and outcome CAS.
- **FIFO fairness.** Ticket locks prevent overtaking, and mutex donation or
  priority lending holds the leaf donation lock only across bounded scalar
  updates.
- **Queue sets rejected.** `configUSE_QUEUE_SETS` is rejected at compile time
  because member queues and container sets would hash to different slots.

To bound interrupt latency when waking multiple tasks on an event group,
`xEventGroupSetBits` links a stack-allocated cursor item into the unordered
waiter list while holding `T`, acquires `I` for one waiter at a time, advances
the cursor, and releases `I` between waiters so API interrupts can run between
each step. `vEventGroupDelete` similarly releases `I` after unblocking each
head waiter.

QEMU instruction counts converted with measured A733 cache-line costs (142.5 to
153.5 cycles per core-to-core transfer, ~1,670 cycles per L3 refill under
streaming at 1,794 MHz) estimate each per-waiter `I` hold at about 0.7 µs on
idle caches and 5.8 µs under streaming (versus 50 µs idle and 550 µs streaming
across 119 waiters if `I` were held across the entire walk). Releasing and
retaking `I` adds 264 instructions per waiter while `T` remains held for the
full walk (estimated 76 µs idle and 585 µs streaming across 119 waiters), which
is acceptable for typical small waiter counts. Direct board timing of
multi-waiter event-group walks remains open.

`checks/scheduler-control-linked.py` perturbs the cursor walk (`object-walk`
in `kernel/scheduler/perturb.h`) under `scheduler-objects-qemu`, verifying
concurrent timeouts on CPUs 4 and 5 across delays of 300, 1,000, and 3,000
turns. `scheduler-objects-qemu` also proves that holding one queue's critical
section never blocks six other cores completing 20 operations each on
independent queues, while mixing queues, semaphores, mutexes with inheritance,
event groups, stream buffers, timeouts, and ISR senders across eight cores.

### Sections that keep the global locks

Public `taskENTER_CRITICAL` and `taskENTER_CRITICAL_FROM_ISR` still acquire the
global port task and ISR ticket locks, nesting cleanly outside per-object
locks. Four classes of callers retain global locks.

| Caller | Protected state | Reason for global lock | Path to remove |
| --- | --- | --- | --- |
| Driver and application critical sections (DMA, GPU, NPU, RTC, UART, SPI, PCIe, I2S, ISP, thermal, deadline table, C-library lock pool, latency recorder) | Caller-owned device state, request slots, and ISR metadata | Protects non-kernel-object state shared with ISRs across cores. Object locks nest cleanly inside | Give each driver a dedicated lock or single-publication lock-free state |
| Timer one-time init (`prvCheckForValidListAndQueue`) | Timer lists and timer queue creation | Runs once before normal use and creates a queue (which takes an object slot) inside it | Pre-create the timer queue during single-core startup |
| Timer service suspension (`prvProcessTimerOrBlockTask`) | Timer service time sample and block decision | Timer callbacks can invoke arbitrary kernel objects on tick wraparound. Native OS builds set `configUSE_TIMERS=0` | Execute callbacks outside suspension, then key on the timer queue |
| Public scheduler suspension (`vTaskSuspendAll` / `xTaskResumeAll`) | FreeRTOS heap free list and global cross-core scheduling pause | Coordinates the cross-core checkpoint gate across all owners | Replace heap exclusion with a dedicated allocator lock |

The scheduler's own ready lists, deadline heaps, registry, and control queues
never take the global port locks.

## Capacity hints guide placement without weakening priorities or affinity

Capacity-hint placement remains open. Today, task creation places unpinned tasks on the allowed
core with the fewest assigned tasks (`ssKernelLoad`), without consulting the
topology table's capacity weights.

Planned task attributes will add a workload class (latency-critical,
throughput, background, or interrupt-bound), allowed CPU mask, migratable flag,
and estimated demand in normalized capacity units. Defaults preserve current
affinity and priority rules, and hints will never override affinity masks or
let lower-priority work preempt higher-priority local work. Execution
accounting will read the 24 MHz architectural counter at task switches and
interrupt boundaries without adding a periodic sampling tick, using clock-owner
operating rates and reserving energy-aware LITTLE placement for background work
once calibrated power tables exist.

## Applications query topology and split parallel work proportionally

Topology queries and maximum-capacity work splitting (`ss_work_split_max()`) are implemented and board-qualified. Live effective-capacity splitting (`ss_work_split()`)
remains open until runtime effective capacities are populated. Enable topology
support at build time with `-DSUNSTONE_A733_CPU_TOPOLOGY=ON` (default off).
[include/sunstone_app.h](../../include/sunstone_app.h) and
[include/sunstone_cpu_topology.h](../../include/sunstone_cpu_topology.h)
declare the read-only API.

```c
int ss_cpu_topology_info(struct ss_cpu_topology_info *out);
int ss_cpu_topology(struct ss_cpu_info *out, size_t capacity, size_t *count);
int ss_work_split(uint64_t units, uint64_t cpu_mask, uint32_t quantum,
                  struct ss_work_range *out, size_t capacity, size_t *count);
int ss_work_split_max(uint64_t units, uint64_t cpu_mask, uint32_t quantum,
                      struct ss_work_range *out, size_t capacity, size_t *count);
int ss_cpu_observations(unsigned core, struct ss_cpu_observation *out);
```

### Splitting parallel tiles across A55 and A76 workers

```c
#include "sunstone_app.h"

struct ss_work_range ranges[8];
size_t count = 0;
uint64_t workers = ss_worker_cores(); /* e.g., eligible A55 and A76 cores */

/* Split 1,000 work units in quanta of 8 using calibrated top-OPP weights. */
int rc = ss_work_split_max(1000, workers, 8, ranges, 8, &count);
if (rc == SS_TOPOLOGY_OK) {
    /* Each ranges[i] holds [begin, end) for core ranges[i].cpu. */
} else if (rc == SS_TOPOLOGY_UNCALIBRATED) {
    /* Fall back to an equal split across the bits in workers. */
}
```

`ss_cpu_info` reports logical CPU ID, `MPIDR_EL1` affinity, `MIDR_EL1`,
physical core and sibling mask, cache and performance-domain IDs, maximum and
effective capacity, and validity flags. The first query validates the immutable
table against each core's boot observations (`runtime/cpu_topology_app.c`) and
caches validation atomically.

The split helpers divide `units` into half-open ranges `[begin, end)` aligned
to `quantum` using integer largest-remainder apportionment in proportion to
capacity, breaking remainder ties by ascending CPU ID. Only the final range
carries any tail (`units % quantum`). No unit is omitted or duplicated, and
empty ranges are allowed when `units` is smaller than the worker count.
Insufficient output capacity returns `SS_TOPOLOGY_SPACE` with the required
count in `*count` without writing partial ranges. Invalid masks or zero quantum
return `SS_TOPOLOGY_INVALID`, and missing calibration (or builds with
`SUNSTONE_A733_CPU_TOPOLOGY=OFF`) returns `SS_TOPOLOGY_UNCALIBRATED`.

## One-shot local timers replace periodic scheduler ticks

Native A733 OS images run a one-shot physical timer (`CNTP`, PPI 30) on all
eight cores (`SUNSTONE_LOCAL_TIMERS=1` and `SUNSTONE_CPU0_ONESHOT=1` by
default). At boot, CPU0 publishes the 24 MHz counter epoch and ticks-per-ms
period (`ss_kernel_timebase`), and every core derives tick time directly from
`CNTPCT_EL0`.

Each core programs `CNTP_CVAL_EL0` for its earliest local deadline or active
time-slice boundary (armed only when an equal-priority ready peer exists). At
EL1 with interrupts masked, `ssKernelTimerFinish` enforces the comparator
invariant at both task selection (`ssKernelSwitch`) and serviced non-switching
interrupt exits (`ssKernelOwnerIRQExit`). Returning to an idle task calls
`ssKernelTimerSync`, which reads hardware `CNTP_CTL_EL0` and `CNTP_CVAL_EL0`
directly so software-shadow drift can never strand a sleeping CPU without an
alarm (skipping writes and `ISB` when hardware already matches). Returning to a
non-idle task uses the cached shadow (`ssKernelTimerArmCached`) with a
zero-call fast path when the timer is stopped and no deadline exists.

Service passes (`ssKernelServiceOnce`) expire due deadlines during task
selection as well as ordinary exits so a mandatory frame save for a newly
blocked or suspended task expires due deadlines and switches in one exception.
Empty deadline heaps skip expiry before any trace hook runs.

`ss_kernel_local_timer_irq` disables `CNTP_CTL_EL0` and sets the shadow to
`UINT64_MAX`, letting the normal interrupt exit expire due work and rearm the
next compare. Whenever deferral postpones timer programming, the owner sets
`timer_deferred`. Task-context paths (`ssKernelSliceRefresh`,
`ssKernelLockExitTail`, `ssKernelControlDrain`) call `ssKernelTimerRequest`,
updating `CNTP` directly at EL1 or posting SGI 0 from EL0 (where
`CNTKCTL_EL1.EL0PTEN` blocks timer writes) if a newly inserted deadline
precedes the current shadow.

CPU0's idle task runs at EL1t so it can reclaim deleted tasks. Before executing
`WFI`, it masks `PSTATE.I`, checks pending cleanup and idle-priority peers,
runs `ssKernelTimerSync` against hardware `CNTP`, and services any due
deadline. Retiring owners wake CPU0 with SGI 0 when adding work to an empty
cleanup bitmap. Secondary idle tasks run at EL0t and enter `WFI` after
`ssKernelTimerSync` has verified their comparator. A GIC interrupt becoming
pending during the masked check still wakes `WFI`
([Arm Critical Interrupt Prioritization, page 7](https://documentation-service.arm.com/static/5ed6547eca06a95ce53f9321#page=7)).

`sunstone_deadline_wait_until()` puts precise microsecond waits directly onto
the local deadline heap via `ss_kernel_notify_take_until()` on any core with a
local timer, falling back to CPU0's virtual timer (`CNTV`, PPI 27) only on
builds without local timers or before epoch publication.

Setting `SUNSTONE_CPU0_PERIODIC_TICK=ON` (also enabled automatically for
`latency-cost`, control-interrupt builds, and remote-release latency runs)
keeps CPU0's 1 ms periodic tick for comparison measurements while retaining
counter-derived tick time. On the counter clock, `xTaskCatchUpTicks()` services
overdue local waits without double-adding elapsed ticks. On builds without
local timers (`SUNSTONE_LATENCY_CONTROL` or `SUNSTONE_TIMER_PPI_CHECK`), CPU0
advances the software tick count and scans all cores' deadlines, and
`xTaskCatchUpTicks()` adds the supplied ticks and signals every core.
[checks/qemu-clock-api.py](../../checks/qemu-clock-api.py) exercises explicit
advances and software timer restart across 2^32 ticks, and
[checks/scheduler-idle-timer-qemu.c](../../checks/scheduler-idle-timer-qemu.c)
tests low-32-bit rollover and missed-alarm recovery on the 64-bit tick clock.

When a timed notification wait (`ulTaskNotifyTake`, `xTaskNotifyWait`, or
`sunstone_deadline_wait_until`) expires before a notification arrives, the
owner completes the wait and stores `notify_value` before marking the task
ready, so the task returns without masking interrupts a second time. If the
notification value, completion latch, and gate count are all zero, timeout
uses one CAS from `WAITING` to `NOT_WAITING` with no ticket lock or `SEV`. On
contention, it takes the FIFO gate so a winning notification or retained state
bits are never lost. Suspension, abort, and deletion cancel the deadline before
the task resumes or retires.

## Primitive bounds include waiting, copying and holder progress

Let `S_r,c` denote the maximum service time of object `r` on CPU `c` (including
permitted IRQ interference and release). Under single-outstanding non-preemptive
FIFO acquisition across up to eight CPUs with uniform service bound `S_r`, wait
time is at most `7 * S_r` and total exclusion is at most `8 * S_r`
([MSRP assumptions](scheduler-research.md#locking-bounds-depend-on-progress-rules-and-workload-contracts)).
Where control or priority-repair paths nest locks, the bound sums the wait and
service of each nested lock. Reverse object-to-control nesting is forbidden.

| Primitive | Bound and remaining obligation |
| --- | --- |
| Local ready operation, uncontended local notification give | Zero shared-lock wait, bounded local instructions plus admitted higher-priority IRQ time |
| Remote wake publication | One native release store or atomic RMW plus SGI, with measured coherence latency |
| Queue send/receive, semaphore | Per-slot FIFO bound including item-copy bytes in `S_r` |
| Contended notification or compound owner op | Per-slot FIFO bound after one failed fast CAS or direct gated entry |
| Event-group set, stream buffer | Per-slot FIFO bound proportional to copied bytes and awakened waiters `k` (`O(k)` under `T`, `O(1)` per waiter under `I`) |
| Local application mutex | Priority inheritance bounds inversion only under declared critical-section, nesting, and arrival bounds |
| Cross-core application mutex | Metadata FIFO does not bound sleeping holders. Hard bounds require declared hold limits and a cross-core progress protocol |
| Global critical section and `vTaskSuspendAll` | Caller hold plus cross-core checkpoint and IRQ bounds, excluded from the 25 µs scheduler budget |
| Migration and deletion | Bounded fixed storage and checkpoints, with slow-path acknowledgment deadlines |

The latency-qualified queue class copies at most 64 bytes per call and awakens
at most 16 tasks per batch. For short internal locks, `8 * S_r` plus local
bookkeeping must stay under 25 µs. `WFE` reduces bus polling without shortening
the waiting core's non-preemptive blocking interval.

## Masked-span cost follows dependent cache-line refills

Provisional owner instruction targets (pending full linked-code and board
audit) are 64 retired instructions for ready enqueue or remove, 96 for pick or
yield, and 160 for untimed local notification give before switching. QEMU host
models (`latency-partitioned-writes-model` and `latency-partitioned-loads-model`
in `cmake/latency.cmake`, using `checks/latency-ops.h`) count scheduler atomic
stores, RMWs, and loads inside every masked span across eight emulated cores,
though QEMU does not model cache misses or DRAM timing.

With `SUNSTONE_LATENCY_PMU=ON`, read-only Performance Monitoring Unit (PMU)
counters record retired instructions, cycles, L1D and L2D refills, and
`STALL_BACKEND` cycles for each core's longest masked spans on hardware. On the
board under eight-core 1 MiB streaming (records
`scheduler-partitioned-masked-span-instruction-mix`,
`1793591168258054823-33d41fe5`, and `1793593624607852116-12606140`), 17 to
30 µs spans retire 770 to 2,100 instructions with 20 to 60 L1D refills (25 to
50 cycles per instruction), and `STALL_BACKEND` accounts for 94% to 98% of
cycles (59% to 68% on core 3's critical section). A service entry with two
`DSB SY` barriers and 35 L1D refills stalls about 33,000 cycles (~0.5 µs per
serialized refill behind saturated DRAM), showing that reducing distinct
cache lines touched per entry has the largest payoff. On the native non-MPU
port with full FP frames, notification expiry prefetches the incoming ready
task's saved context before saving the outgoing frame on IRQ exit without
changing selection or synchronization rules. PMU instrumentation compiles out
completely when disabled. [Mixed-load timing](../status/latency.md#control-work-under-sustained-load)
reports shared-A76 timings.

## Wake-path cache footprint and core-class placement

Under memory contention, wake latency scales with the number of distinct
64-byte instruction and data cache lines touched from IRQ vector entry through
`eret`. The scheduler layout minimizes both line count and cross-core sharing.

- **Per-CPU hot control line (`struct ssKernelCPU`).** Hot flags and counters
  touched on every IRQ exit (`yield_tail`, `control_open_mask`,
  `service_depth`, `preempt`, `irq_drained`, `slice_active`, `idle_marked`,
  `control_seen_dirty`, `pull_targets_local`, `object_repair_count`,
  `deadline_count`, `timer_armed`, and `reschedule`) occupy one 64-byte line
  enforced by `_Static_assert`.
- **Owner runqueue line 0 (`struct ss_owner`).** `current`, `ready_bitmap`,
  `detached_bitmap`, `taken[8]`, `spilled_seen`, `migratable_queued`, and the
  highest-priority FIFO (`ready_by_rank[0]`) share cache line 0. On AArch64,
  two 64-bit `LDAR` loads check all eight source counts, and single-hint
  cross-core wakes bypass `detached[]` and `cursor[]`.
- **Task hot lines (`struct ssKernelTask`).** `ready` (32 bytes), `generation`,
  `notify_wait`, and owner wake flags fit on one 64-byte line, while `deadline`,
  `notify_value`, and `notify_finished` sit on the adjacent 64-byte line so
  untimed wakes never touch the deadline line.
- **Cached deadline heap root (`struct ss_deadline_heap`).** Storing `root`
  directly in the heap header lets single-entry local timer expiry complete
  without reading `entries[]`.
- **Single-pass clean wakes.** `ssKernelOwnerIRQExit` runs
  `ssKernelServiceFromIRQ` directly and sets `cpu->irq_drained`, letting
  `ssKernelSwitch` skip a duplicate service pass and descriptor refcount
  pinning. Lazy `control_seen` clearing, inbox gate-phase shadowing, fast
  pull-target guards, and early `ssKernelSliceRefresh` exits avoid touching
  cold shared lines on clean wakes.
- **Contiguous hot wake code (`.text.wake`).** Hot wake functions carry
  `SS_WAKE_HOT` (`kernel/scheduler/wake_hot.h`) so linker scripts group them at
  a 64-byte boundary at the start of `.text`, while cold error, spill, sift,
  and continuation paths carry `SS_WAKE_COLD`.

### Checked wake footprint budget

`checks/wake-footprint-budget.py` runs `latency-local-model` on single-threaded
QEMU (`-icount shift=0,sleep=off`) and traces every distinct 64-byte
instruction and data line from IRQ vector entry (PPI 30 or SGI) to `eret`
across three wake paths (excluding diagnostic hooks). Any growth over
`checks/wake-footprint-budget.json` fails the check.

| Wake path | Core and IRQ | Production I-lines (rel / phys) | Production D-lines (total / non-stack) | Production instructions |
| --- | --- | ---: | ---: | ---: |
| `timer_expiry` | CPU 4, PPI 30 | 90 / 95 | 61 / 17 | 1,230 |
| `cross_core` | CPU 5, SGI 3 | 92 / 97 | 65 / 18 | 1,225 |
| `idle_exit` | CPU 1, PPI 30 from WFI | 91 / 96 | 63 / 19 | 1,237 |

Between 44 and 47 of the production data lines belong to exception and task
SIMD/FP context stacks (`configUSE_TASK_FPU_SUPPORT=2`,
`SUNSTONE_IRQ_FP_UNSAVED=OFF`). Per-CPU port fields (`ullTaskHasFPUContext`,
`ullOwnedLocks`, `ullOpenMask`, `ullCriticalNesting`, `ullPortYieldRequired`,
and `ullPortInterruptNesting`) live together inside 64-byte-aligned
`PortCoreState_t xPortCoreStates[]`, eliminating cross-core false sharing on
interrupt entry, exit, and critical sections.

### Core-class placement and L3 partitioning

Minimizing wake footprint cannot stop a memory-streaming task on the same core
from evicting private L1 and L2 caches between wakes. Applications needing
bounded wake latency declare real-time cores with `ss_rt_cores`
([include/sunstone_rt.h](../../include/sunstone_rt.h)) and pin real-time and
bulk workers onto disjoint cores
([separating real-time tasks from bulk memory work](../application-guide.md#separating-real-time-tasks-from-bulk-memory-work)).

- **Quiet real-time cores.** Run pinned real-time tasks (`SS_CORE(n)`) with
  default application tasks, movable OS services, and bulk drivers excluded
  from `ss_rt_core_mask()`, keeping the wake working set resident in L1/L2.
- **Bulk memory cores.** Run streaming workers pinned to `ss_bulk_core_mask()`
  (excluding core 0 and all declared real-time cores).
- **DSU L3 partitioning.** `a733_rt_plan_compute()`
  ([include/a733_rt_partition.h](../../include/a733_rt_partition.h)) derives
  the required 256 KiB four-way DSU groups from the wake footprint (97
  instruction lines plus 65 data lines per quiet core) plus
  `ss_rt_cores.working_set_bytes`. EL3 programs `CLUSTERPARTCR_EL1` (`0x1E`,
  `0x3C`, or `0x78`) and `CLUSTERTHREADSID_EL1` (`1` on quiet cores, `0` on
  bulk cores), clearing both on every exit.
- **Registry reporting.** `apps/os/obs-devices.c` exposes `rt/partition` and
  `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}` for
  applications, MicroPython, and the shell `rt` command.

Measured board comparisons appear in
[the real-time scheduler design](scheduler-realtime.md#board-measurement).

## EDF/CBS is a second-stage policy with explicit admission

Per-core Earliest Deadline First (EDF) Constant Bandwidth Servers (CBS) remain open. Once fixed-priority partitioning, per-object locks,
migration, and one-shot timing meet all qualification bars, EDF/CBS will provide runtime,
relative-deadline, and period reservations. Exhausting a server's budget stops
it until one-shot replenishment, using counter-based accounting at transitions.
The reservation band will sit below emergency/IRQ fixed-priority work and above
ordinary background work. Admission will deduct higher-band demand, interrupts,
object blocking, and scheduler overhead from each CPU's calibrated capacity,
and migration will require destination admission. GRUB reclaiming and proxy
execution remain deferred options
([EDF/CBS research](scheduler-research.md#linux-distributes-state-but-still-uses-runqueue-locks)).

## Validation exercises ownership transitions and hardware completion

**Host models and QEMU checks.**
`kernel/scheduler/model/explore.py` (run by `checks/scheduler-wake-model.py`,
documented in [the wake model README](../../kernel/scheduler/model/README.md))
is an exhaustive Python breadth-first-search (BFS) explicit-state model checker
covering 32 positive and 16 negative protocol models for notification fast-CAS and
FIFO gate interactions, `PREPARING`/timeout/switch races, descriptor retirement
barriers, migration forwarding and route-epoch bank reuse, and wake-mailbox
outbox/spill delivery. Every negative case removes one barrier, latch, or
validation check and must produce a counterexample trace. Threaded native host
tests (`checks/scheduler-owner.py`, `checks/scheduler-route.py`,
`checks/scheduler-notification.py`) also check compiled C code and verify
zero LL/SC loops in AArch64 disassembly. Linked-kernel QEMU fixtures
(`checks/scheduler-partitioned-qemu.c`, `checks/scheduler-yield-qemu.c`,
`checks/scheduler-objects-qemu.c`, `checks/scheduler-precise-qemu.c`,
`checks/scheduler-idle-timer-qemu.c`, `checks/scheduler-lend-qemu.c`,
`checks/scheduler-admission-qemu.c`) exercise real task, notification, queue,
event-group, stream-buffer, and timer APIs across eight emulated cores under
injected delays and above-mask interrupt storms. These host checks establish
protocol safety in finite abstractions without proving physical Arm weak-memory
timing.

**Board qualification.** Each live board run records its image hash, Git
revision, queue entry ID, exact workload output, and clean stop/return, with
idle and loaded ready-to-running and IRQ-to-task p50, p99, and maximum
latencies, lock waits and holds, context-switch duration, masked spans, and
idle wakeups per CPU. Capacity calibration runs identical fixed integer and
SIMD kernels on every core at top operating points, normalizing the fastest
core to 1,024. Energy per job is reported only when calibrated power and
sampling bandwidth are available.

## Open work

1. **Task-path wake latency to the 10 µs p99.99 target.** Current 1, 2, and
   4 kHz task-path runs reach p99.99 of 19 to 26 µs, with control drains and
   idle-pull transfers (5 to 17 µs) and context switches (up to 11 µs)
   dominating the handler-to-task tail. Shorten the wake path, bound drain work
   per exit, qualify the full 16-record control batch, and explain CPU0 wake
   regressions.
2. **Global-lock compatibility sections.** Bound or replace remaining driver
   and allocator sections that still take the global port task and ISR locks.
3. **Isolate notification and lock improvements.** Run matched soaks comparing
   the global-lock baseline with notification updates to separate 4 kHz wake
   gains from per-object locks.
4. **Cortex-A76 task-path soak.** Repeat the task-path soak on cores 6 and 7
   and measure recognition throughput alongside it.
5. **Long control-path runs at 1 to 8 kHz.** Collect million-period control
   interrupt runs at 1 to 8 kHz (currently only 10 kHz has million-period
   runs).
6. **Shorten exception and mask primitives.** Bound owner exit work per
   interrupt and reduce instruction and barrier counts in yield, mask/unmask
   supervisor calls, and `FromISR` mask pairs.
7. **Unmasked queue-lock abort and coexistent control timers.** Allow tasks to
   abort queue lock waits with interrupts enabled, and measure control-period
   jitter while local scheduler timers remain active on control cores.
8. **Eight-core soak masked-span sweep.** Re-sweep masked spans on the
   eight-core soak workload.
9. **Idle pull measurement.** Quantify missed pulls (beyond the 8-per-priority
   scan limit) and compare idle pull on versus off on the board.
10. **Heterogeneous placement and EDF/CBS.** Implement capacity-hint placement,
    live effective-capacity splitting (`ss_work_split()`), EDF/CBS
    reservations, and physical idle-residency and energy qualification.

## Design review

Two independent design reviews (covering correctness, and performance and
progress) approved staged implementation, though review approval does not
establish physical board timing.
[The review inventory](scheduler-partitioned-reviews.json) pins their reports,
and research citation verification is recorded in
[the research document](scheduler-research.md).
