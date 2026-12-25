# Scheduler ownership, delegation and heterogeneous placement

This document is a **research review** of real-time scheduling literature and
kernel implementations. Its architectural conclusions are implemented in
[the partitioned kernel](scheduler-partitioned.md) and tracked in
[scheduler status](../status/scheduler.md).

## Prerequisites and definitions

Readers are expected to know operating systems, concurrency primitives, and
basic real-time scheduling. Two definitions frame the analysis below.

- **Priority inversion.** Time during which lower-priority work prevents a
  ready higher-priority task from executing.
- **Hard real-time bound.** An analytical upper bound on response time proved
  under explicit workload and arrival assumptions. Observed tail percentiles
  (such as p99 or p99.99) provide empirical evidence over finite runs and do
  not establish a hard bound
  ([Brandenburg, dissertation, chapters 2–3][dissertation]).

The review supports five mechanisms for SunstoneOS, namely owner-only per-core ready
queues, queued remote wakeups, short per-object locking, one-shot local timers,
and topology-driven placement. These are SunstoneOS engineering conclusions
derived from the evidence below, and do not claim that another operating
system's measurements transfer directly to the A733.

## Evidence separates board observations, source facts and predictions

Each claim in this review is tagged by source type.

- **Paper.** A primary research paper checked for the stated mechanism or
  measurement.
- **Code.** An upstream or local implementation checked at a pinned Git
  revision.
- **Secondary.** Reporting (such as an LWN article) that summarizes work in
  progress without proving merge or runtime status.
- **Inference.** A proposed SunstoneOS adaptation or predicted behavior.

Downloaded references, revisions, sections, SHA-256 hashes, and licenses are
recorded in [the source inventory](scheduler-research-sources.json). References
serve as read-only research inputs, and no external code from these papers is
copied into SunstoneOS.

### Historical global-lock baseline on the A733

Stock FreeRTOS symmetric multiprocessing (SMP) shares global ready lists, a
recursive task lock, and a recursive interrupt service routine (ISR) lock
across all eight cores, taking both locks on every task switch
([port and scheduler audit](scheduler-realtime.md#the-global-tick-has-one-owner)).
Board measurements of that global-lock baseline motivated partitioning.

| Board observation | Measured value | Scope |
| --- | ---: | --- |
| Task-lock wait | 177.875 µs maximum | Bounded-traversal CPU image, including initialization |
| Task-lock outer hold | 11.500 µs maximum | Same image and recording window |
| Ready to running under eight-core load | 133.333 µs maximum | Same image, highest-priority pinned probes |
| Interrupt-masked duration during workload | 62.750 µs maximum on core 6 | CPU control workload |
| Task-lock wait during workload | 73.417 µs maximum on core 6 | Same control workload (initialization maxima obscured other cores) |

These measurements come from records `1793560934366050732-4e45b5ea` and
`1793559978973913698-7f7e36e0` in [scheduler.jsonl](../evidence/scheduler.jsonl)
and [latency.jsonl](../evidence/latency.jsonl). Counter frequency and boundary
definitions appear in [latency status](../status/latency.md). Notification-take
opened the 62.750 µs masked interval (which included waiting on the kernel
lock), and recorded hold spans omitted part of the unlock tail. Those figures
are observed finite-run prefixes without percentiles. No table in this document
substitutes another system's measurements for A733 hardware measurements.

## Partitioning removes contention by giving each scheduler exclusive state

| Model | Ownership and contention | Scheduling cost and limitation | Evidence |
| --- | --- | --- | --- |
| Partitioned | Assign each task to one CPU, and let each CPU schedule its own tasks | Local decisions avoid any shared ready queue. Offline assignment resembles bin packing, and spare capacity on another core does not automatically help | **Paper.** dissertation chapters 3–4, Earliest Deadline First (EDF) comparison §1 [B1][dissertation], [B2][edf] |
| Clustered | Assign each task to a subset of CPUs and schedule globally inside that subset | Limits contender count and migration distance, while shared cluster state still requires synchronization | **Paper.** EDF comparison §§1, 4–6 [B2][edf] |
| Global | Eligible tasks may run on any CPU in the processor set | Work conservation and flexible placement require cross-core coordination and migration. A single shared queue is one implementation choice and is not a mathematical requirement | **Paper.** dissertation chapters 2–4 [B1][dissertation] |
| RTEMS scheduler instances | Assign processors to separate scheduler instances, including single-core partitions | Allows distinct policies per CPU group. Multiprocessor Resource Sharing Protocol (MrsP) coordinates shared resources across instances | **Documentation.** clustered configuration and MrsP [R1][rtems-cluster], [R2][rtems-key] |
| AUTOSAR multicore OS | Statically assign OS applications and tasks to cores and activate remote tasks via OS services | Local resources stay local to one core. Cross-core spinlocks require configured lock ordering and local interference protection | **Specification.** R24-11 §§7.9.3, 7.9.21, 7.9.28–29 [A1][autosar] |

The LITMUS^RT experiments measure scheduling and migration overhead on a
24-core Intel machine, finding partitioned EDF preferable for hard real-time
workloads and clustered EDF effective for soft real-time workloads. That result
demonstrates the practical impact of synchronization overhead without
establishing a schedulability theorem for the A733
(**Paper.** [B1, abstract and chapter 4][dissertation], [B2, §§4–6][edf]).

**Inference.** Starting with single-core partitions addresses the shared-lock
waiting already observed on the A733 while preserving explicit FreeRTOS core
affinity. Event-driven idle pull can move unpinned tasks whose affinity allows
migration. Although the A733's shared 1 MiB L3 cache can reduce migration cost,
private L1/L2 refills and transfer synchronization still carry measurable cost
([A733 cache topology](../cpu-coherence.md)).

## Locking bounds depend on progress rules and workload contracts

Let `m` be the number of CPUs accessing a resource, `n` the number of tasks,
and `L` the longest resource service time in seconds (including lock handoff
and permitted interrupt interference, beyond the C critical-section body). The
bounds below assume mutually exclusive, non-nested requests unless noted.
Suspension-aware analysis distinguishes blocking from CPU execution, while
suspension-oblivious analysis charges blocking time as execution demand,
yielding different priority-inversion bounds
(**Paper.** [Brandenburg's locking review, §§2, 5.1–5.2][locking]).

| Protocol | Progress and queueing rule | Blocking bound and qualifications | SunstoneOS implication |
| --- | --- | --- | --- |
| Multiprocessor Priority Ceiling Protocol (MPCP) | Suspends waiters, boosts holders above ordinary tasks, and orders requests by priority | Lacks an `(m−1)L` first-in, first-out (FIFO) bound. Higher-priority requests can overtake waiters, so ceilings, arrival bounds, and interference enter response-time analysis. Priority queues admit an `Ω(mn)` suspension-aware inversion lower bound in the general model | Unsuitable as a blanket finite bound for arbitrary FreeRTOS mutexes. **Paper.** [review §§5.2.1, 5.2.3][locking] |
| Multiprocessor Stack Resource Policy (MSRP) | Non-preemptive FIFO spinning for global resources and local stack resource policy | Each request waits for at most one critical section per other participating CPU (`B ≤ Σ L_c ≤ (m−1)L`). A locally released task can also experience one full non-preemptive request including its remote wait | Fits bounded internal metadata locks when wait time is counted inside the masking budget. **Paper.** [review §4.1][locking] |
| Flexible Multiprocessor Locking Protocol (FMLP) | Short resources use FIFO spinlocks, and long resources use FIFO suspension with inheritance or boosting | The partitioned short variant inherits MSRP's bound. The global long variant has at most `(n−1)L` suspension-oblivious inversion per request, which applies only to that variant | Sleeping application mutexes cannot inherit a short-spinlock bound. **Paper.** [review §§4.2, 5.1.2–3][locking] |
| Optimal Multiprocessor Locking Protocol (OMLP) | Combines bounded FIFO segments, priority tails, donation, or tokens depending on variant | The global semaphore variant bounds suspension-oblivious inversion by `(2m−1)L` per request. `O(m)` bounds hold under each variant's stated analysis and do not represent unconditional wall-clock guarantees | Candidate only if cross-partition sleeping locks later require extra protocol machinery. **Paper.** [OMLP §§2–5][omlp] |
| Multiprocessor Resource Sharing Protocol (MrsP) | FIFO requests, local ceilings, and helping (a waiting CPU can execute a preempted holder) | At most one predecessor per participating CPU bounds required remote critical-section work without nesting. Wall-clock time still adds ceiling-eligible interference and migration or helping overhead | Requires explicit scheduler support and a separate proof before adopting helping. **Paper.** [review §7.2][locking], **documentation.** [RTEMS MrsP][rtems-key] |

**Inference.** With eight contending cores, an MSRP spinlock request can wait
for seven predecessors. Assuming a 12 µs service time gives 84 µs of waiting
and 96 µs total including its own service. Fair FIFO ordering alone therefore
cannot achieve a 25 µs masked-span budget. An eight-way internal lock would
need per-core service time below 3.125 µs even before accounting for other
overhead. Removing shared scheduler locks therefore takes priority over
reordering lock queues. (The 12 µs figure is illustrative, as observed holds do
not prove a worst-case service upper bound.)

### FIFO spinlocks and locality optimizations have different contracts

FIFO admission orders contenders by arrival, which prevents starvation while
all holders make progress, yet it cannot bound wall-clock wait if a holder or
predecessor stops executing. No spinlock supplies priority inheritance or a
hard real-time bound on its own.

| Lock and primary source | Admission, coherence, and storage behavior | Tradeoff for the A733 runtime |
| --- | --- | --- |
| Ticket lock, [Mellor-Crummey and Scott, TOCS 1991](https://homepages.inf.ed.ac.uk/mic/PPLS/mellor-crummey.pdf), §2.2 | Fetch-and-increment assigns tickets while all waiters poll the serving counter. FIFO with constant storage. Unlock invalidates the shared cache line read by every waiter | Simple fair admission suits eight cores, though shared-line traffic and predecessor blocking remain. Measure real contention before replacing it |
| Mellor-Crummey and Scott (MCS) lock, same paper, §2.4 | Atomic tail exchange queues a per-acquisition node so each waiter spins on a local flag released by its predecessor. FIFO with O(1) remote references per acquisition, requiring nodes to outlive handoff | Local spinning cuts shared-counter traffic, yet node lifetime, task/IRQ nesting, cancellation, and preemption must fit the RTOS. The paper's 8 MHz MC68000 and 16 MHz 80386 results do not predict A733 cycles |
| Linux qspinlock, [Linux v6.12 source](https://github.com/torvalds/linux/blob/v6.12/kernel/locking/qspinlock.c), layout comment and `queued_spin_lock_slowpath` | Four-byte lock packs locked, pending, and queue-tail fields with per-CPU MCS nodes indexed by nesting level. First waiter spins on the lock word while others spin locally, with a pending fast path under light contention | Preserves queued handoff without promising strict function-entry FIFO. Per-CPU node reuse assumes Linux nesting rules and atomic byte/halfword operations. Serves as a primary implementation reference without supplying a platform-independent latency claim |
| Compact NUMA-Aware (CNA) lock, [Dice and Kogan, EuroSys 2019](https://arxiv.org/pdf/1810.05600), §§4–7 | MCS-derived local spinning that prefers same-socket successors at unlock and moves remote waiters to a secondary queue flushed probabilistically. Breaks strict global FIFO in favor of long-term probabilistic fairness | Targets multi-socket Non-Uniform Memory Access (NUMA) servers (evaluated on 72-thread dual-socket Xeon E5-2699v3 with 39% to 50% throughput gains over MCS at 70 threads). Single-cluster A55/A76 benefits are unestablished |
| ShflLocks, [Kashyap et al., SOSP 2019](https://multics69.github.io/pages/pubs/shfllock-kashyap-sosp19.pdf), §§3–4, §§6.1–6.3 | Waiters reorder the queue off the unlock critical path to group same-socket threads, intentionally breaking FIFO. Blocking variants allow test-and-set fast-path stealing | Evaluated on an 8-socket, 192-core Xeon E7-8890v4 machine (2× to 2.8× throughput gains on specific microbenchmarks). Throughput gains do not bound maximum wait or justify queue shuffling on eight A733 cores |

CNA and ShflLocks are research options only when cross-socket cache transfers
dominate. Because they reorder waiters, they cannot rule out repeated bypass of
a high-priority contender. Any Arm lock adaptation must use explicit
acquire/release atomics and prove weak-memory ordering for publication and node
reuse. [Paolillo et al.'s CNA weak-memory verification](https://arxiv.org/abs/2111.15240)
shows that pseudocode without fences is insufficient (its qspinlock and Linux
Kernel Memory Model (LKMM) findings apply to the specific revisions analyzed).

## Linux distributes state but still uses runqueue locks

Linux's queued remote wakeup reduces remote lock contention without making the
scheduler lock-free. A wakeup can still take the task's priority-inheritance
(`pi_lock`) lock and a target runqueue lock, and the target takes its own
runqueue lock while draining pending wakes
(**Code.** [`try_to_wake_up`, `ttwu_queue`, `sched_ttwu_pending`, Linux v6.12][linux-core]).

| Mechanism | Verified behavior | Proposed SunstoneOS use |
| --- | --- | --- |
| Per-CPU runqueues | Each CPU owns a runqueue with its own lock, while cross-CPU migration can lock multiple runqueues | **Inference.** Restrict ready-queue writes exclusively to the owning CPU, removing even local shared locking. **Code.** [`rq_lock`, `ttwu_queue`][linux-core] |
| `TTWU_QUEUE` | Queues remote activations onto a lockless linked list and sends a call-single interrupt so the target drains and activates locally when cache-separated or idle | **Inference.** Publish remote wake hints without mutating remote ready lists, proving task lifetime and timeout races separately. **Code.** [`ttwu_queue_cond`, `__ttwu_queue_wakelist`][linux-core], [list contract][linux-llist] |
| Real-time push/pull and `RT_PUSH_IPI` | Pushes overloaded runnable real-time tasks to eligible CPUs while serializing scans via IRQ work to avoid lock contention and interprocessor interrupt (IPI) storms | **Inference.** Use event-triggered idle pull on the slow migration path. **Code.** [`rto_push_irq_work_func`, `pull_rt_task`, v6.12][linux-rt] |
| `SCHED_DEADLINE` | Earliest Deadline First (EDF) picks the earliest deadline while Constant Bandwidth Server (CBS) enforces runtime/period budgets under admission and affinity rules, with optional Greedy Reclamation of Unused Bandwidth (GRUB) | **Inference.** Add per-core EDF/CBS reservations after fixed-priority paths meet timing budgets. **Documentation.** [algorithm, bandwidth management, reclaiming][linux-dl] |
| Earliest Eligible Virtual Deadline First (EEVDF) | Uses lag eligibility and virtual deadlines to allocate fair CPU shares | **Inference.** Suits general fairness but supplies neither execution budgets nor hard-deadline admission. **Documentation.** [EEVDF][linux-eevdf] |

### sched_ext separates policy from the scheduler core

Linux's `sched_ext` installs Berkeley Packet Filter (BPF) scheduler callbacks
connected to runnable tasks via dispatch queues, falling back to the default
fair scheduler if the BPF scheduler exits or faults. Its BPF interface is
explicitly unstable across kernel versions. **Inference.** These deep Linux
and BPF dependencies prevent direct reuse as a small FreeRTOS policy module
([sched_ext documentation](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-ext.rst)).

Jonathan Corbet's July 16, 2026 LWN article (**Secondary**) summarizes
sub-scheduler enqueue isolation and proxy-execution proposals from Tejun Heo's
v5 series (July 9, 2026) and Andrea Righi's v7 series (July 16, 2026) targeting
`sched_ext/for-7.3` ([LWN article](https://lwn.net/Articles/1082717/),
[Heo v5 cover letter, message 20260709225041.1695495-1](https://lwn.net/ml/all/20260709225041.1695495-1-tj@kernel.org/),
[Righi v7 cover letter, message 20260716132229.61603-1](https://lwn.net/ml/all/20260716132229.61603-1-arighi@nvidia.com/)).
Heo's v5 series proposes per-CPU enqueue and preemption capabilities bounded by
ancestor grants, noting cgroup migration and tasks affined outside granted CPUs
as open items at that revision. Righi's v7 series proposes proxy execution
where a blocked lock waiter donates its scheduling eligibility to the lock
holder via `SCX_OPS_ENQ_BLOCKED`, separating the selected scheduling entity
from the executing task.

**Code.** In the pinned Linux commit `46fec1c3029b552ec63b2d01af9d43a386f043ea`,
`kernel/sched/ext/ext.c` contains `__scx_allow_proxy_exec()`,
`scx_block_proxy_donor()`, `scx_proxy_donor_start()`, and
`SCX_OPS_ENQ_BLOCKED`, while `init/Kconfig` exposes `SCHED_PROXY_EXEC` under
`EXPERT` and excludes `PREEMPT_RT`, and `kernel/sched/ext/sub.c` implements
capability delegation
([ext.c](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/kernel/sched/ext/ext.c),
[Kconfig](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/init/Kconfig),
[sub.c](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/kernel/sched/ext/sub.c)).
Source presence confirms configuration rules and does not establish distribution adoption
or runtime qualification.

**Inference.** Proxy execution changes runtime accounting, lock-wait chains,
and migration contracts compared with priority inheritance, and is unnecessary
for static heterogeneous placement
([Righi v7](https://lwn.net/ml/all/20260716132229.61603-1-arighi@nvidia.com/),
[Capacity scheduling requirements](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-capacity.rst)).

### Tick suppression does not replace timed preemption

Linux `NO_HZ_IDLE` stops scheduling ticks on idle CPUs, while `NO_HZ_FULL`
suppresses ticks on selected CPUs with one runnable task. Full suppression
still requires a designated timekeeping CPU, Read-Copy-Update (RCU) callback
offloading, and active timers for POSIX CPU timers, and adds entry/exit
accounting overhead
([NO_HZ documentation](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/timers/no_hz.rst)).

**Inference.** One-shot local timers remove idle periodic ticks while keeping
exact deadlines. In FreeRTOS, replacing global tick ownership requires a shared
counter-derived epoch paired with per-core comparator programming
([Local multicore skill](../../.agents/skills/sunstone-a733-multicore/SKILL.md)).

### PREEMPT_RT and lazy preemption address different latency costs

`PREEMPT_RT` converts most spinlocks into sleeping priority-inheritance locks
and moves most interrupt handlers into threads, while leaving low-level
exception entry, core scheduler sections, and select interrupt handlers
nonpreemptible
([PREEMPT_RT theory](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/core-api/real-time/theory.rst)).
**Inference.** Reducing unpreemptible regions still requires measuring
worst-case execution and interrupt-masked durations.

Lazy preemption defers fair-class reschedule requests until return to user
space or the next tick while still honoring real-time preemption immediately
([Scheduler preemption](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-preemption.rst),
[Kconfig.preempt](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/kernel/Kconfig.preempt)).
**Inference.** Instead of borrowing Linux lazy-preemption labels, FreeRTOS
must explicitly specify which priorities require immediate preemption and keep
urgent preemption independent of capacity preferences
([Capacity scheduling](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-capacity.rst)).

## Microsecond schedulers trade kernel crossings against dedicated resources

The systems below target microsecond-scale datacenter services on x86 Intel
servers. Their published measurements depend on their workloads, percentile
definitions, and hardware, and do not predict A733 interrupt, context-switch,
or scheduler costs. A service-level objective (SLO) specifies a latency or
throughput target, and a scheduling quantum caps continuous execution before
another runnable request receives CPU time. The rightmost column gives
**SunstoneOS inferences**.

| System and primary source | Mechanism and requirements | Measured result and platform | Applicability to the A733 FreeRTOS runtime |
| --- | --- | --- | --- |
| [Shinjuku, NSDI 2019](https://cs.stanford.edu/~jhumphri/documents/shinjuku.pdf), §§3.1–3.3, Tables 1–2, §4.1 | Central dispatcher with shared-memory messages and preemptive user contexts. Dune uses x86 VMX non-root mode and posted interrupts to skip receiver VM exits, while the trusted dispatcher maps the APIC directly | Table 1 reports 298 sender cycles, 1,212 receiver cycles, and 1,993 total cycles for a no-op handler, plus a 110-cycle optimized switch in the introduction (Table 2 varies signal-mask and FP-state saves). Evaluated on dual 2.3 GHz Xeon E5-2658 CPUs (128 GB RAM, 10GbE) with quanta down to 5 µs (examples convert at 2 GHz) | Central dispatch and short quanta are portable concepts, whereas VMX, APIC, and Dune are x86-specific. Arm requires its own timer/SGI path and measured save/restore costs including SIMD state |
| [Shenango, NSDI 2019](https://pdos.csail.mit.edu/papers/shenango:nsdi19.pdf), §§3–5, §7.3/Table 2 | Dedicated IOKernel core detects packet or runqueue backlog every 5 µs and reallocates cores across runtimes using cooperative user threads, work stealing, `SIGUSR1`, and `eventfd` | Reports 52 ns yield ping-pong, 100 ns condvar ping-pong, 148 ns spawn/join, and 37 ns uncontended mutex on one socket of dual 12-core 2.20 GHz Xeon E5-2650v4 CPUs (hyperthreads on, TurboBoost/C-states/DVFS off) | Queue age, local queues, and explicit core grants transfer cleanly. Its 5 µs reallocation interval differs from interrupt latency, and FreeRTOS already owns the cores directly |
| [Caladan, OSDI 2020](https://pdos.csail.mit.edu/papers/caladan:osdi20.pdf), §§5.2–5.3, Table 1, §7.3/Figure 8 | Dedicated scheduler reacts to queue delay, memory bandwidth, LLC misses, and hyperthread interference. KSCHED publishes per-core commands asynchronously, batches multicast IPIs, and uses `MONITOR`/`MWAIT` | Table 1 reports 10–20 µs decisions and ~20 µs convergence, with ordinary Linux doing 43× more scheduler work and 5× slower migration when rotating 22 tasks on single-socket Broadwell Xeon (Linux 5.2.0 modified, 40GbE) | Asynchronous target-side work and interference feedback are useful. A55/A76 cores have no simultaneous multithreading (SMT), and `MONITOR`/`MWAIT` require Arm event equivalents |
| [Concord, SOSP 2023](https://dslab.epfl.ch/pubs/concord.pdf), §§3–4, §5.4/Table 1 | LLVM pass inserts polls of a per-worker preemption cache line. Dispatcher writes preemption requests after the quantum, uses Join-Bounded Shortest Queue scheduling, and runs work when workers are busy | Across 24 Phoenix, PARSEC, and Splash-2 benchmarks, instrumentation overhead averages 1.04% (max 6.7%), with 0.29 µs average (1.8 µs max) standard deviation on a 5 µs quantum on CloudLab c6420 (32-core/64-thread 2.60 GHz Xeon Gold 6142) | Compiler safe points can serve cooperative workloads if ported to Arm, yet cannot preempt arbitrary assembly, uninstrumented libraries, or blocking kernel paths |
| [Skyloft, SOSP 2024](https://madsys.cs.tsinghua.edu.cn/publication/skyloft-a-general-high-efficient-scheduling-framework-in-user-space/SOSP24-Jia.pdf), §§3.2–3.3, §5.4/Table 6 | Intel Sapphire Rapids User Interrupts (UINTR) with modified Linux 6.0 and kernel module. `SENDUIPI` triggers remote preemption, and LAPIC timer delegation primes pending bits via suppressed self-`SENDUIPI` | On dual 24-core 2.0 GHz Xeon Gold 5418Y CPUs (TurboBoost/C-states/DVFS off), same-socket user-IPI send/receive/delivery take 167/661/1,211 cycles (separate metrics, non-additive), and user timer takes 642 cycles versus 5,057 for `setitimer` | Requires Intel UINTR and LAPIC hardware absent on Cortex-A55/A76 and GIC-600. Per-core timer preemption works on FreeRTOS natively, but Skyloft's delivery costs do not transfer |

Concord's ~2-cycle cached poll and ~150-cycle coherence miss (§3.1) describe
its x86 testbed and do not supply a portable budget, and its separate UINTR
comparison uses a 192-core Xeon Platinum 8648 server (§6).

**Inference.** A shared counter-derived clock and per-core hardware comparators
must replace CPU0's global tick together so local timers never race on a shared
tick variable. Context preservation and interrupt masking remain part of every
measured preemption budget
([Current timer contract](../../.agents/skills/sunstone-a733-multicore/SKILL.md)).

## ghOSt techniques transfer selectively to an in-kernel real-time scheduler

The [ghOSt SOSP 2021 paper][ghost-paper] runs userspace scheduling agents over
a Linux scheduling class in either per-CPU (local) mode or centralized
(multi-CPU) mode. `NR` indicates that the paper reports no isolated effect for
that technique alone. All applicability ratings below are **SunstoneOS
inferences**.

| Technique | What it does | Measured effect in paper | Applies to SunstoneOS | Reason | SunstoneOS design counterpart |
| --- | --- | --- | --- | --- | --- |
| Policy separated from mechanism | Kernel checks decisions while agents pick runnable tasks (§§2–3) | Isolated gain NR | Yes, inside kernel | An in-kernel policy boundary keeps local dispatch fast and preserves FreeRTOS APIs without a userspace hop | Fixed-priority mechanism first, EDF/CBS policy second |
| Per-CPU and centralized agents | Local or centralized scheduling tasks (§3.3) | Table 3 reports 725 ns local and 265 ns central message delivery (central agent spins) | Partly | Per-core ownership transfers directly, whereas dedicated agent tasks add a hop | CPU-owned runqueues with direct caller/ISR paths |
| Shared-memory kernel-to-agent messages | Queues state changes to agents (§3.1) | Transport-only gain NR | Partly | Owner mailboxes transfer remote wakes without sharing ready lists, given bounded capacity and lifetime rules | Per-source outbox, spill bitmap, and control mailbox |
| Status words with sequence numbers | Reads state without taking the writer's lock (§3.1) | Isolated gain NR | Yes | Guides remote observation when paired with memory-ordering proofs around sleep and priority lowering | Sequence-tagged status and inbox counts |
| Sequence-validated transactions | Rejects decisions made against stale state (§3.2) | Local switch 888 ns versus CFS 599 ns (isolated sequence cost NR) | Partly | Detects stale snapshots, while off-CPU handoff acknowledgments prove migration safety | Epoch-tagged owner commands and acknowledged migration |
| Batched commits and synchronized groups | Amortizes commits and IPIs (§3.2) | Table 3 reports 1.50M (1 target) versus 2.52M (10 targets) dispatches/s, with end-to-end latency rising from 1.772 to 5.688 µs | Partly | Useful per owner, though A733's `Aff1` core layout prevents one GIC SGI write from targeting arbitrary cores | Per-target coalescing and affinity-compatible SGIs |
| BPF pick-next hooks | Kernel fills idle gaps while agents decide (§3.2, §5) | Isolated gain NR | Partly | Direct local selection fills idle cores without BPF infrastructure | Local bitmap `CLZ` selection on every scheduler entry |
| Spinning global agent core | Polls messages continuously (§3.3) | 265 ns central delivery (energy cost NR) | No by default | Permanently burns one of eight cores and prevents WFI idle | Optional research experiment only with explicit power budget |
| Policy hot upgrade and CFS fallback | Replaces agents live with watchdog fallback (§3.4) | Isolated pause and gain NR | No immediate need | Single-image RTOS has no separately isolated userspace scheduler agent | Explicit invariants without hot-upgrade machinery |
| Shinjuku-style preemption | Central FIFO with 30 µs slices (§4.2) | Within 5% of Shinjuku saturation throughput, with slightly higher loaded tails | Partly | Supports bounded preemption and mixed-duration testing using workload-tuned slices | One-shot local time slice only for equal-priority peers |

Table 3 of ghOSt uses dual 28-core 2 GHz Xeon Platinum 8173M CPUs with
hyperthreading, while section 4.2 uses Xeon E5-2658 CPUs on mixed short and
10 ms requests (**Paper.** [§§4.1–4.2, Table 3, Figure 6][ghost-paper]).
Checked post-paper revisions (`9ca0a1fb6ed88f0c4b0b40a5a35502938efa567f` for
userspace and `edd5f9490d82df24c16f90a62f7be05c6c389867` for kernel) confirm
the mechanism structure (**Code.** [status-word reads][ghost-status],
[transaction validation][ghost-valid], [commits][ghost-commits],
[`ghost_send_reschedule`][ghost-ipi]). On non-x86 architectures ghOSt sends
target interrupts individually, matching A733's `Aff1`-per-core SGI routing
([A733 routing contract](../../.agents/skills/sunstone-a733-multicore/SKILL.md)).

**Inference.** Status reads still require a protocol covering concurrent
priority lowering and WFI entry, and sequence numbers alone cannot confirm that
a migrating task is off-CPU.

## Heterogeneous placement needs measured capacity and explicit demand

### Capacity describes a CPU and utilization describes demand

Linux defines original CPU capacity as work per clock times maximum frequency,
normalized to 1,024 on the fastest CPU, and deducts interrupt or higher-class
activity to estimate available fair-class capacity. One scalar cannot capture
every integer, floating-point, and branch workload
([Linux capacity documentation §§1–5](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-capacity.rst)).
Arm device-tree `capacity-dmips-mhz` bindings derive per-MHz factors from
Dhrystone and scale by maximum clock rate, so A55-to-A76 capacity cannot be
inferred from MHz alone
([CPU capacity binding §§2–3](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/devicetree/bindings/cpu/cpu-capacity.txt)).

Linux normalizes task duty cycles by current-to-maximum frequency and
CPU-to-maximum capacity using frequency-invariant counters (such as Arm
Activity Monitors Unit, AMU) or known frequency transitions, without requiring
PMU instruction or cache-miss counters. Per-Entity Load Tracking (PELT) decays
1,024 µs periods with a 32-period (~32 ms) half-life using execution time and
runnable transitions without tracking instruction mix
([Linux schedutil](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/schedutil.rst),
[PELT implementation](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/kernel/sched/pelt.c)).
A historical Android Window-Assisted Load Tracking (WALT) implementation
([commit d7311986f7fc1b7e5df44c4556e190ee24733370](https://android.googlesource.com/kernel/common/+/d7311986f7fc1b7e5df44c4556e190ee24733370/kernel/sched/walt.c),
`walt_ravg_window`, `scale_exec_time`, `walt_update_task_ravg`,
`walt_fixup_busy_time`) tracks demand over nominal 20 ms windows scaled by CPU
capacity and migrated with tasks, representing a pinned Android reference
outside upstream Linux policy.

### Placement requires topology and a correction path

Linux flags heterogeneous domains with `SD_ASYM_CPUCAPACITY` and
`SD_ASYM_CPUCAPACITY_FULL`, comparing estimated demand with capacity on wakeup
and using misfit load balancing to migrate continuously runnable tasks that
outgrow a little core
([Linux capacity documentation §§1–5](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-capacity.rst)).
Real-time wakeups check minimum utilization clamps as a preference while
preserving strict priority ordering. Utilization clamps
([Linux utilization clamp §§1–3](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-util-clamp.rst))
guide frequency and placement hints without replacing affinity or guaranteeing
deadlines. Energy Aware Scheduling (EAS) evaluates candidate placements with an
Energy Model over performance domains and yields to load balancing when
overutilized. Capacity-aware placement works independently without an Energy
Model
([Linux EAS](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/scheduler/sched-energy.rst),
[Linux Energy Model](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/power/energy-model.rst)).

### Hardware feedback adds information beyond time accounting

Several platforms expose extra hardware or OS placement hints beyond simple
duty-cycle accounting.

- **Intel Turbo Boost Max Technology (ITMT).** Ranks cores by maximum turbo
  frequency without classifying thread instruction mix
  ([Linux ITMT](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/arch/x86/kernel/itmt.c)).
- **Intel Thread Director and Hardware Feedback Interface (HFI).** Thread
  Director monitors instruction mix and core state in hardware
  ([Intel article 000097053, reviewed 2023-11-20](https://www.intel.com/content/www/us/en/support/articles/000097053.html)).
  Linux HFI reports per-core performance and energy-efficiency tables (0–255)
  with update interrupts relayed via thermal notifications
  ([Linux HFI](https://github.com/torvalds/linux/blob/46fec1c3029b552ec63b2d01af9d43a386f043ea/Documentation/arch/x86/intel-hfi.rst)).
  The A733 lacks equivalent hardware.
- **Apple Quality of Service (QoS) classes.** Placement combines application
  QoS hints, observed load, and system state, and threads may execute on both
  performance and efficiency cores over time
  ([Apple news](https://developer.apple.com/news/?id=vk3m204o),
  [Apple tuning documentation](https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon)).
- **Heterogeneity-Aware Signature-Supported (HASS) and Comprehensive Asymmetric
  Multicore Processor (CAMP) schedulers.** HASS ranks fast-core benefit using
  offline reuse-distance or online cache-miss counters, varying clock frequency
  at fixed microarchitecture
  ([Saez et al., JPDC 71 (2011), 114–131](https://people.ece.ubc.ca/sasha/papers/JPDC-2011.pdf)).
  CAMP combines last-level-cache miss speedup estimates with thread-level
  parallelism on OpenSolaris using per-core dynamic voltage and frequency
  scaling (DVFS) emulation
  ([Saez et al., EuroSys 2010](https://people.ece.ubc.ca/sasha/papers/eurosys163-saez.pdf)).
  Both evaluations emulate asymmetry via frequency scaling without testing
  distinct A55/A76 microarchitectures.

### A733 can start with measured capacity and existing clock ownership

The A733 has six Cortex-A55 cores in CPU-L, two Cortex-A76 cores in CPU-B,
and a shared DynamIQ Shared Unit (DSU) domain. For speed bin `vf0400`, top
operating performance points (OPPs) are 1,794 MHz (CPU-L), 2,002 MHz (CPU-B),
and 1,274 MHz (DSU)
([Local top-OPP design](../designs/cpu-top-opp.md), local source revision
`0f2e3f16c3c5e4cf51081ce68c512e2190fef45c`). Those clock rates represent
frequency policy and do not directly equal a throughput ratio.

The clock interface (`include/a733_cpu_clock.h`, `a733_cpu_clock_report`,
`a733_cpu_clock_timing`) supplies decoded rates and timing samples, while
`apps/os/cpu.c` (`os_cpu_clock_step`) owns CPU clock transitions and runs
under thermal policy (with `HIGH` as default and thermal trips overriding
mode selection, documented at branch revision `2cb455da` in
[performance-modes.md](https://github.com/pedapudi/sunstoneos/blob/2cb455da/docs/performance-modes.md)
and
[resident-performance.md](https://github.com/pedapudi/sunstoneos/blob/2cb455da/docs/designs/resident-performance.md)).

**Inference.** A read-only scheduler topology interface should expose core
identity, admitted/online state, cluster membership, calibrated maximum
capacity, and the clock owner's applied rate while keeping requested, applied,
and unknown states distinct and leaving clock/voltage control in the clock
owner. Worker pools can split initial chunks by capacity weight and optionally
draw remainder chunks dynamically. Task accounting and scheduling correctness
should precede PMU classification or EAS, keeping absolute deadlines and strict
affinities independent of performance hints.

## SunstoneOS priorities follow contention, latency and idle-power evidence

The ranking below orders the architectural changes predicted to address the
global-lock failure modes. Acceptance tests each live change on the same
latency workloads, reporting initialization separately from idle and loaded
phases ([Board evidence and boundaries](../status/latency.md)).

| Rank | Chosen change | Expected effect and test | Power cost and guard |
| ---: | --- | --- | --- |
| 1 | Owner-only per-core ready queues with local O(1) fixed-priority selection | Eliminate shared kernel locks from local wake and context switch, targeting the 178 µs lock wait and 133 µs loaded dispatch maxima | Local state avoids coherence traffic with no spinning agent core |
| 2 | Queued remote wakeups, sequence-tagged status, and a verified sleep/preemption handshake | Cut remote ready-list traffic and redundant SGIs, targeting loaded ready-to-running p99 below 10 µs and workload mask/wait maxima below 25 µs | Send SGIs for urgent work or sleeping targets with no polling |
| 3 | Short per-object FIFO metadata locks and owner-routed timeout/control operations | Stop unrelated queues and notifications from serializing, measuring per-lock service, wait, and masking including unlock tails | `WFE`/`SEV` reduces spin traffic while counting waits inside the masking budget |
| 4 | Topology-based capacity placement and capacity-proportional work splitting | Direct heavy and latency-critical tasks to fastest eligible cores, measuring fixed kernels per class and equal versus weighted mimus splits | Race to idle at vendor top points until calibrated energy data supports EAS |
| 5 | One-shot per-core timers and counter-derived tick conversion | Remove CPU0's idle periodic tick and supply sub-tick deadlines without raising tick frequency | Zero scheduler timer wakes without a deadline or slice peer, preserving counter time across WFI |
| 6 | Sequence-validated migration and grouped reschedule requests | Keep remote migration on a bounded slow path and batch SGIs where GIC affinity encoding allows | Bound migration frequency and private-cache refills without delaying urgent wakes |
| 7 | Per-core EDF/CBS reservations | Isolate periodic budgets after fixed-priority qualification, accounting for blocking and higher-priority work at admission | Charge actual execution with one-shot replenishment and no periodic sampler |
| 8 | Dedicated centralized microsecond dispatcher | Research-only opt-in for demonstrated request-dispatch workloads, never default | Permanently dedicating one spinning core is expensive in capacity and idle power on eight cores |

Any partitioned design must also prove safety for wake-versus-timeout
ownership, notification arrival during blocking, task deletion with active
references, migration epochs, and lost wakeups around WFI. Sequence validation
alone solves none of those lifetime or memory-ordering requirements. Board
reports must cover p50, p99, and maximum ready-to-running and IRQ-to-task
latencies, lock waits and holds, interrupt masking, context-switch cost, idle
wakeups per core, measured A76/A55 capacity ratios, and exact mimus
recognition output
([Working rules](../../AGENTS.md),
[Priorities and timekeeping](scheduler-realtime.md)).

## References and verification anchors

An independent accuracy review on 2026-11-01 checked all cited paper
measurements, protocol assumptions, Linux code anchors, ghOSt applicability
claims, A733 topology limits, downloaded-source hashes, and local Git revision
hashes. That review verifies citation accuracy and does not evaluate board timing.

Links beside each claim identify the checked paper section or code symbol, and
[the source inventory](scheduler-research-sources.json) pins downloaded bytes.
Linux v6.12 anchors cite a stable kernel tree, while newer features reference
an explicit pinned commit. The ghOSt paper is also indexed at
[Google Research](https://research.google/pubs/pub50833/).

[dissertation]: https://www.cs.unc.edu/~anderson/diss/bbbdiss.pdf
[edf]: https://people.mpi-sws.org/~bbb/papers/pdf/rtss10b.pdf
[locking]: https://arxiv.org/abs/1909.09600
[omlp]: https://people.mpi-sws.org/~bbb/papers/pdf/daes12.pdf
[rtems-cluster]: https://docs.rtems.org/docs/main/c-user/config/scheduler-clustered.html
[rtems-key]: https://docs.rtems.org/docs/main/c-user/key_concepts.html#multiprocessor-resource-sharing-protocol-mrsp
[autosar]: https://www.autosar.org/fileadmin/standards/R24-11/CP/AUTOSAR_CP_SWS_OS.pdf
[linux-core]: https://github.com/torvalds/linux/blob/v6.12/kernel/sched/core.c#L3762
[linux-llist]: https://github.com/torvalds/linux/blob/v6.12/include/linux/llist.h
[linux-rt]: https://github.com/torvalds/linux/blob/v6.12/kernel/sched/rt.c#L2111
[linux-dl]: https://www.kernel.org/doc/html/latest/scheduler/sched-deadline.html
[linux-eevdf]: https://docs.kernel.org/6.12/scheduler/sched-eevdf.html
[ghost-paper]: https://storage.googleapis.com/gweb-research2023-media/pubtools/6413.pdf
[ghost-status]: https://github.com/google/ghost-userspace/blob/9ca0a1fb6ed88f0c4b0b40a5a35502938efa567f/lib/ghost.h#L411
[ghost-valid]: https://github.com/google/ghost-kernel/blob/edd5f9490d82df24c16f90a62f7be05c6c389867/kernel/sched/ghost.c#L1268
[ghost-commits]: https://github.com/google/ghost-userspace/blob/9ca0a1fb6ed88f0c4b0b40a5a35502938efa567f/lib/enclave.cc#L502
[ghost-ipi]: https://github.com/google/ghost-kernel/blob/edd5f9490d82df24c16f90a62f7be05c6c389867/kernel/sched/ghost.c#L6484
