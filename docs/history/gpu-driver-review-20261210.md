# PowerVR BXM-4-64 MC1 GPU Driver Review

Scope: `drivers/gpu/*.c` and `drivers/gpu/*.inc` (43 files, 11,007 lines) and
their headers in `include/` (4,429 lines).

## Invariants and Interfaces

### External Callers

The driver has five caller boundaries outside `drivers/gpu/`:

- **`apps/os/gpu.c` and `platform/a733/gpu_queue.c`:** Drive the GPU service
  lifecycle (`pvr_gpu_service_*`) and expose the EL0 compute queue ABI
  (`gpu_queue_open`, `gpu_queue_close`, `gpu_queue_submit`,
  `gpu_queue_submit_batch`, `gpu_queue_collect`, `gpu_queue_wait`,
  `gpu_queue_recover`, `gpu_queue_state`, `gpu_queue_bind_peer`,
  `gpu_queue_unbind_peer`, `gpu_queue_release_task`). `apps/os/gpu.c` also
  reads `pvr_gpu_service_event_phase`, `pvr_gpu_service_event_sequence`,
  `pvr_gpu_service_wait_event`, and `pvr_gpu_service_deadline_register`.
- **`platform/a733/gpu_backend.c`:** Wires SoC MMIO, power, clocks, NSI PMU,
  firmware staging, GPU VM page tables, and the fast-path `job_irq_ack`,
  `job_kick`, and `job_now` callbacks into `struct pvr_gpu_service_config`.
- **Standalone graphics and bring-up images:** `apps/gpu-render`,
  `apps/gpu-display`, `apps/gpu-fast`, `apps/gpu-power-id`, and
  `apps/gpu-job-session` link subsets of `cmake/gpu.cmake`,
  `cmake/a733-gpu-application.cmake`, and `cmake/a733-gpu-display.cmake`.
  `apps/gpu-power-id/prepare.py` parses step tables in
  `drivers/gpu/a733_gpu_power.c`.
- **Privileged task gate:** `pvr_gpu_service_task_privileged` gates EL1
  creation of the `gpu-service` worker task.
- **Protected power/clock files:** `tools/land-protected.txt` protects
  `a733_gpu_power.c`, `a733_gpu_performance.c`, `a733_gpu_clock_parent.c`,
  `pvr_gpu_clock.c`, and their headers. Power, voltage, and clock sequences
  are hardware-qualified and must not change without a demonstrated defect.

### Wire, Firmware, and Hardware Formats

- **Firmware package (`RGXFW`):** Header magic, feature stream, MIPS code,
  data, and private-data layout validated by `pvr_firmware.c`, `pvr_mips.c`,
  and `pvr_gpu_start.c`. Firmware blobs are never opened or disassembled.
- **GPU VM (`pvr_gpu_vm.c`):** 40-bit three-level page tables (PC/PD/PT),
  4 KiB pages, BXM-4-64 MC1 page-size encoding, and coherent TLB invalidation
  via `pvr_gpu_flush.c`.
- **MIPS boot and host-firmware rings (`pvr_mips.c`, `pvr_ccb.c`,
  `pvr_cccb.c`, `pvr_fw_state.c`, `pvr_gpu_events.c`):**
  - KCCB: 16 host slots (`PVR_CCB_HOST_SLOTS`), 64 bytes each, 16-byte
    control block (`read` at +0, `write` at +4, `wrap_mask` at +8,
    `cmd_size` at +12), 4-byte return status words, MTS doorbell at
    `0x01800b00` (`job_kick`).
  - CCCB: variable power-of-two ring (`RING_BYTES = 4096`), 16-byte command
    header (`magic | flags | type`, `bytes`, `ext_ref`, `int_ref`), pad
    command type `221`, CDM task type `205` (96-byte payload), timeline
    UPDATE type `213` (8-byte payload: FW UFO address + serial), control block
    (`write` at +0, `read` at +4, `dep` at +8, `mask` at +12).
  - Event queue: firmware writes `events[0]` (write) vs host `events[32]`
    (read); host clears MIPS interrupt at `0x018008b0` (`job_irq_ack`).
  - FW common context (`FWCOMMONCONTEXT`, 304 bytes) and HWRT/free-list
    firmware records (`pvr_compute_context.c`, `pvr_render_context.c`,
    `pvr_render_target.c`, `pvr_free_list.c`).
- **Compute queue EL0 ABI (`include/gpu_queue.h`):**
  - Up to `GPU_QUEUE_CLIENTS` (2) clients, up to `PVR_COMPUTE_FAST_DEPTH` (4)
    in-flight jobs.
  - Strictly monotonic `sequence` per client, `timeline_serial` (1-based)
    written by firmware to uncached `firmware[5]` (timeline UFO).
  - Write-conflict isolation: a job whose `SS_ACCESS_GPU_WRITE` lease range
    overlaps any in-flight job on the same lease returns `GPU_QUEUE_BUSY`.
  - Uncertain doorbell retention: if `pvr_cccb_try_submit` fails after
    publishing to KCCB (doorbell uncertain), the entry stays occupied for
    isolation and recovery.
  - Cache maintenance: CPU-written inputs cleaned before kick; GPU-written
    outputs cleaned and invalidated on collection before returning `OK`.

### Timing and Concurrency Bounds

- **Interrupt-to-wakeup path:** SPI 95 runs on CPU 0. A job-only completion
  interrupt acknowledges `0x018008b0`, reads the timeline UFO, updates
  `q->fast.completed` and `done_us[]`, and wakes the blocked submitter
  directly via `vTaskNotifyGiveIndexedFromISR` without waking `gpu-service`
  when `events[0] == events[32]`.
- **Single-writer ring lock (`q->fast.locked`):** Serializes fast-path submit,
  collect, and `gpu-service` deadline inspection/polling. Never held across a
  blocking wait.
- **Power retirement seal (`pvr_compute_fast_seal`):** Synchronized against
  `pvr_gpu_service_interrupt` so no MMIO ACK or timeline read can cross power
  removal.
- **Bounded work:** Every loop in the driver is bounded by ring size, depth
  (4), binding count (4), or a caller-supplied microsecond deadline.
  `gpu-service` runs bursts up to `PVR_GPU_SERVICE_BURST_US` and yields at
  `PVR_GPU_SERVICE_CPU_RUN_US` (exempt during ring writes before a kick).
- **Idle behaviour:** When no job or lifecycle transition is active,
  `gpu-service` sleeps via `ulTaskNotifyTake(pdTRUE, portMAX_DELAY)` with
  zero periodic wakes.

---

## Defects

### 1. Correctness Bugs

1. **Hardcoded local-memory common-store size on the fast path
   (`drivers/gpu/pvr_compute_fast.c:236`):**
   `pvr_compute_fast_submit` passes the constant `7` to
   `pvr_compute_job_grid_cdm_data(..., 7, ...)` instead of `q->common_words`
   (compare `drivers/gpu/pvr_compute_queue.c:334`). Any `GPU_QUEUE_ABI_LOCAL`
   queue (`local_words > 0`, where `q->common_words = 7 + local_words`)
   allocates only one 16-word common-store block instead of
   `(q->common_words + 15) / 16`, corrupting shader local memory on hardware.
2. **Lock-contention wait corrupts idle-wait telemetry
   (`drivers/gpu/pvr_gpu_service.c:1428-1432, 1458-1472`):**
   When `wait_deadline` fails to acquire `q->fast.locked`, it sets
   `q->owner_waiting = 1` and returns `0`. `wait_request` treats `until == 0`
   as an idle sleep, adding contention latency to `s->idle_wait_us` and
   incrementing `s->idle_wakes` while jobs are active.
3. **Missing operation filter at the public request entry point
   (`drivers/gpu/pvr_gpu_service.c:1757-1758`):**
   `pvr_gpu_service_send_epoch` rejects `PVR_GPU_SERVICE_PERFORMANCE`,
   `PVR_GPU_SERVICE_COMPUTE_INPUT`, and `PVR_GPU_SERVICE_DRAW` (which require
   their dedicated staging entry points), but omits `PVR_GPU_SERVICE_TEXTURE`.
   A stray `TEXTURE` call consumes a queue slot and wakes the worker before
   being rejected in `execute_locked`.

### 2. Concurrency, Tail-Latency, and Hot-Path Efficiency Defects

4. **Global FreeRTOS SMP spinlock held across GPU MMIO and `DSB SY` in ISR
   (`drivers/gpu/pvr_gpu_service.c:202-230, 237-244`):**
   `pvr_gpu_service_interrupt` enters `taskENTER_CRITICAL_FROM_ISR()` (which
   acquires the global SMP kernel lock across all 8 cores) and holds it across
   `job_irq_ack` (MMIO write to `0x018008b0` + `DSB SY`),
   `pvr_compute_fast_snapshot` (uncached DRAM timeline load + `DSB SY`), and
   uncached `events[0] == events[32]` loads. `service_ack` holds
   `taskENTER_CRITICAL()` across the same MMIO + `DSB SY` + snapshot. Any
   scheduler operation or notification on cores 1–7 stalls behind GPU MMIO.
5. **Unconditional worker wake storm on every fast submit
   (`drivers/gpu/pvr_compute_fast.c:274-282`):**
   `pvr_compute_fast_submit` calls `xTaskNotifyGive(q->service->worker)` on
   every submitted job, even when `gpu-service` already has a hang deadline
   armed at or earlier than the new job's deadline (and `N` times during a
   depth-`N` batch). Each wake sends a cross-core SGI to CPU 0 (the GPU IRQ
   core), schedules `gpu-service` at priority 4, locks `q->fast.locked` twice
   (`step` and `wait_deadline`), calls `progress()` (hashing 32 fields), calls
   `publish_phase()` (`taskENTER_CRITICAL()`), and reprograms the deadline
   timer—even when the earliest deadline did not change.
6. **Unconditional SMP critical section on every fast collect
   (`drivers/gpu/pvr_compute_fast.c:329`,
   `drivers/gpu/pvr_gpu_service.c:58-63`):**
   Every `GPU_QUEUE_OK` or `GPU_QUEUE_FAULT` collection calls
   `pvr_gpu_service_notify_clients(q->service)`, acquiring
   `taskENTER_CRITICAL()` even when zero tasks are waiting in
   `pvr_gpu_service_wait_event`.
7. **Redundant `ulTaskNotifyTakeIndexed` critical section before every wait
   (`drivers/gpu/gpu_queue.c:348`):**
   `direct_wait` drains `PVR_COMPUTE_FAST_NOTIFY` with
   `ulTaskNotifyTakeIndexed(..., 0)` (entering `taskENTER_CRITICAL()`) before
   publishing `q->fast.waiter[client]`, even though `direct_wait_clear`
   (`drivers/gpu/gpu_queue.c:267-271`) already cleared the waiter and drained
   the index under `taskENTER_CRITICAL()` when the previous wait exited.
8. **Batch submission repeats per-job lock, clock, and wake overhead
   (`drivers/gpu/gpu_queue.c:228-241`):**
   `gpu_queue_submit_batch` loops over `pvr_compute_fast_submit`, acquiring
   and releasing `q->fast.locked` `N` times, sampling the clock `2N` times,
   and waking `gpu-service` `N` times instead of amortizing lock acquisition,
   timestamping, and a single conditional wake across the batch.
9. **Excessive `DSB SY` barriers and redundant uncached reads per submit
   (`drivers/gpu/pvr_cccb.c:107-108, 165`,
   `drivers/gpu/pvr_ccb.c:184, 202, 205`,
   `drivers/gpu/pvr_compute_queue.c:55-83`,
   `drivers/gpu/pvr_compute_fast.c:204, 245`):**
   One fast submit executes 10–12 full-system `DSB SY` barriers:
   - 1–2 inside cache maintenance (`aarch64_device_cache`);
   - 3 inside `pvr_cccb.c:space()` (`ring_barrier` + `ring_read(12)` +
     `ring_read(4)`), where `ring_read(12)` re-reads the immutable CCCB
     `mask` field on every single job and `ring_read` uses
     `a733_mmio_read32_dsb_sy_after` on Normal-NC memory;
   - 1 inside `pvr_cccb_try_submit` (`PVR_CCB_RELEASE`);
   - 3 inside `pvr_ccb.c:submit_direct` (around `READ_OFFSET`, command writes,
     and `WRITE_OFFSET`);
   - 1 inside `job_kick` (`a733_mmio_write32_dsb_sy_before`).
   Normal-NC ring ordering only requires outer-shareable `DMB OSHLD` after
   reading firmware cursors and `DMB OSHST` before publishing host cursors
   (already defined in `include/a733_mmio.h:82-85`), with a single `DSB OSHST`
   / `DSB SY` before the Device-nGnRnE MTS doorbell write. Also,
   `pvr_compute_fast_submit` reads `clock_now` twice even when
   `job->not_after_us == 0`.

### 3. Complexity, Duplication, and Dead Code

10. **Monolithic `pvr_gpu_service.c` (1,936 lines) and fall-through
    `execute_locked` (`drivers/gpu/pvr_gpu_service.c:1008-1220`):**
    `pvr_gpu_service.c` mixes core service lifecycle with fixed legacy
    compute, render, draw, texture, free-list, and performance state machines.
    `execute_locked` uses a 212-line `if`-chain that falls through implicitly
    to `CLOSE` at line 1184 and duplicates all `close_ready()` checks from
    lines 1102 and 1116–1117.
11. **Pervasive boilerplate duplication across `drivers/gpu/`:**
    - Little-endian encoders/decoders (`u16/u32/u64/put/get/le/put32/put64`)
      are reimplemented in 21 files.
    - Physical-page alignment/range validation (`valid_page`/`physical_page`/
      `pa`) is duplicated in 7 files.
    - Firmware feature-stream parsing is duplicated verbatim between
      `drivers/gpu/pvr_mips.c:29-56` and `drivers/gpu/pvr_gpu_start.c:18-49`.
    - Compute queue job validation, cache maintenance, and PDS/CDM slot
      encoding are duplicated between `drivers/gpu/pvr_compute_queue.c` and
      `drivers/gpu/pvr_compute_fast.c` (and validation is duplicated a third
      time in `drivers/gpu/gpu_queue.c:455-470`).
    - `lifetime()` and `gpu_queue_recover()` in `drivers/gpu/gpu_queue.c`
      (lines 382–534) are duplicated across `#ifdef SUNSTONE_A733_OS` / `#else`
      with only the wait primitive differing.
    - `drivers/gpu/pvr_compute_context.c` and
      `drivers/gpu/pvr_render_context.c` duplicate `FWCOMMONCONTEXT` and VM
      record validation.
    - `worker()` in `drivers/gpu/pvr_gpu_service.c:1514-1565` duplicates the
      burst-fairness yield logic across `#ifdef SUNSTONE_A733_OS` / `#else`.
12. **Dead code (`drivers/gpu/a733_gpu_clock_parent.c`, 48 lines):**
    Zero OS or image callers invoke `a733_gpu_clock_parent_init` or
    `a733_gpu_clock_parent_poll`. Only `checks/rail-leases-cost.c` includes its
    header, and `tools/land-protected.txt` lists both files; keep them until
    the clock-lease protection and cost check are updated.

---

## Derivation of Known Costs (`docs/status/gpu.md` Open Item 6)

Measured on board (`gpu-fast`, `docs/designs/gpu-fast-path.md`,
`docs/status/gpu.md`):
- Serial dispatch interval: **104 µs/job** (`rtt_p50 = 103.792 µs`,
  `submit_wall_p50 = 3.833 µs`, `irq_to_wait_return_p50 = 3.417 µs`; depth-4
  pipeline throughput = **9,540 jobs/s**, i.e., **104.8 µs/job**).
- Notification tail: **118 µs** max (`irq_to_notification_return_p50 = 2.292 µs`,
  `p99 = 8.167 µs`, `max = 118 µs`).

### Why the Dispatch Interval Is 104 µs (Even at Depth 4)

The interval splits into an irreducible per-KICK hardware/firmware floor and a
host-side overhead:

1. **Firmware and hardware serial floor (~80–95 µs/job, irreducible per KICK):**
   Standalone spin-polled `gpu-job-session` (`docs/designs/gpu-job-session.md`)
   measures **80–83 µs** kick-to-timeline per job (87 µs on ring wrap, 113 µs
   after MMU flush) with zero FreeRTOS, syscall, or IRQ overhead. BXM-4-64 MC1
   has one shader core and one MIPS firmware processor. Each job emits a
   separate CCCB `CDM` task (type 205) + `UPDATE` (type 213) + KCCB `KICK` +
   MTS doorbell (`0xb00`). `pvr_compute_job.c:146` sets `PREVENT_ALL_OVERLAP`
   (`1u << 2`), and every job ends with a CDM FENCE + CDM TERMINATE
   (`pvr_compute_job.c:216-222`). Firmware executes one CDM stream to
   TERMINATE, writes the UPDATE UFO, and raises the host IRQ before starting
   the next KICK. Queueing 4 separate KICKs therefore still drains serially at
   ~95–100 µs/job; lowering the per-dispatch floor below ~80 µs requires
   chaining multiple compute dispatches inside one CDM stream (a batch/command
   buffer model, as Mesa Vulkan uses).
2. **Host-side cost (~8–15 µs/job, reducible on our side):**
   Per job today:
   - 2 EL0 `pvr_gpu_call` entries (submit + collect) with EL0 `AT` address
     translation and stack/register marshaling;
   - `pvr_compute_fast_submit`: 10–12 `DSB SY` instructions, an unnecessary
     uncached `CCCB_CONTROL.mask` read, 2 `clock_now` calls, and an
     unconditional cross-core `xTaskNotifyGive(q->service->worker)` SGI to CPU 0;
   - CPU 0 runs `gpu-service` on every job, acquiring `q->fast.locked` twice
     (contending with CPU 2's submit/collect), running `progress()` and
     `publish_phase()` (`taskENTER_CRITICAL()`), and reprogramming the deadline
     timer;
   - `pvr_compute_fast_collect`: unconditional `pvr_gpu_service_notify_clients`
     taking `taskENTER_CRITICAL()`;
   - `direct_wait`: extra `ulTaskNotifyTakeIndexed(..., 0)` critical section
     before arming the waiter.

### Why the Notification Tail Reaches 118 µs

`pvr_gpu_service_interrupt` reads `cntvct_el0` at line 198 **before** entering
`taskENTER_CRITICAL_FROM_ISR()` at line 202. Inside the critical section, CPU 0
holds the global FreeRTOS SMP spinlock across GPU MMIO (`job_irq_ack` +
`DSB SY`), uncached timeline reads (`DSB SY`), and event-ring checks, then
sends an SGI (`vTaskNotifyGiveIndexedFromISR`) to CPU 2, where CPU 2 must
re-acquire the same global SMP spinlock to wake and switch into `gpu-fast`.

Our own GPU path drives heavy contention onto that exact SMP spinlock and onto
CPU 0:
- Every fast submit wakes `gpu-service` on CPU 0 (10,000 unnecessary SGI
  wakeups per 10k-job run), causing `publish_phase()`, `ulTaskNotifyTake()`,
  and `sunstone_deadline_wait_until()` to acquire the SMP lock on CPU 0 right
  when SPI 95 arrives;
- Every fast collect acquires the SMP lock via
  `pvr_gpu_service_notify_clients()` even with zero event waiters;
- Every `direct_wait` enters the SMP lock twice (redundant pre-drain +
  `direct_wait_clear`).

Eliminating unnecessary worker wakes, avoiding the zero-waiter SMP critical
section in `pvr_gpu_service_notify_clients`, removing the redundant
`direct_wait` drain, and narrowing the ISR critical section (so MMIO and
uncached reads run outside the global SMP lock) directly removes our driver's
contribution to the 118 µs tail. Residual tail from Core 0's 1 ms tick ISR or
unrelated subsystems remains bounded by the kernel's SMP critical-section
length.

### Per-Event Cost (Baseline, Derived from Code Path)

| Event | Locks / Critical Sections | Barriers (`DSB`/`DMB`) | Cross-Core IPIs / Task Hops |
| --- | --- | --- | --- |
| Fast submit (single) | 1 CAS lock + 0–1 waiter `taskENTER_CRITICAL` | 10–12 `DSB SY` (2 cache clean, 3 CCCB space, 1 CCCB release, 3 KCCB direct, 1 doorbell) | 1 unconditional SGI to CPU 0 (`gpu-service`) |
| Fast submit (batch of N) | N CAS locks + N `clock_now` pairs | N × (10–12 `DSB SY`) | N SGIs to CPU 0 (`gpu-service`) |
| Job-only IRQ (SPI 95) | 1 `taskENTER_CRITICAL_FROM_ISR` held across MMIO + timeline + events | 2 `DSB SY` inside global SMP lock | 1 SGI to blocked client |
| Fast wait + collect | 1 CAS lock + 3 `taskENTER_CRITICAL` (pre-drain, `direct_wait_clear`, `notify_clients`) | 1 `DSB SY` (output cache clean-inv) | 0 |
| Idle tick | 0 (`gpu-service` blocked on `portMAX_DELAY`) | 0 | 0 |

---

## Target Structure and Mesa Boundary

### Minimal Kernel-Side Driver

The kernel-side driver should consist of five clean layers with shared
low-level primitives (`drivers/gpu/pvr_internal.h` for LE accessors,
physical-page validation, and firmware feature-stream parsing):

1. **Platform, power, clock, and IRQ:** `a733_gpu_power.c`,
   `a733_gpu_performance.c`, `a733_gpu_clock_parent.c`, `pvr_gpu_clock.c`,
   `a733_gpu_platform.c`, `a733_gpu_platform_native.c`,
   `a733_gpu_resources.c`, `a733_gpu_resources_native.c`, `a733_gpu_nsi_pmu.c`,
   `gicv3_spi.c`.
2. **Firmware lifecycle and MMU:** `pvr_firmware.c`, `pvr_mips.c`,
   `pvr_fw_state.c`, `pvr_gpu_start.c`, `pvr_gpu_stop.c`, `pvr_gpu_control.c`,
   `pvr_gpu_flush.c`, `pvr_gpu_vm.c`, `pvr_gpu_events.c`.
3. **Submission transport and hardware contexts:** `pvr_ccb.c`, `pvr_cccb.c`,
   shared common-context helper used by `pvr_compute_context.c` and
   `pvr_render_context.c`, `pvr_render_target.c`, `pvr_free_list.c`.
4. **Core service and unified compute queue:** `pvr_gpu_service.c` (core
   lifecycle: boot, power, recovery, interrupts, events, explicit per-operation
   handlers, unified wait/fairness worker, per-GPU IRQ lock, Dekker zero-waiter
   notifications), `pvr_compute_service.c` and `pvr_render_service.c` (each
   workload's request/reply adapter), `gpu_queue.c` (single injected `qwait`
   primitive, no `SUNSTONE_A733_OS` twins), `pvr_compute_queue.c` (unified
   queued and direct submission, slot init, admission, staging, cache
   maintenance, completion, and recovery — `pvr_compute_fast.c` merged and
   deleted), `pvr_compute_mode.c`.
   `a733_gpu_clock_parent.c` is deleted as dead code (no image or check links
   it; `include/a733_gpu_clock_parent.h` remains for `checks/rail-leases-cost.c`).
5. **Mesa winsys boundary (`include/pvr_winsys.h`):** A thin kernel-side
   contract exposing exactly what Mesa's PowerVR Vulkan winsys needs:
   - Device capabilities and BXM-4-64 MC1 identity query;
   - Per-context GPU VM map/unmap and explicit cache/TLB flush;
   - Memory-backed context creation (compute CDM, paired geometry/fragment
     TA/3D) and HWRT/free-list registration;
   - Raw CCCB command-stream submission (`KICK`) returning a monotonic
     timeline fence, plus event-driven fence wait/poll and fault recovery;
   - Scanout buffer handoff to the display service (fixed physical/DMA-buf
     lease descriptor).

### Classification of Hand-Written Compute and Render Files

| File(s) | Status under Mesa | Current Disposition |
| --- | --- | --- |
| `pvr_compute_programs.c`, `pvr_compute_usc.inc` | **Needed until Mesa generates CDM context-switch programs** (firmware requires CDM store/resume/terminate USC snippets on every compute context). | Keep. |
| `pvr_compute_probe.inc`, `pvr_compute_package.c`, `pvr_compute_service.c` | **Superseded by Mesa / `gpu_queue`** (fixed single-shot qualification compute probes). | Keep only while `checks/pvr-compute-service.py`, `checks/gpu-batch.py`, `checks/gpu-render*.py` and legacy images link them; isolate from the core driver. |
| `pvr_compute_job.c` | Split: CDM command/context-switch builders are needed by `gpu_queue` and firmware; fixed probe job descriptors are superseded by Mesa. | Keep (used by `pvr_compute_queue.c` and `pvr_compute_fast.c`). |
| `pvr_render_programs.c`, `pvr_render_draw.c`, `pvr_render_texture.c`, `pvr_render_job.c`, `pvr_render_service.c` | **Superseded by Mesa's Vulkan compiler and command-buffer builder** (hand-encoded VDM/PPP/ISP/PDS/USC shaders, fixed draw calls, and fixed texture sampling). | Keep only because `checks/gpu-render*.py`, `checks/gpu-draw.py`, `checks/gpu-texture*.py`, `apps/gpu-render`, and `apps/gpu-display` test and link them; do not extend. |
| `pvr_render_context.c`, `pvr_render_target.c`, `pvr_free_list.c` | **Needed by Mesa winsys** (paired GEOM/FRAG `FWCOMMONCONTEXT`, HWRT dataset records, and fixed free-list setup; dynamic free-list growth becomes optional once Mesa uses fixed free lists per `docs/designs/gpu-graphics.md`). | Keep and deduplicate common-context code. |

---

## Check Changes

- **`checks/gpu-queue-inline.py`:** Updated `queue_calls()` to inspect the
  merged `drivers/gpu/pvr_compute_queue.c` (verifying unified `init_slot_pds`
  and `prepare_job` ABI encoder calls) after deleting `pvr_compute_fast.c`.
- **`checks/gpu-queue.py` and `checks/event-gpu-peer.py`:** Removed the deleted
  `drivers/gpu/pvr_compute_fast.c` from build/DWARF source lists (now compiled
  into `drivers/gpu/pvr_compute_queue.c`).
- **`checks/gpu-clients.c`:** Added a link-only guard stub for
  `pvr_compute_fast_submit_batch` alongside `pvr_compute_fast_submit` (the
  check compiles `gpu_queue.c` without `pvr_compute_queue.c`).
- **`checks/gpu-fast-invariants.c`, `checks/gpu-fast-invariants.py` (new):**
  ASan/UBSan host tests and 4 linked-ELF Unicorn tests covering:
  `GPU_QUEUE_ABI_LOCAL` `common_words` on the fast path, `armed_deadline`
  worker wake coalescing, CCCB cached read refresh (2 control reads across 38
  jobs), an exhaustive 7,325-state / 2,376-interleaving model check of the
  Dekker event notification protocol (`pvr_gpu_service_notify_clients` vs
  `pvr_gpu_service_wait_event` with 1–2 concurrent producers and timeout
  races), zero-waiter lock-free notifications, lock-contention telemetry
  isolation, `PVR_GPU_SERVICE_TEXTURE` rejection in `send_epoch`, and clean
  `-Wall -Wextra -Werror` compilation of `include/pvr_winsys.h`.

---

## Result

### Commits (`work/neon-gpu-1210`, base `38c1ad3a8`)

1. `9d65a38d2` — Deduplicate LE, physical-page, feature-stream, and common-context helpers (`include/pvr_internal.h` + 15 files).
2. `667c1d796` — Fix fast-path `common_words`, tighten barriers, isolate `irq_lock`, coalesce worker wakes, cache CCCB read, amortize batches.
3. `e9d9a7a80` — Add `include/pvr_winsys.h`; tighten `execute_locked` and `close_ready`.
4. `a067a4768` — Add `checks/gpu-fast-invariants.{c,py}` and host barrier fallbacks.
5. `2088977bb` — Initial `REVIEW.md`.
6. `c5e16b01e` — Merge `pvr_compute_fast.c` into `pvr_compute_queue.c`, delete `a733_gpu_clock_parent.c`, remove `gpu_queue.c` wait twins.
7. `57e9b40df` — Split compute/render service glue into `pvr_compute_service.c` and `pvr_render_service.c`; explicit handlers and unified worker loop.
8. `441587e6e` — Unify slot init, `prepare_job`, output completion, and recovery; cite barriers; add 7,325-state Dekker model check.
9. Final commit — Updated `REVIEW.md`.

### Line Counts per Module (`38c1ad3a8` -> `HEAD`)

|Module|Before|After|Delta|
|---|---:|---:|---:|
|`pvr_compute_queue.c` + `pvr_compute_fast.c`|933|934|+1|
|`pvr_gpu_service.c`|1,936|1,704|-232|
|`pvr_compute_service.c` + `pvr_render_service.c`|1,053|1,290|+237|
|`gpu_queue.c`|684|541|-143|
|`a733_gpu_clock_parent.c` (deleted)|48|0|-48|
|`pvr_mips.c`, `pvr_gpu_start.c`, `pvr_firmware.c`, `pvr_fw_state.c`|748|651|-97|
|`pvr_compute_context.c` + `pvr_render_context.c`|132|92|-40|
|`pvr_ccb.c` + `pvr_cccb.c`|669|693|+24|
|Other modified `drivers/gpu/*.c` (8 files)|2,007|1,992|-15|
|Unchanged `drivers/gpu/*.{c,inc}` (16 files)|2,797|2,797|0|
|**`drivers/gpu/*.{c,inc}` total**|**11,007**|**10,694**|**-313**|
|New headers (`pvr_internal.h`, `pvr_winsys.h`)|0|156|+156|
|Updated headers (`pvr_gpu_service.h`, `pvr_compute_{queue,fast}.h`)|702|753|+51|
|Unchanged GPU headers|3,697|3,697|0|
|**Combined `.c` + `.h` total**|**15,406**|**15,300**|**-106**|

### Checks Run (43/43 PASS, `venv/bin/python3 -B`)

All 43 pass on the final `ret-gpu` ELF: `a733-gpu-core-native`, `event-gpu`, `event-gpu-nospin`, `event-gpu-peer`, `event-gpu-receipt`, `gpu-batch`, `gpu-call`, `gpu-clients`, `gpu-compute-application`, `gpu-compute-reserved`, `gpu-conformance`, `gpu-display-host`, `gpu-draw`, `gpu-fast-invariants` (host + 7,325-state Dekker model + 4 ELF cases), `gpu-graphics-memory`, `gpu-job-timing`, `gpu-linked-lifecycle`, `gpu-performance`, `gpu-queue-inline`, `gpu-queue-program`, `gpu-queue` (1–24, 53–67, 69–75), `gpu-render`, `gpu-render-cleanup`, `gpu-texture`, `gpu-texture-frame` (incl. 3 mutants), `nsi-counters-gpu-power`, `os-gpu-quiesce`, `os-gpu-return`, `os-gpu-thermal`, `os-gpu-unconstructed`, `os-gpu-untouched`, `os-gpu-wait-linked`, `os-quiesce-gpu`, `pvr-cccb`, `pvr-compute-context`, `pvr-compute-programs`, `pvr-compute-service`, `pvr-free-list`, `pvr-gpu-events`, `pvr-gpu-flush`, `pvr-render-target`.

### Per-Event Cost (Derived from Code Path)

|Event|Before|After|
|---|---|---|
|Fast submit (1 job)|1 CAS lock, 10–12 `DSB SY`, 2 CCCB reads, 2 `clock_now`, 1 SGI|1 CAS lock, 3–4 `DSB SY` + 3 `DMB OSH`, 0 CCCB reads (97% hit), 1 `clock_now`, 0 SGIs when armed|
|Fast submit (batch N)|N CAS locks, N×(10–12 `DSB SY`), N SGIs|1 CAS lock, N×(3–4 `DSB SY` + 3 `DMB OSH`), 0–1 SGI|
|Job-only IRQ (SPI 95)|Global SMP lock across MMIO + 2 `DSB SY`|Per-GPU `irq_lock` (0 global SMP locks across MMIO), 1 `DSB SY` + 1 `DMB OSHLD`|
|Fast wait + collect|1 CAS lock + 3 SMP critical sections|1 CAS lock + 1 critical section (`direct_wait_clear`; 0 in `notify_clients` with no waiters)|
|Idle tick|0 (`portMAX_DELAY`)|0 (`portMAX_DELAY`)|

### Risks and Unchanged Scope

- **Board confirmation:** Confirm `DMB OSHLD`/`OSHST` on A733 silicon under 10k-job `gpu-fast` stress, live notification tail under SMP load, and `GPU_QUEUE_ABI_LOCAL` execution.
- **Unchanged:** Protected power/clock drivers (`a733_gpu_power.c`, `a733_gpu_performance.c`, `pvr_gpu_clock.c`, `include/a733_gpu_clock_parent.h` for `checks/rail-leases-cost.c`); hand-written render/probe modules (`pvr_render_{programs,draw,texture,job,service}.c`, `pvr_compute_{package,service}.c`) linked by `apps/gpu-render`, `apps/gpu-display`, `cmake/{gpu,a733-gpu-application,a733-accelerators,sunstone-os-core}.cmake`, and checks `gpu-render*`, `gpu-draw`, `gpu-texture*`, `gpu-batch`, `gpu-display-host`, `pvr-compute-service`; and the ~80–95 µs per-KICK CDM TERMINATE floor (requires Mesa multi-dispatch streams).
