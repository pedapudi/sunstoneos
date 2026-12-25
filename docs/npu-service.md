# FreeRTOS NPU ownership and privileged execution

The integrated OS runs the application and Neural Processing Unit (NPU)
service at EL1. For synchronous calls the application sends copied requests
to a FreeRTOS driver task. That task owns the [controller](npu-controller.md)
and its [CPU adapter](npu-native.md). It also sets up and tears down the
resident queue. While that queue runs, its [interrupt handler](../drivers/npu/npu_runtime_queue.c)
reads the event register. Reading clears events, so a second reader could
lose a completion.

The [interface](../include/npu_service.h) and
[implementation](../drivers/npu/npu_service.c) manage the controller state,
client slots, permission bitmaps, ticket counters, reply queues, interrupt
binding, runtime hooks, restart handshakes, and direct-queue handoff without
dynamic heap allocation.

## Startup reserves one worker and caller-sized tables

Before initializing the service, the caller supplies private 8-byte-aligned
table memory through `npu_service_tables(service, clients, commands, memory, bytes)`,
sized by `npu_service_tables_bytes(clients, commands)`. There is no hard cap on
client count or command count. Command `0` is always the bootstrap stream, and
entries `1` through `commands - 1` hold trusted application command
descriptors. In the OS image, the bootstrap task allocates these tables from
kernel-private ledger chunks when an application calls `ss_npu_open`
([`apps/os/npu.c`](../apps/os/npu.c)).

Construction calls (`npu_service_tables`, `npu_service_init` or
`npu_service_init_deferred`, `npu_service_bind` or `npu_service_bind_range`,
`npu_service_share`, `npu_service_runtime`, `npu_service_bind_irq`,
`npu_service_restart_enable`, and `npu_service_observe`) run while no NPU task
can execute (either before the FreeRTOS scheduler starts or inside the single
constructor task guarded by `npu_constructing()`).

- **Client binding.** `npu_service_bind` binds a unique live `TaskHandle_t` to
  a client slot with a 32-bit command mask. `npu_service_bind_range` binds a
  client to an arbitrary contiguous range of command indices (excluding
  command `0`). The worker task cannot register as a client.
- **Deferred activation.** `npu_service_init_deferred` leaves the worker idle
  until the designated bootstrap task calls `npu_service_activate`. Activation
  invokes the `prepared` callback once to verify the backend, MMU image, and
  command descriptors against independent startup state before waking the
  worker.
- **Signals.** `struct npu_service_signals` holds atomic status words
  (`irq_pending`, `irq_stopped`, `runtime_parked`, `runtime_failed`,
  `irq_mask_lost`). The OS places this struct in image memory readable by the
  application's retirement wait (`ss_finish`) while keeping the rest of
  `struct npu_service` in EL1-private memory.

## Requests preserve task and session ownership

`npu_service_send` and `npu_service_send_until` (for deadline-bounded runtime
`SUBMIT` requests) identify the caller through FreeRTOS and copy the request
into the service queue. No application pointer crosses into the worker. Each
client may have at most one pending request ticket, tickets increase
monotonically without reuse, and `npu_service_collect` accepts only the
caller's active ticket. Both APIs require finite FreeRTOS tick waits and refuse
`portMAX_DELAY` so a timed-out caller never leaves a dangling stack pointer.

| Operation | Ownership and resulting behavior |
| --- | --- |
| `NPU_SERVICE_STATUS` | Any bound client inspects controller state and fault status and learns whether it owns the session |
| `NPU_SERVICE_OPEN` | Claims an unowned session (or joins a shared session) and starts the controller bootstrap stream |
| `NPU_SERVICE_SUBMIT` | Requires session ownership, `READY` state, and command permission, returning a job ticket |
| `NPU_SERVICE_CANCEL` | Requires ownership and an active bootstrap or job, starting the controller's bounded cancellation pulse |
| `NPU_SERVICE_REAP` | Consumes one `DONE` or `CANCELED` result and returns its job ticket and cancellation flag |
| `NPU_SERVICE_CLOSE` | Requires ownership and `READY` or `DRAINED` state, closing the controller and retiring the IRQ route |
| `NPU_SERVICE_WAIT` | Owner-only zero-timeout wait whose reply the worker holds until the active bootstrap, job, or cancellation leaves its running state |
| `NPU_SERVICE_LOAD` | Runtime mode only, carrying a model catalogue index to load into the client's slot |

A held `WAIT` occupies a dedicated per-owner slot and never blocks `STATUS` or
other clients' requests. A controller fault retains the session owner and all
borrowed buffers, answering diagnostic `STATUS` queries while refusing further
hardware callbacks (except recoverable Memory Management Unit (MMU) exceptions
in runtime mode).

## Shared mode gives each client its own session

Calling `npu_service_share` after initialization lets multiple bound clients
share one controller. The first `OPEN` boots the controller and later `OPEN`
calls join it. Each member may keep one job in flight. `SUBMIT` queues the job
and replies immediately, while the worker dispatches queued jobs one at a time
in round-robin order starting after the last served client. Completed results
stay in the member's slot until `REAP`, so one slow reaper never stalls other
members. Cache maintenance is isolated per client through
[memory session groups](npu-memory.md#session-groups-isolate-per-job-cache-invalidation).

| Member state | Reported reply state |
| --- | --- |
| No job while bootstrap runs | `BOOTING` |
| No job while controller is ready or running another member | `READY` |
| Job queued or running on hardware | `RUNNING` |
| Finished job awaiting `REAP` | `DONE` |
| Queued job canceled before hardware start, awaiting `REAP` | `CANCELED` |
| Session exited via `CLOSE` | `CLOSED` |
| Any terminal controller fault | `FAULT` |

`CANCEL` removes only a queued job that has not started on hardware. `CLOSE`
leaves the shared session, and the last member's `CLOSE` closes the controller
and retires the interrupt route.

## Runtime mode, thermal stop, MMU recovery, and direct queue handoff

Calling `npu_service_runtime` after `npu_service_share` delegates `LOAD` and
`SUBMIT` scheduling to the NPU runtime (`drivers/npu/a733_npu_runtime.c`). The
runtime's `request` hook holds replies while preparing slots, starts hardware
jobs via `npu_service_start`, completes them via `finished`, and releases held
replies via `npu_service_release`.

Runtime mode adds four capabilities used by the OS image.

- **Bounded submission and thermal STOP.** `npu_service_send_until` bounds
  when a runtime `SUBMIT` may start. `npu_service_runtime_stop` publishes a
  terminal thermal cutoff (`stop_by_us`) and wakes the worker to refuse new
  bounded submissions and drain or cancel the active job before the cutoff
  (`NPU_SERVICE_EXPIRED` or `NPU_SERVICE_CANCELED`).
- **Recoverable MMU exceptions.** When an application job raises event bit 30
  (`A733_NPU_MMU`), the runtime records MMU status (`+0x384`), faulting device
  address (`+0x380`), and progress marks (`enum npu_service_mark`), runs
  `a733_npu_recover` to reset and re-bootstrap the controller, and replies with
  `NPU_SERVICE_JOB_FAULT` so subsequent jobs can run on the healthy session.
- **Resident-queue direct handoff.** When an application opens a resident queue
  (`in_flight > 1`), the runtime installs `struct npu_service_direct` on the
  routed core with local interrupts masked, handing IRQ 97 and job MMIO to
  [`npu_runtime_queue.c`](../drivers/npu/npu_runtime_queue.c) while the service
  worker parks until `CLOSE`. If a queue open arrives while bootstrap is still
  in progress, `runtime->resident_owner` wakes the waiting task once bootstrap
  settles.
- **Synchronous local restart.** For single-client synchronous mode,
  `npu_service_restart_enable`, `npu_service_restart_prepare`,
  `npu_service_restart_resume`, and `npu_service_restart_retain` park the
  worker after `CLOSE` and resume it after `a733_npu_startup_restart`, keeping
  the worker task, queues, ticket counters, and page tables intact
  ([lifecycle design](designs/npu-lifecycle.md)).

The runtime-mode state and loop live behind a function pointer installed by
`npu_service_runtime`, so targets that never call it link neither.

## A preemptible EL1 task performs device operations

The [SMP port patch](../patches/freertos-smp-privileged.patch) grants EL1t
privilege (privileged execution using `SP_EL0` as task stack) only to the
service worker during construction via `npu_service_task_privileged`.
Application tasks remain at EL0 (or trusted EL1 in the OS image's shared
address space). The worker stays preemptible and uses ordinary FreeRTOS queues
and task notifications.

## Optional interrupt service preserves one event owner

`npu_service_bind_irq(service, ops, cookie, route)` binds Generic Interrupt
Controller (GIC) Shared Peripheral Interrupt (SPI) 65 (INTID 97) to the
service. Because the `mask`, `rearm`, and `stop` callbacks run inside the
worker task and operate on the routed CPU, binding requires the worker's
affinity mask to match the single CPU specified in `route` (core 1 by default
in the OS image, or core 0 in `SUNSTONE_LATENCY_NPU` builds).

In synchronous mode, the Interrupt Service Routine (ISR) in
[`platform/a733/npu_irq.c`](../platform/a733/npu_irq.c) masks INTID 97 at the
GIC distributor and calls `npu_service_irq_notify_from_isr` without reading any
NPU register. Only the worker reads the destructive event register `+0x10`.
In direct-queue mode, the ISR dispatches directly to `direct->irq` while
leaving the level-sensitive SPI enabled, masking it only on error and latching
`irq_mask_lost` if the GIC refuses the mask.

| Callback | Invocation and completion condition |
| --- | --- |
| `mask` | Invoked before `OPEN`, `SUBMIT`, `CANCEL`, `CLOSE`, or event service when unmasked. Return `1` proves disable propagation and no active handler |
| `rearm` | Invoked inside a kernel critical section for an active bootstrap or job when no notification is pending. Never clears pending state |
| `stop` | Invoked only after controller `CLOSE` disables device events and proves full idle. Return `1` proves the GIC source disabled, inactive, and pending clear |

Each callback returns `1` on completion, `0` when deferred, or `-1` on a
retained fault. Under `SUNSTONE_A733_OS`, the worker uses precise compare-timer
deadlines (`sunstone_deadline_wait_until`) for idle waits, active job
deadlines, and 50 µs GIC/idle retries ([owner events](designs/npu-owner-events.md)).
In standalone QEMU models without the OS deadline runtime, the worker polls at
most once per tick while active and samples the counter every 1 s while idle.

### Pending interrupt callbacks have a service deadline

A deferred `mask`, `rearm`, or `stop` callback has a 10 ms budget (measured by
absolute compare deadline in `SUNSTONE_A733_OS` builds, or
`pdMS_TO_TICKS(10) + 1` ticks in standalone builds) from its first deferred
return. This prevents a stalled GIC distributor write (`GICD_CTLR.RWP`) or
active-handler bit from wedging `OPEN` or `CLOSE` indefinitely.

Expiry latches `A733_NPU_IRQ`, retains session ownership and all buffers, and
stops further interrupt-adapter calls. If `mask` or a failed `rearm` cannot
prove the GIC line disabled, `npu_service_irq_mask_lost` sets `irq_mask_lost`
so the OS fails the boot immediately when an interrupt cannot be masked. A
successful `mask` resets any interrupted `rearm` wait so the next job receives
a fresh budget.

## Focused validation and QEMU reproduction

- **Two-core QEMU service models.** [`checks/npu-service.c`](../checks/npu-service.c)
  (`npu-service-model`) and [`checks/npu-interrupt-service.c`](../checks/npu-interrupt-service.c)
  (`npu-service-irq-model`) test EL0 clients, the preemptible EL1t worker,
  cross-core migration preserving general and floating-point registers,
  session ownership, `WAIT`, cancellation, idle counter sampling, and
  interrupt binding with deferred callbacks.
- **Host OS service and event checks.**
  [`checks/os-npu-service.py`](../checks/os-npu-service.py) tests dynamic
  tables up to 400 graphs, queue handoff, synchronous 20-cycle restart, and
  thermal refusal. [`checks/event-npu.py`](../checks/event-npu.py) tests
  compare-timer idle waits, missing-IRQ timeout, MMU recovery failure, and
  10 ms GIC callback expiry.

Reproduce the two-core QEMU service check after configuring a build as
described in [build.md](build.md).

```sh
cmake --build ~/.cache/sunstoneos/build/qemu-virt --target npu-service-model
timeout 10s ~/.cache/sunstoneos/host/usr/bin/qemu-system-aarch64 \
  -machine virt,gic-version=3,secure=off,virtualization=off \
  -cpu cortex-a55 -smp 2 -m 128M -nographic -monitor none \
  -semihosting-config enable=on,target=native \
  -kernel ~/.cache/sunstoneos/build/qemu-virt/npu-service-model.elf
```

The emulator exits with status 0 and prints `PASS NPU service:`. Board
qualification of interrupt completion, MMU recovery, and synchronous restart is
recorded in [NPU status](status/npu.md).

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/npu-service.md#L269-L274)
