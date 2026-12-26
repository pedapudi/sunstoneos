# GPU compute queue

The primary compute queue is board-demonstrated on ports 3-1 and 3-3 across ten
open/job/close cycles, a shared peer job, full recorded speech recognition,
high-rate direct dispatch benchmarks, and injected-timeout recovery. Additional
independent raw compute contexts (`apps/gpu-contexts`) are also
board-demonstrated on port 3-1 across two contexts and a replacement
generation, with cache visibility preserved on rewritten inputs. Recovery from
a shader that prevents the GPU hardware from becoming idle remains unqualified.
[GPU status](../status/gpu.md)

The GPU compute queue is the OS service through which an application runs a
precompiled OpenCL compute shader on the PowerVR BXM-4-64 GPU. The application
creates a context with one shader compiled by `tools/gpu-program-compile.py`,
declares memory leases over buffers it already owns, submits workgroup grids,
and waits for generation-tagged completion records. The public C header is
[include/gpu_queue.h](../../include/gpu_queue.h), the service implementation is
[drivers/gpu/pvr_compute_queue.c](../../drivers/gpu/pvr_compute_queue.c)
([include/pvr_compute_queue.h](../../include/pvr_compute_queue.h)), and the
A733 constructor is [platform/a733/gpu_queue.c](../../platform/a733/gpu_queue.c).
The OS links the compute queue by default (`SUNSTONE_GPU=ON`), and applications
such as Mimus and [apps/queue-add](../../apps/queue-add/README.md) call it
through the standard application kit.

## Mental model and lifecycle

Think of a compute context as a sealed execution environment for one shader
program. When the application creates the primary context, the OS powers on the
GPU, copies the Unified Shading Cluster (USC) shader binary into private
executable pages, maps the caller's memory leases into a private GPU virtual
address space (256 KiB GPU pages), builds the firmware compute context, and
flushes GPU translation caches. After creation, the GPU page tables never
change, so submitting a job touches no page tables and copies no input or
output tensor bytes.

### Minimal usage example

```c
struct gpu_queue_context_config cfg = {
    .job_us = 20000,
    .program = &my_program,
    .lease_count = 2,
    .lease = { { in_addr, in_bytes }, { out_addr, out_bytes } },
};
struct gpu_queue_context ctx;
struct gpu_queue_lease_info info[2];
if (gpu_queue_context_create(&cfg, 3000, &ctx, info) != GPU_QUEUE_OK) {
    /* Handle refusal or timeout. */
}

struct gpu_queue_job job = {
    .sequence = 1,
    .bindings = 2,
    .groups = { 1, 1, 1 },
    .binding = {
        { .lease = 1, .address = 0, .sync_offset = 0, .sync_bytes = 256 },
        { .lease = 0, .address = 0, .sync_offset = 0, .sync_bytes = 256 },
    },
};
if (gpu_queue_submit(ctx, &job) == GPU_QUEUE_OK) {
    struct gpu_queue_record rec;
    gpu_queue_wait(ctx, &rec, GPU_QUEUE_WAIT_FOREVER);
}
gpu_queue_close(ctx, 1000);
```

## Retained close, shared clients and fault recovery

The primary compute context retains one shader program, its admitted memory
leases, and one published GPU page-table map. Both the application's main task
and any peer task declared in the image's manifest can share that primary
context through `gpu_queue_context_join` or `gpu_queue_context_join_sized`.
Application sequence numbers are tracked independently per client, while an
internal strictly increasing firmware serial ensures equal application sequence
numbers from two clients never satisfy each other's timeline fence.

Only the primary owner controls device-wide lifecycle. Collect and destroy
additional contexts before closing. A pending context operation or an
attached context returns `GPU_QUEUE_BUSY` before close seals the queue.
Once only the primary context remains, calling
`gpu_queue_close` seals new job admission, drains the owner's owed records,
and returns `GPU_QUEUE_BUSY` while a peer still holds uncollected work (without
discarding the peer's job). Successful close runs acknowledged firmware
idle/off handshakes, hardware idle polls, and platform power-off while
retaining program bytes, leases, and GPU page tables. Calling `gpu_queue_open`
reconstructs firmware context state and repeats startup, health check, and
MMU-cache invalidation. Explicit close stays closed until explicit
`gpu_queue_open`, while thermal parking reopens automatically when temperature
returns to normal.

When a `READY` job misses its `job_us` deadline or firmware reports a context
reset (event 105) or restart request (event 109), and the backend clock, power
lease, and session remain healthy, the service starts automatic recovery. The
worker seals direct submission, masks GPU Shared Peripheral Interrupt (SPI) 63,
aborts kernel queue traffic, and runs `pvr_gpu_stop_init_unacknowledged`
(Sidekick, BIF, and System-Level Cache (SLC) idle polls, full GPU soft reset
write with fencing readback, and platform power-off, as defined in
[gpu-recovery-reset-readback.md](gpu-recovery-reset-readback.md)). Only after
proven isolation and firmware-memory reclaim does the queue publish terminal
`GPU_QUEUE_FAULT` records (`GPU_QUEUE_HANG` for the expired job and
`GPU_QUEUE_RESET` for other in-flight jobs). Failed jobs are never replayed.

Recovery then reconstructs the primary firmware state, increments the service
epoch, and requires fresh health and MMU-cache completion before admitting new
work. A primary peer's still-queued job preserves its buffers and kick
deadline, while additional independent contexts return terminal records and
must be destroyed or replaced after recovery. Calling `gpu_queue_recover` waits
for this bounded recovery without consuming an owed completion record.

Recovery stop is bounded by 300 ms and restart to `READY` by 1 s from fault
detection, clipped to the OS lifetime bound (`OS_NO_DEADLINE_US`). If any idle
check, reset write or readback, power-off, or restart step fails, the service
latches `FAILED`, retains every resource and unpublished owed record, and
refuses to release buffer ownership. Recovery never forces reset past a failed
idle check, so stuck hardware requires external reset.

At application exit, OS shutdown drains owed work, seals the context, and
parks the GPU before returning or suspending. If an application never touches
the GPU, the OS produces an untouched GPU retirement receipt proving all GPU
state remained zero. See [app-abi.md](app-abi.md) for peer task declarations
and [apps/gpu-queue-peer](../../apps/gpu-queue-peer/README.md) for the peer
fixture.

## Context resources and job limits

The application declares its job deadline, lease list, priority, payload cache
mode, outstanding-job capacity, and maximum submission shape in
`struct gpu_queue_context_config` so the worker can size and validate all
storage before opening hardware.

| Quantity | Configured by | Bound and sizing rule |
| --- | --- | --- |
| Job timeout | `job_us` | At least 1 µs. Sets the hang bound, reply window, and ring-staging limit |
| Caller tasks | Main task plus image-declared peers | Each peer runs on a [distinct core outside main affinity and real-time partition](app-abi.md#trusted-gpu-peers-share-the-applications-gpu-context). Slot 1 is reserved for the thermal/performance owner |
| Retained jobs | `outstanding_jobs` | Direct submission reserves the declared payload slots and CPU records. Zero uses the slots fitting in one page (at least one). Programmable Data Sequencer (PDS) job slots lie between `0xda001e0000` and `0xda001f0000`, and uncached slots start after the timeline's 64-byte line |
| Leases per context | `lease_count` (inline up to 4, or via `lease_requests` span) | Each lease is 2 MiB-aligned in the 36-bit physical address space |
| Bindings per job | `max_bindings` (0 selects inline 4) | 16-bit count sizing retained cache ranges and the argument block |
| Argument bytes | `max_argument_bytes` (0 selects inline 64) | 16-bit count bounded by the program Application Binary Interface (ABI) and PDS aperture |
| Page-table pages | Admitted GPU mappings | One root page, one directory per occupied 1 GiB region, and one leaf per occupied 2 MiB region allocated from the unified memory ledger |
| Program bytes | `struct gpu_queue_program` | Allocated as 4 KiB pages for the complete USC code plus 32 bytes of instruction prefetch within the 4 GiB USC heap |

The primary context owns device open, close, and reopen. While the device is
`READY`, the owner task can call `gpu_queue_context_create` again to attach an
additional independent raw context with its own shader program, Client Command
Control Buffer (CCCB) ring, GPU address space, timeline, and job records while
sharing power, Kernel Command Control Buffer (KCCB), and SPI 63. The worker
allocates the new context's firmware objects from the MIPS heap, flushes GPU
translation caches, and issues a never-reused handle generation. Calling
`gpu_queue_context_destroy` after collecting all records runs firmware
`CLEANUP`, removes MIPS mappings, flushes translation caches, waits for
interrupt readers to drain, and frees the context's pages. These sequences
follow pinned Linux `pvr_queue.c:1059–1079`, `pvr_fw.c:1096–1138`, and
`pvr_rogue_fwif.h:720–727,1343–1355`.

## The application interface

[include/gpu_queue.h](../../include/gpu_queue.h) is plain C with no FreeRTOS
types so applications and host checks share the same header. Calls execute in
the bound GPU client task at Exception Level 0 (`EL0`) and enter Exception
Level 1 (`EL1`) via fixed gateway entry points (`runtime/gpu_call.S`).

### Creation opens the device, maps the leases and loads the program

`gpu_queue_context_create` takes a `struct gpu_queue_context_config`, a finite
`wait_ticks` timeout, an output handle, and an optional `lease_info` array. If
`wait_ticks` expires before creation finishes, the ticket stays pending and the
next creation call collects it. External `lease_requests` spans must stay
mapped and immutable until creation completes.

On the first creation from `COLD`, the worker performs six steps.

1. Validate the program descriptor and every lease request against application
   memory ownership.
2. Copy the USC shader binary into private program pages.
3. Plan GPU mappings, allocate exact page-table pages from the unified memory
   ledger, and construct the GPU address space once.
4. Clean and invalidate every GPU-writable lease once.
5. Construct the firmware compute context and context-switch programs.
6. Run the `OPEN` sequence and reply once the GPU reaches `READY`.

### Direct submission and completion bypass the request queue

In the integrated OS image, `gpu_queue_submit`, `gpu_queue_submit_fence`,
`gpu_queue_submit_batch`, and `gpu_queue_submit_probe` execute directly inside
the calling task's `EL1` gateway under a per-queue transport lock instead of
forwarding every job through the GPU service worker's FreeRTOS request queue.
The gateway validates sizes, binding ranges, and grid dimensions, copies the
argument block into a GPU job slot, cleans input cache ranges, writes the
Compute Data Master (CDM) command stream and client ring, and rings the
hardware doorbell. Submission returns `GPU_QUEUE_BUSY` if no slot is free or
if an uncollected job in any context already owns an overlapping writable
output range.

When the GPU finishes, SPI 63 reads the uncached timeline word in the interrupt
handler and wakes the waiting task directly through FreeRTOS notification index
2. Calling `gpu_queue_wait` (oldest owed record) or `gpu_queue_wait_fence`
(specific fence, even out of order) acquires any GPU-written output cache
ranges in the kernel and returns a 16-byte `struct gpu_queue_record` containing
the sequence, result, detail code, and `kick_to_done_us`.

### A job binds leases in place

Each `struct gpu_queue_binding` selects a lease index, a byte offset handed to
the shader as a GPU address, and a `[sync_offset, sync_offset + sync_bytes)`
range for CPU cache maintenance (rounded to 64-byte cache lines; `sync_bytes = 0`
skips maintenance). Maintenance policy depends on the lease's memory access
bits (`include/sunstone_app.h`).

| Lease access policy | At creation | Before kick | After timeline update |
| --- | --- | --- | --- |
| CPU read/write, GPU read (write-back) | None | Clean declared range to Point of Coherency (`DC CVAC`) | None |
| CPU read-only, GPU write (write-back) | Clean and invalidate entire lease (`DC CIVAC`) | None | Clean and invalidate declared range (`DC CIVAC`) |
| CPU read-only, GPU read (write-back) | None | None | None |
| Uncached (`SS_MEMORY_UNCACHED`) | None | None (barriers only) | None |

For GPU-written cached leases, the CPU mapping is read-only at both `EL1` and
`EL0` (AArch64 has no encoding writable at `EL1` and read-only at `EL0`), so
the CPU can hold only clean cache lines. Both maintenance steps use `DC CIVAC`
because `DC IVAC` faults on a read-only mapping while `DC CIVAC` requires only
read permission. Creation refuses leases that permit both CPU writes and GPU
writes (to prevent dirty CPU writebacks from overwriting GPU output) and
refuses leases without CPU read permission. Cache ranges limit maintenance
only, while the GPU MMU confines shader accesses to the context's leases.

### Programs keep the compiler's two-pointer register layout

`tools/gpu-program-compile.py` supports three raw-queue shader ABIs.

- **`GPU_QUEUE_ABI_GRID` (profile 3).** Unified registers 0–1 hold the GPU
  address of the argument block (containing the 64-bit GPU addresses of
  bindings `1..n-1` followed by `argument_bytes`), unified registers 2–3 hold
  the GPU address of binding 0, unified register 4 holds the flat local
  invocation index, coefficients 0–2 hold workgroup IDs, and coefficients 4–6
  hold workgroup counts. Every lane in a 32-lane task loads the argument block
  from memory.
- **`GPU_QUEUE_ABI_GRID_INLINE` (profile 3 with `--inline-arguments`).** The
  PDS dispatch program writes up to 16 bytes (`GPU_QUEUE_INLINE_BYTES`) of the
  argument block directly into unified registers 0–1 (bytes 0–7) and 4–5
  (bytes 8–15), with binding 0 in registers 2–3 and the flat local index in
  register 6. Loading arguments once per task avoids 32 per-lane memory loads.
  On port 3-1, the four-elements-per-lane vector add with inline arguments
  reached 1,179.3 jobs/s (1.54× faster than per-lane loads, record
  `1797922227585944006-abfa87f0`), and the one-element add verified ten owner
  jobs and one peer job. The 16-byte limit exists because the dispatch program
  fills all 16 instruction words of its 64-byte code line.
  `checks/gpu-queue-inline.py` verifies the emitted PDS register loads against
  compiled shader inputs.
- **`GPU_QUEUE_ABI_LOCAL` (profile 4).** Extends the grid ABI with mutable
  per-workgroup on-chip common-store local memory and uniform task barriers,
  documented in [gpu-compute-local-memory.md](gpu-compute-local-memory.md).

Programs are trusted binaries reviewed offline. `gpu_queue_context_create`
checks descriptor fields (`abi`, `code_bytes`, `temps`, `coefficients`,
`local_size`, `local_words`, `barriers`) and copies the code without proving
arbitrary USC instruction behavior.

### Validation and error reporting

Every job is validated before reaching the client ring.

| Check | Refusal detail |
| --- | --- |
| Context open and live | `GPU_QUEUE_CLOSED` |
| Nonzero binding count within declared `max_bindings` and valid lease indices | `GPU_QUEUE_BINDING` |
| Binding address and maintenance range inside its lease | `GPU_QUEUE_RANGE` |
| Sequence strictly greater than caller's last sequence and below `2³² - 1` | `GPU_QUEUE_SEQUENCE` |
| All three workgroup grid counts nonzero | `GPU_QUEUE_GRID` |
| Argument bytes within `max_argument_bytes` (and block at most 16 bytes for `GRID_INLINE`) | `GPU_QUEUE_ARGUMENTS` |
| Optional `not_after_us` kick deadline not yet expired | `GPU_QUEUE_DEADLINE` |

The queue never falls back to CPU execution. The caller decides how to
handle a missed [dispatch cutoff](scheduler-dispatch.md).

- **`GPU_QUEUE_EXPIRED`.** A direct submission missed its cutoff before
  publication. A worker can also return this result in an accepted job’s
  record. Collect that record before reusing its buffers. Neither case
  produces output.

- **`GPU_QUEUE_REFUSED`.** Nothing reached the GPU and the context remains
  usable. An application may compute the work on the CPU instead.
- **`GPU_QUEUE_PARKED`.** Explicit close, thermal parking, active recovery, or
  final shutdown prevented submission.
- **`GPU_QUEUE_FAULT`.** After proven device isolation, the queue delivers a
  collectible fault record (`HANG` or `RESET`) and recovers the primary
  context. If isolation or restart fails permanently, resources stay retained
  and no record returns buffer ownership.

### Upstream PowerVR correspondence

| Upstream Linux (`linux-orangepi` `2ac08e8c7`, `bsp/drivers/gpu/imagination`) | SunstoneOS compute queue |
| --- | --- |
| `DRM_IOCTL_PVR_CREATE_CONTEXT` (`include/pvr_drm.h:764`, `pvr_context.c:280-311`) | `gpu_queue_context_create` with one address space per context |
| `DRM_IOCTL_PVR_VM_MAP` and MMU flush (`pvr_vm.c:735`, `pvr_mmu.c:124`) | Leases mapped once at creation with startup MMU flush repeated on reopen |
| `struct drm_pvr_job` (`include/pvr_drm.h:1229`) | `struct gpu_queue_job` where the kernel emits the CDM stream from the program and grid |
| Timeline UFO completion (`pvr_queue.c:942-962`) | Uncached timeline word matched against internal firmware serial |
| Process ID at byte 144 (`pvr_queue.c:1074`, `pvr_rogue_fwif_check.h:190`) | All queues use the [GPU service](../../drivers/gpu/pvr_gpu_service.c) accounting PID. Host memory owners stay separate. See [compute switching](../status/gpu.md). |

## Internal architecture, job page, and memory layout

Each context uses six MIPS firmware objects (compute context, register state,
CCCB control, 1 KiB CCCB ring, VM memory context, and uncached timeline word),
occupying 6 of the 64 MIPS page-table slots alongside the firmware's 19 core
resources (`25 / 64` for the primary context).

Each job slot holds a PDS data block (128 bytes), PDS dispatch program (64
bytes), fence PDS program (64 bytes), CDM stream (grid kernel, fence kernel,
and terminate word), and argument block (for non-inline ABIs). The driver builds the
dispatch and fence programs once. It reuses the grid command until the
dimensions change or a batch replaces its fence with a link. On a single
submission, the driver cleans only the changed command and argument lines.

Leases adopt memory previously acquired with `ss_memory_acquire` (with GPU
access bits) or 2 MiB-aligned `/input/` files, recording a permanent mapping in
the OS memory ledger so `ss_memory_release` cannot free pages while the GPU
address space references them. Because PowerVR silicon erratum BRN 71317 makes
1 MiB and 2 MiB GPU page encodings unsafe on this hardware, every lease maps
with 256 KiB GPU pages (`include/pvr_gpu_vm.h:12-17`) while preserving 2 MiB
lease alignment.

For the Mimus recognition context, the primary queue uses 6 uncached firmware
pages, 22 write-back payload pages (job slots, 7,624-byte USC program, ten
context-switch buffers, and CPU records), and 24 GPU page-table pages plus one
CPU page for their physical-address list. `checks/gpu-queue-storage.py` tests
dynamic sizing with five leases (including a 64 MiB span), a 12 KiB USC
program, and 96-byte argument blocks.

Mimus keeps its GPU glue in its own application repository (`gpu_linear.c`,
`gpu_linear_job.h`, `gpu_linear.cl`) and uses the `GRID` ABI because its
32-byte argument record exceeds the 16-byte inline limit. Because each Mimus
inner loop executes at least 49,152 loads per 32-lane task (for `K = 512..3520`),
the 64 per-task argument-record loads represent at most 0.13% of memory
requests.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Ten open/job/close cycles with a peer job | Returned with ten owner jobs and one peer job verified | [gpu.jsonl](../evidence/gpu.jsonl) `1793558732769026225-99c2d8da` |
| Injected-timeout recovery preserving the peer | Returned with one recovered `HANG`, peer and next owner job verified | [gpu.jsonl](../evidence/gpu.jsonl) `1793560094069288734-8923c447` |
| Two independent contexts plus replacement generation | Three exact jobs verified, overlapping output and stale handle rejected | [gpu-compute-queue.jsonl](../evidence/gpu-compute-queue.jsonl) |
| Full recorded recognition through the queue | Returned with 186 completed GPU jobs | [gpu.jsonl](../evidence/gpu.jsonl) `1793560622000131271-53954059` |
| Direct fast-path vector add (40,056 jobs) | 3.542 µs median submit, 103.667 µs median serial RTT, 3.359 µs/dispatch at batch 64 | [gpu.jsonl](../evidence/gpu.jsonl) `1797898471624297720-2aded398` |
| Four-elements-per-lane inline-argument add | 1,179.3 jobs/s, 886.8 µs serial job (917.2 µs synced), 1,048,576 exact sums | [gpu.jsonl](../evidence/gpu.jsonl) `1797922227585944006-abfa87f0` |
| Kick to timeline per job (historical session) | 80 to 83 µs, 87 µs after ring wrap, 113 µs after MMU flush | [gpu-job-session.jsonl](../evidence/gpu-job-session.jsonl) `gpu-job-session-set30` |
| Host and native models | 14 queue cases, 38 service cases, 204-job replay with 5,870,398 checked sums, 71 constructor-refusal cases | [gpu-compute-queue.jsonl](../evidence/gpu-compute-queue.jsonl) `gpu-compute-queue-host` |

## Risks and limitations

- **Ledger exhaustion.** Context page tables are allocated from the shared OS
  memory ledger after scheduling begins, so an exhausted pool refuses creation.
- **GPU read-only enforcement is unverified on silicon.** Board tests have not
  demonstrated that the GPU MMU faults on a store through a read-only mapping,
  so correctness does not depend on hardware write protection of read-only
  leases.
- **Recovery requires hardware idle.** Automatic recovery resumes the queue
  only after idle checks, reset readback, and platform `OFF` succeed. A shader
  that prevents the GPU from becoming idle leaves resources permanently
  retained.
- **Programs are trusted.** A shader can access every lease mapped into its
  context because the queue validates descriptors without verifying shader
  machine code.

## Open work

1. Qualify reset and recovery records across concurrent additional raw contexts
   on the board.
2. Qualify hardware isolation when external GPU Direct Memory Access (DMA)
   remains active during an unacknowledged hang.
