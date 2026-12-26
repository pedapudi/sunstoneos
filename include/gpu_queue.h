#ifndef SUNSTONE_GPU_QUEUE_H
#define SUNSTONE_GPU_QUEUE_H
/* The GPU compute queue: the application interface of the OS GPU compute
 * service (docs/designs/gpu-compute-queue.md).
 *
 * An application creates a context with one program and declares its memory
 * leases and submission shape. The native path retains
 * the declared number of outstanding jobs across all clients and returns one completion
 * record per job. A job binds leased ranges in place, gives
 * a grid of workgroups and a small argument block, and carries the
 * application's sequence number. The queue copies the job description, never
 * buffer contents. It never computes a job on the CPU; REFUSED and FAULT
 * records leave that choice to the application.
 *
 * Immutable image admission binds client tasks before scheduling.
 * Each context handle belongs to its registered task. The owner creates the
 * context and controls its device lifetime. Admitted peers join the shared map.
 * Every call runs in task context. Plain C with no FreeRTOS types, so host
 * checks and application code share these definitions. */
#include "sunstone_accel_priority.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#define GPU_QUEUE_STATIC_ASSERT static_assert
extern "C" {
#else
#define GPU_QUEUE_STATIC_ASSERT _Static_assert
#endif

/* The original small descriptors carry their arrays inline. A span can
 * supply larger arrays without changing those callers or the firmware ABI. */
#define GPU_QUEUE_INLINE_LEASES 4u
#define GPU_QUEUE_INLINE_BINDINGS 4u
#define GPU_QUEUE_INLINE_ARGUMENT_BYTES 64u
/* Source names used by applications that fill the inline descriptors. */
#define GPU_QUEUE_LEASES GPU_QUEUE_INLINE_LEASES
#define GPU_QUEUE_BINDINGS GPU_QUEUE_INLINE_BINDINGS
#define GPU_QUEUE_ARGUMENT_BYTES GPU_QUEUE_INLINE_ARGUMENT_BYTES
#define GPU_QUEUE_WAIT_FOREVER UINT32_MAX
#define GPU_QUEUE_LEASE_ALIGN (UINT64_C(2) << 20)

/* Results. A call returns one of these; a completion record carries OK,
 * REFUSED, EXPIRED or FAULT.
 * - OK: accepted (submit), completed (record) or done (other calls).
 * - BUSY: all slots are occupied or an uncollected output overlaps this
 *   job. The queue did not accept this job.
 * - PARKED: the OS closed the device for thermal throttling or image return;
 *   nothing was queued. The context accepts jobs again after the OS reopens
 *   the device.
 * - REFUSED: malformed or not admissible; no device access took place for
 *   it. The context stays usable.
 * - FAULT: this job or the service failed. After proven device isolation, an
 *   owed fault record stays collectible and recover waits for restart. Failed
 *   isolation retains the owed record and buffers without publishing a record.
 *   Buffer reuse requires successful completion or successful recovery.
 * - EXPIRED: the job missed its start cutoff. A direct submission returns
 *   no fence. A worker job returns a record with GPU_QUEUE_DEADLINE and
 *   no output. The sequence can be reused.
 * - TIMEOUT: the caller's wait ended first. A record stays owed; a pending
 *   create reply is collected by the next call. */
enum gpu_queue_result {
    GPU_QUEUE_OK, GPU_QUEUE_BUSY, GPU_QUEUE_PARKED, GPU_QUEUE_REFUSED,
    GPU_QUEUE_FAULT, GPU_QUEUE_TIMEOUT, GPU_QUEUE_EXPIRED
};
enum gpu_queue_detail {
    GPU_QUEUE_NO_DETAIL, GPU_QUEUE_PROGRAM, GPU_QUEUE_LEASE, GPU_QUEUE_BINDING,
    GPU_QUEUE_RANGE, GPU_QUEUE_PERMISSION, GPU_QUEUE_SEQUENCE, GPU_QUEUE_GRID,
    GPU_QUEUE_ARGUMENTS, GPU_QUEUE_DEADLINE, GPU_QUEUE_CLOSED,
    /* FAULT details. */
    GPU_QUEUE_HANG, GPU_QUEUE_RESET, GPU_QUEUE_TIMELINE, GPU_QUEUE_MAINTENANCE,
    GPU_QUEUE_SERVICE
};
GPU_QUEUE_STATIC_ASSERT(sizeof(enum ss_accel_priority) == sizeof(uint32_t), "compute priority ABI");
enum gpu_queue_payload_cache {GPU_QUEUE_PAYLOAD_WRITEBACK, GPU_QUEUE_PAYLOAD_UNCACHED};

struct gpu_queue_context { uint32_t generation, client; };
struct gpu_queue_fence {
    struct gpu_queue_context context;
    uint32_t serial, sequence;
};

/* A program from tools/gpu-program-compile.py, compile --profile 3 or 4, as the
 * descriptor that the compiler step generates. The queue copies the code into
 * the context's program pages at creation. Programs are trusted: the queue
 * checks the descriptor's shape, never the code's memory behaviour. Source
 * admission stays an offline review step. */
#define GPU_QUEUE_ABI_GRID 1u
#define GPU_QUEUE_ABI_LOCAL 2u
/* GRID with the argument block in registers: compile --profile 3
 * --inline-arguments. The PDS writes the block's first 16 bytes into unified
 * registers with the pointer constants, so every lane reads its arguments
 * without a memory load (registers under struct gpu_queue_job). */
#define GPU_QUEUE_ABI_GRID_INLINE 3u
#define GPU_QUEUE_INLINE_BYTES 16u
/* A733 BXM (36.56.104.183): 4096 coefficient words after the Mesa
 * common-store reserves and BRN44079 split. This equals the CDM maximum
 * of 256 64-byte units. The allocation includes system values. */
#define GPU_QUEUE_COMMON_WORDS (256u * 16u)
#define GPU_QUEUE_BARRIER_TASK 1u /* uniform barriers within one 32-lane task */
struct gpu_queue_program {
    uint32_t abi;              /* GPU_QUEUE_ABI_GRID, _LOCAL or _GRID_INLINE */
    uint32_t code_bytes;       /* USC code without the compiler's 8-byte header */
    uint32_t temps;            /* compiler metadata word 0 */
    uint32_t coefficients;     /* 3, or 7 when the program reads the group counts */
    uint32_t local_size[3];    /* product 32 */
    uint32_t reserved;
    const uint32_t *code;
    uint8_t program_sha256[32], source_sha256[32], compiler_sha256[32];
    /* LOCAL: mutable per-workgroup coefficient words, beginning immediately
     * after coefficients system-value words. All lanes share this on-chip
     * allocation. Compiler global backing and zero initialization are refused.
     * GRID requires both fields zero. Source review requires every shared read
     * to follow a write in its group and every barrier to be uniform. */
    uint32_t local_words, barriers;
};

/* One lease adopts the first bytes of memory that ss_memory_acquire took with
 * a GPU access bit (include/sunstone_app.h), named by the address the call
 * returned, or of an application input (an /input/ file) that starts on a 2 MiB block with no other input or output in its blocks, named by
 * its address and rounded up to 2 MiB. bytes is a multiple of 2 MiB at most
 * the memory's size; zero takes all of it. CPU and GPU access come from the bits the memory was taken with:
 * - CPU write and GPU read: the queue cleans each job's declared range
 *   before the kick;
 * - CPU read and GPU write: the application's mapping is read-only, at EL0
 *   and at EL1, so no store through it reaches the memory. The queue cleans
 *   and invalidates the whole lease once at creation, which removes lines
 *   from the zeroing and earlier reads, and each job's declared range after
 *   the timeline;
 * - CPU read and GPU read: no maintenance (an input was published at boot).
 * - Uncached memory (SS_MEMORY_UNCACHED, SS_ACCESS_UNCACHED): CPU accesses
 *   bypass the CPU cache (MAIR 0x44), so the queue skips per-job cache
 *   maintenance on that lease while preserving overlap checks and bounds.
 * The OS records each lease as a mapping in the memory ledger, so
 * ss_memory_release refuses the memory for the rest of the boot and the
 * GPU's map, which never changes, stays valid. */
struct gpu_queue_lease_request { uint64_t address, bytes; };
struct gpu_queue_lease_info {
    uint64_t address;          /* CPU, physical and GPU address */
    uint64_t bytes;
    uint32_t access;           /* the region's SS_ACCESS_* bits */
    uint32_t reserved;
};

/* Creation copies the program, maps the leases with 256 KiB GPU pages, builds
 * the GPU address space once and opens the device. The map never changes
 * afterwards. job_us bounds each job from its kick to its timeline update;
 * a job that exceeds it faults the service. */
struct gpu_queue_context_config {
    uint64_t job_us;           /* at least 1 */
    const struct gpu_queue_program *program;
    uint32_t lease_count, reserved;
    struct gpu_queue_lease_request lease[GPU_QUEUE_INLINE_LEASES];
    enum ss_accel_priority priority; /* fixed until destruction */
    uint32_t payload_cache;    /* enum gpu_queue_payload_cache; fixed mapping */
    /* Retained native jobs, including completed jobs whose records are owed.
     * Zero uses one payload page of native slots. The worker path has one
     * outstanding job per client and accepts zero or one here. LOW admits
     * one outstanding job across all clients on either path. For LOW, zero
     * selects one and values above one are refused. */
    uint32_t outstanding_jobs;
    /* Use lease_count entries from this span when present. Keep the span
     * mapped and immutable until CREATE completes, including across a timeout. */
    const struct gpu_queue_lease_request *lease_requests;
    /* Nonzero max_bindings declares the maximum job shape for this context.
     * Zero selects the shape represented by the original inline job arrays. */
    uint16_t max_bindings, max_argument_bytes;
};

/* One buffer range of a job. The program receives the GPU address
 * lease.address + address. The queue maintains the cache lines of
 * [sync_offset, sync_offset + sync_bytes) in the lease for this job, as the
 * lease's access requires; sync_bytes 0 skips maintenance. The range limits
 * maintenance only: the GPU MMU confines the program to the context's
 * leases, not to the ranges of its bindings. */
struct gpu_queue_binding {
    uint16_t lease;
    uint16_t reserved;
    uint32_t address;
    uint32_t sync_offset, sync_bytes;
};
GPU_QUEUE_STATIC_ASSERT(sizeof(struct gpu_queue_binding) == 16, "binding record");

/* One job. sequence rises strictly for each client through the boot, across
 * close, reopen and recovery. The record carries the caller's sequence; the
 * firmware timeline uses a separate serial shared by the clients. groups is
 * the grid in workgroups of the program's local size. A nonzero not_after_us
 * is an exclusive start cutoff in ss_now_us() units. A job committed before
 * the cutoff may finish later.
 *
 * The argument block holds the GPU addresses of bindings 1 .. bindings-1 as
 * 64-bit words, then argument_bytes bytes. A GRID or LOCAL program receives:
 * - unified registers 0-1: the GPU address of the argument block;
 * - unified registers 2-3: the GPU address of binding 0;
 * - unified register 4: the local invocation index.
 * A GRID_INLINE program receives the block itself and no block address:
 * - unified registers 0-1: block bytes 0-7;
 * - unified registers 2-3: the GPU address of binding 0;
 * - unified registers 4-5: block bytes 8-15;
 * - unified register 6: the local invocation index.
 * Bytes past the block's end read as zero. A GRID_INLINE job whose block is
 * longer than GPU_QUEUE_INLINE_BYTES is refused with GPU_QUEUE_ARGUMENTS:
 * the job slot holds 16 PDS instruction words (pvr_compute_queue.h), and the
 * third pointer write fills the last one. A longer block needs the PDS
 * program to move out of the slot's 64-byte code line. */
struct gpu_queue_job {
    uint32_t sequence;
    uint16_t bindings, argument_bytes;
    uint32_t groups[3];
    uint32_t reserved;
    uint64_t not_after_us;
    struct gpu_queue_binding binding[GPU_QUEUE_INLINE_BINDINGS];
    unsigned char arguments[GPU_QUEUE_INLINE_ARGUMENT_BYTES];
    /* When present, these spans supply bindings and argument_bytes
     * entries. Keep them mapped and immutable until submission returns. */
    const struct gpu_queue_binding *binding_data;
    const unsigned char *argument_data;
};

static inline const struct gpu_queue_binding *gpu_queue_job_bindings(const struct gpu_queue_job *job)
{ return job->binding_data ? job->binding_data : job->binding; }

static inline const unsigned char *gpu_queue_job_arguments(const struct gpu_queue_job *job)
{ return job->argument_data ? job->argument_data : job->arguments; }

/* Check the representation before dereferencing a span. The context and
 * its program ABI additionally bound each submitted shape. */
static inline int gpu_queue_job_has_bindings(const struct gpu_queue_job *job)
{ return job->binding_data || job->bindings <= GPU_QUEUE_INLINE_BINDINGS; }

static inline int gpu_queue_job_has_arguments(const struct gpu_queue_job *job)
{ return job->argument_data || job->argument_bytes <= GPU_QUEUE_INLINE_ARGUMENT_BYTES; }

/* kick_to_done_us covers command publication through the interrupt's
 * acquisition of the completed timeline, in microseconds. */
struct gpu_queue_record {
    uint32_t sequence;
    uint16_t result, detail;   /* enum gpu_queue_result, enum gpu_queue_detail */
    uint32_t kick_to_done_us, reserved;
};
GPU_QUEUE_STATIC_ASSERT(sizeof(struct gpu_queue_record) == 16, "completion record");

/* The owner creates a context and waits at most wait_ticks for it to become
 * ready. The first context opens the device and may be shared with admitted
 * peers. Later contexts use the open device and belong to the owner task.
 * If supplied, info receives one entry per lease. A timeout leaves the
 * request pending for the next creation call to collect. */
int gpu_queue_context_create(const struct gpu_queue_context_config *, uint32_t wait_ticks,
                             struct gpu_queue_context *, struct gpu_queue_lease_info *info);
/* Destroy an additional context after collecting all its records. The worker
 * waits for firmware cleanup and translation invalidation before releasing
 * its memory. A timeout leaves destruction pending for the next call. */
int gpu_queue_context_destroy(struct gpu_queue_context, uint32_t wait_ticks);
/* A peer task registered by immutable image admission joins the owner
 * context and receives its shared leases. It uses the same trusted program
 * and map, with independent application sequences and completion records. */
int gpu_queue_context_join(struct gpu_queue_context *, struct gpu_queue_lease_info *info);
/* Join a context that has more leases than the inline descriptor holds. */
int gpu_queue_context_join_sized(struct gpu_queue_context *, struct gpu_queue_lease_info *info, uint32_t capacity);
/* Native submission executes in the calling task through a fixed EL1 entry.
 * It can wait for the transport lock until the start cutoff. It returns
 * BUSY on capacity or range conflicts. OK owes a completion.
 * Buffer ranges and command storage remain owned until collection. */
int gpu_queue_submit(struct gpu_queue_context, const struct gpu_queue_job *);
/* Return the context-bound firmware fence. A nonzero returned serial also
 * identifies retained work after an uncertain kick returns FAULT. */
int gpu_queue_submit_fence(struct gpu_queue_context,const struct gpu_queue_job *,struct gpu_queue_fence *);
struct gpu_queue_dispatch_probe;
/* Submit one ordinary fence with PRE/POST timestamp commands. This diagnostic
 * requires empty native queues and the optional fast timing build. A bounded
 * observation after the kick can leave missing timestamps zero. Always
 * collect the returned fence through the normal notification path. */
int gpu_queue_submit_probe(struct gpu_queue_context, const struct gpu_queue_job *,
    struct gpu_queue_fence *, struct gpu_queue_dispatch_probe *);

/* Submit up to the context's outstanding job count from one kernel entry.
 * Keep jobs immutable and both arrays mapped and disjoint until return.
 * The accepted prefix includes fences for accepted or uncertain jobs.
 * Slots and output ranges remain owned until collection. An overlapping
 * output range returns BUSY. The earliest nonzero start cutoff bounds the
 * lock wait. Expiry before the shared kick discards the staged batch. */
int gpu_queue_submit_batch(struct gpu_queue_context,const struct gpu_queue_job *,uint32_t count,
    struct gpu_queue_fence *,uint32_t *accepted);
/* Collect a specific fence, including out of submission order. */
int gpu_queue_wait_fence(struct gpu_queue_fence,struct gpu_queue_record *,uint32_t wait_ticks);
/* Optional IRQ-entry CNTVCT timestamp of the last collected job. Zero when
 * timing is disabled, or when slow event handling acquired its fence. */
uint64_t gpu_queue_last_irq_counter(struct gpu_queue_context);
/* Counter sampled when a GPU notification resumes the last collecting wait;
 * zero if that wait found its fence ready before blocking, or timing is off. */
uint64_t gpu_queue_last_wake_counter(struct gpu_queue_context);
/* Collect the oldest owed record. Zero wait_ticks polls once; WAIT_FOREVER
 * waits without a timer. Explicit finite waits bound the caller's wait.
 * Native completion uses direct task notifications, then acquires output
 * cache ranges in the caller. Timeout retains the job and all its buffers.
 * A permanent service fault preserves owed records and leaves *record intact
 * until isolation establishes a collectible fault record. */
int gpu_queue_wait(struct gpu_queue_context, struct gpu_queue_record *, uint32_t wait_ticks);
/* Absolute versions use ss_now_us() microseconds. Zero polls once and
 * UINT64_MAX waits indefinitely. A timeout keeps the record collectible. */
int gpu_queue_wait_until(struct gpu_queue_context, struct gpu_queue_record *, uint64_t until_us);
int gpu_queue_wait_fence_until(struct gpu_queue_fence, struct gpu_queue_record *, uint64_t until_us);
/* Owner only: refuse new jobs, drain accepted work and close the device.
 * The primary context keeps its pages, leases and per-client sequences.
 * Finish any context operation and destroy additional contexts first, or
 * close returns BUSY without sealing the queue. Uncollected peer records
 * also return BUSY so the peer can collect them before close. */
int gpu_queue_close(struct gpu_queue_context, uint32_t wait_ticks);
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
/* The NSI counter diagnostic (include/a733_nsi_counters.h), owner task only. OK means the call reached the counter
 * owner; the call's status gives its result. */
struct a733_nsi_counter_call;
int gpu_queue_nsi_counters(struct gpu_queue_context, struct a733_nsi_counter_call *);
#endif
/* Owner only: reopen a healthy closed device, preserving the context. */
int gpu_queue_open(struct gpu_queue_context, uint32_t wait_ticks);
/* Owner only: wait for bounded worker recovery after a fault. An owed fault
 * record remains collectible; permanent recovery failure returns FAULT. */
int gpu_queue_recover(struct gpu_queue_context, uint32_t wait_ticks);
#ifdef SUNSTONE_GPU_TIMING
/* Optional diagnostic builds expose copied timing records after work ends.
 * The record layout is in gpu_queue_timing.h; no diagnostic API is linked
 * into ordinary images. */
struct gpu_queue_timing_record;
unsigned gpu_queue_timing_count(void);
int gpu_queue_timing_read(unsigned index, struct gpu_queue_timing_record *out);
#endif
#ifdef __cplusplus
}
#endif
#endif
