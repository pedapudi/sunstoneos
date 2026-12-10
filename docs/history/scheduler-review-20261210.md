# Partitioned scheduler and SMP platform review

This review covers `kernel/scheduler/`, `platform/a733-smp-cached/`, `platform/qemu-smp/`, and the non-TCP FreeRTOS patches under `patches/freertos-*.patch`. At base commit `38c1ad3a8`, the 63 code and patch files total **16,920 lines**: 8,893 in `kernel/scheduler/` (4,154 in `freertos.c`), 2,251 in `platform/a733-smp-cached/`, 508 in `platform/qemu-smp/`, and 5,268 in 17 FreeRTOS patches (plus 891 lines of linker scripts, CMake, and the TLA-style model checker in `kernel/scheduler/model/`).

## A partitioned SMP scheduler on FreeRTOS fundamentally needs ~2,700 lines of kernel code

A partitioned SMP scheduler running FreeRTOS tasks on AArch64 requires five mechanisms:

1. **Per-core ready lists and local timers (~450 lines):** per-core priority bitmap and FIFO queues, one-shot `CNTP` timer programming on non-tick cores, and per-core context switching.
2. **One mechanism for cross-core wakes and notifications (~550 lines):** lockless per-source outbox rings with spill fallback for cross-core wake hints, one atomic task-notification word with a ticket-gated slow path, and single-gate notification waits.
3. **Deadlines and time slices (~300 lines):** per-core min-heap for tick and precise waits, shared counter-epoch timebase, and equal-priority round-robin slicing.
4. **Task placement, affinity, lifetime, and control (~900 lines):** permanent handle registry with reference-counted retirement, per-task control slots for affinity/migration/suspend/delete, idle pull, and topology validation.
5. **Masking rules and FreeRTOS object-lock compatibility (~500 lines):** reschedule SGI priority bands, API-mask entry/exit, and one shared ticket-lock implementation covering global compatibility sections, per-object slot locks, administrative serialization, and priority donation.

In total, the scheduler core itself needs roughly **2,700 lines** of C and headers (plus ~2,400 lines of platform boot, MMU, admission, and IRQ glue, and ~2,500 lines of FreeRTOS port and API patches). The current tree is more than twice that size because of 2,401 lines of separate latency-diagnostic modules, ~730 lines of inline diagnostics, dead experiments, and test scaffolding in `freertos.c`, ~420 lines of duplicated lock, ticket, SGI, notification, and epilogue logic, and 2,450 lines of `#if configSS_PARTITIONED_SCHEDULER` wrappers around upstream `tasks.c`.

## Component classification accounts for all 16,920 code and patch lines at base `38c1ad3a8`

| Component | Lines | Category | Role and disposition |
| --- | ---: | --- | --- |
| `kernel/scheduler/owner.{c,h}` | 496 | Required | Per-core ready queues, lockless outbox rings, descriptor refs; keep, minor cleanup |
| `kernel/scheduler/notification.{c,h}` | 247 | Required | Atomic notification word and ticket gate; keep strongest primitives |
| `kernel/scheduler/deadline.{c,h}` | 234 | Required | Per-core min-heap and published snapshot (`published` pinned at offset 1088); keep |
| `kernel/scheduler/freertos_registry.{c,h}` | 206 | Required | Permanent handle table and retirement; keep |
| `kernel/scheduler/freertos_control.{c,h}` | 785 | Required + 30 dup | Task control slots, route epochs, suspend-all gate; collapse `consume()` epilogues, add `ss_control_route_pin_with` |
| `kernel/scheduler/bands.h` | 85 | Required | Reschedule SGI priority bands; keep |
| `kernel/scheduler/topology.c` | 157 | Required | CPU topology validation and work split; fix missing NULL checks |
| `kernel/scheduler/freertos.h` | 105 | Required | Adapter interface and object-walk macros; keep |
| `kernel/scheduler/freertos.c` — core scheduler and API | ~2,870 | Required | Partitioned FreeRTOS adapter; simplify hot paths and remove dead branches |
| `kernel/scheduler/freertos.c` — duplicated lock/ticket/notify/control paths | ~370 | Duplicated mechanism | 2 lock domains with 5 `At` wrappers and 4 exit tails, separate admin ticket lock, duplicate SGI/unmask/suspend/gate blocks; collapse |
| `kernel/scheduler/freertos.c` — active latency/owner hooks | ~210 | Diagnostic-only | `SUNSTONE_LATENCY`, `SUNSTONE_SCHED_LATENCY_TRACE`, `SUNSTONE_SCHED_PMU`, `SUNSTONE_LATENCY_CAUSE`, `SUNSTONE_OWNER_COUNTERS` (6 checked fields); compact to zero-residue macros |
| `kernel/scheduler/freertos.c` — dead experiments | ~345 | Experiment scaffolding | `SUNSTONE_OBJECT_TRACE` (~165), `SUNSTONE_PMU_ACCOUNT` (~32), `SUNSTONE_IRQ_COUNT` (~36), `ssPhases`/`ulSunstonePhase` (~48), unused `ssOwnerCounters` timing fields (~25), `SS_SERVICE_PASSES`/`SS_KERNEL_TEST_IRQ_SLOW`/`SUNSTONE_LOCK_TAS_CONTROL`/dead test hooks (~39); delete |
| `kernel/scheduler/freertos.c` — active test hooks | ~359 | Test scaffolding | `SS_KERNEL_TEST_{PERTURB,ADMIN_ENTER,IRQ_EXIT,DEADLINES}` needed by `scheduler-control-linked`; keep compiled out by default |
| `kernel/scheduler/perturb.h` | 23 | Test scaffolding | Perturbation site enum for `scheduler-control-linked`; keep |
| `kernel/scheduler/latency_cause.{c,h}` | 972 | Diagnostic-only | Wake-cause tracing required by `scheduler-cause`, `latency-cause-*`, `tick-footprint-budget`, `latency-npu`; keep |
| `kernel/scheduler/latency_trace.{c,h}` | 897 | Diagnostic-only | Scheduler trace recorder required by `scheduler-latency-trace`, `latency-control-integration`, and `patches/freertos-latency-c.patch`; keep |
| `kernel/scheduler/latency_pmu.{c,h}` | 356 | Diagnostic-only | PMU scope recorder required by `scheduler-pmu` and `latency-pmu-decoder`; keep |
| `kernel/scheduler/service_cycles.{c,h}` | 176 | Diagnostic-only | Service/drain cycle brackets required by `scheduler-cause` and `latency-cause-decoder`; keep |
| `platform/a733-smp-cached/` core (`boot.*`, `admission.c`, `platform.c`, `continue.*`, `memory.c`, `irq_table.*`, `devices.c`, `start.S`, config) | 1,985 | Required (+20 dup) | A733 cached SMP boot, MMU, admission, IRQ dispatch; isolate `diagnostic_deadline` line, deduplicate `admission.c` |
| `platform/a733-smp-cached/perf_session.{c,h}`, `diagnostic.c` | 266 | Experiment scaffolding | Multicore performance runbook measurements (off by default) and standalone cached diagnostic entrypoint; keep compiled out |
| `platform/qemu-smp/` (`platform.c`, `deadline.c`, `start.S`, config) | 508 | Required (~75 test) | QEMU SMP harness (`SS_STORM`/`SS_WAKE` test hooks); cache `core()` once in IRQ handler |
| `patches/freertos-{smp,partitioned,a733,aarch64,gpu}*.patch` | 4,652 | Required | FreeRTOS port and API patches (`freertos-smp-*.patch` are protected; `freertos-partitioned-api.patch` is 2,450 lines of `#if` API routes); keep untouched |
| `patches/freertos-{latency-*,mask-returns}.patch` | 616 | Diagnostic-only | Restore-span and mask-return instrumentation required by `latency-restore` and `latency-control-integration`; keep |

## Invariants, interfaces, and timing bounds constrain every change

- **Single-owner task state and lock ordering:** Each live task belongs to one owner core `s->owner`, which alone mutates its ready links, deadline entry, and execution state under the API mask. Global compatibility locks precede one per-object slot lock (`task` then `isr`), which precedes the leaf donation lock.
- **External callers and wire layouts:** Patched `tasks.c` includes `kernel/scheduler/freertos.c`; `queue.c`, `event_groups.c`, `stream_buffer.c`, and `timers.c` call `ssKernelObject*`, `ssKernelEvent*`, and `ssKernelPriority*`; `runtime/deadline.c` calls `ss_kernel_notify_take_until` and `ss_kernel_own_deadlines`; `apps/os/topology.c` calls `ss_cpu_topology_*`. Binary layouts pinned by host checks include `struct ss_deadline_heap` (`published` at offset 1088), 64-byte `ss_owner_inbox`/`ss_owner_outbox`/`ss_owner_descriptor`, `struct a733_smp_contract`, and the `SSTC`/`SSTR`/`SSPM`/`SSSC` trace records.
- **Timing and cache bounds:** A733 boot admission enforces a one-second startup bound and a four-second watchdog lease. QEMU yield models enforce a 200,000-instruction (200 us) wake critical path. CPU0 busy-tick data footprints must stay within `checks/tick-footprint-budget.json` (~1,268 cycles per streaming DRAM refill on A733).
- **Memory-ordering discipline:** Keep the simplest, strongest obviously-correct atomic primitive (`atomic_exchange` for waiter sets, `ss_deadline_snapshot` for deadline reads, existing `freertos_control.c` atomics). Never introduce hand-argued weaker orderings without model proof.
- **Scope exclusions:** Service-core placement belongs to another branch and is not changed here. Issue 13 (precise waits on the owner core's timer with keyed expiry completion) is already on `main`.

## Concrete defects waste lines, cache lines, and clarity

1. **Dead experiments left in `kernel/scheduler/freertos.c` (~345 lines):**
   - `freertos.c:951-1066,1083-1400`: `SUNSTONE_OBJECT_TRACE` has zero callers anywhere in the repository yet adds 116 lines of tables, 18 `SS_TR_*` sites, and five `__attribute__((noinline))` `At` wrapper functions.
   - `freertos.c:279-304` (`SUNSTONE_PMU_ACCOUNT`), `freertos.c:331-359` (`SUNSTONE_IRQ_COUNT`), `freertos.c:306-330` (`ssPhases`/`SS_PH_*`/`ulSunstonePhase`), and `freertos.c:2021-2035` (`ssOwnerClock`/`ssOwnerSpan` and unused fields 4–8 of `ssOwnerCounters`): zero checks or latency evidence use them; `runtime/irq_count.c` and `runtime/control_irq.c` already provide weak stubs.
   - `freertos.c:879-881,1791` (`SS_SERVICE_PASSES` fixed to 1), `freertos.c:2211` (`SS_KERNEL_TEST_IRQ_SLOW`), `freertos.c:59` (`SUNSTONE_LOCK_TAS_CONTROL`), `freertos.c:2326,2342` (`ss_kernel_test_event_insert`), `freertos.c:2587-2588` (`ss_kernel_test_control_prepare`), and `freertos.c:3757,3762-3770` (unreachable branches in `ssKernelCommand`) are dead.
2. **Duplicated lock, ticket, SGI, notification, control, and admission mechanisms (~420 excess lines):**
   - `freertos.c:1079-1436`: Global compatibility locks and per-object slot locks duplicate task-lock acquire/release, four identical lock-exit tails, and five `At` wrappers.
   - `freertos.c:268,667-708,3001-3009`: The admin ticket lock (`ssKernelAdminNext`/`Serving`/`Enter`/`Exit`/`TryEnter` and park-recheck) duplicates `struct ssObjectTicket`, `ssTicketAcquire`/`Release`/`TryAcquire`, and `ssObjectRepairPark`.
   - `freertos.c:360-419,2393-2427,2431-2527,2682-2727,3569-3616,3914-3944`: Duplicated SGI send logic, notification unmask tails, double-masked non-blocking notification waits, gate-checkpoint checks in `ssKernelControlDrain`, local suspend blocks in `ssKernelSuspendCurrent`, and gate identity lookups in `ssKernelSuspendAll`/`ResumeAll`.
   - `freertos_control.c:337-508`: `consume()` duplicates its unlock/PMU/trace epilogue three times.
   - `platform/a733-smp-cached/admission.c:27-57`: Resident and returning paths duplicate common timing and watchdog register checks.
3. **Cache-line waste and unnecessary work on hot paths:**
   - `platform/a733-smp-cached/platform.c:12,164,170`: `next_tick` (written by CPU0 every 1 ms) shares a 64-byte cache line with `diagnostic_deadline` (read by all eight cores on every IRQ), and `vApplicationIRQHandler` executes out-of-line `a733_smp_counter()` (`ISB; MRS cntpct_el0`) even when `diagnostic_deadline == A733_SMP_NO_DEADLINE`. Also `probe_take`/`a733_smp_pre_scheduler` (`platform.c:34-68`) divide by 24 on every spin iteration and mix an arbitrary `1000000` cap with the hardware deadline.
   - `kernel/scheduler/freertos.c:2380-2383`: `static const enum ss_notification_action actions[]` consumes a full 64-byte `.rodata` cache line on every `ssKernelNotify`.
   - `kernel/scheduler/freertos.c:425,432,898,1237,1242,2406,2417` and `freertos_control.c:145`: Passing `&ssKernelBackend` where `.barrier`/`.wait`/`.event` are `NULL` pulls `ssKernelBackend` and `ssKernelControl.backend` into wakes; unaligned `ssKernelBackend` when `configSS_BAND_SGIS == 0` straddles two lines; remote wakes read `ssKernelControl.gate_phase` and `ssKernelCPUs[c].reschedule` unnecessarily.
   - `kernel/scheduler/freertos.c:1474-1475,1535-1536,1738,1750,2114`: `ssKernelServiceOnce` and `ssKernelIRQSwitchReady` call `ssKernelNow()` (`UDIV`) even when `slice_deadline == UINT64_MAX`, call `ssKernelKeyNow()` when `deadlines.count == 0`, store `UINT64_MAX` redundantly into `slice_deadline`, and call `ssKernelLocalArm` redundantly before scheduler exits.
   - `kernel/scheduler/freertos.c:3431-3435,3475,3525`: `ssKernelIdlePulls` uses a shared global atomic and `ssKernelIdleWaiting[8]` packs all eight cores onto one cache line.
   - `kernel/scheduler/owner.c:48,65,183,188,199,228`, `kernel/scheduler/topology.c:93,101,111`, and `platform/qemu-smp/platform.c:277-328`: magic constants and four-instruction `first_bit`, missing NULL checks on `t->cpus`/`t->policy`, and repeated `core()` reads in `vApplicationIRQHandler`.

## Target rewrite shrinks the core and preserves strong ordering primitives

1. **Delete all dead experiments and unused hooks** from `kernel/scheduler/freertos.c` (~345 lines deleted). Keep active diagnostics (`SUNSTONE_SCHED_LATENCY_TRACE`, `SUNSTONE_SCHED_PMU`, `SUNSTONE_LATENCY_CAUSE`, `SUNSTONE_LATENCY`, `SUNSTONE_OWNER_COUNTERS` for the six tested fields) behind compact zero-residue macros inside `freertos.c` rather than splitting `freertos.c` into extra headers.
2. **Collapse duplicated mechanisms:** unify global/per-object lock helpers and exit tails; reuse `struct ssObjectTicket` and `ssTicketPark` for admin serialization; unify SGI senders, notification unmask, single-gate `!block` notification waits, `ssKernelControlGateCheck`, `ssKernelSuspendLocal`, `ssKernelGateIdentity`, `freertos_control.c:consume()`, and `admission.c`.
3. **Apply only obviously-correct cache-line and control-flow wins:** isolate `diagnostic_state.deadline` onto its own 64-byte line with resident skip; replace `actions[]` with inline bit-packed lookup; add `ss_control_route_pin_with` and pass `NULL` backend where architectural defaults apply; guard `gate_phase` and `reschedule` reads to local wakes; short-circuit `UINT64_MAX` slice deadlines and empty deadline heaps; unpublish CPUs 1–7 in `ss_kernel_timebase`; move idle-pull counters per core; fix `topology.c` NULL checks, `owner.c` bit scan/constants, and `qemu-smp/platform.c` `core()` caching. Keep `atomic_exchange` for all waiter sets, `ss_deadline_snapshot` in `ssKernelTick`, and existing `freertos_control.c` atomics unchanged.

## Result

Four code commits landed on `work/neon-sched-1210` above `38c1ad3a8` (`c791e324b` SMP platforms and downstream patch contexts, `1d65ad63f` control/owner/topology cleanup, `87bfc80c9` dead-experiment removal and compact trace macros, `adcb459ed` mechanism collapse and hot-path cache reductions). No service-core header was added, Issue 13 and all protected files were untouched, and no memory orderings were weakened.

### Line counts shrink by 340 lines across the reviewed scope

| Component | Before | After | Delta | Primary change |
| --- | ---: | ---: | ---: | --- |
| `kernel/scheduler/freertos.c` | 4,154 | 3,829 | -325 | Deleted dead experiments (`SUNSTONE_OBJECT_TRACE`, `SUNSTONE_PMU_ACCOUNT`, `SUNSTONE_IRQ_COUNT`, `ssPhases`, unused `ssOwnerCounters` timers, dead hooks/branches); unified locks, admin ticket, park, SGI, notify, drain, and gate helpers |
| `kernel/scheduler/freertos_control.{c,h}` | 785 | 770 | -15 | Collapsed three `consume()` epilogues; added `ss_control_route_pin_with` |
| `kernel/scheduler/` other 20 files | 3,954 | 3,954 | 0 | `owner.c` bit-scan/constants and `topology.c` NULL checks; active diagnostics kept compiled out by default |
| `platform/a733-smp-cached/` (17 files) | 2,251 | 2,256 | +5 | Isolated `diagnostic_state.deadline` line (+10); deduplicated `admission.c` (-5) |
| `platform/qemu-smp/` (6 files) | 508 | 503 | -5 | Cached `core()` once in `vApplicationIRQHandler` |
| `patches/freertos-*.patch` (17 non-TCP) | 5,268 | 5,268 | 0 | Untouched |
| **Reviewed scope total** | **16,920** | **16,580** | **-340** | **Net -332 lines across all modified code files (including 11 `apps/*/platform.patch` context updates and `checks/scheduler-control-linked.py`)** |

### Per-event hot-path costs drop without weakening atomic primitives

- **CPU0 busy-tick footprint (`tick-footprint-budget`, `latency-local-model`, 227 ticks):** `local` 18/23 data lines (`actions` 0/1, `ssKernelBackend` 0/1, `ssKernelCPUs` 2/3, `exception stack` 7/7, `code os` 66/71); `remote` 17/23 (`actions` 0/1, `ssKernelBackend` 1/2, `ssKernelControl` 1/2, `ssKernelCPUs` 3/4, `exception stack` 6/7, `code os` 55/55); `outside` 11/17 (`code os` 19/56); `scan` 4/4 (`code os` 4/5). Zero budgets exceeded.
- **Wake critical path (`scheduler-yield-qemu`):** 5,381 instructions (storm: 9,365; budget 200,000).
- **A733 IRQ and scheduler paths:** Resident IRQs skip `a733_smp_counter()` and avoid false sharing with CPU0's 1 ms `tick_state.next`; non-blocking notification waits finish in one gate hold; empty deadline heaps and `UINT64_MAX` slices skip `ssKernelNow()`/`ssKernelKeyNow()` and redundant `slice_deadline` stores; `ssKernelPublishReference` takes pins by pointer (-32 bytes IRQ stack); idle-pull counters are per-core.

### All 38 runnable checks pass on `adcb459ed`

- **Linked scheduler suite:** `scheduler-control-linked.py --positive --perturb` passed all 7 models, wake regression, 27 perturbation points, and 43 negative mutants. Two internal needles in `checks/scheduler-control-linked.py` were updated for collapsed functions (`gate-admission-object-suspend`: `ssKernelObjectSuspendOnAt` -> `ssKernelObjectSuspendOn`; `held-self-mandatory-frame`: inline block -> `ssKernelSuspendLocal(cpu, s, flags)`).
- **System and model suites:** `qemu-os-boot.py` (74/74), `tick-footprint-budget.py`, `smp-ticket-lock.py` (3,382 states, 262,144 wraps, 4 emulator runs), `latency-cause-model.py` (4 models), and `latency-control-integration.py` (busy, wrapper-order, idle) all passed.
- **Standalone host checks (26/26):** `scheduler-{bands,control-class,lock-prewait,owner,notification,deadline,registry,control,route,wake-model,topology,topology-app,pmu,cause,control-decoder,control-stop,latency-trace}`, `deadline`, `event-owner-readiness`, `latency-{cause-decoder,pmu-decoder,kit-task-creation,restore}`, `owner-wake-capture`, `admission-stop-name`, and `os-space-create`.
- **A733 OS image checks (11 rebuilt images):** `deadline-owners.py` (8 images, 3 mutants), `deadline-self-lookup.py`, `owner-static-memory.py` (`sup`, `headset`), `latency-startup.py` (baseline, bar), `os-lifetime-admission.py` (14 cases), and `latency-npu.py` (7 sub-checks) all passed. `latency-periods.py` was skipped (reads cached board evidence outside the allowed boundary); `scheduler-kernel-api-audit.py` is an importable library.

### Risks and scope left unchanged

Physical A733 runs remain needed to qualify the `diagnostic_state` cache-line split and secondary-core deadline unpublication in `ss_kernel_timebase`. Active latency diagnostics (`latency_cause`, `latency_trace`, `latency_pmu`, `service_cycles`, 2,401 lines) and `patches/freertos-*.patch` (5,268 lines) stay unchanged because existing checks, latency decoders, and FreeRTOS compatibility depend on them.
