# NPU owners wait for publications and precise deadlines

**Status.** Implemented and host-tested in the integrated OS profile
([`checks/event-npu.py`](../../checks/event-npu.py),
[`checks/os-npu-service.py`](../../checks/os-npu-service.py)). One physical
512-frame speech recognition session passed with exact output and zero idle
deadline wakes in its outer loops
([npu-owner-events.jsonl](../evidence/npu-owner-events.jsonl)). No-work idle
wake rates and Wait-For-Interrupt (`WFI`) residency on an otherwise idle board
remain unmeasured.

The Neural Processing Unit (NPU) service worker blocks on task notifications
for Generic Interrupt Controller (GIC) interrupt 97 and client requests. When
notified, its completion pass reads and clears `+0x010` and verifies full idle
(`0x7fffffff` at `+0x004`) before publishing output visibility
([interrupt contract](npu-irq-completion.md),
[vendor sequence](../reference-backsolve-npu.md#interrupt-idle-gating-and-combined-image-paths-re-derived-2026-11-01)).
The OS image disables the idle-register completion hint (`NPU_IRQ_IDLE_HINT = 0`),
so a missing interrupt expires at the job deadline and retains all resources.

The mailbox client task (`apps/os/npu-client.c`) wakes on application requests,
thermal policy changes, and final retirement. Thermal freshness updates only
extend admission time. The bootstrap task (`apps/os/npu.c`) wakes on
power-service answers, policy changes, worker park, restart or retune commands,
and client close publications. Every owner rechecks authoritative state after
any wake, including a notification delivered before it entered the wait.

## Waits preserve completion and failure ownership

The service worker, bootstrap task, and mailbox client each register a precise
compare-timer deadline slot before device access and stay blocked or suspended
after retirement. Replies are placed in the client queue before the service
notifies the client. A synchronous client polls once without blocking, sleeps
until an absolute two-second reply limit (eight seconds in fault-injection test
images), and checks the queue again. Once an OS stop starts, `os_stop_deadline_us`
bounds every remaining wait (`apps/os/npu.c`).

A resident queue may submit its first graph load while the controller bootstrap
is still running (after `OPEN` has already replied). The worker records the
waiting task in `runtime->resident_owner` and notifies it once when bootstrap
settles into `READY` or faults, surviving an early interrupt. Case 33 in
[`checks/os-npu-service.c`](../../checks/os-npu-service.c) defers the bootstrap
interrupt until after the first load and verifies both `READY` and a bootstrap
Memory Management Unit (MMU) fault.

An idle interrupt-bound service waits indefinitely for the next request. An
active job waits until IRQ 97 or the controller deadline. Hardware states that
emit no further interrupt (GIC `RWP` propagation, full idle after a latched
event, and cancellation acknowledgment) retry on precise 50 µs compare-timer
deadlines. Deferred GIC callbacks (`mask`, `rearm`, `stop`) share a separate
10 ms elapsed budget. An expired GIC budget retains the interrupt source and
leaves the worker blocked. Arm GIC specification IHI 0069G defines the polled
`GICD_CTLR.RWP` bit ([reference index](../reference-index.md)).

Short vendor controller delays (`npu_native.c`), the three `PLL_NPU` `LOCK`
samples with 3 µs gaps and 20 µs settle (`a733_npu_startup.c`), and the 2 ms
startup settle all use the same compare-timer deadline facility under
`SUNSTONE_A733_OS`, preserving exact register and barrier ordering. The
registered [halt step](failure-return.md#the-ending) still requires client
close, worker park, IRQ retirement, and local stop because a software timeout
cannot prove that DMA or the NPU has stopped.

## Software checks count idle waits and reject tick polling

[`checks/event-npu.py`](../../checks/event-npu.py) runs the production service
worker loops with FreeRTOS and `runtime/deadline.c`. Both stay blocked for two
seconds without events, finish after one interrupt, and retain a job at a
1,237 µs deadline. A client waiting on a submitted job receives a timeout at
that deadline if no interrupt arrives. If the first cancellation register read
fails during MMU-fault recovery, the client receives the I/O fault immediately.
In both failure paths, a late interrupt leaves the job retained and emits no
second reply.

The same suite verifies that a stuck GIC callback expires at 10 ms and remains
blocked, fails a mutation that restores idle tick polling, and exercises
`npu_native.c` delays and `a733_npu_startup.c` PLL waits under early
notifications and a stopped counter. These are host scheduling and register
models and do not measure board interrupt latency or electrical timing.

The OS NPU registration record includes outer-loop wake counters
(`struct npu_service_wake_record`) for the service worker, bootstrap task, and
mailbox client. Each row reports total waits, event wakes, deadline wakes, idle
event wakes, idle deadline wakes, and accumulated idle microseconds. The client
copies these rows after local stop and before final reporting. Native vendor
delays and the resident queue producer's direct IRQ wakes sit outside these
outer-loop counters.

## Qualification remains limited to the measured profile

The host idle target is zero timer wakes per second for the ready service and
for the mailbox without policy changes, replacing legacy tick-paced polling
(1,000 wakes/s while active and 1 wake/s while ready in the service, plus up to
40 wakes/s from 25 ms bootstrap and thermal waits).

The synchronous completion budget remains 1,000 µs from IRQ 97 to client
delivery. Because the resident queue already notifies its producer directly
from the ISR, removing owner tick polling changes speech recognition throughput
very little. Physical predictions and results are recorded in
[npu-owner-events.jsonl](../evidence/npu-owner-events.jsonl). The observed
event wakes include graph loading and client requests and describe active
session waits. Zero-work board idle rates remain unmeasured.
