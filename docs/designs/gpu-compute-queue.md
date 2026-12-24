# GPU compute queue

The primary queue is qualified on the board with ten open/job/close cycles,
a peer job, full recorded recognition and injected-timeout recovery. Additional
raw compute contexts are implemented and checked in the host firmware model.
Recovery from a shader that prevents the GPU from becoming idle remains
unqualified.

The GPU compute queue is the OS service through which an application runs a compute program on the A733 GPU. The application creates a context with one program from `tools/gpu-program-compile.py` and declares leases of memory it holds, submits jobs, and waits for each job's completion record. The application interface is [`include/gpu_queue.h`](../../include/gpu_queue.h). The service worker uses [`include/pvr_compute_queue.h`](../../include/pvr_compute_queue.h) (`drivers/gpu/pvr_compute_queue.c`), and the A733 constructor is [`platform/a733/gpu_queue.c`](../../platform/a733/gpu_queue.c). Every OS image links the service, and a session that grants the gpu device starts it. The external mimus application and [`apps/queue-add`](../../apps/queue-add/README.md) use the same application kit.

Finding 6 of [the layering audit](../layering-audit.md) classes a per-application GPU session as a defect that blocks a second application. An image classifier with a GPU preprocessing kernel must use the queue by adding files under its own `apps/<name>/` directory only. The qualification service that once sat beside the queue (a fixed numerical job with 4,096-byte input and 3,968-byte output limits) was removed on 2026-12-16.

## Retained close, shared clients and fault recovery

One GPU context retains one program, its admitted leases and one published memory map. The main task and each peer declared in the image may share it. Each has one submission slot and one completion queue; only one job executes at a time. The worker selects submitted slots in round-robin order. Application sequence numbers are independent. A separate increasing firmware serial prevents equal sequence numbers from satisfying the wrong job's timeline.

The primary controls device-wide lifecycle. `gpu_queue_close` seals admission, drains its owed record and returns `GPU_QUEUE_BUSY` while the peer still owns work. It preserves the peer's queued job. Successful close includes acknowledged firmware stop, idle checks and platform OFF. `gpu_queue_open` reconstructs firmware context state and repeats startup, health and MMU-cache completion. Program bytes, leases and GPU page tables remain retained. Explicit close stays closed until explicit open; thermal parking reopens automatically.

A READY job timeout or decoded reset event starts automatic recovery when the native backend's clock, power ownership and session remain valid. The worker masks interrupts and stops kernel traffic, then runs the unacknowledged stop plan (`pvr_gpu_stop_init_unacknowledged`, derived from the pinned open driver's `pvr_power_reset` and `pvr_fw_stop`): mandatory Sidekick, BIF and SLC idle polls, full soft reset, the completed reset read and platform OFF. The [reset completion contract](gpu-recovery-reset-readback.md) defines that read. Only completed isolation and firmware-memory reclaim permit the failed job's FAULT record. The failed job is never replayed.

Recovery reconstructs the primary firmware state, increments the service
epoch and requires fresh health and MMU-cache completion before another kick.
The primary peer's queued job retains its buffers and kick deadline.
Additional contexts return one terminal record per accepted job after
proved isolation. The expired job reports HANG and other in-flight jobs
report RESET. The owner can collect those records and create a new context
after recovery. `gpu_queue_recover` waits for this bounded recovery and does not consume a caller's owed record.

Stop is bounded by 300 ms and READY by one second from first fault detection, both clipped to the service's lifetime bound (`OS_NO_DEADLINE_US`, `apps/os/os.h`) and the returning-image workload cutoff. A failed idle check, reset write or read, OFF, restart, clock or session check leaves the service failed and its backing retained. No fault record returns buffer ownership after unproven isolation. Recovery does not force reset through an idle failure, so arbitrary stuck hardware requires external recovery.

Final application completion drains work and seals the context before the CPU return or resident task suspension. All caller slots, records, service replies, IRQ wakes and recovery work must be quiescent. A successful reversible close provides the same GPU quiescence prerequisite for a future system sleep path; complete system suspend and wake are not qualified. Returning images produce an untouched receipt when GPU construction was skipped (an application that never uses the GPU); it requires an admitted application, its current task, entirely zero GPU state and an unexpired return deadline.

The image's sharing declaration appears in [the application interface](app-abi.md). The example peer application ([`apps/gpu-queue-peer`](../../apps/gpu-queue-peer/README.md)) uses independent mutable ranges. Separate application address spaces and GPU programs are outside the shared-context implementation. The vendor power, voltage, operating point and firmware-start sequence are unchanged.

## Context resources and job limits

The application declares its job deadline, lease count and maximum submission
sizes when it creates the context. The worker sizes its storage before it
adopts memory or opens the device.

| Quantity | Given by | Where it is bounded |
| --- | --- | --- |
| Job time | `job_us` of `gpu_queue_context_create` | At least 1 µs. The hang bound, the reply window and the ring-staging bound derive from it |
| Caller tasks | The main task and the image's declared GPU peers | Each peer uses a [distinct core outside the main affinity and real-time partition](app-abi.md#trusted-gpu-peers-share-the-applications-gpu-context). The GPU service also reserves a ticket for the thermal owner, which submits no jobs. |
| Jobs retained | `outstanding_jobs` of the context | Direct submission reserves the declared GPU payload slots and CPU records. A zero declaration reserves the slots that fit in one page, with room for at least one slot. The PDS job span starts at `0xda001e0000` and ends at or before the context-switch terminator at `0xda001f0000`. Uncached slots start after the timeline's 64-byte cache line. The worker path retains one job per client. |
| Leases per context | `lease_count` | Each lease occupies at least 2 MiB of the 36-bit physical address space. The worker allocates one lease record and one GPU mapping per request. |
| Bindings per job | `max_bindings` | The declaration sizes the retained cache ranges and argument block. The count is a 16-bit field. |
| Argument bytes per job | `max_argument_bytes` | The declaration sizes the argument block. The count is a 16-bit field. The program ABI and PDS aperture bound the block. |
| Translation-table pages | admitted GPU mappings | One root page, one directory per occupied 1 GiB region and one leaf per occupied 2 MiB region. The worker allocates the exact plan from the unified memory ledger. |
| Program bytes | the program descriptor | The worker allocates 4 KiB pages for the complete USC program plus 32 bytes of instruction prefetch. The GPU instruction address must fit in the 4 GiB USC heap. |

Applications can provide lease, binding and argument spans to use more
entries than fit in the small inline descriptors. A zero `max_bindings`
selects the capacity of the inline job arrays, subject to the program ABI.
For an explicit declaration the worker rounds the 320-byte firmware prefix
and the largest argument block up to a 64-byte cache line. For the inline
argument ABI the header holds the argument block itself.

The primary context owns device open, close and reopen. The owner task can
attach additional raw contexts while the device is ready. Each has its own
program, client command ring, GPU address space, timeline and job records.
The power lifetime, kernel command buffer and interrupt remain shared.

The worker allocates each additional context's firmware objects from the
MIPS heap and flushes the translation caches before publishing its handle.
The common context carries its own ring addresses, memory context address
and firmware ID. The ID routes a firmware reset to that context. The
application handle uses a separate generation that is never reused.
The Vulkan winsys has its own context interface and lifecycle.

Destroying an additional context requires all its records to be collected.
The worker sends firmware CLEANUP, removes the MIPS mappings and completes
an MMU flush before it releases the leases, tables and payload. It removes
the handle from the lookup list and waits for readers before freeing its
record. These commands follow the pinned Linux reference
`pvr_queue.c:1059–1079`, `pvr_fw.c:1096–1138` and the common-context and reset records
in `pvr_rogue_fwif.h:720–727,1343–1355`.

The write-back allocation holds the application program, ten context-switch
images, the lease and mapping arrays and CPU job records. The chosen cache
policy places GPU job slots in that allocation or in uncached memory after
the timeline's first cache line.

## The application interface

The interface is plain C without FreeRTOS types, so host checks and applications share it. The calls run in the application's GPU client task, which the image binds to a GPU service client slot before the scheduler starts (`pvr_gpu_service_bind`). The caller makes an atomic store or load in shared memory and the EL1 worker does the device work ([application interface](app-abi.md), "Applications call the OS through plain functions that are safe at EL0").

### Creation opens the device, maps the leases and loads the program

The creation call takes the job bound `job_us`, the program descriptor, lease
requests and the maximum submission sizes. It sends a GPU service ticket and
waits at most `wait_ticks`. A reply that arrives after the wait stays with the
pending ticket. The next creation call collects it. A caller that supplies an
external lease span keeps the span mapped and immutable until creation
completes.

The worker, with the device COLD:

1. checks the program descriptor and every lease request against the application's memory;
2. copies the program into the context's program pages;
3. plans the mappings, acquires the planned GPU table pages and builds the context's GPU address space once;
4. cleans and invalidates each GPU-written lease once;
5. builds the firmware compute context;
6. runs the OPEN sequence and replies when the device is READY.

The first creation opens the device. `gpu_queue_close` stops the device
once all contexts have drained. It retains the primary context for
`gpu_queue_open`. A proved stop retires the additional contexts, which the
owner can destroy or replace with new handles after reopen. Final application
completion drains the records the owner still holds and seals the device.

### Direct submission and completion bypass the request queue

The application enters the kernel to submit a job. The kernel checks the
declared sizes, binding ranges and workgroup counts. External binding and
argument spans must stay mapped and immutable until the call returns.

The queue copies the argument block into the GPU slot and saves the output
ranges until collection. Submission returns BUSY when no slot is free or a
retained record in any context still owns an overlapping writable range. The interrupt records timeline
progress and notifies the waiting application task. The caller collects the
record and acquires the output cache ranges in the kernel.

The worker transport copies the admitted job into a caller-owned slot before
sending its wake notification. The worker validates the saved job before it
stages the commands and publishes its completion record.

### A job binds leases in place

A binding names a lease, the byte offset in it that the program receives as a GPU address, and a byte range for cache maintenance (`struct gpu_queue_binding`). The queue copies no buffer data. Maintenance follows the access bits of the lease's memory and touches only the declared range, rounded out to 64-byte lines:

| Memory access | At creation | Before the kick | After the timeline update |
| --- | --- | --- | --- |
| CPU read and write, GPU read | None | Clean the range to the point of coherency | None |
| CPU read, GPU write | Clean and invalidate the whole lease | None | Clean and invalidate the range (`DC CIVAC`) |
| CPU read, GPU read | None | None | None |

- **CPU read and write, GPU read** (mimus's arena): the CPU writes through a write-back mapping, so each job's range is cleaned before the kick.
- **CPU read, GPU write** (mimus's output): the CPU mapping is read-only at EL1 and EL0, because AArch64 has no access encoding that is writable at EL1 and read-only at EL0 (`platform/a733-smp-cached/memory.c:109-117`). Reads leave clean lines. The clean and invalidate at creation removes lines from boot-time accesses and the one after each job removes lines the CPU read before the GPU wrote. `DC IVAC` would fault on the read-only mapping (`docs/designs/gpu-recognition.md:235`), so both use `DC CIVAC`, which needs read permission only.
- **CPU read, GPU read** (read-only inputs, such as mimus's model files): nothing writes them after the context is created.

Creation refuses a region with both CPU write and GPU write, because a CPU store between the clean and the invalidate would be written back over GPU output. It also refuses a region without CPU read, because `DC CIVAC` needs it. A range of zero bytes skips maintenance. The range limits maintenance only: the GPU MMU confines a program to the leases of its context, and a program can read any byte of any lease and write any byte of a GPU-writable one.

### Programs keep the compiler's two-pointer register layout

Profile 3 of `compile.py` admits programs with two 64-bit pointer arguments in unified registers 0-3, the flat local index in unified register 4, the workgroup IDs in coefficients 0-2 and the group counts in coefficients 4-6 (`tools/gpu-program-compile.py:161-167`; the seven coefficients are not OpenCL shared memory, and shared registers and scratch remain unsupported). The queue assigns the two pointers:

- **Unified registers 0-1:** the job's argument block, holding the GPU addresses of bindings 1 to n-1 as 64-bit words, then the job's argument bytes.
- **Unified registers 2-3:** the GPU address of binding 0 (the second pointer register).

The mimus kernel reads this layout: a 32-byte record with the weight and code addresses first and four shape words after them, and the output region in the second pointer (`shaders/pvr_mimus_linear.cl`). Every lane of a GRID program loads the record itself, so a task makes 32 requests for the same bytes.

A program that uses the inline argument ABI (`GPU_QUEUE_ABI_GRID_INLINE`, `compile.py --inline-arguments`) receives the argument block itself, so no lane loads its arguments from memory:

- **Unified registers 0-1:** block bytes 0-7.
- **Unified registers 2-3:** the GPU address of binding 0.
- **Unified registers 4-5:** block bytes 8-15; bytes past the block's end read as zero.
- **Unified register 6:** the flat local index.

The PDS dispatch program writes these registers once per task, with one extra data write (`DOUTW`) for registers 4-5. The queue programs in this repository use this ABI: the one-element add (`apps/queue-add/vector_add.cl`), the four-elements-per-lane add (`apps/accel-overlap/add4/vector_add4.cl`) and the counter build's two-mode add (`apps/accel-overlap/add4inline`). On the board, loading the four-elements-per-lane add's arguments once per task instead of in every lane ran it 1.54 times as fast ([concurrent-accel.md](concurrent-accel.md#arguments-once-per-task)). The one-element add in this form returned exact outputs over ten owner jobs and one peer job on port 3-1, at a median 119 µs per job against 120 µs for the per-lane form on port 3-3 (entry `1794736423674967053-cdb3e5f2`). A three-task job saves at most 0.74 µs, so per-job work sets its time. The four-elements-per-lane add's inline form has host checks only: it ships only in accel-overlap's GPU-width build, which has not run since the change. Such a job may carry at most 16 block bytes (`GPU_QUEUE_INLINE_BYTES`), for example one binding address and 8 argument bytes. The limit comes from the job page: the dispatch program fills all 16 instruction words of its 64-byte code line. `checks/gpu-queue-inline.py` runs the job writer's PDS data and program through an emulator of the PDS data and dispatch instructions, and compares the registers they write with the registers each compiled program reads.

A program descriptor (`struct gpu_queue_program`) carries the code, its byte length, the compiler's temporary count, coefficient count and local size, and the three digests the compiler manifest records. The queue checks the descriptor's fields at creation. It cannot check the code's memory behavior: programs are trusted, and source admission is an offline review step. The trusted PCO usclib profiles take 32 local lanes and two pointer arguments, and no kernel barriers, atomics, scratch, spilling, textures or library linkage; no hash can prove the behaviour of arbitrary USC code. The local-memory ABI is in [gpu-compute-local-memory.md](gpu-compute-local-memory.md).

### The worker repeats every check on its own copy

| Check | Where | Refusal |
| --- | --- | --- |
| Context open | Submit, worker | REFUSED, `CLOSED` |
| Nonzero binding count within the declared size and lease indices below the lease count | Submit, worker | REFUSED, `BINDING` |
| Binding address and maintenance range inside the lease | Worker | REFUSED, `RANGE` |
| Sequence above the caller's last sequence and below 2^32 - 1 | Worker | REFUSED, `SEQUENCE` |
| Each group count nonzero | Submit, worker | REFUSED, `GRID` |
| Argument bytes within the declared size | Submit, worker | REFUSED, `ARGUMENTS` |
| For an inline-argument program, the argument block at most 16 bytes | Submit, worker | REFUSED, `ARGUMENTS` |
| `not_after_us` not passed at the kick | Worker | REFUSED, `DEADLINE` |

Lease access needs no per-job check, because creation already refused the combinations that maintenance cannot serve. Every check compares against the context's lease table, which never changes after creation. The EL0 call checks every page of an external job span before reading it. A refused job gets a REFUSED record and nothing reaches the client ring.

### REFUSED, PARKED and FAULT reach the application, which decides

The queue never computes a job on the CPU. Results follow section 1.8 of [the performance architecture](../performance-architecture.md):

- **REFUSED:** nothing reached the device and the context stays usable. The application may run the work on the CPU; mimus does so (`apps/os/gpu_hook.cc`).
- **PARKED:** explicit close, thermal parking, recovery or final retirement prevents submission. Nothing was queued by this call. Explicit owner OPEN ends manual close; thermal policy ends thermal parking.
- **FAULT:** an isolated failed job produces its own FAULT record. Successful recovery leaves the context usable and preserves the peer's queued work. Permanent isolation or restart failure retains every resource and any unpublished owed record. A scalar FAULT result alone does not prove device isolation or return buffer ownership. The application may end its run; mimus ends it on FAULT.

### Each context has a hang bound, and each job may have a kick deadline

- **Job bound:** `job_us`, at least 1 µs, from the kick to the timeline update.
- **Kick deadline:** `not_after_us`, optional. A job still in the slot at that time, for example during a performance hold, gets a REFUSED record with `DEADLINE`. A recognizer with a fixed service window uses it to bound GPU work it would otherwise wait for.
- **Creation and close:** each takes `wait_ticks`.

### The objects follow the upstream PowerVR driver

| Upstream (`linux-orangepi` `2ac08e8c7`, `bsp/drivers/gpu/imagination`) | Queue |
| --- | --- |
| `DRM_IOCTL_PVR_CREATE_CONTEXT` with a VM context handle and priority (`include/pvr_drm.h:764`, `pvr_context.c:280-311`) | `gpu_queue_context_create`; one address space per context; no priority |
| GEM object mapped by `DRM_IOCTL_PVR_VM_MAP` (`include/pvr_drm.h:645`, `pvr_vm.c:735`), MMU flush on change (`pvr_mmu.c:124`) | Leases mapped once at creation; no per-job map flush, and the startup flush repeats after restart |
| `struct drm_pvr_job` with a caller-built command stream (`include/pvr_drm.h:1229`) | `struct gpu_queue_job`; the worker builds the CDM command from the program and grid, so applications never write firmware commands |
| Done fence signalled when the queue's timeline UFO reaches the job's seqno, signed compare (`pvr_queue.c:942-962`) | Record posted when the timeline reaches the worker's internal serial, retaining the caller's job sequence |

This design uses the upstream driver source only, and no information from the firmware binary.

## The queue runs inside the GPU service worker

The GPU service worker keeps the firmware, the kernel command queue, power, the clock, the interrupt, the lifecycle and the request queue. The queue owns the context's firmware objects, its client ring, its job page and its slot. The worker calls the queue directly (`pvr_compute_queue_prepare`, `_publish`, `_objects`, `_submitting`, `_progress`, `_hold`, `_release`, `_poll`, `_reopen`, `_close`, `_deadline`, `_abort`, `_event`); there is no component table.

The queue uses 6 firmware objects: compute context, register state, client-ring control, client ring (1 KiB), memory context and timeline. With the firmware's 19 resources they use 25 of the 64 entries of the MIPS table (`include/pvr_fw_state.h:13`, `include/pvr_mips.h:7`). They join the table at OPEN, because the firmware table has no live update.

### The job page is written once at creation

The context has one job page in the PDS heap:

| Bytes | Contents | Written |
| --- | --- | --- |
| 0-127 | PDS data: task word, group counts, the two pointer constants; for an inline-argument program, the argument block's 16 bytes at bytes 80 and 112 | At creation; the binding-0 address and the group counts again only when they change; the inline argument block on every job |
| 128-191 | PDS dispatch program | At creation |
| 192-255 | Fence PDS program | At creation |
| 256-315 | CDM stream: the grid kernel, the fence kernel, the terminate word | Per job |
| 320-407 | Argument block: binding addresses, then argument bytes; unused by an inline-argument program | Per job |

The worker writes the PDS data with `pvr_compute_job_grid_pds_abi`. For an inline-argument program it writes the argument block into the PDS data with `pvr_compute_job_grid_inline` on every job, so the per-job clean also covers the PDS data line at bytes 64-127. A program that reads no group counts, such as mimus's, keeps zero counts there; the CDM stream carries each job's grid. Per job the worker writes the CDM stream with `pvr_compute_job_grid_cdm`, the argument block and the 8-byte timeline UPDATE. It rewrites the binding-0 pointer only when the address differs from the previous job's, and the group counts only for a program with seven coefficients and only when they change. The per-job bytes are contiguous from byte 256, so one cache-clean operation covers them. The 96-byte firmware compute command points at the CDM stream and is built once with `pvr_compute_job_command`.

### Completion reads one timeline word

On each READY step after an interrupt, the queue reads the context's timeline word, one uncached load. When it equals the active job's internal firmware serial, the worker cleans and invalidates the job's GPU-written ranges, checks the job bound once more and posts the caller's sequence in the record. A value matching neither the previous nor the active firmware serial produces FAULT `TIMELINE`.

### The wake cannot be lost

The slot state, the lost flag and the wake flag are atomics, and every access on both sides is sequentially consistent (`include/pvr_compute_queue.h`, comment above `pvr_compute_queue_wake`):

1. The client writes the job into the slot, then stores SUBMITTED to the slot state.
2. The client exchanges the wake flag with 1. If the old value was 0, it sends one wake message to the worker's request queue.
3. The worker, on that message, stores 0 to the wake flag, then loads the slot state. If the state is SUBMITTED, it takes the job.

All these operations fall in one total order. Either the worker's clear precedes the client's exchange, which then reads 0 and sends, or the client's store precedes the worker's load, which then sees SUBMITTED. In both cases the worker takes the job, so it can wait with `portMAX_DELAY` when idle. At admission the GPU service allocates one reply slot per registered client. Its request queue has space for one outstanding request per client, one coalesced interrupt wake and one compute-queue wake.

### The performance hold names no client

1. HOLD calls `pvr_compute_queue_hold` on each worker step. The queue stops kicking and returns 1 once nothing is in flight. A job submitted during the hold stays in the slot.
2. When the queue returned 1, the worker starts `pvr_gpu_clock_hold`. RATE and VOLTAGE run only while held.
3. RELEASE resumes the clock and then calls `pvr_compute_queue_release`, which kicks the waiting job.

The client sees a later record instead of a HELD result. A job whose `not_after_us` passes during the hold gets a REFUSED record at that time, because the worker's wait includes that deadline.

### Device OPEN and CLOSE belong to the OS GPU runtime

The primary application requests reversible device transitions through `gpu_queue_close` and `gpu_queue_open`. The OS GPU runtime performs privileged device sequencing and thermal transitions. The peer cannot request lifecycle changes:

- context creation runs the OPEN sequence before its reply;
- thermal throttling calls `pvr_compute_queue_close` and then CLOSE; jobs submitted while closed return PARKED;
- return to normal reopens the device. `pvr_compute_queue_reopen` restores the firmware memory-context record and the firmware context. The timeline restarts at the last internal firmware serial, each caller keeps its own application sequence, and the GPU tables stay published and unchanged;
- the image's return path closes and parks the device ([normal return](gpu-normal-return.md)).

## Memory and MMU

### Leases adopt memory by address

A lease request names an address and a byte count. The address is the one that `ss_memory_acquire` returned for memory taken with a GPU access bit ([application interface](app-abi.md)). Virtual address equals physical address. The count is a multiple of 2 MiB, at most the memory's size; zero takes all of it. The queue refuses a lease that intersects another extent. The platform's CPU tables and the read-only CPU mapping of GPU-written memory come from that design. The queue adds no region table and no CPU mapping rule. The device-memory pools back no lease, so no application buffer is cleared through a write-back alias. Program copies are confined to the immutable `sunstone_gpu_program` section admitted from application objects.

Every lease maps with 256 KiB GPU pages. BRN 71317 makes the hardware encodings for 1 MiB and 2 MiB pages unsafe on this GPU, and the shared A733 planner refuses larger pages. One 2 MiB GPU region uses one page size (`include/pvr_gpu_vm.h:12-17`). Lease alignment remains 2 MiB.

### The map is built once

`pvr_gpu_vm_build` zeroes the firmware memory-context record and writes the catalogue marker `UINT32_MAX` into it, and requires the table extent to be the planned size. A rebuild while the firmware holds the context would reset a record the firmware owns, so the queue builds the map once, at creation, while the device is COLD:

1. The mapping list holds the declared leases and the job, program and context-switch spans at their fixed heap addresses. The worker allocates the spans at CREATE and sorts the mappings by address.
2. `pvr_gpu_vm_require` counts the table pages. The worker allocates them and their physical-address list in one write-back extent from the unified memory ledger. If allocation fails, the worker releases its private payload, tables and firmware object storage before it returns the refusal.
3. `pvr_gpu_vm_build` writes the tables and the memory-context record; `a733_gpu_vm_memory_publish_begin` and `_poll` clean the table pages.

The map then never changes. Reopen restores the memory-context record from the saved root page without rebuilding the tables, and startup still requires MMU-cache completion before READY after reopen or recovery. The mimus mappings need 15 data leaves in one 1 GiB catalogue entry and the planner's 24 table pages (confirmed by the host check). The worker cleans the write-back tables and payload before GPU access. Firmware objects use the uncached device mapping. The standalone firmware diagnostic supplies its own reserved pools.

### Resources for the mimus context

| Resource | Queue, mimus context |
| --- | --- |
| MIPS firmware objects | 6 |
| Uncached firmware pages | 6 |
| Write-back payload pages | 22 for one page of job slots, the 7,624-byte USC program, the context-switch images and one page of CPU records |
| GPU table pages | 24, plus one CPU page for their physical addresses |
| CPU-side state | `struct pvr_compute_queue` with caller records and completion queues sized by image admission |

The AArch64 host check uses five leases, including a 64 MiB span, a 12 KiB USC program and slots for five bindings and 96 argument bytes. It walks the last lease translation, checks every code page and the zeroed prefetch page, and retries creation after releasing memory. See `checks/gpu-queue-storage.py`.

## The interrupt route follows the application's main core

The application-interface design generates the interrupt routes: GPU 95 goes to the application's main core (`ss_main_core()`). The worker task's affinity mask must name the same core, because the interrupt table's dispatcher refuses delivery on any other core (`platform/a733-smp-cached/irq_table.c:31`). The OS GPU runtime creates the worker with the generated route's core, and the image link check compares the two.

## mimus is an ordinary client

The mimus GPU glue lives in mimus (`apps/mimus/gpu_linear.c`, `gpu_linear_job.h`, `gpu_linear.cl`); the OS holds no mimus tensor table or tag geometry.

### Setup at the start of recognition

1. `mimus_gpu_context` fills the configuration: `job_us`, the linear-layer program and the four leases above.
2. `gpu_queue_context_create` opens the device and returns the lease addresses.
3. Tensor admission over the placement table checks each weight extent against its model lease.

### The job record mimus passes

`mimus_gpu_linear_job` fills this record for one slice of `rows` activation rows:

| Field | Value |
| --- | --- |
| `sequence` | The recognizer's next sequence, rising through the boot |
| `groups` | `{⌈n_gpu / 16⌉, ⌈rows / 32⌉, 1}` |
| Binding 0, output | Lease 0, address 0; maintenance `[65536 - 4·tags, 65536 + sums)` |
| Binding 1, weights | Lease 1 or 2, the tensor's model file; address = weight row 0 of the tensor; no maintenance |
| Binding 2, codes | Lease 3; address = `x_offset`; maintenance = the code extent rounded to 64-byte lines |
| Arguments, 16 bytes | K in bits 0-15 and n_gpu in bits 16-31; `rows`; weight stride in bits 0-15 and code stride in bits 16-31; `sequence` |

Here `tags` = ⌈n_gpu / 16⌉ × ⌈rows / 32⌉ × 32 words and `sums` = `rows × n_gpu × (K > 512 ? 8 : 4)` bytes.

### What mimus keeps

mimus keeps one job in flight, the sequence and tag check of each OK record, the comparison of every sum with a CPU sum, CPU computation of refused jobs and the end of the boot on FAULT. It also keeps the CPU path while the device is closed for thermal throttling (the queue reports PARKED).

### mimus keeps the per-lane argument load

The mimus kernel uses the GRID ABI. Its argument record is 32 bytes, which exceeds the 16-byte inline limit, so every lane loads the record in two 16-byte loads: 64 requests per 32-lane task. The kernel's inner loop makes 3K loads per lane, at least 49,152 per task for K from 512 to 3,520. The record loads are therefore at most 0.13% of the kernel's requests; in the four-elements-per-lane add they were 48% of its requests. Three ways to load the record once per task are known, and none is implemented:

- **A larger dispatch program.** The PDS program writes all 32 bytes into unified registers as data words, as the inline ABI does for 16. Its code grows to 18 instruction words (72 bytes), against 15 for a GRID program and 16 for an inline-argument program, and no longer fits the 64-byte code line. Its data grows to 152 bytes, against 112 and 128. The data, code, fence, CDM and argument areas of the job page all move, for every program. Each job cleans at most 5 cache lines, against 3 for a GRID job and 4 for an inline-argument job, and each task runs two more PDS data writes (`DOUTW`) than an inline-argument task.
- **Lane 0 loads the record and shares it through local memory.** Requests per task drop from 64 to 2. The serial memory waits stay, because every lane waits at a barrier for lane 0's loads. The record takes 8 local words, and the kernel moves to the local-memory ABI (`compile.py` profile 4). The pinned compiler does not make this change itself: in the counter build's two-mode add, the uniform record load is issued in every lane. The kernel source must therefore express it.
- **The PDS copies the record from memory into unified registers 0-7 with `DOUTD`.** The dispatch program keeps the GRID program's 15 instruction words and 112 data bytes, and the job page is unchanged, so no job pays an extra cost. The program's unified register allocation grows from 8 to 12. Each task makes one 32-byte copy instead of 64 requests, and each lane has two fewer memory waits. The instruction's destination field selects the unified store or the common store (`src/imagination/csbgen/rogue/pds.xml`, `DOUTD_DEST`). Every `DOUTD` control word in pinned Mesa selects the common store. These are the words built by `pvr_pds_encode_dma_burst`, the compute program's work-group count copy in `src/imagination/vulkan/pds/pvr_pds.c`, and the command-buffer, blit and SPM programs. Mesa fills unified registers from memory only with `DDMAD`, for vertex attributes (`src/imagination/vulkan/pds/pvr_pipeline_pds.c`). A unified-store `DOUTD` for a compute task therefore needs a board run before any program depends on it.

A change to the mimus kernel goes on the sunstoneos branch of the mimus port.

## Performance and failure classes

Budgets per job: submit to kick in one worker step with no tick wait; one client record; no queue round trip to deliver a result; no copy of input or result bytes. Also at most 57 transport and 6 maintenance `DSB SY`; at most 27 translations, all in the backend; 23 aligned uncached ring stores; and hang detection at `job_us` plus at most the 4 ms backup poll. The per-job admission compares (every compared field changes per job) and the copy of the 160-byte job description (the worker must not read fields the client can still change) are the heavier forms used; buffer data is never copied. The estimated added CPU time is at most 0.5 µs per job on an A76, not yet measured on the board ([record](../evidence/gpu-compute-queue.jsonl) `gpu-compute-queue-submit-cost`).

The worker caps its wait at 4 ms while a job is in flight until the GPU interrupt is qualified on a board; a lost interrupt then costs at most 4 ms on that job instead of a FAULT at `job_us`. It keeps its one-tick wait while a masked event batch remains, and an idle worker waits with `portMAX_DELAY`.

| Failure | Class (performance architecture 1.8) | Retained |
| --- | --- | --- |
| Malformed or inadmissible job | Refused before device access | Nothing; context usable |
| Kick deadline passed in the slot | Refused before device access | Nothing |
| Creation refused (region, program, pool) | Refused before device access | Pages acquired so far, retained for the boot |
| Device CLOSE with acknowledged stop | Known terminal state | Context pages and tables, for reopen |
| Job timeout or reset with proved idle, reset and OFF | Isolated failed job | Context, leases and queued peer job survive restart |
| Failed isolation, timeline mismatch, cache or I/O fault, failed restart | State unknown | Every resource and any unpublished owed record; service FAILED |

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Ten open/job/close cycles with a peer job | returned; ten owner jobs, one peer job | [gpu.jsonl](../evidence/gpu.jsonl) `1793558732769026225-99c2d8da` |
| Injected-timeout recovery preserving the peer | returned, one recovered HANG fault, peer and next owner job completed | [gpu.jsonl](../evidence/gpu.jsonl) `1793560094069288734-8923c447` |
| Full recorded recognition through the queue | returned, 186 completed GPU jobs | [gpu.jsonl](../evidence/gpu.jsonl) `1793560622000131271-53954059` |
| Kick to timeline per job | 80 to 83 µs, 87 µs after a ring wrap, 113 µs after an MMU cache flush | [gpu-job-session.jsonl](../evidence/gpu-job-session.jsonl) `gpu-job-session-set30` |
| Host and native models | 14 queue cases, 38 service cases, 204-job replay with 5,870,398 checked sums, 71 constructor-refusal cases | [gpu-compute-queue.jsonl](../evidence/gpu-compute-queue.jsonl) `gpu-compute-queue-host` |

## Risks and limitations

- **Additional contexts have host evidence.** QEMU exercises both raw rings, one shared interrupt, cleanup, a secondary hang and recreation. The primary queue has separate board evidence.
- **The map is built after the scheduler starts**, from a pool that other tasks can also use. An exhausted pool refuses the creation.
- **GPU read-only mappings are not shown to be enforced.** The board has not shown that the GPU MMU refuses a store through a read-only mapping (`apps/os/dispatch.c:228-230`). The queue does not rely on it.
- **Recovery requires hardware idle.** A timeout or reset resumes the retained queue only after the reset and OFF proof; a failed isolation or restart keeps every resource retained. The timeout test does not cover a shader that never becomes idle.
- **Programs are trusted.** A program can reach every lease of its context; the queue checks descriptors only.
- **Compound transport, backup and restoration checks** belong to the external application launcher, not to the OS check of native retirement captures and the generic decoder.

## Open work

1. Qualify concurrent raw contexts and their reset records on the board.
2. Measure caller CPU time from submission to the kick and measure kick-to-timeline time for an eight-job run.
