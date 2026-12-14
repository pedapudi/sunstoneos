#ifndef SUNSTONE_NPU_CONVOLUTION_H
#define SUNSTONE_NPU_CONVOLUTION_H
#include "a733_npu_native.h"
#include "a733_npu_startup.h"
#include "npu_service.h"
#include "nbg_assembly.h"

#define NPU_CONVOLUTION_MODEL_BYTES 1928u /* Baseline artifact only. */
#if defined(SUNSTONE_NPU_NN_POOL_GRAPH)
#if !defined(SUNSTONE_NPU_LARGE_GRAPH)
#error "NN pool graph requires the large retained profile"
#endif
#define NPU_CONVOLUTION_MODEL_CAPACITY 1048576u
#else
#define NPU_CONVOLUTION_MODEL_CAPACITY 8192u
#endif
#define NPU_CONVOLUTION_IO_CAPACITY 512u
#if defined(SUNSTONE_NPU_LARGE_GRAPH)
#define NPU_CONVOLUTION_INPUT_CAPACITY 524288u
#define NPU_CONVOLUTION_OUTPUT_CAPACITY 262144u
#else
#define NPU_CONVOLUTION_INPUT_CAPACITY NPU_CONVOLUTION_IO_CAPACITY
#define NPU_CONVOLUTION_OUTPUT_CAPACITY NPU_CONVOLUTION_IO_CAPACITY
#endif
#define NPU_CONVOLUTION_INPUT_BYTES 192u
#define NPU_CONVOLUTION_OUTPUT_BYTES 72u
#define NPU_CONVOLUTION_COMMAND_BYTES 524288u
#if defined(SUNSTONE_NPU_ACTIVE_CANCEL)
#if defined(SUNSTONE_NPU_LARGE_GRAPH)
#error "Active cancellation uses the baseline convolution profile"
#endif
#define NPU_CONVOLUTION_COMMANDS 3u
#define NPU_CONVOLUTION_STREAMS 3u
#define NPU_CONVOLUTION_WAIT_PAIRS 32768u
#define NPU_CONVOLUTION_WAIT_BYTES (8u*NPU_CONVOLUTION_WAIT_PAIRS+16u)
#else
#define NPU_CONVOLUTION_COMMANDS 2u
#define NPU_CONVOLUTION_STREAMS 2u
#endif
/* SUBMIT fills the job's output bytes with this word, little-endian and
 * repeated from offset zero, before the job publication cleans them to
 * memory. A byte the job does not write keeps its pattern byte, so a job
 * that writes nothing cannot return the previous job's output. */
#define NPU_CONVOLUTION_OUTPUT_POISON UINT32_C(0xc35a3ca5)
enum npu_convolution_buffer {
    NPU_CONVOLUTION_NN, NPU_CONVOLUTION_COEFF, NPU_CONVOLUTION_COMMAND,
    NPU_CONVOLUTION_INPUT, NPU_CONVOLUTION_OUTPUT, NPU_CONVOLUTION_BOOTSTRAP,
#if defined(SUNSTONE_NPU_ACTIVE_CANCEL)
    NPU_CONVOLUTION_WAIT,
#endif
#if defined(SUNSTONE_NPU_LARGE_GRAPH)
    NPU_CONVOLUTION_POOL,NPU_CONVOLUTION_PPU,
#endif
    NPU_CONVOLUTION_BUFFERS
};
struct npu_convolution_config {
    const void *model;
    size_t model_bytes;
    struct a733_npu_buffer buffers[NPU_CONVOLUTION_BUFFERS];
    void *arena;
    size_t arena_bytes;
    uint64_t arena_physical;
    uintptr_t register_cpu;
    uint64_t register_physical;
    void (*fatal)(void *);
    void *fatal_cookie;
};
/* Private static storage, exposed only for reservation without a heap. All
 * allocations, context, service, source copy and startup records are trusted,
 * disjoint, pinned and inaccessible to other writers until the service closes. Shared
 * SMP mappings do not enforce that condition against hostile tasks. */
struct npu_convolution {
    unsigned char model[NPU_CONVOLUTION_MODEL_CAPACITY];
    size_t model_bytes, input_bytes, output_bytes;
    unsigned model_index;
    struct a733_npu_buffer buffers[NPU_CONVOLUTION_BUFFERS];
    unsigned char immutable_digest[4][32];
    size_t stream_bytes[NPU_CONVOLUTION_STREAMS]; /* Real command, bootstrap, optional WAIT. */
    unsigned char stream_digest[NPU_CONVOLUTION_STREAMS][32];
    struct a733_npu_native native;
    struct a733_npu_command commands[NPU_CONVOLUTION_COMMANDS];
    /* The tables of the memory layer and of the service, for this driver's one client and its fixed buffers. */
    _Alignas(8) uint8_t memory_tables[A733_NPU_MEMORY_TABLES_BYTES(NPU_CONVOLUTION_BUFFERS)];
    _Alignas(8) uint8_t service_tables[NPU_SERVICE_TABLES_BYTES(1, NPU_CONVOLUTION_COMMANDS)];
    struct npu_service service;
    struct a733_npu_startup *startup;
    TaskHandle_t client;
    struct npu_service_reply observed;
    uint64_t pending, job;
    enum npu_service_operation pending_operation;
    atomic_uint failed, closed;
    unsigned prepared, bound, opened, ready, output_ready;
    unsigned restarting;
#if defined(SUNSTONE_NPU_ACTIVE_CANCEL)
    unsigned diagnostic_job, diagnostic_canceled, diagnostic_reaped;
    unsigned diagnostic_recovering, diagnostic_recovered;
    struct npu_service_cancel_diagnostic diagnostic;
    uint64_t job_doorbell_us;
    int (*diagnostic_checkpoint)(void *,unsigned);
    void *diagnostic_checkpoint_cookie;
#endif
    /* The latest job's timing, written by the service worker before the DONE
     * reply that a client then reads. At publication, just before the
     * trigger, and at the worker's completion observation: the NPU adapter's
     * counter microseconds, the system counter in ticks, and the NPU's total
     * and idle cycle counters (+0x078, +0x07C) in the order of the vendor's
     * profiling build (vip_drv_task_debug.c:267-268, :332-333). job_cycles
     * holds the total and idle differences, modulo 2^32. A canceled job and
     * the bootstrap record nothing; publication clears the completion values. */
    uint64_t job_published_us, job_finished_us, job_start_ticks, job_done_ticks;
    uint32_t job_start_cycles[2], job_cycles[2];
    /* System counter at the client's SUBMIT send, at the job publication's
     * entry (before its integrity hashes and cache maintenance) and just after
     * the doorbell write (+0x3A4) that starts the job. */
    uint64_t job_submit_ticks, job_publish_ticks, job_doorbell_ticks;
};

/* The command allocation the graph needs, in bytes (its own stream, rounded to a page), or 0 when the model is not
 * admissible. The caller sizes the command buffer of the configuration with it; the layout table's size for that slot is
 * the span it may use, not its size. */
size_t npu_convolution_command_bytes(const void *model, size_t model_bytes);
/* EL1, before scheduling, zero once. Copies then hashes the complete model;
 * accepts only the reviewed complete UINT8 compiled models in the private
 * catalogue. Select once for the context lifetime; no runtime upload or switch.
 * Buffer sizes and roles must match the selected profile's table in
 * npu_convolution_layout.h; unused slots are zero. CPU/PA/device ranges must be exclusive and
 * disjoint from context, source/config, tables and device registers. Native
 * initialization validates mappings; general pointer validity is a caller
 * prerequisite. No peripheral register access occurs.
 *
 * Any admitted initialization failure is terminal; reservations remain owned.
 * No teardown/reinitialization is provided. Model/weights/commands stay immutable.
 * The bootstrap publication and CLOSE check the model copy, weight digests
 * and both command streams; a job publication checks only the selection. Input/output are accessed only
 * through the client API below. Full mapped command tails contain END pairs.
 *
 * Successful preparation admits the selected trusted compiled artifact only;
 * hashes and checksums do not prove hardware access extents or confinement. Physical PD-mode
 * confinement, SRAM ownership/routing, independent recovery, remote exclusion,
 * power/clock/reset and secure attribution remain independent prerequisites. */
int npu_convolution_prepare(struct npu_convolution *,const struct npu_convolution_config *);
/* Opt in before scheduling, after binding the single client and IRQ. The
 * callback is the owned route's stopped-to-masked restart operation. */
int npu_convolution_restart_enable(struct npu_convolution *,int (*irq)(void *));
/* Original bootstrap only, after collected CLOSE and successful local stop.
 * Poll under the original lifetime deadline. READY permits a fresh OPEN;
 * immutable tables, allocations and native counter history stay intact. */
enum a733_npu_platform_result npu_convolution_restart_poll(struct npu_convolution *);
/* Bound bootstrap failure exit: withdraw a pending resume before suspension. */
void npu_convolution_restart_retain(struct npu_convolution *);

/* Pre-scheduler, an initialized startup with its bootstrap task bound; one
 * live client. This constructs the deferred service with the selected fixed
 * command catalogue. Only the startup's task may activate it through
 * npu_service_activate. Keep both tasks alive; task abandonment never
 * releases resources. */
int npu_convolution_bind(struct npu_convolution *,struct a733_npu_startup *,
    TaskHandle_t client,UBaseType_t priority,UBaseType_t affinity);
/* The startup's EL1 task only: one startup step before service activation. A
 * retained startup retains every acquired token and allocation. */
enum a733_npu_platform_result npu_convolution_startup_poll(struct npu_convolution *);

/* Single designated client task, finite queue waits. OPEN, STATUS, WAIT,
 * SUBMIT, REAP and terminal CLOSE are exposed. The active-cancellation profile
 * also accepts CANCEL for its diagnostic job. SUBMIT copies exactly the selected input_bytes and always selects
 * command 1. Other operations require NULL/zero input. OPEN/SUBMIT require
 * finite positive microsecond deadlines; STATUS/WAIT/REAP/CLOSE use zero
 * timeout. WAIT after OPEN or SUBMIT replies once the bootstrap or job has
 * left BOOTING/RUNNING, without STATUS polling.
 *
 * CLOSE requires READY after every job has been reaped. Its copied reply must
 * report CLOSED with no session/job ownership. It stops admission until the
 * optional normal-restart handshake above completes; without that opt-in,
 * CLOSE is terminal. Allocations and platform leases remain owned. CLOSE alone
 * does not restore local clocks/resets (docs/npu-startup.md).
 *
 * Only copied replies establish READY/DONE; there are no reads of worker-owned
 * controller state. One pending request at a time. Failed collect preserves its
 * ticket and ownership; only collecting that same request may resume progress.
 * A service fault or unexpected reply permanently retains this instance.
 * A failed send before queuing may leave the private input updated while READY.
 * Return 1 means queued/collected, never completion of numerical execution.
 * Request/reply/output arguments must not overlap any reserved private storage.
 * Callers must not bypass these functions through the embedded service. */
int npu_convolution_send(struct npu_convolution *,enum npu_service_operation,
    const void *input,size_t bytes,uint64_t timeout_us,TickType_t wait,uint64_t *ticket);
int npu_convolution_collect(struct npu_convolution *,uint64_t ticket,
    struct npu_service_reply *,TickType_t wait);
/* Copy exactly output_bytes only after matching successful DONE with cache finish, before
 * explicit REAP. Refusal preserves output. Reap clears access to that result;
 * all allocations nevertheless remain reserved until the service closes. */
int npu_convolution_output(struct npu_convolution *,void *,size_t bytes);
#if defined(SUNSTONE_NPU_ACTIVE_CANCEL)
/* Sole bound client, READY only. Copies the unchanged input and poisons output
 * as SUBMIT does, but selects the immutable diagnostic command at index 2.
 * CANCEL then uses the ordinary request queue. A canceled output is readable
 * only after the worker's cancel acknowledgment and full-idle finish. */
int npu_convolution_diagnostic_send(struct npu_convolution *,const void *,size_t,
    uint64_t timeout_us,TickType_t wait,uint64_t *ticket);
/* Before scheduling, after binding IRQ97. checkpoint runs in the worker at
 * controller recovery entry (0) and completed bootstrap (1), and must compare
 * PCK4 ON and unchanged local CCU words. The same client later sends RECOVER
 * after canceled REAP; no local startup stop or restart participates. */
int npu_convolution_cancel_diagnostic_enable(struct npu_convolution *,int (*irq)(void *),
    int (*checkpoint)(void *,unsigned),void *cookie);
#endif
/* Original EL1 bootstrap task only, after the client collected successful CLOSE.
 * Poll local module/bus gate and reset shutdown under the original authority.
 * READY denotes a stopped local engine, not released memory, restored PLLs,
 * powered-off domain, or ROM-return qualification. Faults retain all resources. */
enum a733_npu_platform_result npu_convolution_stop_poll(struct npu_convolution *);
#endif
