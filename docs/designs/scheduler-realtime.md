# Scheduler priorities and timekeeping

Status: **implemented** for the priority map, the single periodic tick and the
sub-tick deadline wait; **open** for tickless idle. Every SMP image runs
[the partitioned fork](scheduler-partitioned.md). The reader is assumed
to know interrupt handling, task priorities and mutual exclusion. Qualification
is in [scheduler status](../status/scheduler.md) and the measurement boundaries
are in [latency status](../status/latency.md).

## Priorities

Larger numbers preempt smaller numbers on an eligible core. The standard build has eight levels, 0 to 7; an
application that declares a higher maximum gets more, up to 31
([task priorities](../../include/sunstone_task_priorities.h)). The OS's own tasks take theirs from one table,
[apps/os/os-services.h](../../apps/os/os-services.h):

| Priority | OS tasks at this level |
| ---: | --- |
| 0 | Kernel idle tasks, one pinned to each core |
| 1 | None. An application's main task runs here when the application does not choose (`OS_PRIORITY_APPLICATION`) |
| 2 | Network client (strictly below the radio owner) and console |
| 3 | SSH, MicroPython, video decode and encode, NPU application client and NPU power |
| 4 | Device and storage owners: PMIC, Type-C, power, USB0, USB2, radio, storage, SD, thermal, CE, TLB invalidation, NPU boot and service, GPU, I2C, serial, HIO, RTC, G2D, ADC, SPI, deinterlace, PCIe, camera, display |
| 5 | DMA0 and I2S0 audio capture |
| 6 | Supervisor (`board-watchdog`) |
| 7 | CPU-return stop terminals, one per core 1 to 7 ([CPU return](../../apps/os/cpu-return.c)) |

### An application task may take any level

An application chooses the priority of each of its tasks, from 0 to `configMAX_PRIORITIES - 1`: its main task with
`ss_main_task`, its other tasks when it creates them. The OS does not lower it at creation or on an affinity change
(the kernel's priority change, which OS images do not offer to applications, does not either). The application's tag
([include/os_space.h](../../include/os_space.h)) marks the task for the stop path and the default affinity; it does
not change the priority.

The cost of a high level falls on the OS tasks that share the task's core. A task that computes without blocking at
priority 4 or above delays every device owner placed on its core (USB, storage, the radio) until it blocks or a slice
passes to an equal-priority owner; at 6 or 7 it competes with the supervisor and the stop path. Equal priorities share
the core in 1 ms slices (`configUSE_TIME_SLICING`, 1 kHz tick). The default application affinity excludes core 0,
where the console (2), USB0 (4) and the supervisor (6) run; an application that places a task on core 0 and computes
there at 3 or above delays the console, at 5 or above USB0, and at 7 the supervisor, whose missed watchdog kick resets
the board. The application owns these trade-offs; the OS states them and does not cap them.

A stop still reaches an application task at any level. The stop's application step suspends the application's tasks
through a kernel command (SGI 0, which no band mask holds), whatever their priority, before it wakes the stop terminals
at 7. If an application task at 7 is still running on a core when that core's terminal wakes (the step ran out of time,
or the task holds an OS lock and is not yet suspended), the two share the core in slices: the terminal runs within
1 ms, plus 1 ms for every other ready level-7 task ahead of it. Cores 1 to 7 end a slice with their local timer
([scheduler-slice-qemu](../../checks/scheduler-slice-qemu.c) covers core 0's periodic tick). An application that
declares levels above 7 can run above the terminals, and its tasks are then stopped only by the suspension.

### An owner serves at its caller's priority

An OS call hands a request to an owner task and waits for it through a notification, a queue or a flag, so mutex
inheritance does not reach it. A caller above its owner would otherwise wait while every task between the two runs
ahead of the owner: an unbounded wait. The kernel lends the caller's priority to the owner for as long as the caller
waits ([`ss_kernel_lend`](../../kernel/scheduler/freertos.c), [the call sites' helper](../../include/os_priority_order.h)):

- The owner runs at the highest of its base priority, any mutex donation and the highest level among the tasks that
  lend to it. The kernel counts lenders per level, so several callers raise the owner to the highest of them, and it
  falls back level by level as each one ends.
- A caller lends the priority it has when it begins to wait, only when that is above the owner's declared priority;
  a call from at or below the owner costs one priority read.
- The loan ends when the caller stops waiting: on completion, when its wait times out and it gives up, and when the
  caller is deleted.
- A request already in progress when a higher caller arrives is raised at once and finishes at the raised priority,
  as does all work queued ahead of the new caller. A task between the two priorities therefore delays the caller by no
  more than the owner's own work ahead of the reply.

The limits: a loan is not transitive after it begins (an owner that, serving a lent request, calls a further owner
lends the priority it has at that moment, so a later raise does not pass on); a task lends to one owner at a time;
owners serve their queues in arrival order, not by priority; a suspended caller (a stopped application) keeps its loan
until it is deleted or resumes and ends it; on the owner's own core the loan can outlast the reply by at most one tick,
until the caller runs. Calls that post and return without waiting (Bluetooth posts, USB serial reads that poll, the
NPU application mailbox) lend nothing, because no caller waits; an application that polls such a call at a high
priority keeps the owner off its core until it blocks.

The OS's own tasks still follow the call-dependency table: an OS task's base priority is at or below that of every
owner it calls, and `os_owner_priority_check` reports a violation as a board failure. An application's task is exempt.
[checks/scheduler-lend-qemu.c](../../checks/scheduler-lend-qemu.c) runs lending on the linked kernel and
[checks/os-space-create.py](../../checks/os-space-create.py) through the call helper on the host.

### Mutexes

Mutex inheritance raises a contended mutex holder to its highest waiter and restores it after the holder releases
its last mutex; timeout disinheritance adjusts a holder with one outstanding mutex. Full transitive inheritance and a
priority ceiling protocol need different mechanisms, so bounded response paths avoid nested mutex dependencies.
Cross-core priority inversion with a high-priority waiter and medium-priority interferers has no isolated physical
test.

## The global tick has one owner

[The configuration](../../include/FreeRTOSConfig.h#L35) selects preemption, time
slicing and a 1 kHz tick. The image sets its priority count from the
standard priority range and the application's declaration. [CPU0 programs the physical generic
timer](../../apps/os/platform.c#L149), and only [CPU0 private
peripheral interrupt 30 (PPI30) advances global time](../../apps/os/platform.c#L180).
Secondaries receive scheduler software-generated interrupts (SGIs) and [execute
wait-for-interrupt (WFI) when idle](../../include/a733_cpu_power.h#L23). The
idle-priority time-slice rule sends no SGI when only the eight kernel idle tasks
are ready, so the system has one periodic scheduler timer.

The [late-tick path](../../apps/os/platform.c#L201) processes at
most three periods per IRQ; further overdue periods keep the timer's level
assertion, and each acknowledgment advances the original compare phase. A higher tick
rate would add work and lock traffic, so the tick stays at 1 kHz and sub-tick
deadlines use a separate interrupt-driven path (below).

## Real-time cores may need to exclude streaming work

Status: **open decision** for the robotics target, which runs camera and lidar
pipelines beside control loops.

Streaming memory traffic evicts the scheduler's working set from the private
caches and the shared L3 between ticks. In [the latency cause
measurement](scheduler-latency-measurement.md#cause-capture-separates-release-barrier-and-line-transfer-costs)
(evidence entry `1794504237145636168-9aa4ebd9`), each core of the latency fixture
streams 1 MiB in the busy phase. A busy CPU0 tick then averages 314,510 cycles
with 220 attributable L3 refills, about 1,268 cycles per refill. The same tick in
the idle phase, with no streaming on any core, averages 36,541 cycles (about
20 µs at 1794 MHz) with one L3 refill. Both figures include the measurement's own
hooks.

Two mechanisms can keep the working set resident:

- **Core isolation**, a scheduler policy: real-time cores run no streaming work,
  and bulk producers and consumers run only on the other cores. A real-time core
  then evicts only its own lines. The idle-phase tick bounds what isolation alone
  can give: about 36.5k cycles with the hooks. Streaming on other cores still
  evicts shared L3 lines, so the bound holds only while the real-time core's
  working set fits in its private L1 and 128 KiB L2. Device DMA into memory that
  a real-time core reads is a separate question.
- **L3 partitioning** by DSU scheme ID: a reserved way group keeps the
  real-time cores' lines in L3 whatever the other cores stream. It takes 256 KiB
  (25 percent) of the L3 from the other cores per group. EL3 code writes the
  cluster partition register and each core's scheme register, or grants EL1 that
  access. It does not protect a real-time core from its
  own streaming unless the scheme changes on each context switch.

Isolation alone was measured with streaming confined to CPUs 4-7 and CPUs 0-3
idle between samples (build option `SUNSTONE_LATENCY_STREAM_MASK=0xf0`, evidence
entry `1794597393456307577-46a485eb`; the footprint cuts and the owner SGI fix are
in both images). Against all eight cores streaming (entry
`1794508626388886966-ae6d2457`):

| Busy-phase mean over complete ticks | All cores stream | CPUs 4-7 stream | Idle phase |
| --- | ---: | ---: | ---: |
| Whole tick, cycles | 212,455 | 76,410 | 33,304 |
| Whole tick, L3 refills | 140.1 | 26.5 | 0.7 |
| CPU0's own release, cycles | 61,627 | 7,839 | 2,227 |
| Releases to CPUs 1-3, cycles each | 10,269-30,250 | 4,947-7,519 | 2,616-2,680 |
| Releases to CPUs 4-7, cycles each | 7,819-11,970 | 4,250-8,671 | 2,636-2,672 |
| Outside the releases and scans, cycles | 46,703 | 23,096 | 10,840 |
| CPU0's longest busy wake | 228 µs | 93.1 µs | 28.8 µs (idle wake) |

Isolation removes about three quarters of the busy tick's added cost but does not
reach the idle tick. About 26 lines per tick that the idle tick finds in the
shared L3 come from DRAM while other cores stream, at about 1,670 cycles each
beyond the idle cost. Those lines are spread over every segment, including the
releases to idle cores. An L3 partition should keep them; the partition
measurement below removes about 15,900 of the remaining 43,000 cycles.

The stream mask is a measurement build option. In a product the real-time core
set should come from the board and application declarations, so that the
scheduler places streaming work away from the declared cores; it should not be a
build option.

### An L3 partition would keep the real-time cores' lines in the shared cache

Status: **measured**, one cause-build run on port 3-3 (evidence entry
`1794605350026314973-495cffbe`); the prediction missed at the whole tick's L3
refills. The build option `SUNSTONE_LATENCY_L3_PARTITION` enables the writes;
no other image writes these registers.

The A733's DynamIQ Shared Unit (DSU) reports `CLUSTERIDR_EL1` 0x41, revision
r4p1. Its L3 holds 1 MiB in 16 ways of 1024 sets with 64-byte lines (`CCSIDR`
for level 3 reads 0x707fe07a), so one way group of four ways holds 256 KiB. The
register layout below comes from the DSU Technical Reference Manual for r4p1
(Arm 100453_0401, issue 05, sections 6.3, 11.12, 11.15 and 11.18); it matches
the r3p0 manual (100453_0300) bit for bit. The cause build's capture already
reads these registers at EL3 on every core without a trap; the partition
registers and `ACTLR_EL3` read 0.

The partition registers:

- **`CLUSTERPARTCR_EL1`** (`S3_0_C15_C4_3`) is one 32-bit register for the
  cluster. Bit 4 × *id* + *g* marks way group *g* private to scheme ID *id*.
  Several schemes that mark the same group share it, and a group that no scheme
  marks is shared by all schemes. The register changes only victim selection: a
  core allocates into its scheme's private groups and the shared groups, and a
  lookup still hits in any way. Every bit resets to 0.
- **`CLUSTERTHREADSID_EL1`** (`S3_0_C15_C4_0`) holds a core's scheme ID in
  bits [2:0], one copy per core, reset 0.
- **`CLUSTERACPSID_EL1` and `CLUSTERSTASHSID_EL1`** give the scheme IDs of
  accelerator coherency port (ACP) requests and cache stashes; both reset to 0.
- **`CLUSTERPWRSTAT_EL1`** (`S3_0_C15_C3_7`) bits [7:4] show which L3 portions
  are powered: 0b1111 means all 16 ways. A powered-down portion removes its way
  group from every partition.
- **`ACTLR_EL3` bits 11 (SMEN) and 10 (TSIDEN)** grant EL1 write access to the
  partition registers and to `CLUSTERTHREADSID_EL1`. A Non-secure EL1 write also
  needs the same bit in `ACTLR_EL2`; without both grants the write traps to EL3.
  SunstoneOS runs at Non-secure EL1 with EL2 unused. The vendor monitor sets
  `ACTLR_EL3` to 0xc00, both grants, in SMC `0x8000ff50`
  ([vendor monitor](../vendor-firmware/tf-a-monitor.md)).

The measurement configures two schemes:

- `CLUSTERPARTCR_EL1` = 0x1E. Bits 1 to 3 make way groups 1 to 3 private to
  scheme 0, and bit 4 makes group 0 private to scheme 1. No group is shared.
- CPUs 0 to 3, the real-time set, write 1 to `CLUSTERTHREADSID_EL1`; CPUs 4 to 7
  keep 0. ACP requests and stashes keep scheme 0.
- The real-time cores then allocate only into group 0 (256 KiB, four ways per
  set). The streaming cores, ACP requests and stashes allocate only into groups
  1 to 3 (768 KiB). Streaming cannot evict a line that a real-time core
  allocated.
- `ACTLR_EL3` stays 0, so EL1 code cannot change the partition. An EL1 write
  traps to the image's EL3 vectors, which end the run as a fault.

The image's own EL3 code writes the registers, in `local_boot` in
`platform/a733-smp-cached/continue.c`, under a cause-build option. The runner
cannot do it: it reaches the board through FEL on CPU0 only, and
`CLUSTERTHREADSID_EL1` is a per-core system register with no memory-mapped
alias, so each core must write its own. The sequence:

1. Each core captures the registers before any write, now including
   `CLUSTERPWRSTAT_EL1`, the ACP and stash scheme IDs and
   `CLUSTERTHREADSIDOVR_EL1`. It then writes its `CLUSTERTHREADSID_EL1`, issues
   an ISB and reads it back; a mismatch clears the register and stops the boot
   with detail 0x738.
2. After all eight cores pass the barrier that follows the capture, CPU0 writes
   `CLUSTERPARTCR_EL1`, issues an ISB and reads the register back; a mismatch
   clears it and stops the boot with detail 0x739. Cores that reach EL1 first
   run without a partition for a few microseconds of startup, before any
   measurement.
3. The decoder reports the boot capture and refuses a partition record whose
   readback differs from what was written, which is 0x1E from CPU0 and the
   scheme ID from each core. It treats `CLUSTERTHREADSID_EL1` as a per-core
   value.

Two resets undo the write. Every entry to EL3 ends this image, whether a normal
return, an EL1 fault or an EL3 exception, and the shared EL3 vector entry
(`a733_cached_el3_fault` in `continue.S`) writes 0 to `CLUSTERPARTCR_EL1` and to
the entering core's `CLUSTERTHREADSID_EL1` before anything else. The image
makes no other SMC. Before every run, the runner's watchdog reset returns the
board to FEL; that is a system reset, which should return the DSU's partition
bits to 0. A hang that never reaches EL3 relies on the watchdog reset alone.
The boot capture of the next cause-build run reads the registers before any
write and must read 0 on every core. Because the EL3 clear runs first, that
reading shows that no partition persisted; it does not show which of the two
resets cleared it.

The prediction uses the isolation run (entry `1794597393456307577-46a485eb`,
streaming on CPUs 4 to 7) as its baseline, with the same image apart from the
partition. Lines that CPUs 0 to 3 allocate stay in group 0, so the segments
whose lines those cores own cost what they cost in the idle phase. Lines last
held by CPUs 4 to 7 enter the L3 under scheme 0 when those cores evict them, so
streaming still evicts them, and the releases to CPUs 4 to 7 keep their
isolation cost.

| Busy-phase mean over complete ticks | Isolation | Idle phase | Predicted with the partition | Measured with the partition |
| --- | ---: | ---: | ---: | ---: |
| Whole tick, cycles | 76,410 | 33,304 | 45,000-62,000 | 60,519 |
| Whole tick, L3 refills | 26.5 | 0.7 | 8-17 | 20.3 (miss) |
| CPU0's own release, cycles | 7,839 (3.6 refills) | 2,228 | 1,800-4,000, at most 1 refill | 6,624 (2.7 refills; miss) |
| Releases to CPUs 1-3, cycles each | 4,948-7,519 | 2,616-2,680 | 2,000-4,000, at most 1 refill each | 3,214-3,959 (0.1-0.5 refills) |
| Releases to CPUs 4-7, cycles summed | 24,866 (11.1 refills) | 10,617 | 18,500-31,000 | 24,571 (11.4 refills) |
| Outside the releases and scans, cycles | 23,096 (5.4 refills) | 10,840 | 10,000-23,500 | 16,488 (4.3 refills) |
| Deadline scans, cycles summed | 1,952 | 1,669 | 1,000-3,000 | 2,288 |
| Idle tick, cycles | 33,304 | 33,304 | 28,000-38,000 | 33,232 |
| CPU0's longest busy wake | 93.1 µs | 28.8 µs (idle wake) | at most 85 µs | 69.5 µs |
| 1 MiB sweeps on CPUs 4-7 in the busy phase, summed | 497 | none | 470-505 | 479 (107, 101, 128, 143) |

The run started from reset values: every core read `CLUSTERPARTCR_EL1` 0, scheme
ID 0 and `CLUSTERPWRSTAT_EL1` 0xf0 (all 16 ways powered) before the write. CPU0
read back 0x1E, and CPUs 0 to 3 read back scheme ID 1. The partition kept the
lines that CPUs 1 to 3 own: their releases fell to within about 1,300 cycles of
the idle cost, and the outside segment fell by 6,600 cycles. CPU0's own release
did not follow: it kept 6,624 cycles and 2.7 L3 refills per tick, which meets
the refuting outcome below for that segment. Those lines are either lines a
streaming core last held, which the streaming scheme still evicts, or lines
lost by a path other than L3 eviction; this run does not separate the two. The
streaming cores completed 3.6 percent fewer sweeps.

The point estimate is about 47,800 cycles. The idle-phase costs of CPU0's own
release (2,228 cycles), the releases to CPUs 1 to 3 (7,949) and the outside
segment (10,840), with the scans at their isolation cost (1,952), sum to 22,969.
The releases to CPUs 4 to 7 at their isolation cost add 24,866. The upper bound
assumes that all 5.4 refills of the outside segment are lines that CPUs 4 to 7
last held, which keeps that segment at its isolation cost and the tick at about
60,100 cycles. The tick saving of about 28,600 cycles is 16 µs at 1794 MHz, so
CPU0's longest busy wake should fall from 93.1 µs to about 77 µs.

Refuting outcomes, checked in this order:

- A boot capture with a nonzero `CLUSTERPARTCR_EL1` or scheme ID, or with
  `CLUSTERPWRSTAT_EL1` bits [7:4] other than 0b1111, means the run did not start
  from a reset, fully powered L3; the run says nothing about the partition.
- A readback other than 0x1E, or a scheme ID other than 1 on CPUs 0 to 3, means
  the register does not hold what was written (the boot stops with detail 0x738
  or 0x739); the run says nothing about the partition.
- A busy tick of 70,000 cycles or more, or a CPU0 release of 6,000 cycles or
  more, means the partition does not keep CPU0's lines. The remaining refills
  then come from lines other cores own or from DRAM contention, not from L3
  evictions of real-time lines.
- Releases to CPUs 4 to 7 near their idle cost would mean the partition also
  protects lines that the streaming cores last held, so the line-ownership model
  above is wrong.
- Fewer than 470 sweeps in all on CPUs 4 to 7 means the partition costs the
  streaming cores more than the replacement estimate above.

The streaming cores lose a quarter of the L3: they allocate into 12 ways
instead of 16. Each of the four streams a private 1 MiB buffer per sweep, 4 MiB
in all, so every 1024-line L3 set receives 64 streaming lines per round of
sweeps. Victim selection is not documented. Under random replacement a line
survives 64 later allocations into its set with probability (15/16)^64, about
1.6 percent, with 16 ways, and (11/12)^64, about 0.4 percent, with 12 ways. The
streams therefore read from DRAM nearly always in both cases, and their
throughput should fall by at most a few percent. In the isolation run, CPUs 4
to 7 completed 106, 102, 134 and 155 sweeps in the 0.129 s busy phase, 497 in
all (8.1 GB/s of reads and writes). The prediction is 470 to 505 in all, a fall
of at most 5.4 percent, with each core within 8 percent of its isolation count.
A larger fall would mean the streaming cores reuse L3 lines that the partition
takes from them, which robotics pipelines sharing the cluster would also lose.

Time budget: the isolation run took 21.3 s, with preparation 0.7 s, rails 3.3 s,
reset 4.8 s, DRAM 2.4 s, launch 6.5 s, capture 0.5 s, rail restoration 1.7 s
and 1.4 s in the other stages. The partition adds four register reads, one
write and one readback per core at EL3, under 1 µs, and 512 bytes of output,
under 0.01 s of readback. The expected total is 21 to 22 s, below the 55 s finish_by
and the 60 s session lifetime. The controller publishes progress every 1 ms
tick; the longest gap is the bounded 250 ms line exchange, below the 1 s
application and 3 s runner progress windows. One run follows `check` with
admitted:true, and the first miss ends the stage without a retry.

In a product, the scheme assignment would follow the real-time set that the
board and application declarations name, as for core isolation above.

### Each core's current task has its own cache line

Status: **measured**, one cause-build run on port 3-3 with the partition above
(evidence entry `1794609985926933617-7e0a73a4`); CPU0's own release met its
prediction and the whole tick missed at its L3 refills.

The SMP kernel keeps each core's running task in `pxCurrentTCBs`. Every
context switch writes the switching core's entry, and the port reads it on
every exception entry and exit. With eight 8-byte entries, two lines held all
of them. In the partition run's image, line 0x41257140 held CPU0's tick time
and the entries of CPUs 0 to 4, and line 0x41257180 held the entries of CPUs 5
to 7 with `xIdleTaskHandles[0]`. CPUs 5 to 7 wrote the second line on every
wake, and their streaming then evicted it to DRAM. The latency fixture's ready
hook read `xIdleTaskHandles[0]` in CPU0's own release, the first release of each
tick, so that release refilled the line once per tick. The first line is
refilled, if at all, by the context save at exception entry, which comes
before the measured tick begins.

`include/sunstone_current_tcb.h` gives each core a 64-byte line in the
SunstoneOS kernels: C code indexes the array with `portCURRENT_TCB(core)`, and
assembly shifts the core ID by `portCURRENT_TCB_SHIFT`. The array costs 448
more bytes. The layout belongs to the kernel that defines the array:

- FreeRTOS `tasks.c` patched for the SunstoneOS schedulers refuses to compile
  unless `portCURRENT_TCB_SHIFT` is 6, and `cmake/current-tcb.cmake` sets that
  definition on every target that compiles a generated `tasks.c`.
- The unmodified `tasks.c`, which the emulator models of the device services
  and some bring-up images use, keeps 8-byte entries, the header's default.
- A mismatched kernel and port do not link. The kernel defines the absolute
  symbol `ss_current_tcb_layout_<shift>` and references
  `ss_current_tcb_port_<shift>`; the port does the reverse, and a port built
  with shift 3 supplies the weak layout symbol that the unmodified kernel
  lacks. Both references sit in retained data, so `--gc-sections` keeps them.

`checks/current-tcb-lines.py` fails on an index stride written out in C,
assembly, Python or a kernel patch, and on an image whose array does not match
the layout its guard symbols name. It also links every pairing of kernel kind
and port shift and requires that only the matching pairs link.

The fixture's ready hook reads neither the array nor the idle-task handles.
Each core publishes its running task, and whether it is an idle task, into its
own wake slot from the `traceCURRENT_TCB_SET` hook in the switch path, and the
kernel passes the idle flag from the task's attributes. CPU0 already writes
that slot in every release. The image of the run below found the flag on the
switching core by comparing the task with every core's idle-task handle; the
current fixture takes it from the kernel.

The run used the partition image of entry `1794605350026314973-495cffbe` with
only this change applied (branch `work/sched-tcb-lines-base-1113`). The
prediction removed one DRAM refill, about 1,670 cycles, from CPU0's own release
and left the other segments unchanged.

| Busy-phase mean over complete ticks | Partition | Predicted | Measured |
| --- | ---: | ---: | ---: |
| CPU0's own release, cycles | 6,624 | 4,000-6,000 | 4,719 |
| CPU0's own release, L3 refills | 2.71 | 1.2-2.2 | 1.63 |
| Whole tick, cycles | 60,519 | 54,000-61,000 | 59,148 |
| Whole tick, L3 refills | 20.3 | 17.0-20.0 | 20.14 (miss) |
| Releases to CPUs 1-3, cycles each | 3,214-3,959 | 2,500-4,500 | 3,164-3,606 |
| Releases to CPUs 4-7, cycles summed | 24,571 (11.4 refills) | 20,000-28,000 (9.5-13.0) | 25,461 (12.35) |
| Outside the releases and scans, cycles | 16,488 (4.3 refills) | 13,500-19,500 (3.0-5.5) | 16,699 (4.37) |
| Idle tick, cycles | 33,232 | 28,000-38,000 | 32,475 |
| CPU0's longest busy wake | 69.5 µs | at most 75 µs | 86.7 µs (miss) |
| 1 MiB sweeps on CPUs 4-7, summed | 479 | 465-500 | 481 |

CPU0's own release lost the refill and 1,905 cycles. The tick lost only 1,371
cycles and 0.2 refills, because the releases to CPU4 and CPU5 rose from 3.77
and 3.38 refills to 4.13 and 3.84; one run per image cannot separate that rise
from run-to-run variation. In both runs CPU0's longest busy wake is the first
sample of the busy phase. Without that sample the longest wake falls from 48.8
to 45.1 µs and the median from 37.3 to 36.7 µs.

The refill that disappeared came from the fixture's read, not from the
kernel's own tick path. Inside the measured tick the kernel reads the first
line only after the context save and the tick-time update have brought it into
CPU0's caches, and it does not read the second line. The kernel's share of
the old layout is the exception-entry context save, which this measurement does
not cover. CPU0's own release still takes about 2,500 cycles and one L3 refill
more than in the idle phase.

### A declared real-time core set keeps a private L3 way group

Status: **qualified** on the A733 (board measurement below). Applications declare real-time cores through `ss_rt_cores`
([include/sunstone_rt.h](../../include/sunstone_rt.h)), and the OS derives the
DSU L3 way split, programs the partition at EL3 boot, keeps bulk work and
services off the declared cores, and reports the active state and per-class
latency bounds in the system-information registry.

#### Hardware registers and way-group derivation

The A733 DynamIQ Shared Unit (DSU) holds a 1 MiB, 16-way unified L3 cache with
64-byte lines and 1024 sets (`CCSIDR` `0x707fe07a`). Per the Arm DynamIQ Shared
Unit Technical Reference Manual r3p0 (`100453_0300_00_en`, matching r4p1
`100453_0401`):

- **Section A5.3 (L3 cache partitioning):** the L3 partitions in groups of 4
  cache ways (4 groups of 256 KiB on the A733) assigned to 3-bit scheme IDs.
- **Section B1.7 (`CLUSTERCFR_EL1`, `S3_0_C15_C3_0`):** bit `[4]` confirms L3
  presence.
- **Section B1.12 (`CLUSTERPARTCR_EL1`, `S3_0_C15_C4_3`):** bit `4 * id + g`
  marks way group `g` private to scheme `id`. Scheme 0 must keep at least one
  group because bulk cores, ACP requests (`CLUSTERACPSID_EL1 = 0`, section
  B1.4) and cache stashes (`CLUSTERSTASHSID_EL1 = 0`, section B1.17) allocate
  under scheme 0.
- **Section B1.15 (`CLUSTERPWRSTAT_EL1`, `S3_0_C15_C3_7`):** bits `[7:4]` equal
  `0b1111` when all four L3 portions (16 ways) are powered.
- **Section B1.18 (`CLUSTERTHREADSID_EL1`, `S3_0_C15_C4_0`):** per-core 3-bit
  scheme ID in bits `[2:0]`, reset value 0.

`a733_rt_plan_compute()` ([include/a733_rt_partition.h](../../include/a733_rt_partition.h))
derives the way split from the measured wake-path cache-line footprint and the
application's declaration rather than a fixed constant:

- Each quiet core (core 0 plus every declared real-time core) touches at most
  65 production data lines per wake, sharing 97 physical instruction lines
  (`checks/wake-footprint-budget.json`). The wake working set across `Q` quiet
  cores is `(97 + 65 * Q) * 64` bytes (22,848 bytes for four quiet cores).
- Adding `ss_rt_cores.working_set_bytes` and rounding up to 256 KiB DSU way
  groups gives `rt_groups` (1 to 3). Scheme 1 takes groups `0 .. rt_groups - 1`
  and scheme 0 takes the remaining groups, yielding `CLUSTERPARTCR_EL1` values
  `0x1E` (4 RT ways, 12 bulk ways), `0x3C` (8 / 8), or `0x78` (12 / 4).

#### Declaration, admission, and placement

An application defines `const struct ss_rt_cores ss_rt_cores` with a core
bitmask (`mask`, subset of cores 1 to 7) and optional `working_set_bytes`.
Admission (`a733_rt_plan_compute()`, checked at both EL3 in `local_boot` and
EL1 in `os_application_prepare`) refuses:

1. Out-of-range bits in `mask`, or nonzero `working_set_bytes` with `mask == 0`.
2. Core 0 (`A733_SMP_SERVICE_CORE`) or any dedicated OS core (such as the
   network core) in `mask`.
3. Any `mask` that leaves no Cortex-A55 application core outside the real-time
   set.
4. Any `working_set_bytes` that requires 4 or more way groups (leaving zero
   groups for scheme 0).
5. An NPU service whose fixed interrupt/owner core (`OS_NPU_CORE`) lies
   in `mask` (`apps/os/npu.c`).

When `ss_rt_cores` is active, placement enforces separation automatically:

- Default OS service and application affinities (`os_space_affinity` in
  [include/os_space.h](../../include/os_space.h)), default main-task placement
  (`apps/os/application.c`), movable OS services (`g2d`, `audio`, `dma`,
  `large_load`, `memory`, `ssh`, `storage`, `board-net`), background load
  (`runtime/bg_load.c`), and movable drivers (`video_decode`, `video_encode`,
  `gpu-share`) exclude `ss_rt_core_mask()`.
- `ss_rt_core_mask()` and `ss_bulk_core_mask()` expose the admitted masks to
  applications. The latency application (`SUNSTONE_LATENCY_RT_CORES`) streams
  only on `ss_bulk_core_mask()` when `ss_rt_cores` is active.
- Images without `ss_rt_cores` execute no DSU partition writes and keep all
  existing placement masks unchanged.

#### Applied at EL3 start, cleared on every exit

In `local_boot` ([platform/a733-smp-cached/continue.c](../../platform/a733-smp-cached/continue.c)):

1. Each core validates `a733_rt_plan_image()` (refusal detail `0x73d`). If the
   plan is inactive, no DSU partition register is written.
2. When active, each core checks that `CLUSTERPARTCR_EL1` and
   `CLUSTERTHREADSID_EL1` start at 0 (detail `0x73b` if nonzero), marks
   `a733_l3_partition_active = 1`, writes its scheme ID (`1` for quiet cores,
   `0` for bulk cores), issues an ISB, and verifies readback (detail `0x738`).
3. After all eight cores pass the barrier, CPU0 verifies `CLUSTERCFR_EL1[4]`
   and `CLUSTERPWRSTAT_EL1[7:4] == 0b1111` (detail `0x73c`), writes
   `CLUSTERPARTCR_EL1`, issues an ISB, verifies readback (detail `0x739`), and
   releases the secondary cores via `a733_l3_partition_ready`.
4. `ACTLR_EL3` remains 0, so EL1 cannot alter the partition.

Every EL3 exit clears both registers when `a733_l3_partition_active` is nonzero:
`a733_cached_el3_fault` ([apps/os/continue.S](../../apps/os/continue.S))
clears `CLUSTERPARTCR_EL1` and `CLUSTERTHREADSID_EL1` on normal return, SMCs,
and faults, and `failed()` in `continue.c` clears them before parking.

#### Registry reporting and verification

`os_obs_devices_start()` ([apps/os/obs-devices.c](../../apps/os/obs-devices.c))
registers `rt/partition` and `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}`
so applications, MicroPython, and the shell (`rt` and `info`) read the active
partition parameters and measured per-class wake bounds.

- **Host check (`checks/rt-cores.py`):** tests plan math, way-group scaling
  (`0x1E`, `0x3C`, `0x78`), all refusal cases, placement helpers, registry rows,
  shell `rt` rendering for declared and undeclared images, and AArch64 EL3
  disassembly of `continue.c` and `continue.S`.
- **QEMU check (`checks/qemu-os-boot.py`):** boots declared (`0xc2`), declared
  with spread service mask (`0x1f` -> `0x1d`), undeclared, and invalid (`0x03`)
  eight-core OS images and verifies runtime affinities and EL0 `ss_obs_*` reads.
- **Board measurement:** the latency application with 1 MiB memory streams,
  described in the next section.

#### Board measurement

Conditions: port 3-1, returning latency images at the top CPU points, 128
busy-phase wakes per core, values in µs (mean / max over each class's wakes).
Three images: no declaration with streams on every core; cores 1, 6 and 7
declared (partition 0x1E, streams on cores 2 to 5); and the same placement with
no partition, built with the measurement-only stream mask. The declared and
placement-only images ran three times each, alternating; the table gives the
largest mean and largest max of the three.

| Class | No declaration (1 run) | Placement only (3 runs) | Declared, with partition (3 runs) |
| --- | --- | --- | --- |
| Quiet A55, core 1 | 28.4 / 37.0 (streams too) | 4.8 / 7.8 | 4.9 / 7.2 |
| Quiet A76, cores 6 and 7 | 17.0 / 21.2 (streams too) | 3.9 / 6.8 | 3.8 / 6.4 |
| Streaming A55, cores 2 to 5 | 30.0 / 37.0 | 19.2 / 26.7 | 19.4 / 24.5 |
| Service, core 0 | 137 / 244.8 | 11.6 / 29.5 | 10.3 / 20.6 |
| Stream total, cores 2 to 5 (MiB) | 181 | 490 to 504 | 474 to 476 |

Every run read back `CLUSTERPARTCR_EL1` 0x1E and scheme IDs 1, 1, 0, 0, 0, 0,
1, 1 when declared, and both registers as 0 at the next undeclared boot.

- **Placement gives the declared cores their latency.** A declared core runs no
  stream, so its wake path stays in its private L2 between wakes; the partition
  changes its largest wake by less than 1 µs, inside the run-to-run spread.
- **The partition protects cores whose own L2 is churned.** Core 0 runs services
  between wakes and refills its wake path from L3; its largest wake per run is
  27.4 to 29.5 µs without the partition and 18.1 to 20.6 µs with it, and the
  ranges do not overlap. A declared core that runs real work between wakes is in
  the same position, which is why a declaration reserves a way group.
- **Cost:** the bulk cores stream about 4 percent less (475 against 497 MiB on
  average).

The registry's `rt/class/*` bounds are the "declared" column when a declaration
is active and the "no declaration" column otherwise; an undeclared image has no
quiet class.

#### What the streaming side loses

With `rt_groups` reserved for scheme 1, bulk cores keep `16 - 4 * rt_groups`
ways (12, 8, or 4). In the board measurement above, streaming fell by about 4 percent because
streaming traffic rarely reuses L3 lines. Workloads with a
768 KiB to 1 MiB L3-resident working set lose more and have not been measured
with partitioning; two- and three-group splits remain unmeasured on the board.

## Tickless idle on core 0

With local timers enabled, each core reads time from the architectural counter.
A device IRQ can wake a secondary and its local timeout remains based on that
counter. Core 0's periodic timer still serves time slicing, idle task reclamation
and performance-mode timing. A one-shot timer must preserve those duties and the
returning session's deadlines.

Builds without local timers use the periodic tick as the shared time base.
Suppressing that tick would require a secondary waking on an IRQ to reconcile
its timeouts with the restarted time base. The partitioned scheduler refuses
FreeRTOS's generic `configUSE_TICKLESS_IDLE` path, which assumes one idle task
and keeps the task lock held across sleep.

## High-resolution deadlines use a separate compare consumer

Status: implemented. The [generic counter clock](../../platform/a733/counter_clock.c)
supplies sub-tick timestamps (24 MHz, nominal 41.667 ns period), and reading it does
not create an asynchronous timeout. `sunstone_deadline_wait_until()`
([header](../../include/sunstone_deadline.h), `runtime/deadline.c`,
`runtime/deadline-a733.c`) lets a registered task wait until an absolute
microsecond deadline or a notification on its index. A table sized for the
image's declared owner tasks (16 slots by default for standalone profiles)
holds one slot per owner. Once the counter epoch is published, a caller on CPUs 1-7
waits in its own CPU's deadline heap with the deadline's counter value as the key
(`ss_kernel_notify_take_until`), and its own timer ends the wait
([one-shot local timers](scheduler-partitioned.md#one-shot-local-timers-replace-periodic-scheduler-ticks)).
Other callers publish their slot in a bitmask and share CPU0's virtual-timer compare
(`CNTV`) with the scheduler: CPU0 callers rearm the compare directly, and secondary
callers before the epoch publish a rearm request and send CPU0 an SGI, because the
compare register is private to each core. The ISR reads only published slots, retires one due slot per interrupt and notifies its task, so the added
critical section stays bounded and further due slots keep the level-sensitive
compare pending. Registration reserves notification storage once and preserves
notification index zero. Registered tasks must not be deleted. The caller rechecks
its device predicate after every result, including expiry. Overshoot distributions,
burst expiry, cancellation and cross-core delivery are unmeasured, and the
scheduler tick rate does not satisfy this requirement.

### Application workers use the local deadline heap without a slot

The application main task keeps a slot that the supervisor reads to verify a
wait. A worker can wait without registering a slot. On CPUs 1–7 the worker
uses the same kernel timer wait as the main task, with the application's
deadline notification index. This path also serves the GPU peer and SSH stream
waits. When the kernel declines the local wait on CPU0, the worker waits on
that notification with a timeout rounded up past its deadline. A precise wait
moves with the task if the scheduler migrates it. Application event waits
publish the waiter before rechecking the event predicate.
