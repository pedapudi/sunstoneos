# FreeRTOS NPU ownership and privileged execution

The NPU service is **implemented** and passes a two-core FreeRTOS emulator check.
Application tasks at EL0, the unprivileged execution level, send copied requests
to one preemptible driver task at EL1. That task exclusively calls the
[controller core](npu-controller.md) and its [native CPU adapter](npu-native.md).
The finite interrupt image uses this service for physically qualified
ShuffleNetV2 inference. The runtime also supplies the board and supervised OS
profiles; those application profiles retain their separate qualification limits.

The [interface](../include/npu_service.h) uses static storage and FreeRTOS queues.
The [implementation](../drivers/npu/npu_service.c) owns the controller state,
session owner, command catalogue, request tickets, and reply queues. It performs
no dynamic allocation. NPU applications select the service explicitly at build
time.

## Startup reserves one worker and a fixed command catalogue

The platform initializes the native adapter before starting the scheduler.
It then configures the service with the adapter callbacks, private MMU image,
and trusted command descriptors. Command zero is the bootstrap stream; up to
31 additional entries identify application commands. The service copies these
descriptors, while their memory and tokens remain pinned for its lifetime.

The platform creates application tasks and binds up to eight task handles to
client slots. Each slot has a command-permission mask. Handles must be unique,
remain live, and never be deleted or reused. The worker cannot register as a
client. Initialization and client binding refuse after the scheduler starts.

Commands must already have validated semantics, register permissions, relocations,
and termination. Registration does not validate arbitrary compiled-model commands.
The runtime of the native convolution application (since removed) supplied native model loading and controls
command-catalogue replacement. Platform power, clocks, reset ownership, masked
NPU interrupts, reserved RAM and the admitted recovery plan must precede OPEN.

## Requests preserve task and session ownership

`npu_service_send` identifies its caller through FreeRTOS and copies the request
into the service queue. A successful send means that the request is queued;
the eventual reply reports whether the controller accepted it. No application
pointer is passed to the worker.

Each client has one outstanding request and one private reply slot. Request
tickets increase without reuse; ticket exhaustion refuses further requests.
`npu_service_collect` accepts only the caller's pending ticket. A timeout leaves
that ticket pending and preserves the caller's output argument. The caller must
collect the reply before issuing another request.

Both APIs accept finite wait durations and refuse `portMAX_DELAY`. Queues own
the copied message data, so a caller that times out cannot leave a retained
pointer into its stack. These are task APIs and must not run from an interrupt.

| Operation | Ownership and resulting behavior |
| --- | --- |
| STATUS | Any registered client can inspect state and fault. The reply says whether that client owns the session. |
| OPEN | Claims an unowned session and starts bootstrap. Its timeout begins when the worker executes the request. |
| SUBMIT | Requires session ownership, READY state, and permission for the selected command. The request ticket identifies the resulting job. |
| CANCEL | Requires the owner and an active bootstrap or job. It starts the controller's bounded cancellation sequence. |
| REAP | Requires the owner and a completed or canceled job. It consumes one result and returns the job ticket and cancellation status. |
| CLOSE | Requires the owner and READY or DRAINED state. Only successful controller shutdown releases the session. |
| WAIT | Requires the owner and a zero timeout. The reply has the same fields as STATUS. While a bootstrap, job or cancellation is active, the worker holds the reply and sends it after the first poll or interrupt pass that finds the controller in another state, such as READY, DONE, CANCELED or a FAULT from the controller deadline. |

A held WAIT occupies a separate owner slot. Requests from other clients,
including STATUS, are still answered while it is held. Without WAIT, a client
learns of completion only by sending STATUS after its own delay, so each job
costs at least one extra tick and a STATUS round trip. With WAIT the reply is
sent within one worker poll period in the polled profile, or when the worker
handles the completion interrupt in the interrupt profile.

A bootstrap reaches READY automatically. Successful job completion remains DONE
until the owner reaps it. Cancellation requires acknowledgment and full bus idle;
reaping it enters DRAINED, which requires close before further submission.
Another task cannot cancel, reap, submit into, or close an owned session.

A controller fault retains the owner and all borrowed resources. The service
continues answering status requests but makes no further backend calls.
Reap and close cannot clear the fault. Task abandonment also retains resources.
External recovery must prove device quiescence before releasing faulted memory;
automatic fault reset and task-deletion cleanup remain unimplemented.

## Shared mode gives each client its own session

`npu_service_share`, called after initialization and before scheduling, lets
several clients use the controller at once. The deleted [session runtime](history/npu-session-runtime-20261214.md)
used it to run several models. Each bound client opens its own session: the
first OPEN boots the controller and later OPENs join it, even while the
bootstrap is still running. Sharing refuses a command table in which any
command overlaps the internal-SRAM window, because the controller would refuse
such a command only when the worker later started it.

Each member has at most one job. SUBMIT queues the job and replies at once.
After each poll or interrupt pass and after each request, the worker reaps a
finished job, records the result for its member and starts the next queued
job. It searches the client slots in round-robin order, starting after the
client it served last. While every member keeps a job queued, each member
therefore runs once before any member runs twice. A completed result stays
with its member until that member's REAP, so a member that has not yet reaped
never delays the others. The completion's cache maintenance has already run
for that job's [session group](npu-memory.md).

Replies report the member's own view of the controller:

| Member state | Reply state |
| --- | --- |
| No job; bootstrap running | BOOTING |
| No job; controller ready or running another member's job | READY |
| Job queued or running | RUNNING |
| Job finished, not yet reaped | DONE |
| Queued job canceled, not yet reaped | CANCELED |
| Session left by this CLOSE | CLOSED |
| Any member's controller fault | FAULT |

WAIT is held separately for each member, until that member's own view leaves
BOOTING or RUNNING. CANCEL removes only a job that has not started; REAP then
reports it as canceled. Canceling a started job would drain the controller for
every member, so the request is refused and the job's deadline bounds it.
CLOSE requires a member without a job and leaves the session. The last
member's CLOSE closes the controller exactly as in exclusive mode, including
the interrupt stop. A controller fault, such as an expired deadline, retains
the controller and every member's buffers; every member then receives FAULT.
Exclusive mode, the default, is unchanged.

The shared-mode check (since removed) runs three EL0 member
tasks on two QEMU cores against the actual controller, memory policy and
native cache operations, with a register model that completes one job per
credit granted by the check. It covers:

- Refusals for non-members, joining during the bootstrap and immediate replies
  to queued SUBMITs.
- The start order A, B, C, A when A resubmits while C is still queued.
- A completed result that stays unreaped while other members' jobs run.
- Refusal of CANCEL for a started job, and cancellation of a queued job that
  never reaches the device.
- Held WAITs of all three members at once.
- A member leaving and rejoining, the last member's CLOSE and a second
  bootstrap after it.
- A deadline fault reported to every member with no further register access.

Before scheduling, sharing refuses a command overlapping internal SRAM and a
second `npu_service_share` call.
no host check builds the check with the
npu-service-model flags and link line and runs it:

```sh
no host check BUILD_DIRECTORY NEW_OUTPUT_DIRECTORY --mode service-shared
```

It passed seven consecutive QEMU runs; results are under
`~/.cache/sunstoneos/build/audit-npu-runtime/evidence/service-shared/`. The
exclusive-mode and interrupt checks below still pass with the changed source.

## Runtime mode holds LOAD and SUBMIT replies

`npu_service_runtime`, called after `npu_service_share` and before scheduling,
hands job scheduling to a runtime that owns per-client slots, as in the
[NPU runtime](designs/npu-breadth.md). Members still OPEN and CLOSE as in
shared mode. LOAD (carrying a catalogue index) and SUBMIT go to the runtime's
`request` callback, which normally holds the reply; WAIT, CANCEL and REAP are
refused. The worker starts no job by itself. The runtime starts one with
`npu_service_start` once its preparation is done, which masks INTID 97 and
submits while the controller is ready; a deferred mask returns 0 and the start
is retried. `npu_service_release` sends a held reply.
`npu_service_retain` faults the controller after a runtime integrity failure.
A controller fault releases every held reply with FAULT and refuses later
requests.

Each worker pass makes interrupt progress, hands a completed job to the
runtime's `finished` callback, handles at most one request with a zero wait
and runs one runtime step through the `step` callback. While a job runs,
interrupt progress reads three configuration registers, so a pass runs it
only after a notification or idle hint, while the source is masked or its
rearm is deferred, after a tick timeout or once the job deadline has expired.
Other passes read only the timer to check the deadline. While steps remain the
worker does not block. With none left it blocks on its notification, for at
most one tick while the controller is active. Runtime mode requires the
interrupt binding: the runtime refuses activation without it. Until board
evidence qualifies INTID 97 delivery, the worker also reads the idle register
at offset `0x4`, which acknowledges nothing, after each step and after each
tick timeout while the controller is active. Full idle queues the masked
progress sequence that a notification runs, so the event register is never
read while the source is unmasked. Exclusive and shared modes are unchanged.
The runtime-mode state is a static object that `npu_service_runtime`
installs, together with the pointer through which the worker enters the
runtime loop. An image that never calls `npu_service_runtime` therefore links
neither the loop nor its state.

`checks/npu-session-runtime.c` (deleted on 2026-12-13, with no driver left) checked the mode with
the runtime; no host check runs it with
`--mode runtime`. The shared-mode, session, reserved, exclusive and interrupt
checks pass with the changed source.

## A preemptible EL1 task performs device operations

The [SMP port extension](../patches/freertos-smp-privileged.patch) changes the
initial execution level only for the service's internal worker during its
startup construction. That worker uses EL1t: privileged execution with its task
stack in `SP_EL0`. Exceptions use the separate per-core EL1 exception stacks.
The existing context-switch path preserves the execution level with the task's
other state.

Application tasks continue at EL0. The service uses normal blocking queues,
timer preemption, and core affinity. A long device operation does not hold an
entire supervisor-call handler with interrupts masked. The emulator check moves
the active worker between cores while its register patterns are live.

The port extension applies to a separate generated source copy for the service
target. Existing SMP kernel, C++ runtime, and mimus targets retain their generated
port files. Source license notices remain intact.

The current SMP mappings expose kernel data and peripherals to all tasks.
Task identity and command permissions enforce cooperative API ownership; they
do not isolate malicious tasks or memory corruption. Memory protection remains
a separate platform requirement.

## Polling advances without application requests

The worker processes at most one request between controller polls. During an
active job or cancellation, it waits at most one tick for a request before
polling again. Request traffic therefore cannot suppress completion or deadline
checks. Scheduling latency and callback execution can extend the actual interval;
the platform must assign suitable priority and CPU time.

Healthy idle sessions wake after a one-second queue wait and sample the native
counter. This maintains the counter extension during long periods without NPU
requests. Faulted sessions stop this sampling and all other backend callbacks.

The controller requires completion or cancellation acknowledgment and full idle
before output synchronization. Software polling cannot recover a synchronous bus
stall. Independently qualified watchdog recovery remains a physical prerequisite.

## Focused integration evidence

The [emulator check](../checks/npu-service.c) connects the real service, controller,
MMU builder, memory policy, and native CPU operations to a software NPU register
model. A fixture-only supervisor call reports the caller's saved execution level.
No NPU command stream runs on physical or emulated accelerator hardware.

The final check passed:

- Two EL0 clients, one EL1t worker, and refusal of an unregistered task.
- A worker yield and cross-core migration preserving `x0`–`x30`, stack position,
  `q0`–`q31`, condition flags, floating-point control, and floating-point status.
- Copied requests, deterministic reply timeout, preserved pending tickets,
  rejection of another request while a reply is pending, and single consumption.
- Session ownership, per-client command permissions, close/reopen, and transfer
  of session ownership between clients.
- Completion after event and bus idle without a client poll, cancellation
  acknowledgment before idle, output guards, and required close after cancellation.
- Idle counter maintenance, autonomous job expiry, retained owner and memory,
  and no register or clock callbacks after the retained fault.
- WAIT: refusal for a non-owner and a nonzero timeout, a READY reply after
  bootstrap, one held DONE reply carrying the job ticket while another client
  still receives STATUS replies, and a FAULT reply when the job deadline
  expires. The interrupt check also uses WAIT for bootstrap and both jobs with
  the worker on core 1, and for the missing-notification deadline case.

The initial integration run passed. Review added idle counter maintenance and
an explicit one-second idle case. That case exposed a fixture startup deadline
that expired before the deliberate idle interval ended. The corrected fixture
allows two seconds for those startup waits; driver deadlines are unchanged.
One final integration run passed within the ten-second host limit.

Unchanged controller, memory-policy, native-adapter, DMA, and mimus checks were
not repeated. No physical device request occurred. QEMU does not establish
physical cache coherence, interconnect behavior, interrupt latency, performance,
or NPU numerical correctness. Broader interrupt-nesting and physical multicore
qualification remain outstanding.

Local results, the failed fixture, final artifacts, and input identities are under
`~/.cache/sunstoneos/evidence/npu-service-20261016/`.
The final ELF has SHA-256
`55323616f8c91cb26b77b8b105df3a37de9ce5a01774f35f2eaf1b22a2bc8575`.
It contains 52,488 bytes of code/constants and 1,834,032 bytes of BSS and reserved
stacks, with no initialized data. That ELF predates shared mode. The service
object now occupies 36,920 bytes, including its 32 KiB task stack, eight
64-byte shared-mode member records and the runtime-mode pointer. The native adapter and fixture command/table
buffers are separate. Physical stack usage and latency remain unmeasured.

Reproduce after relevant inputs change, using the [configured toolchain](build.md):

```sh
cmake -S . -B ~/.cache/sunstoneos/build/qemu-virt
cmake --build ~/.cache/sunstoneos/build/qemu-virt --target npu-service-model
timeout 10s ~/.cache/sunstoneos/host/usr/bin/qemu-system-aarch64 \
  -machine virt,gic-version=3,secure=off,virtualization=off \
  -cpu cortex-a55 -smp 2 -m 128M -nographic -monitor none \
  -semihosting-config enable=on,target=native \
  -kernel ~/.cache/sunstoneos/build/qemu-virt/npu-service-model.elf
```

The emulator must exit with status zero and print `PASS NPU service:`.

## Optional interrupt service preserves one event owner

The finite single-core interrupt profile binds copied private callbacks before
scheduling through `npu_service_bind_irq`. The existing unbound service remains
polled. The binding and worker remain pinned. CLOSE is terminal unless the
single-client consumer explicitly enables the
[normal restart handshake](npu-startup.md#normal-restart-within-one-powered-lifetime).
Requests and replies retain their existing layout.

The callbacks run in the worker task and must act on the CPU that receives
interrupt 97. The caller therefore passes the affinity mask of that one CPU,
and binding is refused unless the worker was created pinned to exactly that
CPU. The single-core finite binding passes CPU0. The board runtime and OS
profile route the interrupt and worker to CPU1 through their platform
installers and callback configuration.

The platform ISR masks interrupt 97 and calls
`npu_service_irq_notify_from_isr`. This latches an event notification or a sticky
mask failure and wakes the worker. The ISR performs no NPU register read, output
copy or cache operation. Pre-binding delivery is a retained platform failure.

The worker alone reads the destructive event register. Ordinary deadline and
idle checks do not consume an unnotified event. A successful completion still
requires the completion event without error bits, full idle and output
synchronization.
The service counts only successful notified bootstrap and job completions; the
finite client requires three, covering bootstrap and both inference jobs. Missing
notifications expire with all borrowed memory retained. Cancellation progresses
through its existing bounded request/acknowledgment/idle protocol without requiring
an interrupt.

The callback contract is specific to this source and consumer:

| Callback | Invocation and completion condition |
| --- | --- |
| `mask` | Before OPEN, SUBMIT, CANCEL, CLOSE or notified event service when not already masked. Success proves disable propagation and no active handler. |
| `rearm` | Only for an active bootstrap/job with no latched completion. The worker checks pending notifications and invokes rearm inside one kernel critical section. Pending state is never cleared by rearm. |
| `stop` | Only after successful controller CLOSE has disabled device events and proved full idle. Success proves the owned source disabled, inactive and pending clear. |

Each callback returns 1 for completion, 0 for deferred progress or -1 for a
retained fault. Deferred work resumes after a worker notification or one tick.
Each callback has its own deadline, starting with its first deferred result.
The budget is `pdMS_TO_TICKS(10) + 1` ticks; the extra tick covers the initial
tick phase. Expiry retains the service on the next worker pass, before another
callback invocation. A retained callback is never retried. Notifications
arriving before rearm remain latched for service. Client queue insertion also wakes the worker,
and request traffic cannot suppress deadline checks.

CLOSE remains a worker-owned pending request while mask or stop is deferred. The
service publishes its stopped receipt and releases the session owner only after
stop succeeds. A failure keeps the owner and buffers retained. Controller faults
allow status replies while interrupt masking is pending within that same
budget; they permit no further NPU register or cache access. A late interrupt
revokes the stopped receipt and latches failure. The finite application requires that receipt before suspending
workers and again before normal return.

Focused checks use the real FreeRTOS service, controller, native memory policy
and cache adapter with modeled register effects and IRQ notifications. They
cover pending notification during rearm, three completions and output acquisition,
deferred mask/stop, missing IRQ deadlines, mask/rearm/device/stop failures,
diagnostic replies after a deferred-mask timeout and cancellation without an
event IRQ. They also refuse binding with a route of no CPU, two CPUs or a CPU
other than the worker's, and complete bootstrap plus two jobs with the worker
and the modeled route both on core 1. Changed controller cases also pass address/undefined-behavior
sanitizers. Results and exact inputs reside under
`~/.cache/sunstoneos/evidence/npu-interrupt-service-20261019/`.
The finite image subsequently qualified interrupt completion and matching
ShuffleNetV2 outputs on port 3-3 at 852 MHz. Startup took 4.0 ms and end-to-end
inference about 3.3 ms (`board-session-20261025-15/port-3-3`). These successful
runs do not qualify injected interrupt faults or recovery.

### Pending interrupt callbacks have a service deadline

The deadline prevents a stuck interrupt-controller write or active-handler bit
from holding OPEN or CLOSE forever. The controller's job deadline cannot cover
these waits: OPEN has not started its bootstrap, and CLOSE has already stopped
the controller. A successful mask also ends any interrupted rearm wait, so a
later job starts with a fresh rearm budget.

This is an availability policy, not a hardware completion guarantee. Expiry
latches `A733_NPU_IRQ`, retains the existing session ownership and all resources,
and prevents further interrupt-adapter calls. An OPEN refused before acquiring
a session leaves that session unowned. A CLOSE failure preserves its owner and
withholds the stopped receipt and runtime CLOSE notification. The scheduler
must continue running for any worker deadline to advance.

The scheduler tick bounds the wait independently of the backend microsecond
clock. Unsigned tick subtraction handles counter wrap. The successful immediate
callback path adds no time read, register access, barrier, copy or wake-up.
Each pending retry adds one tick read before the callback. The first pending
result adds one tick read after the callback. The ordinary one-tick retry
interval remains unchanged.

The focused FreeRTOS model covers permanent pending mask before OPEN, pending
rearm, and pending CLOSE in ordinary, shared and runtime services. Each faults
without releasing an existing owner or issuing further adapter calls. A constant
backend clock still permits mask expiry. Transient rearm waits in successive
jobs and deferred CLOSE in all three service modes complete normally. A
notification during pending rearm ends that wait through successful masking;
a later job receives a fresh deadline.
Evidence is in `~/.cache/sunstoneos/evidence/resume-npu-lifecycle-1025/` and its
`runtime-setup-corrected/` and `rearm-notification/` subdirectories. The runtime
fixture enables shared mode before runtime mode; earlier passing cases are
preserved with their original image hashes.
The model exercises real task scheduling, controller and memory ownership with
simulated device events. Physical interrupt-drain failure, fault recovery,
thermal response and in-place restart remain unqualified.
