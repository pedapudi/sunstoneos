#ifndef SUNSTONE_GPU_QUEUE_H
#define SUNSTONE_GPU_QUEUE_H
/* The GPU compute queue: the application interface of the OS GPU compute
 * service (docs/designs/gpu-compute-queue.md).
 *
 * An application creates one context with one program and up to
 * GPU_QUEUE_LEASES leases of memory it owns. The native path retains
 * the declared number of outstanding jobs across all clients and returns one completion
 * record per job. A job binds leased ranges in place, gives
 * a grid of workgroups and a small argument block, and carries the
 * application's sequence number. The queue copies the job description, never
 * buffer contents. It never computes a job on the CPU; REFUSED and FAULT
 * records leave that choice to the application.
 *
 * Immutable image admission binds at most GPU_QUEUE_CLIENTS client tasks before scheduling.
 * Each context handle belongs to its registered task. The owner creates the
 * context and controls its device lifetime; the peer joins the shared map.
 * Every call runs in task context. Plain C with no FreeRTOS types, so host
 * checks and application code share these definitions. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#define GPU_QUEUE_STATIC_ASSERT static_assert
extern "C" {
#else
#define GPU_QUEUE_STATIC_ASSERT _Static_assert
#endif

/* Capacities of the build. Each is a build parameter (CMake cache variable
 * SUNSTONE_GPU_QUEUE_<NAME>, passed as a compile definition to the OS and the
 * application alike). gpu_queue_open and gpu_queue_context_create refuse a
 * request above them (docs/designs/gpu-compute-queue.md). The defaults below
 * are the smallest values that cover the in-tree applications, not a limit of
 * the design.
 * A context and a program are one each: the firmware compute context and the
 * program pages are single objects of the queue. */
#ifndef GPU_QUEUE_CLIENTS
#define GPU_QUEUE_CLIENTS 2u      /* caller tasks that own a job slot and a completion queue */
#endif
#ifndef GPU_QUEUE_LEASES
#define GPU_QUEUE_LEASES 4u       /* leases of granted regions per context */
#endif
#ifndef GPU_QUEUE_BINDINGS
#define GPU_QUEUE_BINDINGS 4u     /* bound ranges per job */
#endif
#ifndef GPU_QUEUE_ARGUMENT_BYTES
#define GPU_QUEUE_ARGUMENT_BYTES 64u /* argument bytes per job */
#endif
/* Pages the context's GPU translation tables may use: the root, the directory
 * pages and one leaf table for each 2 MiB the session maps (pvr_gpu_vm_require,
 * drivers/gpu/pvr_gpu_vm.c). The leases dominate: the build needs about one
 * page for each 2 MiB of leased GPU region plus the 1 GiB directory pages.
 * Context creation refuses a map that needs more (platform/a733/gpu_queue.c). */
#ifndef GPU_QUEUE_TABLE_PAGES
#define GPU_QUEUE_TABLE_PAGES 32u
#endif
/* USC code: the two 4 KiB program pages of the payload, less one cache line.
 * This is the payload layout (platform/a733/gpu_queue.c: PROGRAM_GPU maps two
 * pages), not a free parameter. */
#define GPU_QUEUE_PROGRAM_PAGES 2u
#define GPU_QUEUE_PROGRAM_BYTES (GPU_QUEUE_PROGRAM_PAGES * 4096u - 64u)
GPU_QUEUE_STATIC_ASSERT(GPU_QUEUE_CLIENTS >= 1 && GPU_QUEUE_LEASES >= 1 &&
    GPU_QUEUE_BINDINGS >= 1 && GPU_QUEUE_ARGUMENT_BYTES % 4 == 0, "GPU queue capacities");
/* A binding and a lease index are 16-bit fields of the job record; the
 * argument and binding counts are 16-bit fields. */
GPU_QUEUE_STATIC_ASSERT(GPU_QUEUE_LEASES <= 0xffffu && GPU_QUEUE_BINDINGS <= 0xffffu &&
    GPU_QUEUE_ARGUMENT_BYTES <= 0xffffu, "GPU queue record fields");
#define GPU_QUEUE_WAIT_FOREVER UINT32_MAX
#define GPU_QUEUE_LEASE_ALIGN (UINT64_C(2) << 20)

/* Results. A call returns one of these; a completion record carries OK,
 * REFUSED or FAULT.
 * - OK: accepted (submit), completed (record) or done (other calls).
 * - BUSY: transport lock contention, full retained slots or overlapping
 *   uncollected output ranges; this job was not submitted.
 * - PARKED: the OS closed the device for thermal throttling or image return;
 *   nothing was queued. The context accepts jobs again after the OS reopens
 *   the device.
 * - REFUSED: malformed or not admissible; no device access took place for
 *   it. The context stays usable.
 * - FAULT: this job or the service failed. After proven device isolation, an
 *   owed fault record stays collectible and recover waits for restart. Failed
 *   isolation retains the owed record and buffers without publishing a record.
 *   Buffer reuse requires successful completion or successful recovery.
 * - TIMEOUT: the caller's wait ended first. A record stays owed; a pending
 *   create reply is collected by the next call. */
enum gpu_queue_result {
    GPU_QUEUE_OK, GPU_QUEUE_BUSY, GPU_QUEUE_PARKED, GPU_QUEUE_REFUSED,
    GPU_QUEUE_FAULT, GPU_QUEUE_TIMEOUT
};
enum gpu_queue_detail {
    GPU_QUEUE_NO_DETAIL, GPU_QUEUE_PROGRAM, GPU_QUEUE_LEASE, GPU_QUEUE_BINDING,
    GPU_QUEUE_RANGE, GPU_QUEUE_PERMISSION, GPU_QUEUE_SEQUENCE, GPU_QUEUE_GRID,
    GPU_QUEUE_ARGUMENTS, GPU_QUEUE_DEADLINE, GPU_QUEUE_CLOSED,
    /* FAULT details. */
    GPU_QUEUE_HANG, GPU_QUEUE_RESET, GPU_QUEUE_TIMELINE, GPU_QUEUE_MAINTENANCE,
    GPU_QUEUE_SERVICE
};
enum gpu_queue_priority {GPU_QUEUE_PRIORITY_NORMAL, GPU_QUEUE_PRIORITY_LOW, GPU_QUEUE_PRIORITY_HIGH};
enum gpu_queue_payload_cache {GPU_QUEUE_PAYLOAD_WRITEBACK, GPU_QUEUE_PAYLOAD_UNCACHED};

struct gpu_queue_context { uint32_t generation, client; };
struct gpu_queue_fence {
    struct gpu_queue_context context;
    uint32_t serial, sequence;
};

/* A program from apps/gpu-program/compile.py, compile --profile 3 or 4, as the
 * descriptor that the compiler step generates. The queue copies the code into
 * the context's program pages at creation. Programs are trusted: the queue
 * checks the descriptor's shape, never the code's memory behaviour. Source
 * admission stays an offline review step (include/pvr_compute_package.h). */
#define GPU_QUEUE_ABI_GRID 1u
#define GPU_QUEUE_ABI_LOCAL 2u
/* GRID with the argument block in registers: compile --profile 3
 * --inline-arguments. The PDS writes the block's first 16 bytes into unified
 * registers with the pointer constants, so every lane reads its arguments
 * without a memory load (registers under struct gpu_queue_job). */
#define GPU_QUEUE_ABI_GRID_INLINE 3u
#define GPU_QUEUE_INLINE_BYTES 16u
#define GPU_QUEUE_LOCAL_WORDS 240u /* bounded on-chip allocation, 960 bytes */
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
 * returned, or of a session input that starts on a 2 MiB block with no other input or output in its blocks, named by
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
 * The OS records each lease as a mapping in the memory ledger, so
 * ss_memory_release refuses the memory for the rest of the session and the
 * GPU's map, which never changes, stays valid. Uncached memory
 * (SS_MEMORY_UNCACHED) is refused: the maintenance above assumes write-back. */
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
    struct gpu_queue_lease_request lease[GPU_QUEUE_LEASES];
    uint32_t priority;         /* enum gpu_queue_priority; fixed until destruction */
    uint32_t payload_cache;    /* enum gpu_queue_payload_cache; fixed mapping */
    /* Retained native jobs, including completed jobs whose records are owed.
     * Zero uses one payload page of native slots. The worker path has one
     * outstanding job per client and accepts zero or one here. */
    uint32_t outstanding_jobs;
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
 * the grid in workgroups of the program's local size. not_after_us, when nonzero, is the latest monotonic
 * time at which the worker may kick the job; a later job is refused with
 * GPU_QUEUE_DEADLINE.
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
    struct gpu_queue_binding binding[GPU_QUEUE_BINDINGS];
    unsigned char arguments[GPU_QUEUE_ARGUMENT_BYTES];
};
GPU_QUEUE_STATIC_ASSERT(sizeof(struct gpu_queue_job) == 32 + 16 * GPU_QUEUE_BINDINGS + GPU_QUEUE_ARGUMENT_BYTES,
    "job record: 32-byte header, the bindings and the arguments");

/* kick_to_done_us covers command publication through the interrupt's
 * acquisition of the completed timeline, in microseconds. */
struct gpu_queue_record {
    uint32_t sequence;
    uint16_t result, detail;   /* enum gpu_queue_result, enum gpu_queue_detail */
    uint32_t kick_to_done_us, reserved;
};
GPU_QUEUE_STATIC_ASSERT(sizeof(struct gpu_queue_record) == 16, "completion record");

/* Once per boot, by the owner task. Waits at most wait_ticks for the device to open and the
 * context to become ready; info receives one entry per lease. */
int gpu_queue_context_create(const struct gpu_queue_context_config *, uint32_t wait_ticks,
                             struct gpu_queue_context *, struct gpu_queue_lease_info *info);
/* The second task, registered by immutable image admission, joins the owner
 * context and receives its shared leases. It uses the same trusted program
 * and map, with independent application sequences and completion records. */
int gpu_queue_context_join(struct gpu_queue_context *, struct gpu_queue_lease_info *info);
/* Nonblocking native submission executes in the calling task through a fixed
 * EL1 entry, writes the client ring and kicks firmware. OK owes a completion.
 * Buffer ranges and command storage remain owned until collection. */
int gpu_queue_submit(struct gpu_queue_context, const struct gpu_queue_job *);
/* Return the context-bound firmware fence. A nonzero returned serial also
 * identifies retained work after an uncertain kick returns FAULT. */
int gpu_queue_submit_fence(struct gpu_queue_context,const struct gpu_queue_job *,struct gpu_queue_fence *);
/* Submit up to the context's outstanding job count from one kernel entry, returning a contiguous
 * accepted prefix and one fence per accepted or uncertain job. A non-OK result leaves that
 * prefix owned by the GPU. Slots and declared output ranges remain owned until
 * collected; overlapping output ranges return BUSY. */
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
/* Owner only: refuse new jobs, drain accepted work and close the device.
 * Pages, leases and per-client sequence numbers stay retained. An uncollected
 * peer record returns BUSY so its task can collect it before close. */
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
