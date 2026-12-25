# Mimus on the generic GPU compute queue

The pinned Mimus speech recognizer ran a 512-frame audio recording on port 3-1
with eight CPU workers over the generic SunstoneOS GPU compute queue. The GPU
completed 336 exact-sum linear jobs and powered off cleanly
([status/mimus.md](status/mimus.md), [status/gpu.md](status/gpu.md)). That
matched board run verified every GPU sum against CPU arithmetic, and the
application can fall back to CPU execution whenever a job is refused.

SunstoneOS provides a general-purpose compute queue through its
[application kit](designs/app-abi.md) and keeps application-specific code out
of the OS. Mimus owns its exact-sum shader, tensor admission rules, job sizing,
output tags, and floating-point read-out inside its own repository pinned by
[apps/mimus/source.json](../apps/mimus/source.json). Source paths beginning
with `sunstoneos/` below belong to that external Mimus checkout.

## Components and ownership

| Component | Source | Responsibility |
| --- | --- | --- |
| Public queue | [gpu_queue.h](../include/gpu_queue.h), [gpu_queue.c](../drivers/gpu/gpu_queue.c) | Context handles, memory leases, job submission, and completion records |
| Compute queue driver | [pvr_compute_queue.c](../drivers/gpu/pvr_compute_queue.c), [pvr_compute_queue.h](../include/pvr_compute_queue.h), [pvr_compute_fast.h](../include/pvr_compute_fast.h) | Client slots, command ring, timeline fences, direct submission, and bounded job progress |
| GPU service | [pvr_gpu_service.c](../drivers/gpu/pvr_gpu_service.c) | Firmware lifecycle, interrupt routing, scheduling, and timeout recovery |
| Native queue construction | [gpu_queue.c](../platform/a733/gpu_queue.c), [a733_gpu_queue.h](../include/a733_gpu_queue.h) | Pool pages, virtual memory mappings, context-switch programs, and firmware context |
| OS runtime | [gpu.c](../apps/os/gpu.c) | Queue construction, Interrupt ID 95 (IRQ95) binding, thermal park and reopen, and final retirement |
| Mimus context and program | `sunstoneos/apps/mimus/gpu_linear.c`, `gpu_linear_program.c` | Model, arena, and output leases, tensor admission, and compiled shader |
| Mimus job adapter | `sunstoneos/apps/mimus/gpu_linear_job.h` | Job bounds, argument words, bindings, cache extents, and tag validation |
| Mimus engine hook | `sunstoneos/apps/os/gpu_hook.cc` | Splits linear calls into jobs, verifies sums, and feeds engine read-out |

The generic queue supports a primary context plus dynamically allocated
additional contexts, arbitrary lease counts (`GPU_QUEUE_INLINE_LEASES = 4`
inline or an external `lease_requests` array), multiple admitted caller tasks,
and pipelined or batched job slots sized to the caller's declared
`outstanding_jobs`. Mimus opens one context with its four leases (two model
regions, activation arena, and output region) and keeps one job in flight per
linear call. The native mapping planner caps workload GPU pages at 256 KiB
(`page_shift = 18`, matching silicon erratum BRN 71317) and enables GPU
System-Level Cache (SLC) caching on workload leases while managing coherency
with per-job CPU cache maintenance and firmware cache flushes. See
[gpu-compute-queue.md](designs/gpu-compute-queue.md) and
[gpu-slc-coherence.md](designs/gpu-slc-coherence.md) for admission, ownership,
and lifecycle contracts.

## One job

1. **Context creation and lease checks.** Mimus acquires its two model buffers,
   activation arena, and output buffer through `ss_memory_acquire`, opens its
   queue context, checks every tensor extent against the returned leases, and
   bounds each job by output capacity, workgroup count, and arithmetic budget.
2. **Job submission.** The engine hook builds a `gpu_queue_job` carrying a
   monotonic sequence number, buffer bindings, cache sync ranges, and shader
   arguments. The queue validates every binding and extent, runs declared CPU
   cache cleans, and writes firmware command `COMPUTE` (205), timeline `UPDATE`
   (213), and `KICK` (101).
3. **Completion and output visibility.** On the integrated OS fast path, the
   GPU completion interrupt on IRQ95 reads the uncached hardware timeline and
   wakes the waiting caller directly through FreeRTOS task notification index 2
   (`SS_NOTIFY_DEADLINE`), while the GPU service worker monitors job deadlines
   and firmware events. Output cache invalidation runs before the caller reads
   the completed output buffer.
4. **Tag and numerical verification.** Mimus requires the returned record's
   sequence to match and verifies every lane's sequence tag inside the output
   buffer. Qualification builds also compare every GPU sum against CPU `int64`
   arithmetic before passing results to engine read-out. The next job reuses
   the output region only after all reader workers finish.

[gpu-mimus.md](gpu-mimus.md) details the exact-sum arithmetic and tag layout.
SunstoneOS accepts any application-owned compute shader through the same
interface. [queue-add](../apps/queue-add/README.md) provides a standalone
vector-addition consumer with no Mimus dependency.

## Failure classes

The public queue separates pre-submission refusals, thermal parking, job
timeouts, and latched device faults. A refusal before submission lets Mimus
execute that layer on the CPU without losing the context. Output reuse requires
a completion matching the exact submitted sequence, preventing stale data from
being read. A timeout does not prove the GPU stopped executing. Reclaiming
buffers or resuming work after a timeout requires the service's documented
quiescence, reset, and hardware isolation checks
([gpu-fast-path.md](designs/gpu-fast-path.md)).

## Lifecycle and power limits

The shared power and performance controller runs the GPU at the vendor's
1008 MHz and 960 mV operating point by default. A healthy context close powers
off the GPU while keeping its page tables and memory leases ready for a fast
reopen. Timeout recovery requires idle confirmation, hardware reset, firmware
`OFF`, and firmware memory reclamation before reopening. If hardware isolation
fails, all buffers and owed completion records stay retained. Final OS shutdown
requires every caller to quiesce before retiring the GPU. A
[passive CPU thermal trip](status/power-thermal.md) under mixed load let
accepted GPU jobs drain cleanly, while repeated recognition restarts and
physical fault recovery mid-inference remain open work.

[checks/gpu-queue.py](../checks/gpu-queue.py) tests the generic queue and
service model on the host, while the Mimus repository hosts shader, read-out,
and recognition checks. [GPU status](status/gpu.md) lists all qualified board
workloads and evidence records.
