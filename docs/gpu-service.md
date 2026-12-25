# FreeRTOS GPU lifecycle ownership

The GPU lifecycle service ([include/pvr_gpu_service.h](../include/pvr_gpu_service.h),
[drivers/gpu/pvr_gpu_service.c](../drivers/gpu/pvr_gpu_service.c)) owns the
PowerVR firmware lifecycle inside one privileged FreeRTOS worker task. That
worker prepares firmware memory, powers the GPU on, boots the internal MIPS
firmware processor, verifies compatibility and health, invalidates the GPU
Memory Management Unit (MMU) cache, services firmware events, coordinates live
clock changes and timeout recovery, and shuts the GPU down cleanly.

The service is linked by default into integrated A733 OS images
(`SUNSTONE_A733_OS=ON` with `SUNSTONE_GPU=ON`), where board runs have
demonstrated compute queues, offscreen graphics, live clock transitions,
timeout recovery, and orderly retirement. Standalone QEMU targets
(`gpu-service-model`, `gpu-memory-model`, `gpu-power-service-model`, and
`gpu-irq-model` in `cmake/gpu.cmake` and `cmake/gpu-irq.cmake`) and linked host
models (`checks/event-gpu.py`, `checks/event-gpu-nospin.py`,
`checks/gpu-performance.py`) test the same service code with software-modeled
hardware. [GPU status](status/gpu.md)

The [native memory adapter](gpu-memory.md) supplies address translation checks
and cache maintenance. The [interrupt integration](gpu-interrupts.md) handles
GPU Shared Peripheral Interrupt (SPI) 63, dispatching job-only completions
directly in the interrupt handler when the fast path is active and waking the
worker task whenever firmware events or lifecycle work require service. The
[event dispatcher](gpu-events.md) decodes and resolves firmware event payloads.

## Reserved resources belong to one worker

Before the FreeRTOS scheduler starts, the platform calls `pvr_gpu_service_init`
with the pinned firmware image, three firmware allocations (code, private data,
and MIPS page table), nineteen shared firmware resources, backend callbacks,
worker priority and core affinity, and a caller-supplied client table sized
with `PVR_GPU_SERVICE_TABLE_BYTES(clients)`. Initialization copies the
configuration and validates buffer sizes, CPU range disjointness, physical page
uniqueness, and 36-bit physical address bounds without touching hardware or
writing firmware buffers. The platform independently guarantees reserved RAM
ownership, CPU-to-physical mappings, firmware SHA-256 verification, and
stopped initial hardware state.

Next, the platform binds each client task slot with `pvr_gpu_service_bind`
before scheduling begins. In the OS image (`apps/os/gpu.c`), slot 0 is the
application's main task, slot 1 is the thermal/performance owner task, and
additional slots hold any admitted peer submitter tasks. Bound task handles
must remain live for the boot. Each client holds at most one pending request
ticket and one reply queue slot, and all request and reply messages are copied
by value. If `pvr_gpu_service_collect` times out, the pending ticket remains
active so the caller must collect that reply before sending another request.

Only the internal service worker receives Exception Level 1 (`EL1t`) privilege
through `pvr_gpu_service_task_privileged`. Ordinary application clients run at
`EL0`. In the integrated OS image (`SUNSTONE_A733_OS`), the worker stack is
allocated as a guarded 4,096-word stack via `os_guarded_task_stack`, while
standalone builds embed `worker_stack` directly inside `struct pvr_gpu_service`.

## Lifecycle transitions retain ownership until isolation

| Operation | Required state and behavior |
| --- | --- |
| `PVR_GPU_SERVICE_STATUS` | Any bound client reads current phase, epoch, ownership, and component error codes with zero timeout. |
| `PVR_GPU_SERVICE_OPEN` | Claims an unowned `COLD` or `STOPPED` device, increments the epoch, prepares firmware memory, enables power, and starts firmware. Reopening a stopped compute queue requires the previous owner and matching closed epoch. |
| `PVR_GPU_SERVICE_QUEUE_CREATE` | Creates the primary compute context on a `COLD` service and immediately starts the initial `OPEN` sequence. |
| `PVR_GPU_SERVICE_RENDER_OPEN` | Opens a `COLD` service in render-only mode (client slot 0) when `SUNSTONE_GPU_RENDER=ON` and no raw compute context is pending. |
| `PVR_GPU_SERVICE_QUEUE_ATTACH` / `DESTROY` | Attaches or destroys an additional independent raw compute context while the service is `READY` and idle. |
| `PVR_GPU_SERVICE_RENDER_REPLAY` | Starts a recorded-frame or Vulkan render submission on a `READY` service when `SUNSTONE_GPU_RENDER=ON`. |
| `PVR_GPU_SERVICE_PERFORMANCE` | Runs a live operating-point action (`HOLD`, `RATE`, `VOLTAGE`, `RELEASE`, or `READ`) from the pre-bound performance client slot when `PVR_GPU_PERFORMANCE` is compiled in. |
| `PVR_GPU_SERVICE_CLOSE` | Only the session owner may close an idle `READY` device. Runs firmware idle and power-off handshakes, hardware idle checks, and platform isolation to reach `STOPPED`. |
| `PVR_GPU_SERVICE_PARK` | Invokes the platform `park` callback after `STOPPED` to restore board rails and reach `PARKED` before OS shutdown. |

An `OPEN` reply confirms that the worker accepted the request, not that the
firmware is ready. The worker advances through `PUBLISHING` (when preparing a
compute queue), `ENABLING` (asynchronous power-on and identity check),
`STARTING` (MIPS boot), and `CHECKING` (compatibility, health check, and
optional catalogue-level MMU cache flush) under one absolute deadline. When
`config.executed` is set, as on the A733, the health check confirms execution
by reading the firmware's executed-command counter because the open A733 firmware
does not write a return word for the health command.

Similarly, `CLOSE` begins bounded shutdown. The worker sends the firmware
forced-idle and power-off handshakes, retires the command queue and control
worker, polls local hardware idle registers, and calls platform isolation.
Only after `STOPPED` is reached does the service release session ownership and
allow a reopen with the next epoch. Calling `pvr_gpu_service_quiesce` from the
OS shutdown supervisor seals new requests, drains or accounts for abandoned
outputs, and drives `CLOSE` and `PARK` to completion before suspending the
worker.

If a compute job misses its deadline, a Vulkan job hangs, or firmware delivers
a restart request (`REQUEST_GPU_RESTART`, event 109) or context reset (event
105), and `config.recovery_begin` is configured, the worker enters
`RECOVERING`. It seals direct submission, masks SPI 63, runs an unacknowledged
stop with full GPU soft-reset and platform power-off within
`PVR_GPU_SERVICE_RECOVERY_STOP_US` (300 ms), posts `HANG` or `RESET` records to
affected clients, increments the epoch, and restarts firmware within
`PVR_GPU_SERVICE_RECOVERY_READY_US` (1 s). Any unrecoverable preparation,
power, startup, control, clock, interrupt, or shutdown failure latches
`PVR_GPU_SERVICE_FAILED`, masks SPI 63, aborts active controllers, and retains
all ownership and backing memory with no further backend calls.

<a id="worker-pacing-measured-in-the-emulator"></a>

## Worker bursts, waits, and statistics

Before waiting for the next request, the worker executes a burst of controller
steps as long as each step changes phase or progress state and no request or
interrupt wake is queued. A burst stops after 200 µs
(`PVR_GPU_SERVICE_BURST_US`). When CPU work remains after a burst, the worker
checks the request queue without waiting and yields (`taskYIELD()`). After
1 ms of consecutive CPU-only bursts (`PVR_GPU_SERVICE_CPU_RUN_US`), it pauses
so lower-priority tasks on the same core can run. Only the fixed-size ring
writes immediately preceding a queued-path compute kick
(`pvr_compute_queue_submitting`) are exempt from that 1 ms pause.

Waiting behavior depends on whether the build uses the OS deadline backend
(`SUNSTONE_A733_OS`) or the legacy tick-based standalone port.

- **Integrated OS build (`SUNSTONE_A733_OS`).** The worker blocks on its
  FreeRTOS task notification (`ulTaskNotifyTake` or
  `sunstone_deadline_wait_until`) until a request, an interrupt, a power-domain
  row wake, the earliest in-flight job or recovery deadline, or a persisted
  hardware retry timestamp arrives. An idle `READY` service with routed
  interrupts blocks indefinitely with no periodic timer and accumulates
  `event_wakes`, `deadline_wakes`, `idle_wakes`, and `idle_wait_us` for the
  shutdown receipt. [Owner waits](designs/gpu-owner-events.md)
- **Standalone model builds.** Without `SUNSTONE_A733_OS`, the worker waits on
  its request queue using tick timeouts. It waits 1 tick during transitional
  phases or masked interrupts, up to 4 ms (`PVR_GPU_SERVICE_JOB_POLL_US`) or
  the earliest job deadline while a job is in flight, 50 ms
  (`PVR_GPU_SERVICE_IDLE_POLL_US`) when ready and idle without interrupt
  callbacks, and `portMAX_DELAY` when idle with armed interrupts or in `COLD`,
  `STOPPED`, `PARKED`, or `FAILED`.

All composed controllers sample time through one worker-owned monotonic clock
(`pvr_gpu_service_now`), which rejects any backward sample before hardware I/O.
The worker also owns a single-entry [event dispatcher](gpu-events.md) for
firmware statistics updates (`UPDATE_STATS`, event 107), applying signed
adjustments for process ID 0 to six per-session counters in `s->statistics`
that reset to zero on every `OPEN`. Other firmware events route to the render
owner, compute queues, or the platform event callback.

## Power enable can advance without blocking service requests

A platform supplies either one synchronous `enable` callback or the paired
asynchronous `power.begin` and `power.poll` callbacks (never both). With
asynchronous power enabled, as on the A733, `OPEN` enters `ENABLING` after
preparing firmware buffers. The worker calls `power.begin` once with the
absolute `OPEN` deadline and then calls `power.poll` once per worker advance.
`STATUS` requests continue to receive replies while power sequencing is in
progress, while `CLOSE` returns `BUSY` until the device reaches `READY`.
Interrupt delivery stays masked until firmware startup and health checks
finish. Any power failure or deadline expiry latches `FAILED` and retains all
partially acquired resource leases.

## Verification scope

Board runs on ports 3-1 and 3-3 exercise the full integrated OS service across
compute queues, Vulkan rendering, live operating-point changes, injected
timeout recovery, and normal and failure retirement. See
[GPU status](status/gpu.md) and [docs/evidence/gpu-owner-events.jsonl](evidence/gpu-owner-events.jsonl).

Host models in `checks/event-gpu.py`, `checks/event-gpu-nospin.py`,
`checks/event-gpu-peer.py`, `checks/os-gpu-quiesce.py`, and
`checks/gpu-performance.py` verify notification ordering, deadline races,
transport-lock contention, and quiesce behavior on linked service code.

The standalone QEMU fixtures in `cmake/gpu.cmake` and `cmake/gpu-irq.cmake`
(`gpu-service-model`, `gpu-memory-model`, `gpu-power-service-model`, and
`gpu-irq-model`, all built from [checks/pvr-gpu-service.c](../checks/pvr-gpu-service.c)
or [checks/pvr-gpu-irq.c](../checks/pvr-gpu-irq.c)) remain buildable with the
pinned firmware to test the tick-based standalone path, EL0/EL1 privilege
separation, core migration, statistics updates, guard pages, and worker pacing
counters.

```sh
cmake -S . -B ~/.cache/sunstoneos/build/qemu-virt \
  -DSUNSTONE_GPU_FIRMWARE="$HOME/.cache/sunstoneos/sources/gpu/imagination-firmware/powervr/rogue_36.56.104.183_v1.fw"
cmake --build ~/.cache/sunstoneos/build/qemu-virt --target gpu-service-model -j 8
```

Historical standalone QEMU pacing results (showing the reduction from 34 ticks
to 2 ticks from `OPEN` reply to `READY` and from 200 to 4 active ticks per 200
idle ticks when moving from per-tick polling to single-wait pacing) and removed
host check outputs are recorded in [evidence/gpu-service.jsonl](evidence/gpu-service.jsonl)
and `~/.cache/sunstoneos/evidence/gpu-service-20261016/`. Quiet-phase wake
rates and hardware WFI residency on the board remain unmeasured.

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/gpu-service.md#L243-L248)
