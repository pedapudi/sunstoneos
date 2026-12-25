# Bounded GPU replies in supervised recognition

The bounded caller wait rules for GPU lifecycle operations are implemented in
[apps/os/gpu.c](../../apps/os/gpu.c) and [apps/os/gpu-runtime.h](../../apps/os/gpu-runtime.h),
and host-tested with modeled service replies and admission checks in
[gpu-recognition-wait.jsonl](../evidence/gpu-recognition-wait.jsonl). Physical
board execution of supervised fault-retention waits, GPU drain after failure,
and reuse of a failed board lifetime remain open.

Supervised recorded recognition uses the GPU service through the generic
compute queue ([gpu-mimus-service.md](../gpu-mimus-service.md)). Every GPU
lifecycle and queue wait ends at a captured absolute deadline so a missing
reply transitions cleanly to terminal failure without relying on an external
watchdog or unbounded polling.

## Service and caller deadlines

The GPU service bounds command-ring admission by one second and starts a
separate execution deadline when a job is kicked. Only a timely completion, a
matching hardware timeline value, and completed output cache invalidation
publish a successful job record.

In `apps/os/gpu.c`, `runtime_window`, `runtime_live`, `runtime_observe`,
`runtime_event`, `runtime_phase`, and `runtime_request` enforce caller-side
deadlines independently of the service's device deadline. `OPEN`, `CLOSE`, and
thermal park or reopen transitions each run under a one-second absolute
deadline (`OS_GPU_OPEN_US = 1,000,000` µs in `apps/os/gpu-runtime.h`) using
event-driven waits (`pvr_gpu_service_wait_event` on FreeRTOS task notification
index 2, replacing older `OS_GPU_WAIT_TICKS = 10` polling loops in integrated
OS builds). If an accepted `OPEN` never receives a reply, the runtime latches a
terminal retained failure. A refusal before the request enters the service
queue lets the application fall back to CPU-only execution.

On terminal failure, the OS supervisor closes board admission and retains the
running lifetime without returning to Boot ROM (FEL) or resetting the GPU. The
recognizer marks itself stopped, invokes `board_fail`, and suspends forever so
the borrowed inference buffers and all GPU-accessible mappings stay pinned.

## Request lifetime

Before submitting a job in the supervised recognition protocol, the caller
captures one absolute deadline equal to the minimum of current time plus two
seconds (`OS_GPU_REPLY_US`) and the board live-until limit minus a 10 ms guard.
In integrated OS images, the board live-until value is `OS_NO_DEADLINE_US`
(`apps/os/main.c`), so the two-second bound governs. Checked arithmetic rejects
an overflowing window, and queue polling, unrelated CPU progress, or later
board renewals never extend a captured deadline.

Two seconds covers the service's two one-second stages without introducing an
unbounded third interval. Because the deadline starts before submission, a
heavily delayed service can lose caller admission before its own device
deadline expires. Such a caller timeout establishes neither device failure nor
completion and supports no hardware timing claim.

- **Pending ownership.** The caller records a pending job and deadline only
  after submission succeeds. A pre-submission refusal that reclaimed the slot
  allows CPU fallback. While a job is pending, the caller cannot submit another
  job, call `CLOSE`, reopen, or retire the GPU.
- **Distinct protocol timeout.** Completion waiting returns a caller status
  separate from the PowerVR job record and populates the record only on actual
  receipt. The recognition hook treats a missing reply as a protocol failure
  without fabricating a firmware `LOST` record.
- **Monotonic deadline checks.** Every wait checks board admission, monotonic
  AArch64 counter progress (`a733_smp_counter() / 24`), and its captured
  deadline before and after blocking. Reaching or exceeding the deadline is
  treated as late, and a late record cannot lend output sums to the engine.
  Counter reversal is a terminal protocol failure. In non-event-driven
  tick-polled harnesses (`OS_GPU_WAIT_TICKS = 10`), a captured FreeRTOS tick
  budget and finite observation cap (4,004 receives per job and 2,004 per
  lifecycle call) also guard against a frozen counter.
- **Retained failure isolation.** On timeout, board revocation, or an invalid
  reply, the caller latches failure and enters `os_dispatch_failed` without
  sending `CLOSE`, asserting reset, clearing the service slot, or releasing any
  memory mapping, buffer, clock, or power-rail lease. Once `board_fail` closes
  admission, no later completion can resume the suspended caller, and manual
  whole-board power removal is required to recover a potentially active GPU.

`OPEN`, `CLOSE`, thermal park and reopen, and terminal shutdown retirement all
share these bounded deadline rules. These bounds assume FreeRTOS scheduling and
bounded queue primitives continue to run and cannot break out of a wedged CPU,
interconnect, or memory-mapped I/O (MMIO) instruction.

## Supervised composition and admission

The baseline supervised composition pairs two inference workers with the GPU
service (Cortex-A55 cores 2 and 3, or Cortex-A76 cores 6 and 7). In integrated
OS builds (`include/a733_smp_placement.h`), the GPU service worker runs at
priority 4 on core 0 (`A733_SMP_SERVICE_CORE`) with Interrupt ID (INTID) 95
routed to the same core. Eight-worker, Neural Processing Unit (NPU), and
performance-mode compositions are specified separately in
[gpu-eight-workers.md](gpu-eight-workers.md), [os-gpu-npu.md](os-gpu-npu.md),
and [gpu-performance.md](gpu-performance.md). Supervised GPU combinations with
live audio, radio, or Bluetooth headset services are unsupported.

- **Linked image layout.** The image embeds the exact-sum hook, GPU worker,
  interrupt handler, pinned firmware digest, and model placement table while
  keeping the writable activation arena at `0x46000000`–`0x46c00000`, the CPU
  read-only output view at `0x46c00000`–`0x47000000`, and all image, stack, and
  heap extents disjoint.
- **Owner token exclusion.** GPU startup verifies that firmware and queue owner
  tokens are distinct from the thermal, USB, and NPU owner identities
  (`include/a733_board.h`) before constructing providers.
- **Configuration binding.** A retained configuration record embeds the native
  deadline, priority, and core constants checked by the link validator and
  frozen-entry admission, refusing any supervised GPU image that lacks bounded
  wait support.
- **Hardware entry requirements.** Reviewed entry bundles bind the exact GPU
  configuration, exclusive GPU ownership, initial GPU and interrupt state,
  shared clock and power readiness, DDR reservations, firmware digest, and
  mandatory whole-board power removal after retained failure.
- **Operating clock promotion.** Pre-binding reserved preparation records
  400 MHz to satisfy backend admission, and native binding promotes the clock
  to `A733_GPU_CORE_HZ` (1008 MHz) before publishing callbacks so both firmware
  system-init (offset 344) and runtime (offset 12) clock fields match
  `PLL_GPU0` at 960 mV.

## Qualified figures

All values below come from host models with simulated queues and scheduling
without executing the physical GPU
([gpu-recognition-wait.jsonl](../evidence/gpu-recognition-wait.jsonl)).

| Figure | Value | Record |
| --- | --- | --- |
| Image cases (timely, absent, late, and invalid reply, plus accepted OPEN without reply) | 5 pass | `gpu-recognition-wait-software` |
| Host admission cases and refusing CMake combinations | 17 pass, 6 refused | `gpu-recognition-wait-software` |
| Caller executable size and static state | 3,196 to 4,484 B code, 78,448 to 78,504 B static state | `gpu-recognition-wait-software` |
| Added work for a timely job | 9 counter reads, 3 tick reads, 2 task queries, one 8-byte record copy | `gpu-recognition-wait-software` |
| Missing-reply terminal suspension (tick-polled harness) | After 200 ten-tick receives | `gpu-recognition-wait-software` |

## Limitations and open work

- The timely job path preserves single-slot submission, direct interrupt wake,
  and zero buffer copies, dynamic allocations, or extra address translations.
- Physical wait latency, GPU drain after a caller timeout, and board recovery
  remain unverified in supervised recognition runs.
- Qualify the bounded-wait failure path on physical hardware in a supervised
  run with whole-board power removal available.
