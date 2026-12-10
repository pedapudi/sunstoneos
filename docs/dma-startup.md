# DMA starts after authenticated platform preparation

The [DMA startup adapter](../platform/a733/dma_startup.c) connects native register
operations, the common clock registry, shared FreeRTOS register locks, and the
privileged DMA service. A designated EL1 bootstrap task prepares DMA0 after the
scheduler starts. Client requests remain disabled until that task confirms
platform readiness and activates the service.

The implementation passes a focused two-core FreeRTOS composition with modeled
MMIO. Physical DMA startup remains unqualified. A private handoff record carries
the boot authority's assertions; it cannot establish that remote firmware stopped
or that earlier memory transactions drained. Those facts require independent
board evidence before physical execution.

<a id="one-physical-counter-history-covers-admission-and-register-locks"></a>

## One counter clock serves admission and register locks

The [counter provider](../platform/a733/counter_clock.c) supplies absolute
microseconds from `CNTPCT_EL0`. Initialization checks `CNTFRQ_EL0` against the
established platform rate, which is 24 MHz for native A733 use. It does not
program the counter or reset its time origin.

One platform-lifetime object must supply `a733_counter_clock_now` to the clock
registry, shared register locks, and every startup callback. Adapter initialization
checks that the registry and lock service use the same function and object.

Each call reads the counter with no lock and no interrupt mask: an instruction
barrier, the counter, and a load whose address depends on the value read, so
that later loads and stores are ordered after the read (Linux
`__arch_counter_get_cntpct` and `arch_counter_enforce_ordering`). Readings by
different cores need no shared history:

- The DSU distributes one count to every core (Arm DynamIQ Shared Unit TRM
  r3p0, section A2.2).
- On the board, every pair of the eight cores passed a cache line 100,000 times
  through a release store and an acquire load, each side reading the counter
  this way. No core read the counter below the reading the other core made
  before the handoff. The smallest margin was 3 ticks, 125 ns
  ([apps/counter-skew](../apps/counter-skew/main.c), run
  1796904871766763029-1e90496b).
- No counter erratum applies. Linux enables its counter workarounds by
  device-tree property, CPU or ACPI table, and the vendor A733 timer node names
  none.

Every core keeps its own history of its largest reading, on a cache line that
only that core writes. A caller raises its core's history to its sample with a
compare-and-swap. A failed compare-and-swap reloads the history and samples the
counter again, so a caller interrupted between its sample and its update by
another task on its core neither lowers the history nor faults. A sample below
its core's history is a backward step of the counter and permanently faults
the provider. Failure preserves the caller's output. All consumers must retain
their outstanding resources when time becomes uncertain.

The conversion to microseconds is the OS's one conversion
([include/a733_counter_time.h](../include/a733_counter_time.h)), which the
deadline clock ([runtime/deadline-a733.c](../runtime/deadline-a733.c)) also
uses. It multiplies by a constant prepared once from `CNTFRQ_EL0` and shifts.
At 24 MHz it equals the counter divided by 24 for about 500 years of counter
time. `checks/counter-time.py` compares it with the exact quotient at ten
rates. It also runs the provider with a modeled counter and core number: a
backward step on one core, a stalled caller, and eight concurrent readers.

## The copied handoff authorizes an exact controller configuration

The [startup interface](../include/a733_dma_startup.h) copies a private handoff
record before scheduling begins. It records the controller address, complete
16-channel ownership, service channel mask, evidence identity, and exact allowed
platform configuration. That configuration includes the expected clocks, CPU/MCU
routes, permitted route changes, owner, cold/adopt mode, and absolute deadline.

The boot authority must establish these conditions before approving the record:

- All earlier CPU and remote-MCU controller users are quiescent.
- FIFO producers stopped and earlier DMA transactions drained.
- DMA interrupt delivery remains masked throughout startup.
- Independent watchdog recovery is qualified for the planned accesses.

The record must refer to the corresponding board evidence. Setting its flags or
assigning a matching identity does not prove those conditions. Every earlier
controller and route writer must remain stopped while the DMA0 reservation lives.

Channel security and controller access require independent admission. The
handoff's quiet/drain/interrupt flags do not establish nonsecure permissions.
The manual's security overview conflicts with its channel reset-value table,
and neither passage authorizes nonsecure reads of `DMA_SEC_REG`. Startup keeps
that register outside its allowlist. A trusted external record must establish
controller access, selected-channel nonsecure state and descriptor/data firewall
access, including validity after reset release and exclusion of security writers
through recovery. It must not infer these facts from reset defaults or idle
registers. Physical security and access remain unqualified.

The adapter registers one bootstrap task before scheduling starts. Acquisition
requires that task, EL1 execution, the copied configuration, and the derived
shared-clock mask. It then requests one combined registry token for stable
fabric/parent clocks and exclusive DMA0 ownership. An admitted token retains its
identity through later polls and failures. The record and authority callbacks
are privileged state; they are not an application-supplied authorization scheme.

Native register access uses the existing DMA platform allowlist. Each access
occurs while the bootstrap task owns the shared register mutex. Ownership
admission occurs outside that mutex. The underlying
[platform preparation](dma-platform.md) controls reset release, gate ordering,
route changes, deadlines, and retained faults.

All startup objects, clock and lock services, bootstrap task storage, activation
callbacks, and native memory-adapter state must remain reserved and excluded
from DMA allocations. Task deletion, handle reuse, and object reinitialization
are forbidden while the service exists. Current shared mappings do not isolate
malicious privileged writers.

## Deferred service activation closes the scheduler ordering gap

`dma_service_init_deferred` creates the service and copies its activation
configuration before the scheduler starts. Clients are also bound before
scheduling. The private configuration contains the bootstrap task, a bounded
prepared-state callback, and its lifetime context. The existing
`dma_service_init` API still creates an immediately active service whose hardware
prerequisites must already hold.

While deferred activation is pending, the worker waits on a task notification.
It performs no controller polling or other device callbacks. Client sends fail
without creating tickets. The bootstrap task can therefore use FreeRTOS register
mutexes while the service remains inactive.

`dma_service_activate` authenticates the designated task before checking EL1.
An atomic claim admits one activation check. Initialization snapshots activation
metadata before writing service storage, including when the caller supplied
metadata inside that storage. The startup adapter's
`a733_dma_startup_prepared` callback compares the actual service controller and
channel mask with its private handoff, verifies token identity, and requires
completed platform preparation. It also refuses a failed clock provider, retained
shared lock authority, or an unhealthy registry. A read-only registry operation
checks the live token under its existing lock without sampling time or changing
state. Registry contention keeps activation pending. No hardware operation occurs.

| Prepared callback result | Service behavior |
| --- | --- |
| Ready | Publish active state with release ordering, then notify the worker |
| Pending | Keep the service inactive; a later bootstrap attempt may check again |
| Retained failure | Permanently prohibit activation and device access |

The worker and clients acquire the published state before accessing device state.
A notification sent before the worker starts waiting remains pending. Unauthorized
or duplicate activation does not invoke the callback. Failure preserves admitted
platform tokens; the adapter has no release, rollback, or reset path.

A production bootstrap performs this sequence:

1. Before scheduling, initialize one physical counter provider, the common clock
   registry, and the shared lock service with that provider.
2. Supply an independently approved handoff record and initialize the startup
   adapter. Prepare native DMA memory policy and protected reservations.
3. Create the privileged bootstrap task and register it with the adapter.
4. Initialize the deferred DMA service with that task and
   `a733_dma_startup_prepared`, then bind application tasks.
5. Start scheduling. The bootstrap task polls bounded platform preparation and
   activates the service only after readiness.

The production task-creation privilege hook must recognize both the registered
bootstrap task function and the private DMA service worker. All other clients
retain their existing privilege policy. Independent board recovery and validated
Device mappings remain prerequisites for the bootstrap's native accesses.

## Focused checks cover activation and retained startup failure

The [composition fixture](../checks/dma-startup.c) runs the real clock registry,
physical-counter provider, shared FreeRTOS mutex implementation, platform core,
and service on two emulated AArch64 cores. Linker wrappers model peripheral
registers; this check does not execute physical MMIO or DMA transfers.

One image runs in two bounded modes because the singleton service cannot both
activate successfully and enter permanent failure during one lifetime. Both
modes pass:

- Successful startup checks copied handoff authentication, a regression observed
  inside registry admission, mutex contention across cores, preactivation silence,
  unauthorized and duplicate activation, publication, and client OPEN/CLOSE.
- Retained failure injects a write that changes modeled hardware before reporting
  failure. The token remains held, later startup polls perform no device access,
  activation remains permanently closed, and the worker makes no device calls.

A separate focused mode checks aliased activation metadata, read-only token
observation, registry contention, and refusal after the registry or shared
register authority becomes uncertain.

The [CMake fragment](../cmake/dma-startup.cmake) is included by the central build.
The integrated `dma-startup-model` target compiles and links; component emulator
results are reused after matching source and generated-port identities.
Raw logs, commands, artifact identity, and input hashes are in
`~/.cache/sunstoneos/evidence/dma-startup-20261016/`; integration records are in
`hardware-integration-20261016d`. Physical controller handoff, counter synchronization, bus-stall
recovery, transfer completion, and microphone capture remain unqualified here.

The recorded results of the removed host checks are in [the evidence record](evidence/dma-startup.jsonl).
