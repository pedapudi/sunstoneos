# Partitioned scheduler integration

**Status: implemented.**

The A733 SMP images build the partitioned FreeRTOS fork. Each CPU owns its
ready queues and deadline heap. Remote operations publish a command and
signal the owner with a software-generated interrupt. A blocked task's
deadline travels with it if its affinity changes. An idle core can pull a queued task
whose mask permits the move. Each task runs on one core at a time.
Multiple workers can run in parallel with the same mask. Default masks
normally give OS tasks CPU0 and application tasks CPUs 1–5. Explicit
masks can include CPUs 6 and 7 (Cortex-A76). The scheduler does not use
capacity weights to place tasks. [Application examples](../application-guide.md#tasks-run-on-the-cores-the-application-selects) ·
[Build selection](../../cmake/scheduler-partitioned.cmake) ·
[End-to-end scheduling](../designs/scheduler-dispatch.md) ·
[CPU queues](../designs/scheduler-partitioned.md) · [Timing budgets](latency.md) ·
[CPU topology](cpu-topology.md)

Native OS images default to one-shot PPI30 timers on all eight cores.
A local compare serves the earliest deadline or due time slice. The
CPU0 idle path also checks for pending task retirement and reconciles
the hardware timer before sleeping. Control-interrupt profiles reserve
PPI30 on CPUs 1–7 and retain periodic release from CPU0. Selected
measurement builds also keep CPU0 periodic. [Native OS build selection](../../cmake/sunstone-os-core.cmake) ·
[Scheduler implementation](../../kernel/scheduler/freertos.c)

On the native counter clock, `xTaskCatchUpTicks()` services overdue local
deadlines without adding elapsed time twice. The [two-core check](../../checks/scheduler-idle-timer-qemu.c)
covers a missed alarm and rollover of the low 32 bits. The periodic
clock still advances by the supplied tick count.

Tick waits and precise waits share the owner's deadline heap when the
counter time base is available. Tick waits use the counter at their
tick boundary, and precise waits use the requested counter deadline.
Expiry checks the wait generation and arbitrates with notification
delivery under the notification lock. A timeout that wins stores the
result before making the task ready, so the resumed task returns without
masking interrupts again. A later notification remains pending for the
next wait. Registered service waits retain a CPU0 timer fallback without
a local timer, while unregistered task waits fall back to a tick timeout.
Callers recheck the device condition after either result. [Deadline API](../../include/sunstone_deadline.h) ·
[Deadline runtime](../../runtime/deadline.c) · [Scheduler implementation](../../kernel/scheduler/freertos.c)

The [owner count check](../../checks/deadline-owners.py) compares linked
task creations with the allocated deadline slots. Registration stores the
[notification index](../notifications.md) in the slot. The [linked wait
check](../../checks/event-gpu-peer.py) verifies application and service
indices on both timer paths.

The linked QEMU wait cases exercise notification races at expiry,
migration, suspension, abort and deletion. Negative controls verify
that the cases catch stale expiry results, a second interrupt mask on
timeout return and a precise wait routed through CPU0.
[Precise-wait cases](../../checks/scheduler-precise-qemu.c) ·
[Linked negative controls](../../checks/scheduler-control-linked.py)

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| Per-core queues, remote wake, notifications, migration and task descriptors | board-demonstrated | Five 25 s soaks at 10 kHz returned with exact recognition output | `scheduler-owner-exit-guard-validation` in the [scheduler board records](../evidence/scheduler.jsonl) |
| Idle pull | board-demonstrated | Three 25 s runs on port 3-3 started 6,722, 3,939 and 6,266 transfers | [Scheduler records](../evidence/scheduler.jsonl) `1793617020998598953-a6ecdfc1`, `1793617131735748473-bef01b84`, `1793617277487733781-666ca5a4` |
| Control interrupt above the kernel API mask | board-demonstrated | At 10 kHz, wake maximum 3.6 µs and p99.99 3.0 µs over 1,254,587 periods. Maximum jitter 3.4 µs. The workload ran Mimus without the four-core memory streaming fixture | `scheduler-owner-exit-guard-validation`, `scheduler-robot-target-results` in the [scheduler board records](../evidence/scheduler.jsonl) |
| Task wake in the control interrupt diagnostic | board-demonstrated, target missed | At 1, 2 and 4 kHz, maxima of 23.5–31.5 µs and p99.99 of 19.7–24.5 µs | `scheduler-long-runs-kernel-verdict`, `scheduler-task-path-wake-tail` in the [scheduler board records](../evidence/scheduler.jsonl) |
| Boot-time task reporting and interrupt encodings | host-checked | Boot reporting uses registered task state and priority. Linked checks reject regressions in boot reporting and interrupt encoding | [QEMU and linked checks](../../checks/scheduler-control-linked.py) |
| Owner-local precise waits and notification timeouts | host-checked and board-demonstrated | Each of two comparisons met the 1 µs maximum-wake allowance on CPUs 1–4, 6 and 7 | [Timing conditions and results](latency.md#precise-waits-and-notification-timeouts) |
| Notification lock release during wake and timeout | host-checked | One AArch64 atomic add commits the payload and drops the registration. The eight-thread test preserves all 80,000 increments. Board timing remains open. | [Host and instruction checks](../../checks/scheduler-notification.py) |
| One-shot service, idle entry and deadline recovery | host-checked | QEMU exercises a due, unarmed or out-of-sync timer and runnable work published before idle | [QEMU fixture](../../checks/scheduler-idle-timer-qemu.c) · [Linked negative controls](../../checks/scheduler-control-linked.py) |
| Application-declared real-time cores | host-checked and board-demonstrated | The declared-core fixture kept streams on CPUs 2–5 and recorded maxima of 7.2 µs on CPU1 and 6.4 µs on CPUs 6–7 | [Admission and board comparison](../designs/scheduler-realtime.md#declaration-admission-and-placement) |
| Wake and publication models | host-tested | Finite abstractions | [design](../designs/scheduler-partitioned.md#validation-exercises-ownership-transitions-and-hardware-completion) |
| Diagnostic exclusion from production | host-tested | Default production OS and mimus builds contain no latency recorder, scheduler trace, scheduler PMU capture or restore-span implementation | `scheduler-production-measurement-exclusion`; [audit record](../evidence/scheduler-latency-measurement.jsonl) |

## Known limits

- With `top` on CPU0, four unpaced streams on CPUs 4–7, unpartitioned
  L3 and IRQ FP saves enabled, three interleaved timer comparisons had
  consecutive samples on all cores. CPU0 one-shot kept all seven secondary
  maxima within the 1 µs allowance and reduced quiet timer interrupts from
  100 to 11–13 per 100 ms. [Timer measurements](latency.md#cpu0-one-shot-timer-wakes)
- Idle pull scans at most eight queued tasks per priority. Eligible work
  can remain queued while another core is idle. The cost of missed pulls
  remains unmeasured. [Selection code](../../kernel/scheduler/freertos.c)
- CPU0 one-shot operation is enabled in production. The quiet interval
  measures scheduler accounting. Hardware idle residency and sustained
  wake timing need separate measurements.
- Above-mask control interrupt measurements occupy PPI30 on secondary
  cores. Qualifying control jitter alongside local scheduler timers
  requires a diagnostic that keeps those timers available.

## Per-object locks

Queues, event groups and stream buffers use hashed task-side and
interrupt-side locks. Independent hash slots can progress concurrently.
Scheduler compatibility sections retain global exclusion.
[Lock status](scheduler-locks.md) ·
[Locking design](../designs/scheduler-partitioned.md#sections-that-keep-the-global-locks)

## Open work

1. Measure hardware idle residency and sustained CPU0 wake timing.
   Separate USB0 interrupt time from scheduler work during long wakes.
2. Measure masked work through the full owner dispatch and restore path
   against the 25 µs budget. The sixteen-record maintenance limit bounds
   work per pass. The complete elapsed time remains unqualified.
3. Measure the 10 µs p99.99 task wake target under representative CPU,
   device and service loads. Characterize above-mask control jitter with
   memory streaming and collect long runs at 1–8 kHz. Keep the measured
   control interrupt and task deadlines separate. For a loop that waits
   on an owner request, include queued work ahead of that request in the
   response time. [Priority lending limits](../designs/scheduler-realtime.md#an-owner-serves-at-its-callers-priority)
4. Measure a pinned control task alongside the intended camera and lidar
   loads. Start with the same pinned control task and the existing bulk
   stream fixture. Measure every release through completion, including
   load steps. Compare placement with and without the L3 split before
   spending ways on the control loop. The synthetic comparison changed
   the quiet-core maxima by less than 1 µs with partitioning and reduced
   bulk stream throughput by about 4%. Capacity-based placement and
   EDF/CBS scheduling remain open.
   [Placement comparison](../designs/scheduler-realtime.md#board-measurement)

## Evidence

Board results are records in `docs/evidence/scheduler.jsonl` (runs and their summaries); host results and unrun predictions of the design are in `docs/evidence/scheduler-partitioned.jsonl` and `docs/evidence/scheduler-realtime.jsonl`.
