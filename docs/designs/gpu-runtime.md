# Design: concurrent GPU sessions, recovery and power management

This architectural design covers multi-session GPU runtime goals, worker
pacing, memory classes, recovery, and future power and firmware features.
Several parts of this design are implemented and board-demonstrated today
through newer dedicated subsystems.

- **Implemented and board-demonstrated.** Worker pacing, event-driven owner
  waits ([gpu-owner-events.md](gpu-owner-events.md)), explicit `PARK` and
  healthy `CLOSE`/reopen ([gpu-mimus-service.md](../gpu-mimus-service.md)),
  shared and independent compute contexts with direct submission and timeout
  recovery ([gpu-compute-queue.md](gpu-compute-queue.md),
  [gpu-fast-path.md](gpu-fast-path.md)), 1008 MHz / 960 mV default and
  600 MHz / 800 mV live clock switching ([gpu-vendor-default.md](gpu-vendor-default.md),
  [gpu-performance.md](gpu-performance.md)), and offscreen Mesa Vulkan graphics
  ([gpu-vulkan-on-board.md](gpu-vulkan-on-board.md)).
- **Still open future work.** Zero-copy display scanout hand-off with
  vertical-blank (vblank) lease return, automatic idle power-off after a 50 ms
  idle timeout, loading the PowerVR firmware binary from the FAT32 card volume
  instead of embedding it in the OS image, and the remaining open budget rows
  below.

Firmware failure classes are documented in [gpu-recovery.md](../gpu-recovery.md),
and current service mechanics are in [gpu-service.md](../gpu-service.md). The
memory-class parts of this design depend on `device_memory_set_state()`, the
single-holder rule, and the 2 MiB-aligned `gpu` memory class defined in
[memory-architecture.md](memory-architecture.md).

## Data flow and ownership

In the multi-session runtime model, the GPU service worker owns hardware
registers, firmware queues, and per-session state transitions, while the
integrated OS compute queue also admits a lock-guarded direct submission path
for raw compute jobs ([gpu-fast-path.md](gpu-fast-path.md)). For future
combined render-and-display sessions, the target ownership contract is
described below.

- **Sessions.** Each session owns its own GPU page catalogue, firmware timeline
  word, and per-job deadline `max_job_us` (for example, 100 ms for display
  rendering). Every buffer is a memory lease acquired at session open. A static
  limit allows one render session when the free-list owner holds one set of
  parameter free lists.
- **Buffer slots.** Each slot alternates between `CPU` (accessible to the
  client) and `DEVICE` (owned by the GPU). Submitting a job orders client CPU
  writes before cache cleaning, and completing a job orders cache invalidation
  before client reads.
- **Submit and completion messages.** In the message-based design, a 32-byte
  submit message carries session, slot, written input byte count, a flag
  indicating whether the CPU wrote the output range, and a sequence number.
  Completion returns sequence, result (`OK`, `RESET`, or `LOST`), and error
  without copying output payload bytes, so `EL1` clients read outputs in place.
  Unprivileged `EL0` clients either use mapped shared leases or register
  buffers for single-copy transfer (at 1 GB/s, copying 256 KiB adds roughly
  0.26 ms, or 1.6% of a 60 Hz frame).
- **Display hand-off (open).** After rendering completes into a device-only
  scanout target, the physical span passes to the display owner with no CPU
  cache maintenance or byte copy and its lease enters `DISPLAY`. The display
  owner returns the lease after the next frame latches at vblank. While a
  target is in `DISPLAY`, the GPU worker refuses to render into it, and close
  or reset waits for both an acknowledged GPU stop and display return before
  releasing the backing pages.
- **Close.** Closing a session is refused while jobs remain in flight. Close
  cleans up firmware contexts (retrying `CLEANUP_BUSY` until the close
  deadline), invalidates GPU translations with an MMU cache flush command, and
  marks leases `PENDING_RELEASE` until a subsequent stop or reset reaches
  `STOPPED`.

## Interrupts and worker pacing

GPU Shared Peripheral Interrupt (SPI) 63 (`INTID 95`) is routed to the service
worker's core (CPU0). When the fast path is active for compute jobs, the
interrupt handler acknowledges the firmware event register, acquires completed
timelines, and wakes waiting clients directly without waking the worker when
the firmware event queue (FWCCB) is empty. Otherwise, it masks SPI 63 and wakes
the worker to drain FWCCB, check timelines, and rearm the interrupt.

In the integrated OS image (`SUNSTONE_A733_OS`), the worker blocks on its
FreeRTOS task notification until a request, interrupt, power-domain wake,
persisted hardware retry timestamp, or earliest in-flight job deadline arrives
([gpu-owner-events.md](gpu-owner-events.md)). In standalone builds without the
OS deadline backend, the worker waits up to 4 ms (`PVR_GPU_SERVICE_JOB_POLL_US`)
or the earliest job deadline while work is in flight, 50 ms
(`PVR_GPU_SERVICE_IDLE_POLL_US`) when idle without interrupts, and indefinitely
when idle with armed interrupts. Future automatic idle parking would reuse that
50 ms idle window as the park delay.

Controller waits and worker bursts are bounded so GPU preparation cannot starve
other tasks on CPU0.

- **Hardware waits.** In the integrated OS build, `pvr_gpu_start.c`,
  `pvr_gpu_stop.c`, and `a733_gpu_power.c` sample pending hardware predicates
  once and yield back to the worker with a 50 µs retry timestamp
  ([gpu-owner-events.md](gpu-owner-events.md)). Legacy standalone builds use
  bounded in-step counter waits (`include/a733_gpu_spin.h`) capped at 50 µs
  (`A733_GPU_SPIN_US`) and 1,024 stalled clock reads
  (`A733_GPU_SPIN_STALLED_READS`).
- **Burst and CPU-run bounds.** The worker repeats progressing steps for up to
  200 µs per burst (`PVR_GPU_SERVICE_BURST_US`). When CPU work remains after a
  burst, it checks the request queue without blocking and calls `taskYIELD()`.
  After 1 ms of consecutive CPU-only bursts (`PVR_GPU_SERVICE_CPU_RUN_US`), the
  worker pauses for 1 ms (or one tick in standalone builds) so lower-priority
  tasks on CPU0 can run. Only the fixed-size ring writes before a queued
  compute kick (`pvr_compute_queue_submitting`) are exempt from that 1 ms pause.

## Memory placement and cache policy

Ranges are classified by CPU access pattern to minimize cache maintenance.

| Range class | Placement | CPU cache maintenance |
| --- | --- | --- |
| (a) CPU-written input (vertices, indices, textures, compute input) | `gpu` class, write-back | Clean written bytes at submit |
| (b) CPU-read output (compute results, readback) | `gpu` class, write-back | Invalidate read bytes at completion (and clean-invalidate at submit if CPU dirtied it) |
| (c) Device-only (depth/stencil, parameter buffers, scanout render targets) | `gpu` class, write-back | Clean and invalidate once at session open |
| Firmware queues, rings, timelines, runtime config, system-init page | `uncached` pool (MAIR `0x44`) | None, barriers only |
| Firmware code, private data, MIPS page table (buffers 0–2, 139,264 bytes) | Write-back (MAIR `0xff`) | Invalidate at stop, clean and invalidate at start after CPU write |
| GPU page tables | Write-back | Clean once after construction or edit |

Class (b) relies on firmware advancing a timeline word only after GPU writes,
including System-Level Cache (SLC) lines, reach the Point of Coherency (PoC).
Board coherence runs in [gpu-slc-coherence.md](gpu-slc-coherence.md) confirm
this visibility for cached compute and Vulkan buffers on the A733.

Each GPU virtual address space maps only its own leases, using 2 MiB GPU pages
where aligned extents allow ([gpu-vm.md](../gpu-vm.md)). Validating CPU
mappings once at admission and lease state changes avoids repeating `AT`
(Address Translate) instructions on every hot-path access.

## Hang detection and bounded reset

A missed job deadline (`max_job_us`) or a firmware `REQUEST_GPU_RESTART` (ID
109) or `CONTEXT_RESET` (ID 105) triggers bounded recovery
(`PVR_GPU_SERVICE_RECOVERING`). In the current OS implementation, the service
seals direct submission, masks SPI 63, runs `pvr_gpu_stop_init_unacknowledged`
with idle polls, full GPU soft-reset write and readback, and platform power-off
within 300 ms (`PVR_GPU_SERVICE_RECOVERY_STOP_US`), posts `HANG` or `RESET`
completions, increments the epoch, and restarts firmware within 1 s
(`PVR_GPU_SERVICE_RECOVERY_READY_US`).

If any step of shutdown or platform power-off fails or times out, the service
latches `FAILED`, masks SPI 63, issues no further GPU or power I/O, and retains
all leases, firmware buffers, clocks, and power domains. Board runs on port 3-1
have verified injected timeout recovery with a pending peer job, while
isolation under active unacknowledged GPU DMA remains open.

## Idle power-off (open)

Explicit `PARK` and healthy `CLOSE`/reopen are implemented and board-tested.
Automatic idle parking after 50 ms of inactivity remains an open design item.

- **Automatic park.** After 50 ms with no work in flight (matching the vendor
  driver's autosuspend delay), the worker would mask SPI 63 and run
  `pvr_gpu_stop`, reclaiming firmware buffers 0–2 while preserving open
  sessions, page tables, and buffer leases.
- **Unpark.** On the next submission, the worker would power the GPU back on
  and run startup. Clearing the firmware readiness word (system-init offset 352)
  before `DSB SY` ensures every warm boot waits for fresh firmware startup.
  Buffers 0–2 only require clean-and-invalidate when the CPU modified them
  since the last reclaim. The target unpark latency from power-on to first kick
  is 5 ms, and the park delay stays at least `max(50 ms, 10 × unpark time)` so
  a 60 Hz display never parks between frames.

Operating points of 1008 MHz at 960 mV (default) and 600 MHz at 800 mV (low)
are already implemented and board-verified, superseding this design's earlier
400 MHz / 600 MHz proposal. [gpu-vendor-default.md](gpu-vendor-default.md),
[gpu-performance.md](gpu-performance.md)

## Firmware from the FAT volume (open)

Today the OS build embeds the SHA-256-verified PowerVR firmware binary into
`.rodata.gpu_firmware` at build time. A future alternative would load the
131,072-byte firmware file from the FAT32 storage volume into a static buffer
and check its digest with `storage_digest_bytes()`. If the buffer stays
writable, it would be re-hashed at each reset (4,593,001 AArch64 instructions,
roughly 2.6 ms at 1.8 GHz, or faster with Armv8 Crypto Engine SHA-256
instructions). Mapping the verified buffer read-only after boot removes the
need to re-hash it.

## Performance budgets (design targets)

The table below preserves the original multi-session runtime budget baselines
and targets (from `checks/pvr-gpu-service.c`, `checks/device-memory-capacity.c`,
and disassembly). Worker pacing rows passed in host models
([record](../evidence/gpu-runtime.jsonl) `gpu-runtime-pacing-host`), and direct
compute submission has since superseded the old worker-queued submit baseline
([gpu-fast-path.md](gpu-fast-path.md)).

| Metric | Original baseline | Target |
| --- | --- | --- |
| Jobs in flight | 1 | Render 1 + compute 2 |
| Client wake-ups per compute job | 1 per tick + 32 | 2 |
| `DC` cache-maintenance lines per park and unpark | 2,176 + 2,176 | 2,176 + 0 |
| Queue round trips, 3,968-byte result | 31 | 0 beyond completion |
| Copies per input byte and per result byte | 2 input, at least 5 result | 0 for EL1 clients, 1 for EL0 |
| Copies per rendered frame byte | 2 (slot copy, RGB565) | 0 for scanout |
| `DC` lines per display frame, 720p | 329,152 (profile 2), 591,552 (profile 4) | Written input bytes / 64 |
| Compute job cache work | 132 lines (fixed program) or 192 (package), 256- or 4,096-byte fill, 2 extra `DSB SY` | Written input / 64 + read output / 64, no fill, no extra `DSB SY` |
| `DSB SY` per submit, one input range | 16 transport + 2 per cache call | 5, 4 with no-trailing-DSB cache helper, 2 after qualification |
| `DSB SY` per FWCCB drain, `n` events | `11n + 5` | 2, then 2 `DMB OSHLD` |
| `AT` instructions per register read | 5 | 0 |
| GPU MMU leaf entries, 4 MiB buffer | 1,024 | 2 |
| Free extents after both sessions open and close | Not modeled | Identical to before |
| Hang detection | None | `max_job_us` + 4 ms |
| Firmware header decodes | 1 per call at 5 sites | 1 per boot |
| Firmware hashes | 0 (embedded) | 1 per boot + 1 per reset, or 1 per boot after read-only mapping |
| Unpark wall clock | Not measured | 5 ms (board) |

## Remaining scope boundaries

- **Containment after a latched failure.** Forcing domain power-off or reset
  during an unacknowledged hang while AXI memory transactions are still in
  flight risks hanging the SoC interconnect and remains unqualified on hardware.
- **Drain-only recovery without firmware acknowledgement.** Isolating the GPU
  memory-bus gate (CCU `0x5e0` bit 16) without firmware acknowledgement remains
  open.
- **Adopting a GPU found running at boot.** SunstoneOS refuses to adopt a live
  GPU whose existing page tables are unknown.

## Board evidence needed for the open items

- Display scanout hand-off with vblank lease return and zero frame copies.
- Automatic 50 ms idle park and unpark across 100 cycles with measured unpark
  wall-clock latency and verified fresh firmware readiness words.
- Concurrent render and compute sessions where a page fault in one session
  leaves the other session's memory intact and recovers cleanly.
- Card-loaded firmware verified against the pinned SHA-256 digest on cold boot
  (if FAT loading is adopted in place of embedded firmware).
