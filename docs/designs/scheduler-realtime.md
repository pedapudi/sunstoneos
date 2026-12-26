# Scheduler priorities and timekeeping

The priority table, one-shot local scheduler timers, priority lending, real-time
core reservations, and sub-tick deadline waits are implemented in
[the partitioned scheduler fork](scheduler-partitioned.md). Native OS builds
enable one-shot timers on all eight cores by default. Full physical
qualification of wake timing under production workloads and hardware idle
residency remains open.
[End-to-end scheduling](scheduler-dispatch.md) · [Scheduler status](../status/scheduler.md) · [Latency status](../status/latency.md)

## Priorities

In FreeRTOS fixed-priority preemptive scheduling, larger priority numbers
preempt smaller numbers on any eligible CPU core. Standard SunstoneOS images
provide eight priority levels (0 through 7). An application can declare a
higher maximum at build time up to level 31 through
`SUNSTONE_TASK_PRIORITY_MAX`
([task priorities](../../include/sunstone_task_priorities.h)), matching the
scheduler's 32-bit ready bitmap. Every OS task takes its base priority from one
central table in [apps/os/os-services.h](../../apps/os/os-services.h).

| Priority | OS tasks at this level |
| ---: | --- |
| 0 | Kernel idle tasks, one pinned to each core |
| 1 | Default level for an application's main task when it does not declare one (`OS_PRIORITY_APPLICATION`) |
| 2 | Network client (`board-net`, strictly below `board-radio`) and USB console (`console`) |
| 3 | SSH, MicroPython, video decode, video encode, neural processing unit (NPU) application client, and NPU power |
| 4 | Device and storage owners (PMIC, Type-C, port power, USB0, USB2, radio, storage, SD, thermal, Crypto Engine, TLB invalidation, NPU boot and service, GPU, I2C, serial, header I/O, RTC, G2D, ADC, SPI, deinterlace, PCIe, camera, and display) |
| 5 | DMA0 and I2S0 audio capture owner (preempts 0.8 ms PMIC I2C transfers on core 0) |
| 6 | Supervisor (`board-watchdog`) |
| 7 | CPU-return stop terminals, one per secondary core 1 to 7 ([CPU return](../../apps/os/cpu-return.c)) |

### An application task may take any level

An application selects the priority of each of its tasks from 0 to
`configMAX_PRIORITIES - 1`. It configures its main task with `ss_main_task()`
during its init hook and sets worker priorities when creating them. The OS
preserves that priority at creation and across affinity changes. The
application tag in [include/os_space.h](../../include/os_space.h) identifies
application tasks for the stop path and default core affinity without altering
priority.

A CPU-bound task competes with owners on every core where it can run.
Equal-priority tasks share time slices. Yielding leaves the task ready,
so a lower-priority owner on that core still cannot run. Block while
waiting for results, run computation below the owners it needs or give
those owners a separate core. On CPU0, protect the console (priority 2),
USB0 (4) and supervisor (6). A continuously ready task at priority 7 can
starve the supervisor and cause a watchdog reset.

During shutdown, the stop sequence suspends every application-tagged task via a
kernel command over software-generated interrupt 0 (SGI 0), which no reschedule
band mask blocks, before waking the priority-7 stop terminals. If a priority-7
application task is still running when its core's terminal wakes (for example,
because it holds an OS lock or the suspend step reached its time limit), both
tasks share 1 ms slices with any other ready tasks at level 7. Each CPU in the
native one-shot configuration ends a time slice with its local timer. Total
dispatch time also includes interrupt and scheduler overhead. Application tasks
above level 7 can preempt stop terminals and rely on the SGI 0 suspend command.

### An owner serves at its caller's priority

Most OS service calls pass a request to a dedicated owner task and wait on a
notification, queue, or atomic flag. Because those primitives are not mutexes,
FreeRTOS mutex priority inheritance does not apply. Without priority lending, a
high-priority caller waiting on a lower-priority owner would suffer unbounded
priority inversion while medium-priority tasks preempt the owner.

To bound this wait, the kernel temporarily lends the caller's priority to the
owner while the caller blocks ([`ss_kernel_lend`](../../kernel/scheduler/freertos.c)
and [`os_owner_lend`](../../include/os_priority_order.h)).

- The owner runs at the maximum of its base priority, any mutex donation, and
  the highest priority currently lent to it. The kernel maintains a per-level
  lender count so multiple concurrent callers raise the owner to the highest
  caller's priority and step down cleanly as each loan ends.
- A caller lends its current priority when it begins waiting, only if that
  priority exceeds the owner's base priority. Calls from at or below the
  owner's priority cost one priority read.
- The loan ends when the caller finishes waiting, when its wait times out, or
  when the caller is deleted.
- Work already running or queued ahead of a newly arrived high-priority caller
  immediately finishes at the raised priority. Medium-priority tasks therefore
  cannot delay the caller past the owner's own queued work.

Priority lending has explicit boundaries. A loan is non-transitive after it
starts, so if a boosted owner calls a second owner, it lends the priority it
holds at that instant and a later boost does not propagate automatically. Each
task lends to at most one owner at a time. Owners still dequeue requests in first-in, first-out (FIFO) arrival order. A
suspended caller (such as a stopped application task) retains its loan until it
resumes or is deleted. A reply wakes the caller. The loan can last until the
caller runs and releases it, even if that takes several ticks. Non-blocking
calls that post work and return immediately (such as Bluetooth posts, polling
USB serial reads, or the NPU application mailbox) lend nothing. An application
that busy-polls such a call at high priority can starve an owner sharing its
core.

OS tasks themselves follow a strict call-dependency order. Every OS task's base
priority must be at or below the base priority of every owner it calls and
waits for. `os_owner_priority_check` enforces this at runtime on submit paths
and records a board failure on violation. Application tasks are exempt from
this static ordering because lending covers them.
[checks/scheduler-lend-qemu.c](../../checks/scheduler-lend-qemu.c) tests
lending on the linked kernel in Quick Emulator (QEMU), and
[checks/os-space-create.py](../../checks/os-space-create.py) tests the helper
on the host.

### Mutexes

FreeRTOS mutex priority inheritance raises a contended mutex holder to the
priority of its highest waiting task and restores the holder's base priority
when it releases its last held mutex. Timeout disinheritance adjusts a holder
that owns one mutex. Full transitive inheritance and priority-ceiling protocols
require separate machinery, so latency-bounded paths avoid nested mutex
dependencies. Cross-core priority inversion with a high-priority waiter and
medium-priority interferers has no isolated physical board test yet.

## The global tick has one owner

CPU0 publishes the 24 MHz architectural counter epoch for the common 1 kHz time
base (`ss_kernel_timebase`). Every core derives the current tick count directly
from the architectural counter (`CNTPCT_EL0`). In native OS builds, each core
programs its own physical timer, Private Peripheral Interrupt 30 (PPI 30), as a
local one-shot comparator set to its earliest owned deadline or equal-priority
time-slice boundary. Before entering idle wait-for-interrupt (WFI), the kernel
verifies the hardware comparator against the next deadline. Remote ready
publications arrive over SGIs.
[Platform timer selection](../../apps/os/platform.c) ·
[Scheduler timer implementation](../../kernel/scheduler/freertos.c)

Control-interrupt builds (`SUNSTONE_LATENCY_CONTROL=ON`) reserve PPI 30 on
secondary cores for benchmark triggers and keep CPU0's periodic tick active.
When local timers are disabled, CPU0 advances the software tick count and scans
every core's deadlines. Selected measurement builds
(`SUNSTONE_CPU0_PERIODIC_TICK=ON`) keep CPU0 periodic while letting secondary
cores use local timers. The periodic handler processes at most three overdue
tick periods per interrupt (`TICK_CALLS_PER_IRQ`) and leaves any further
overdue periods pending at the level-sensitive timer so one interrupt cannot
monopolize the core.
[Build selection](../../cmake/sunstone-os-core.cmake) ·
[Periodic handler](../../apps/os/platform.c)

## Real-time cores may need to exclude streaming work

Applications can reserve quiet real-time cores through `ss_rt_cores`
([include/sunstone_rt.h](../../include/sunstone_rt.h)). The board measurements
below use synthetic memory streams. Qualifying complete robotics workloads with
live camera and lidar pipelines remains open.

Memory-streaming workloads evict the scheduler's code and data from private
L1/L2 caches and the shared 1 MiB L3 cache between ticks. In
[the latency cause measurement](scheduler-latency-measurement.md#cause-capture-separates-release-barrier-and-line-transfer-costs)
(evidence record `1794504237145636168-9aa4ebd9`), each of the eight cores
streams a 1 MiB buffer during the busy phase. Under that load, CPU0's periodic
tick averages 314,510 cycles with 220 attributable L3 refills (about 1,268
cycles per refill). In the idle phase with no streaming, the same tick averages
36,541 cycles (about 20 µs at 1,794 MHz) with one L3 refill. Both measurements
include the diagnostic's own hooks.

Two complementary mechanisms keep the scheduler's working set in cache.

- **Core isolation (placement policy).** Keep streaming producers and consumers
  off real-time cores so a real-time core only evicts lines from its own
  private caches. The idle-phase tick (about 36.5k cycles with hooks) bounds
  what isolation alone can reach. Streaming on other cores still evicts shared
  L3 lines, so isolation alone works best while the real-time core's working
  set fits inside its private L1 and 128 KiB (A55) or 256 KiB (A76) L2 caches.
  Device direct memory access (DMA) into memory read by a real-time core must
  be evaluated separately.
- **L3 cache partitioning (DynamIQ Shared Unit scheme IDs).** Assign private L3
  way groups to the real-time cores so streaming on bulk cores cannot evict
  real-time lines from L3. Each reserved group dedicates 256 KiB (25% of the
  1 MiB L3) away from bulk cores. Exception Level 3 (EL3) boot code programs
  the cluster partition register and each core's scheme register. Partitioning
  does not protect a real-time core from evicting its own lines if it streams
  memory itself.

Core isolation alone was measured on port 3-3 by confining 1 MiB streams to
CPUs 4 to 7 while CPUs 0 to 3 stayed idle between samples
(`SUNSTONE_LATENCY_STREAM_MASK=0xf0`, evidence record
`1794597393456307577-46a485eb`), compared against all eight cores streaming
(record `1794508626388886966-ae6d2457`). Both images included the same
footprint reductions and owner SGI fixes.

| Busy-phase mean over complete ticks | All cores stream | CPUs 4 to 7 stream | Idle phase |
| --- | ---: | ---: | ---: |
| Whole tick (cycles) | 212,455 | 76,410 | 33,304 |
| Whole tick (L3 refills) | 140.1 | 26.5 | 0.7 |
| CPU0's own release (cycles) | 61,627 | 7,839 | 2,227 |
| Releases to CPUs 1 to 3 (cycles each) | 10,269 to 30,250 | 4,947 to 7,519 | 2,616 to 2,680 |
| Releases to CPUs 4 to 7 (cycles each) | 7,819 to 11,970 | 4,250 to 8,671 | 2,636 to 2,672 |
| Outside releases and scans (cycles) | 46,703 | 23,096 | 10,840 |
| CPU0's longest busy wake | 228 µs | 93.1 µs | 28.8 µs (idle wake) |

Core isolation removes roughly three-quarters of the streaming overhead on
CPU0's tick, leaving about 26 L3 refills per tick (about 1,670 cycles each)
caused by bulk cores evicting shared L3 lines. Adding an L3 partition (below)
recovers about 15,900 of the remaining 43,000 cycles.

`SUNSTONE_LATENCY_STREAM_MASK` is a measurement-only build option. Production
applications declare real-time cores with `ss_rt_cores` so the OS places bulk
tasks and movable services away from them automatically.

### An L3 partition would keep the real-time cores' lines in the shared cache

This diagnostic partition was measured in one cause-build run on port 3-3 (evidence
record `1794605350026314973-495cffbe`), where whole-tick L3 refills missed the
prediction. The measurement-only option `SUNSTONE_LATENCY_L3_PARTITION` enables
this diagnostic partition independently of `ss_rt_cores`.

The A733's DynamIQ Shared Unit (DSU) reports `CLUSTERIDR_EL1` `0x41` (revision
r4p1). Its unified L3 cache holds 1 MiB across 16 ways, 1,024 sets, and 64-byte
lines (`CCSIDR_EL1` for level 3 reads `0x707fe07a`). Each four-way partition
group holds 256 KiB. Register definitions come from the Arm DSU Technical
Reference Manual r4p1 (`100453_0401`, issue 05, sections 6.3, 11.12, 11.15, and
11.18) and match r3p0 (`100453_0300`) bit for bit. Boot captures on the board
read these registers at EL3 without trapping and confirm that the partition
registers and `ACTLR_EL3` start at 0.

The DSU exposes five relevant system registers.

- **`CLUSTERPARTCR_EL1` (`S3_0_C15_C4_3`).** One 32-bit cluster-wide register.
  Setting bit `4 * id + g` assigns way group `g` as private to scheme ID `id`.
  Multiple schemes that set the same bit share that group, and any group marked
  by no scheme is shared by all schemes. This register restricts allocation
  victim selection only, while cache lookups still hit in every way. Resets to
  0.
- **`CLUSTERTHREADSID_EL1` (`S3_0_C15_C4_0`).** Per-core register holding the
  core's 3-bit scheme ID in bits `[2:0]`. Resets to 0.
- **`CLUSTERACPSID_EL1` and `CLUSTERSTASHSID_EL1`.** Scheme IDs used by
  accelerator coherency port (ACP) requests and cache stashes. Both reset to 0.
- **`CLUSTERPWRSTAT_EL1` (`S3_0_C15_C3_7`).** Bits `[7:4]` indicate which of
  the four L3 cache portions are powered (`0b1111` means all 16 ways are
  powered). Any powered-down portion is unavailable to all partitions.
- **`ACTLR_EL3` bits 11 (`SMEN`) and 10 (`TSIDEN`).** Grant EL1 write access to
  `CLUSTERPARTCR_EL1` and `CLUSTERTHREADSID_EL1`. Non-secure EL1 writes also
  require matching grants in `ACTLR_EL2`, which SunstoneOS leaves unused.
  Keeping `ACTLR_EL3` at 0 prevents EL1 code from altering the partition (any
  EL1 write traps to EL3 as a fault). The vendor firmware monitor sets
  `ACTLR_EL3` to `0xc00` in SMC `0x8000ff50`
  ([vendor monitor](../vendor-firmware/tf-a-monitor.md)).

The diagnostic partition configures two schemes with no shared way groups.

- `CLUSTERPARTCR_EL1` is set to `0x1E` (bits 1 to 3 assign groups 1 to 3, or
  768 KiB, to scheme 0, and bit 4 assigns group 0, or 256 KiB, to scheme 1).
- CPUs 0 to 3 write scheme ID `1` to `CLUSTERTHREADSID_EL1`, while CPUs 4 to 7,
  ACP requests, and cache stashes keep scheme ID `0`.
- `ACTLR_EL3` remains 0 so EL1 cannot modify the partition.

The image's EL3 boot code (`local_boot` in
`platform/a733-smp-cached/continue.c`) writes these registers because
`CLUSTERTHREADSID_EL1` is a per-core system register with no memory-mapped
alias, so the host runner cannot program it over fast external boot mode (FEL)
from CPU0. Each core first captures the pre-write values, writes its scheme ID,
issues an Instruction Synchronization Barrier (`ISB`), and verifies readback
(fault detail `0x738` on mismatch). After all eight cores pass a boot barrier,
CPU0 writes `CLUSTERPARTCR_EL1`, issues `ISB`, and verifies readback (fault
detail `0x739` on mismatch). On every exit to EL3 (normal return, EL1 fault, or
EL3 exception), `a733_cached_el3_fault` in `apps/os/continue.S` clears
`CLUSTERPARTCR_EL1` and the entering core's `CLUSTERTHREADSID_EL1` back to 0.
A system watchdog reset also clears DSU partition state.

Using the isolation run (record `1794597393456307577-46a485eb`) as baseline,
the table compares predicted and measured busy-phase means with the diagnostic
`0x1E` partition active.

| Busy-phase mean over complete ticks | Isolation | Idle phase | Predicted with partition | Measured with partition |
| --- | ---: | ---: | ---: | ---: |
| Whole tick (cycles) | 76,410 | 33,304 | 45,000 to 62,000 | 60,519 |
| Whole tick (L3 refills) | 26.5 | 0.7 | 8 to 17 | 20.3 (miss) |
| CPU0's own release (cycles) | 7,839 (3.6 refills) | 2,228 | 1,800 to 4,000, at most 1 refill | 6,624 (2.7 refills, miss) |
| Releases to CPUs 1 to 3 (cycles each) | 4,948 to 7,519 | 2,616 to 2,680 | 2,000 to 4,000, at most 1 refill each | 3,214 to 3,959 (0.1 to 0.5 refills) |
| Releases to CPUs 4 to 7 (cycles summed) | 24,866 (11.1 refills) | 10,617 | 18,500 to 31,000 | 24,571 (11.4 refills) |
| Outside releases and scans (cycles) | 23,096 (5.4 refills) | 10,840 | 10,000 to 23,500 | 16,488 (4.3 refills) |
| Deadline scans (cycles summed) | 1,952 | 1,669 | 1,000 to 3,000 | 2,288 |
| Idle tick (cycles) | 33,304 | 33,304 | 28,000 to 38,000 | 33,232 |
| CPU0's longest busy wake | 93.1 µs | 28.8 µs (idle wake) | at most 85 µs | 69.5 µs |
| 1 MiB sweeps on CPUs 4 to 7 (summed) | 497 | none | 470 to 505 | 479 (107, 101, 128, 143) |

Every core read reset values (`CLUSTERPARTCR_EL1` 0, scheme ID 0, and
`CLUSTERPWRSTAT_EL1` `0xf0`) before the write, and read back `0x1E` and scheme
ID 1 on CPUs 0 to 3 afterward. The partition retained lines owned by CPUs 1 to
3, dropping their releases to within about 1,300 cycles of idle and reducing
work outside releases and scans by 6,600 cycles. CPU0's own release still
incurred 6,624 cycles and 2.7 L3 refills per tick because it read a line
shared with streaming cores (resolved in the next section). Streaming
throughput across CPUs 4 to 7 fell by 3.6% (479 sweeps versus 497), matching
the expectation for 1 MiB streams that rarely reuse L3 lines (under random
replacement over 64 allocations into a 1,024-set L3, survival falls from
`(15/16)^64` or 1.6% with 16 ways to `(11/12)^64` or 0.4% with 12 ways).

### Each core's current task has its own cache line

Per-core current-task cache lines are implemented and measured in one cause-build run on port 3-3 with
the partition above (evidence record `1794609985926933617-7e0a73a4`). CPU0's
own release met its prediction, while whole-tick L3 refills (20.14) missed the
17.0 to 20.0 target slightly.

Stock FreeRTOS SMP packs `pxCurrentTCBs` as contiguous 8-byte pointers, placing
multiple cores on the same 64-byte cache line. In the earlier partition image,
CPUs 5 to 7 shared a cache line with `xIdleTaskHandles[0]`. Every switch on
CPUs 5 to 7 dirtied that line and their streaming evicted it to DRAM, causing a
refill whenever CPU0's release hook read `xIdleTaskHandles[0]`.

[include/sunstone_current_tcb.h](../../include/sunstone_current_tcb.h) gives
each core its own 64-byte line in patched SunstoneOS kernels (adding 448 bytes
total). C code indexes `pxCurrentTCBs` with `portCURRENT_TCB(core)`, and
assembly shifts the core index by `portCURRENT_TCB_SHIFT`.

- Patched SunstoneOS kernels require `portCURRENT_TCB_SHIFT=6` (enforced by
  `_Static_assert` and set by `cmake/current-tcb.cmake`).
- Unmodified FreeRTOS `tasks.c` builds (such as emulator models of individual
  device services) keep the default shift of 3 (8-byte stride).
- Link-time guard symbols (`ss_current_tcb_layout_<shift>` and
  `ss_current_tcb_port_<shift>`) in retained `.rodata` prevent linking a
  mismatched kernel and port. `checks/current-tcb-lines.py` verifies both the
  stride and link-time rejection of mismatched pairs.

In addition, each core now publishes its running task handle and idle flag into
its own wake slot via `traceCURRENT_TCB_SET` during context switch, so the
latency fixture reads neither `pxCurrentTCBs` nor `xIdleTaskHandles`.

Comparing the partition baseline (record `1794605350026314973-495cffbe`) with
this layout change alone shows CPU0's own release dropping by 1,905 cycles and
1.08 L3 refills.

| Busy-phase mean over complete ticks | Partition | Predicted | Measured |
| --- | ---: | ---: | ---: |
| CPU0's own release (cycles) | 6,624 | 4,000 to 6,000 | 4,719 |
| CPU0's own release (L3 refills) | 2.71 | 1.2 to 2.2 | 1.63 |
| Whole tick (cycles) | 60,519 | 54,000 to 61,000 | 59,148 |
| Whole tick (L3 refills) | 20.3 | 17.0 to 20.0 | 20.14 (miss) |
| Releases to CPUs 1 to 3 (cycles each) | 3,214 to 3,959 | 2,500 to 4,500 | 3,164 to 3,606 |
| Releases to CPUs 4 to 7 (cycles summed) | 24,571 (11.4 refills) | 20,000 to 28,000 (9.5 to 13.0) | 25,461 (12.35) |
| Outside releases and scans (cycles) | 16,488 (4.3 refills) | 13,500 to 19,500 (3.0 to 5.5) | 16,699 (4.37) |
| Idle tick (cycles) | 33,232 | 28,000 to 38,000 | 32,475 |
| CPU0's longest busy wake | 69.5 µs | at most 75 µs | 86.7 µs (miss) |
| 1 MiB sweeps on CPUs 4 to 7 (summed) | 479 | 465 to 500 | 481 |

In both runs CPU0's longest busy wake occurred on the first busy sample.
Excluding that cold sample, CPU0's longest wake dropped from 48.8 µs to
45.1 µs, and its median dropped from 37.3 µs to 36.7 µs.

### A declared real-time core set keeps a private L3 way group

Declared real-time core sets are qualified on the A733 for the synthetic streaming comparison below.
Applications declare real-time cores with `ss_rt_cores`
([include/sunstone_rt.h](../../include/sunstone_rt.h)). The OS computes the DSU
L3 way split from the measured wake footprint, programs the partition at EL3
boot, keeps bulk work and movable services off the declared cores, and exports
the active reservation and per-class wake bounds in the system-information
registry.

An application opts in by defining one global constant in its source.

```c
#include "sunstone_app.h"

const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(1) | SS_CORE(6) | SS_CORE(7),
    .working_set_bytes = 0, /* reserve L3 for the OS wake path only */
};
```

#### Hardware registers and way-group derivation

The A733 DSU holds a 1 MiB, 16-way unified L3 cache with 64-byte lines and
1,024 sets (`CCSIDR_EL1` `0x707fe07a`). Per the Arm DSU Technical Reference
Manual r3p0 (`100453_0300_00_en`, matching r4p1 `100453_0401`), partitioning
uses these fields.

- **Section A5.3 (L3 cache partitioning).** The 16 ways divide into four groups
  of four ways (256 KiB per group), assigned to 3-bit scheme IDs.
- **Section B1.7 (`CLUSTERCFR_EL1`, `S3_0_C15_C3_0`).** Bit `[4]` confirms L3
  cache presence.
- **Section B1.12 (`CLUSTERPARTCR_EL1`, `S3_0_C15_C4_3`).** Bit `4 * id + g`
  assigns way group `g` as private to scheme `id`. Scheme 0 must retain at
  least one private group because bulk cores, ACP requests
  (`CLUSTERACPSID_EL1 = 0`, section B1.4), and cache stashes
  (`CLUSTERSTASHSID_EL1 = 0`, section B1.17) allocate under scheme 0. Leaving
  an active scheme with zero private and zero shared ways is a programming
  error that falls back to group 0.
- **Section B1.15 (`CLUSTERPWRSTAT_EL1`, `S3_0_C15_C3_7`).** Bits `[7:4]` equal
  `0b1111` when all four L3 portions (16 ways) are powered.
- **Section B1.18 (`CLUSTERTHREADSID_EL1`, `S3_0_C15_C4_0`).** Per-core 3-bit
  scheme ID in bits `[2:0]`, reset value 0.

`a733_rt_plan_compute()` in
[include/a733_rt_partition.h](../../include/a733_rt_partition.h) calculates the
way split from measured wake-path cache lines and the application's declared
working set.

1. Each quiet core (core 0 plus every declared real-time core) touches at most
   65 production data lines per wake, sharing 97 physical instruction lines
   (`checks/wake-footprint-budget.json`). Across `Q` quiet cores, the OS wake
   working set is `(97 + 65 * Q) * 64` bytes (22,848 bytes for four quiet
   cores).
2. Adding `ss_rt_cores.working_set_bytes` and rounding up to 256 KiB way groups
   gives `rt_groups` in the range 1 to 3.
3. Scheme 1 (quiet cores) receives groups `0 .. rt_groups - 1`, and scheme 0
   (bulk cores, ACP, stashes) receives the remaining groups. This yields
   `CLUSTERPARTCR_EL1` values of `0x1E` (4 RT ways, 12 bulk ways), `0x3C`
   (8 / 8), or `0x78` (12 / 4).

#### Declaration, admission, and placement

Admission (`a733_rt_plan_compute()`, checked at both EL3 in `local_boot` and
EL1 in `os_application_prepare`) refuses invalid declarations before any task
runs.

1. Out-of-range bits above core 7 in `mask`, or nonzero `working_set_bytes`
   with `mask == 0` (`A733_RT_PLAN_ERR_BAD_MASK`).
2. Core 0 (`A733_SMP_SERVICE_CORE`) in `mask` (`A733_RT_PLAN_ERR_SERVICE_CORE`).
3. Any dedicated OS core (such as a dedicated network core when elastic pooling
   is off) in `mask` (`A733_RT_PLAN_ERR_DEDICATED_CORE`).
4. Any `mask` that leaves zero Cortex-A55 application cores outside the
   real-time set (`A733_RT_PLAN_ERR_NO_BULK_A55`).
5. Any `working_set_bytes` that requires all four way groups, leaving zero ways
   for scheme 0 (`A733_RT_PLAN_ERR_L3_OVERFLOW`).
6. An NPU service whose fixed core (`OS_NPU_CORE`) lies in `mask`
   (`apps/os/npu.c`).

When `ss_rt_cores` is active, placement enforces separation automatically.

- Default OS service and application affinities (`os_space_affinity` in
  [include/os_space.h](../../include/os_space.h)), default main-task placement
  (`apps/os/application.c`), the elastic A55 pool (`apps/os/elastic-pool.c`),
  movable OS services, background load (`runtime/bg_load.c`), and movable
  drivers exclude `ss_rt_core_mask()`.
- `os_space_affinity_allowed()` refuses any application task affinity mask that
  straddles declared real-time cores and bulk cores.
- `ss_rt_core_mask()` and `ss_bulk_core_mask()` return the admitted masks to
  applications. The latency application streams only on `ss_bulk_core_mask()`
  when `ss_rt_cores` is active.
- Images without `ss_rt_cores` perform no DSU partition writes and leave all
  placement masks unchanged.

#### Applied at EL3 start, cleared on every exit

In `local_boot` ([platform/a733-smp-cached/continue.c](../../platform/a733-smp-cached/continue.c)),
EL3 programs and verifies the partition before entering EL1.

1. Each core validates `a733_rt_plan_image()` (refusal detail `0x73d`). If no
   declaration is active, no DSU partition register is written.
2. When active, each core verifies that `CLUSTERPARTCR_EL1` and
   `CLUSTERTHREADSID_EL1` start at 0 (detail `0x73b` if nonzero), sets
   `a733_l3_partition_active = 1`, writes its scheme ID (`1` for quiet cores,
   `0` for bulk cores), issues `ISB`, and verifies readback (detail `0x738`).
3. After all eight cores pass the barrier, CPU0 verifies `CLUSTERCFR_EL1[4]`
   and `CLUSTERPWRSTAT_EL1[7:4] == 0b1111` (detail `0x73c`), writes
   `CLUSTERPARTCR_EL1`, issues `ISB`, verifies readback (detail `0x739`), and
   releases the secondary cores through `a733_l3_partition_ready`.
4. `ACTLR_EL3` stays 0 so EL1 cannot alter the partition.

Every EL3 exit clears both registers when `a733_l3_partition_active` is
nonzero. `a733_cached_el3_fault` ([apps/os/continue.S](../../apps/os/continue.S))
clears `CLUSTERPARTCR_EL1` and `CLUSTERTHREADSID_EL1` on normal return, SMCs,
and faults, and `failed()` in `continue.c` clears them before parking.

#### Registry reporting and verification

`os_obs_devices_start()` ([apps/os/obs-devices.c](../../apps/os/obs-devices.c))
publishes `rt/partition` and
`rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}` so
applications, MicroPython, and the shell (`rt` and `info`) can inspect the
active partition and measured per-class wake bounds.

- **Host check (`checks/rt-cores.py`).** Verifies plan math, way-group scaling
  (`0x1E`, `0x3C`, `0x78`), all refusal cases, placement helpers, registry
  rows, shell `rt` output for declared and undeclared images, and AArch64 EL3
  disassembly of `continue.c` and `continue.S`.
- **QEMU check (`checks/qemu-os-boot.py`).** Boots declared (`0xc2`), declared
  with spread service mask (`0x1f` reduced to `0x1d`), undeclared, and invalid
  (`0x03`) eight-core OS images and checks runtime affinities and `ss_obs_*`
  reads.
- **Board measurement.** Uses the latency application with 1 MiB memory
  streams, reported below.

#### Board measurement

Conditions on port 3-1 were returning latency images at top CPU operating
points with 128 busy-phase wakes per core. All latency figures are in
microseconds (mean / maximum over each core class's wakes). The comparison tested three configurations, namely no declaration (streams on every core), cores 1,
6, and 7 declared with partition `0x1E` (streams on cores 2 to 5), and the same
placement without partitioning (using the measurement stream mask). The
declared and placement-only images ran three times each in alternating order.
The table reports the largest mean and largest maximum of the three runs.

| Class | No declaration (1 run) | Placement only (3 runs) | Declared, with partition (3 runs) |
| --- | --- | --- | --- |
| Quiet A55 (core 1) | 28.4 / 37.0 (streams too) | 4.8 / 7.8 | 4.9 / 7.2 |
| Quiet A76 (cores 6 and 7) | 17.0 / 21.2 (streams too) | 3.9 / 6.8 | 3.8 / 6.4 |
| Streaming A55 (cores 2 to 5) | 30.0 / 37.0 | 19.2 / 26.7 | 19.4 / 24.5 |
| Service (core 0) | 137 / 244.8 | 11.6 / 29.5 | 10.3 / 20.6 |
| Stream total, cores 2 to 5 (MiB) | 181 | 490 to 504 | 474 to 476 |

Every declared run read back `CLUSTERPARTCR_EL1` `0x1E` and scheme IDs
`1, 1, 0, 0, 0, 0, 1, 1`, and the subsequent undeclared boot observed both
registers at 0.

- **Placement produces the main latency drop on declared cores.** Keeping
  streams off a declared core preserves its wake path inside private L2, so L3
  partitioning shifts its maximum wake by less than 1 µs (within run-to-run
  variation).
- **L3 partitioning protects cores whose private L2 is churned.** Core 0 runs
  OS services between wakes and refills its wake path from L3. Its largest wake
  dropped from 27.4 to 29.5 µs without the partition to 18.1 to 20.6 µs with
  it, with non-overlapping ranges. A declared core that churns its own L2
  between wakes should measure whether partitioning helps its specific
  workload.
- **Bulk throughput cost.** Bulk streaming on cores 2 to 5 dropped by about 4%
  (475 MiB average versus 497 MiB).

The registry's `rt/class/*` rows report the declared column when `ss_rt_cores`
is active and the undeclared column otherwise (an undeclared image has no quiet
class).

#### What the streaming side loses

Reserving `rt_groups` way groups for scheme 1 leaves bulk cores with
`16 - 4 * rt_groups` ways (12, 8, or 4). Synthetic 1 MiB streams lost about 4%
throughput because they rarely reuse L3 lines. Workloads with a 768 KiB to
1 MiB L3-resident working set lose more and remain unmeasured under
partitioning. Two-group (`0x3C`) and three-group (`0x78`) splits also remain
unmeasured on hardware.

## Tickless idle on core 0

In the default native one-shot configuration, CPU0 derives tick time from the
24 MHz architectural counter while sleeping. Before executing `WFI`, CPU0
checks for pending task retirement and ready tasks at idle priority, and
reconciles the hardware `CNTP` comparator against its next deadline. Any
retiring owner signals CPU0 with SGI 0 when cleanup work is added to an empty
cleanup word. Due deadlines are serviced before sleeping, and any interrupt
wakes the core without restarting a periodic tick. The partitioned fork rejects
stock FreeRTOS `configUSE_TICKLESS_IDLE` at compile time.
[Idle code](../../kernel/scheduler/freertos.c) ·
[QEMU idle case](../../checks/scheduler-idle-timer-qemu.c)

Measurement builds can retain CPU0's periodic tick with
`SUNSTONE_CPU0_PERIODIC_TICK=ON`. In three matched board pairs on port 3-1,
CPU0 took 11 to 13 one-shot timer interrupts per 100 ms of quiet time versus
100 periodic interrupts. All seven secondary cores stayed within the 1 µs
regression allowance for maximum busy wake latency.
[Board measurements](../status/latency.md#cpu0-one-shot-timer-wakes)

## High-resolution deadlines use a separate compare consumer

The 24 MHz architectural counter provides microsecond-scale deadlines beyond
the 1 ms FreeRTOS tick. A registered owner task calls
`sunstone_deadline_register()` (or `sunstone_deadline_register_index(index)`)
once before its first wait, then blocks with
`sunstone_deadline_wait_until(absolute_us)`. Each registered task holds a
permanent supervision slot (`struct sunstone_deadline_slot`) for the lifetime
of the image, letting the supervisor inspect when the task armed its wait and
when it woke.

Once CPU0 publishes the counter epoch, any CPU using a local scheduler timer
inserts precise waits directly into its own deadline heap via
`ss_kernel_notify_take_until()`. Tick waits and precise waits share that heap
using 24 MHz counter values as keys, and the deadline travels with the task if
ownership migrates to another core.
[Deadline API](../../include/sunstone_deadline.h) ·
[Scheduler implementation](../../kernel/scheduler/freertos.c)

On a CPU without a local scheduler timer (or before the counter epoch is
published), a registered caller publishes its slot into a shared bitmap and
kicks CPU0 via SGI 0. CPU0 programs its separate virtual timer (`CNTV`,
PPI 27) for the earliest published deadline. The virtual-timer ISR
(`sunstone_deadline_irq`) scans published slots and notifies at most one
expired owner per invocation so its critical section stays bounded, leaving the
level-sensitive interrupt pending if additional slots are due. Because device
completion can race expiry, callers must always recheck their authoritative
device condition after receiving either `SUNSTONE_DEADLINE_NOTIFIED` or
`SUNSTONE_DEADLINE_EXPIRED`.
[Runtime implementation](../../runtime/deadline.c) ·
[Virtual timer backend](../../runtime/deadline-a733.c)

### Application workers use the local deadline heap without a slot

A worker task that does not need a supervision record can call
`sunstone_deadline_task_wait_until(absolute_us, index)` without registering a
slot. On a CPU with a local scheduler timer, it uses the same local deadline
heap as a registered owner. Without a local timer, it falls back to
`ulTaskNotifyTakeIndexed()` with a tick timeout rounded up past `absolute_us`.
Application event waits publish their waiter registration before rechecking
their event predicate so a concurrent signal cannot be lost.
[Deadline runtime](../../runtime/deadline.c)
