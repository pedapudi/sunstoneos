# GPU owners wait for publications and absolute deadlines

Event-driven GPU owner waits are implemented and host-tested in the integrated
OS build (`SUNSTONE_A733_OS`). On port 3-3, one native session completed ten
open, job, and close cycles plus a peer job with exact outputs and native
retirement. The [owner evidence](../evidence/gpu-owner-events.jsonl) records
the physical scope and cumulative wait counts. A dedicated quiet-phase wake
rate, sustained repeatability, and hardware Wait-For-Interrupt (WFI) residency
remain unmeasured on the board.

The GPU service worker task owns firmware lifecycle transitions and timeout
recovery. When the service is `READY` with routed interrupts, the worker blocks
on its FreeRTOS task notification until a control request, a device interrupt,
or the earliest outstanding job deadline arrives. An idle direct compute queue
arms no periodic timer. A direct submission writes the hardware doorbell in the
calling task and notifies the worker so it can arm the hang deadline without
putting the worker on the path before the doorbell or between completion and
collection. The GPU completion interrupt acquires the hardware timeline fence
and wakes the calling task directly.

Hardware predicates such as firmware-started, compatibility readiness, power
acknowledgements, and register readbacks have no completion interrupt. The
pinned vendor driver polls them, as documented in
[GPU startup](gpu-firmware-start.md), [GPU shutdown](../gpu-stop.md), and
[GPU power](../gpu-power.md). In SunstoneOS, the startup, shutdown, and power
controllers sample each pending hardware predicate once and record an absolute
retry timestamp. The service releases its transport lock before arming its
scheduler timer, and each native memory-mapped I/O (MMIO) callback releases its
register mutex before returning, so timer waits hold neither lock. Acquiring
the register mutex inside a callback can still block while the transport lock
is held (`platform/a733/shared_locks.c`), retaining its existing ownership and
failure checks.

Unsatisfied controller predicates wait 50 µs between observations, capped by
the operation deadline. This interval matches the firmware-start reference and
is shared by the GPU `CORE6`, Phase-Locked Loop (`PLL_GPU0`), and clock-update
observations. If a retry timestamp passes while the worker is computing its
next wait, the service refreshes it after releasing the transport lock so a
short retry does not turn into a busy loop. An unrelated early notification
cannot shorten a stored observation delay.

The Clock Control Unit (CCU) reference (`ccu_common.c:47–61` at board kernel
`2ac08e8c7`) caps PLL lock polling at 100 reads, requires three consecutive
stable samples, and holds 3 µs after every sample including the last. Because
the 24 MHz system counter truncates down to whole microseconds, the native
controller keeps those counts and uses a 4 µs minimum hold (plus 21 µs for the
20 µs output-gate hold and 4 µs for each 3 µs firmware reset-release hold).
Minimum holds advance only after their stored timestamp expires and are never
shortened by early notifications. Clock-update waits keep their 100-read cap,
and every path preserves its original absolute deadline and retains resource
ownership on failure.

A healthy PLL lock sequence budgets 104 µs across two 50 µs observations and a
final 4 µs hold. Two such sequences plus their output-gate holds budget 250 µs
before MMIO and scheduler overhead. A missing lock bit budgets 100 intervals of
50 µs (5 ms plus overhead), and a missing clock update budgets 99 intervals of
50 µs (4.95 ms plus overhead). These figures are calculated scheduling budgets and do not represent board
measurements. The runtime `OPEN` and `CLOSE` wrappers keep a
1 s window (`OS_GPU_OPEN_US`), and initial context creation keeps a 3 s window.

Before the scheduler starts, the GPU service binds its wake callback to the
power-domain owner's row (`gpu.power.power.row.wake`). A power-domain wait
therefore arms only its operation deadline and wakes immediately when the
power-domain owner publishes an answer. If the answer arrives before wait
registration, the first poll observes it. Other provider, compatibility, and
firmware-control phases use a 1 ms retry cadence (`GPU_LIFECYCLE_RETRY_US`)
where no completion notification exists. Standalone builds without
`SUNSTONE_A733_OS` keep their tick-based polling waits.

## A publication sequence closes the client wake race

To prevent missed wakeups between checking a condition and blocking, every
service client reads the atomic `event_sequence` counter before testing its
completion predicate. Inside `pvr_gpu_service_wait_event`, the client records
its notification index and sets `event_waiting` under the kernel critical
section, rechecks `event_sequence`, and blocks in
`sunstone_deadline_wait_until` only when the sequence has not changed. A
publication before registration changes `event_sequence` so the caller does not
sleep, while a publication after registration leaves a task notification
pending. Disarming under the same critical section clears late notifications
before the caller enters another wait.

Service replies, lifecycle phase transitions, queue completions, and peer
collections all advance `event_sequence`. A caller waiting for `READY`,
`STOPPED`, `PARKED`, or recovery completion avoids repeated `STATUS` polling
and sends one final `STATUS` request only after the published phase reaches
its target. If `CLOSE` returns `BUSY`, the caller sets `lifecycle_waiting`,
rechecks `pvr_gpu_service_close_ready`, and waits for the next publication
within its original deadline. If no publication arrives before the deadline,
the call fails and retains outstanding ownership.

Direct compute fence waits use FreeRTOS task notification index 2, shared with
their precise timeout. Context creation registers the primary client once, and
joining registers the peer task. The application retains index 0 for its own
uses, and other OS service requests use index 1. Callers always recheck the
fence and transport-lock predicates after waking, including after a timeout.
Waiter removal and late-notification cleanup share the kernel critical section
with publication.

An OS-created trusted peer task carries no application address-space tag. Its
explicit task identity selects notification index 2 so it matches the GPU
completion interrupt. Its startup-ready publication also signals index 2 after
storing the ready flag, and a ready flag observed before registration requires
no wait.

## Failure return preserves retirement proofs

The OS shutdown quiesce callback (`gpu_quiesce_step` in `apps/os/gpu.c`) seals
admission, drains accepted fences, closes firmware, verifies native stop, parks
the platform, and suspends the worker task under one absolute quiesce deadline
(`OS_FAILURE_RETURN_US`). A deadline wake never reads a firmware timeline or
converts a missing interrupt into a completion. Instead, the existing recovery
and retained-fault paths decide the outcome, and an unretired queue prevents
the shutdown receipt from reporting clean retirement.

Versions 1 and 4 of the GPU retirement record store the constant `960000` in
their voltage field even when the GPU parked at the 600 MHz / 800 mV operating
point. The receipt decoder checks that marker to verify retirement of the
Power Management Integrated Circuit (PMIC) snapshot. To read the live DCDC4
operating voltage, query the [performance owner](../performance-modes.md) while
the GPU is active.

If a direct submitter task stops during shutdown while still holding the
transport lock, the worker waits for either unlock or the quiesce deadline.
Because the worker cannot retire a pending clock-change ticket until it holds
the transport lock, an expired clock request cannot shorten this wait. If the
quiesce deadline expires or the timer fails while the lock remains held, the
worker reports a fault and suspends while the submitter retains its queue and
outstanding fence. Physical isolation of active Direct Memory Access (DMA)
under a stalled producer remains open.

The service maintains four 64-bit telemetry counters in `struct pvr_gpu_service`.
They are `event_wakes`, `deadline_wakes`, `idle_wakes` (notifications ending an
indefinite wait with no queued request), and `idle_wait_us` (total microseconds
spent in completed indefinite waits). Clock reversal or 64-bit overflow
saturates `idle_wait_us` to `UINT64_MAX` so the telemetry is visibly invalid
without altering device retirement. The final indefinite wait interrupted by
worker suspension adds no duration.

After suspending the worker, `apps/os/gpu.c` writes those four 64-bit counters
immediately after the unchanged eight-word (64-byte) retirement proof in
`os_gpu_return_report[12]`. The proof's size word remains `64`. The runner
accepts report objects of 64 bytes (legacy images) or 96 bytes (with
telemetry) and checks malformed telemetry through its deferred error path after
DRAM and rail restoration.

The `gpu-lifecycle` application holds its initial context open for one quiet
second without submitting jobs, using precise waits and rechecking an absolute
counter target after each wake. The shutdown receipt reports cumulative
`idle_wakes` per second of `idle_wait_us` across the whole run, which measures
owner notifications instead of CPU core WFI residency.

## Host checks

Five linked host models verify the wait and shutdown software logic without
measuring board interrupt latency, electrical power, or WFI residency.

- `checks/event-gpu.py` executes linked owner and client code with modeled
  device steps, testing quiet `READY`, completed fences, exact job deadlines,
  transport-lock contention, publications before and during wait registration,
  expiry, direct fence delivery, sub-tick close deadlines, accumulated idle
  duration, and performance ownership blocking `CLOSE`.
- `checks/event-gpu-receipt.py` checks 64-byte and 96-byte retirement receipts
  and rejection of malformed proofs and telemetry.
- `checks/board-runner.py --only gpu-capture` exercises USB0 receipt capture on
  a real GPU image for both valid and malformed records.
- `checks/os-gpu-quiesce.py` tests native shutdown with modeled service replies.
- `checks/event-gpu-nospin.py` exercises the startup, shutdown, and power
  controllers with modeled registers and time, covering sample caps, early
  notifications, minimum holds, power-domain wake publications, and deadline
  failures.
- `checks/event-gpu-peer.py` exercises the untagged peer task-index selector,
  startup-ready publication, runtime deadline waits, and GPU interrupt and
  transport-unlock publishers.

Legacy diagnostic builds outside `SUNSTONE_A733_OS` keep in-call spins and
tick-based waits because their standalone platform ports do not provide the OS
deadline backend.
