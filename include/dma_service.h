#ifndef SUNSTONE_DMA_SERVICE_H
#define SUNSTONE_DMA_SERVICE_H
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "dma_service_i2s_stream.h"
#include <stdatomic.h>

#define DMA_SERVICE_CLIENTS 8u
#define DMA_SERVICE_JOBS 16u
#define DMA_SERVICE_SEGMENTS 8u
#define DMA_SERVICE_MAPPINGS 16u
#define DMA_SERVICE_STACK_WORDS 4096u
#define DMA_SERVICE_NO_JOB DMA_SERVICE_JOBS
/* I2S0 stream jobs use one channel, or two for a duplex pair. */
#define DMA_SERVICE_STREAMS 2u

enum dma_service_kind { DMA_SERVICE_RAM, DMA_SERVICE_I2S_STREAM, DMA_SERVICE_FIFO };
enum dma_service_operation { DMA_SERVICE_STATUS, DMA_SERVICE_OPEN, DMA_SERVICE_SUBMIT,
    DMA_SERVICE_CANCEL, DMA_SERVICE_REAP, DMA_SERVICE_CLOSE,
    DMA_SERVICE_PERIOD_GET, DMA_SERVICE_PERIOD_PUT,
    DMA_SERVICE_PERIOD_END, /*8: finite TX only; timeout is valid tail frames. */
    DMA_SERVICE_RETIRE }; /* Optional normal return, job zero and no timeout. */
enum dma_service_result { DMA_SERVICE_OK, DMA_SERVICE_INVALID, DMA_SERVICE_DENIED,
    DMA_SERVICE_BUSY, DMA_SERVICE_FAULT };
enum dma_service_phase { DMA_SERVICE_CLOSED, DMA_SERVICE_OPENING, DMA_SERVICE_READY,
    DMA_SERVICE_RUNNING, DMA_SERVICE_DRAINING, DMA_SERVICE_RESULT, DMA_SERVICE_CLOSING,
    DMA_SERVICE_RECOVERY };
enum dma_service_quiesce_fault { DMA_QUIESCE_NO_FAULT, DMA_QUIESCE_CHANNEL_HELD,
    DMA_QUIESCE_REQUEST_HELD, DMA_QUIESCE_REPLY_HELD, DMA_QUIESCE_MASK_FAILED };
enum dma_service_outcome { DMA_SERVICE_NO_RESULT, DMA_SERVICE_COMPLETE,
    DMA_SERVICE_CANCELED, DMA_SERVICE_FAILED };
struct dma_service_request {
    enum dma_service_operation operation;
    unsigned job; /* Index in private startup table; selects its fixed channel. */
    uint64_t timeout; /* SUBMIT: per-period DMA ticks. I2S OPEN/CLOSE: microseconds. END: valid final frames (nonzero). Otherwise zero. */
    uint64_t period_ticket; /* PERIOD_PUT/END: exact ticket returned by GET. */
};
struct dma_service_reply {
    uint64_t ticket, job_ticket;
    enum dma_service_result result;
    enum dma_service_phase phase;
    enum dma_service_outcome outcome;
    unsigned owns_session, holds_buffers;
    struct a733_i2s_period period; /* Kind distinguishes raw, copied and metadata-only progress. */
    uint64_t stream_frames; /* Completed cyclic prefix; cancel preserves the last ACTIVE observation. */
};
/* Metadata is copied at initialization; pointed-to RAM allocations remain
 * reserved/pinned for service lifetime. RAM jobs prohibit FIFO requests.
 * FIFO jobs require one fixed FIFO endpoint and direction throughout a finite
 * transfer; native port policy authenticates its request, width and burst.
 * FIFO producer request gating and final wire drain belong to its sole client.
 * Single-direction I2S stream profiles must use one fixed DMA channel; a
 * duplex pair uses two distinct channels. */
struct dma_service_protected {
    uintptr_t cpu;
    uint64_t physical;
    size_t bytes;
};
/* Protected ranges are trusted platform reservations. Include a range covering
 * all service storage and every adapter/callback context. CPU-to-physical facts
 * and all other reserved firmware/page-table memory are platform obligations. */
struct dma_service_job {
    enum dma_service_kind kind;
    unsigned channel;
    struct a733_dma_transfer transfer;
    const struct dma_service_i2s_stream_profile *stream;
};
struct dma_service_private_job {
    enum dma_service_kind kind;
    unsigned channel;
    struct a733_dma_transfer transfer;
    struct a733_dma_segment segments[DMA_SERVICE_SEGMENTS];
    struct a733_dma_mapping mappings[DMA_SERVICE_MAPPINGS];
    struct dma_service_i2s_stream_profile stream;
};
struct dma_service_message { struct dma_service_request request; uint64_t ticket; unsigned client; };
struct dma_service_client {
    TaskHandle_t task;
    void (*notify)(void *,unsigned);
    void *notify_cookie;
    uint32_t jobs;
    uint64_t next_ticket,pending;
    QueueHandle_t replies;
    StaticQueue_t queue;
    uint8_t storage[sizeof(struct dma_service_reply)];
};
struct dma_service_channel {
    unsigned owner,profile,job,holds_buffers;
    unsigned stream; /* Index in streams, or DMA_SERVICE_STREAMS. */
    uint64_t job_ticket;
    enum dma_service_phase phase;
    enum dma_service_outcome outcome;
};
/* Trusted private bootstrap configuration, copied before scheduling starts.
 * prepared is bounded and performs no device operations. It authenticates the
 * prepared platform controller and exact channel mask: 1 ready, 0 pending,
 * -1 retained failure. Its context remains private and protected for lifetime. */
struct dma_service_activation {
    TaskHandle_t bootstrap;
    int (*prepared)(void *, uintptr_t controller, uint16_t channels);
    void *context;
};
/* Optional single-owner DMA0 interrupt binding (GIC SPI 111, INTID 143). The
 * platform ISR masks the SPI, never reads DMA registers, and then calls
 * dma_service_irq_notify_from_isr. The worker keeps all register work and
 * acknowledges pending events by polling before it calls rearm. rearm runs
 * only in the worker inside the kernel critical section, never clears a
 * pending SPI, and returns 1 enabled, 0 deferred or -1 retained failure.
 * fallback (1..configTICK_RATE_HZ/4 kernel ticks) bounds each wait while the
 * SPI is enabled; fallback_ticks is the same interval in DMA ticks. */
struct dma_service_irq {
    int (*rearm)(void *);
    void *cookie;
    TickType_t fallback;
    uint64_t fallback_ticks;
};
/* Private static storage. Public layout permits reservation without a heap.
 * Applications must not modify/read these fields. Only this service's worker
 * calls the controller, native adapter or I2S callbacks after initialization. */
struct dma_service {
    struct a733_dma_controller controller;
    struct dma_service_private_job jobs[DMA_SERVICE_JOBS];
    unsigned job_count,initialized;
    atomic_uint activation_state;
    struct dma_service_activation activation;
    struct dma_service_channel channels[A733_DMA_CHANNELS];
    /* Bound to channels at initialization; never reassigned. */
    struct a733_i2s_stream streams[DMA_SERVICE_STREAMS];
    struct dma_service_client clients[DMA_SERVICE_CLIENTS];
    QueueHandle_t requests;
    StaticQueue_t request_queue;
    uint8_t request_storage[DMA_SERVICE_CLIENTS*sizeof(struct dma_service_message)];
    struct dma_service_irq irq;
    atomic_uint irq_pending;
    atomic_uint_fast64_t irq_deliveries;
    unsigned irq_bound,irq_armed,irq_spurious,irq_retained;
    uint32_t irq_events; /* Controller event count when the SPI was rearmed. */
    int (*retirement_mask)(void *);
    void *retirement_cookie;
    unsigned retirement_senders,retirement_client;
    uint64_t retirement_ticket;
    atomic_uint retirement_collected;
    atomic_uint quiesce_requested, quiesce_fault;
    atomic_uint abandoned; /* Clients the OS has parked (dma_service_abandon), one bit each. */
    atomic_uint idle_waiting; /* Native indefinite-wait intent, diagnostic observation only. */
    TaskHandle_t worker;
    StaticTask_t worker_state;
#ifndef SUNSTONE_A733_OS
    StackType_t worker_stack[DMA_SERVICE_STACK_WORDS];
#endif
};
/* Initialize/bind once at EL1 before scheduler start. Controller initialization
 * performs no MMIO. One service instance owns DMA0 and authorized channels.
 * Prerequisites: pinned reserved RAM and native memory/FIFO policy, prepared
 * stable DMA clocks/reset/CPU routing, masked DMA IRQ and watchdog recovery.
 * Only dma_service_bind_irq may later unmask that IRQ, through its rearm.
 * Every admitted mapping must exclude ALL privileged state, including adapter,
 * page tables and callback state. Init additionally rejects the complete service
 * allocation and copied metadata overlapping registered DMA allocations.
 * Native adapter and callback state outlive the service. I2S parents/pins need
 * their separate leases. Current shared mappings do not isolate malicious EL0
 * tasks. Bound task handles must remain live; deletion/reuse is forbidden. */
int dma_service_init(struct dma_service *, const struct a733_dma_operations *, void *,
    uintptr_t base, uint16_t channels, uint64_t drain_timeout_ticks,
    const struct dma_service_job *, unsigned count,
    const struct dma_service_protected *, unsigned protected_count,
    UBaseType_t priority, UBaseType_t affinity);
/* Deferred variant: initialize and bind before scheduling, then prepare hardware
 * from the designated EL1 bootstrap task using shared task mutexes. No worker
 * device callbacks or client sends occur before successful activation. Hardware
 * readiness is deferred; memory reservations and all other init prerequisites
 * remain mandatory. Existing init creates an immediately active service. */
int dma_service_init_deferred(struct dma_service *, const struct a733_dma_operations *, void *,
    uintptr_t base, uint16_t channels, uint64_t drain_timeout_ticks,
    const struct dma_service_job *, unsigned count,
    const struct dma_service_protected *, unsigned protected_count,
    UBaseType_t priority, UBaseType_t affinity, const struct dma_service_activation *);
/* Designated bootstrap task only, EL1, scheduler running. No supplied token or
 * callback can replace copied authority. Pending returns BUSY without activation;
 * a failed prepared callback permanently retains the inactive service. Success
 * publishes readiness across cores and wakes its worker. Activation is one-way;
 * unauthorized or duplicate calls do not invoke prepared or change readiness. */
enum dma_service_result dma_service_activate(struct dma_service *);
int dma_service_bind(struct dma_service *, unsigned slot, TaskHandle_t, uint32_t job_mask);
/* Optional, once, after init and before scheduling; the SPI starts masked.
 * Without a binding the worker polls every tick while any channel progresses.
 * With one it waits for the interrupt, for at most fallback ticks, only while
 * every progressing channel is an ACTIVE transfer whose deadline is more than
 * twice fallback_ticks away and, for an I2S stream, has no pending register,
 * health, priming or RX copy work; otherwise it still polls every tick. After
 * an interrupt that acknowledged no event since the rearm, it polls every tick
 * until a poll acknowledges one. A failed mask or rearm permanently returns
 * the service to tick polling; channel state and buffers are unaffected. */
int dma_service_bind_irq(struct dma_service *, const struct dma_service_irq *);
/* Optional trusted boot setup, after IRQ binding and before scheduling. mask
 * runs once on accepted RETIRE, on the worker after admission closes and the
 * IRQ notifier is synchronized. No kernel critical section is held while it
 * masks and verifies the SPI within a bounded deadline; exactly 1 succeeds.
 * RETIRE requires every channel CLOSED, all results collected, and no queued
 * work or other pending client. Refusal leaves the running service unchanged.
 * A failed mask retains the stopped service and never acknowledges retirement.
 * The caller must collect its successful RETIRE reply and then observe retired
 * before restoring platform state. Allocations and clock leases stay owned. */
int dma_service_bind_retirement(struct dma_service *,int (*mask)(void *),void *);
int dma_service_retired(const struct dma_service *);
/* Trusted EL1 return owner: close admission and ask the worker to retire an
 * idle service. No caller may own a channel, result, queued request or reply.
 * The worker uses the existing IRQ mask and final-access acknowledgment.
 * Returns 1 retired, 0 pending, -1 retained or invalid. This entry never
 * cancels or reaps a client's work; for a parked client, dma_service_abandon
 * comes first. */
int dma_service_quiesce(struct dma_service *);
/* Trusted EL1 return owner, before dma_service_quiesce: CLIENT's task is parked and will make no further call, so the
 * worker ends its work with the client's own operations: it answers a request the client had queued, cancels a running
 * transfer, waits for the drain, reaps the result, closes the channel and drops the replies nobody will collect. A
 * channel that does not drain stays in RECOVERY and the service is retained, as for any client.
 * Returns 0 once asked, -1 for an invalid call. */
int dma_service_abandon(struct dma_service *,unsigned client);
/* ISR only, after the platform has masked the SPI; mask_ok is its result. */
void dma_service_irq_notify_from_isr(struct dma_service *, int mask_ok, BaseType_t *woken);
/* Task-only. Identity comes from FreeRTOS. send copies the request, never
 * retains a caller stack pointer. A queued SUBMIT freezes its registered
 * buffers until refusal or terminal completion. Consume successful payloads
 * while STATUS reports RESULT with a held reservation; finish all access before
 * queueing REAP, which relinquishes that reservation. Acceptance retains
 * allocations after DMA drain until REAP; CLOSE cannot discard unreaped results.
 * One pending reply per task. A collection timeout preserves its ticket.
 * All client waits are finite; outputs unchanged on refusal/timeout.
 * Task abandonment retains session, results and buffers indefinitely.
 * Stream OPEN reserves the complete ring until CLOSE; GET grants one period
 * and PUT returns RX storage or commits TX data. REAP requires all client-held
 * periods returned after a terminal stop. TX completion means DMA consumed
 * memory, not wire playback. No automatic reclamation after task abandonment.
 * A finite stream permits one START per open; after REAP, CLOSE and OPEN
 * before reuse. The worker polls all active channels between requests, and
 * polls the request's channel before answering STATUS, PERIOD_GET or REAP.
 * With an interrupt binding, send also notifies the worker.
 * Each I2S channel dispatches only through stream APIs, never through an
 * independent generic DMA poll. */
int dma_service_send(struct dma_service *, const struct dma_service_request *, TickType_t wait, uint64_t *ticket);
int dma_service_collect(struct dma_service *, uint64_t ticket, struct dma_service_reply *, TickType_t wait);
/* Optional wake hints for a notification-driven client. Bind before scheduling;
 * callbacks run on the worker or bootstrap task after authoritative publication.
 * A hint grants no buffer access: collect the reply or period after waking. */
enum dma_service_event { DMA_SERVICE_REPLY_EVENT=1u,DMA_SERVICE_PROGRESS_EVENT=2u };
int dma_service_bind_event(struct dma_service *,unsigned,void (*notify)(void *,unsigned),void *);
void dma_service_notify_clients(struct dma_service *);
/* Optional native wait telemetry. Atomic fields permit a diagnostic consumer
 * to sample counters while the worker remains live. */
struct dma_service_wait_record {
    atomic_uint_fast64_t waits,wakes,idle_us,idle_notifications,idle_timeouts,deadline_expiries;
};
#ifdef SUNSTONE_A733_OS
extern struct dma_service_wait_record dma_service_wake_record;
#endif
/* Copy only a collected CAPTURED_COPY staging lease for this task/job/ticket.
 * No pointer is queued; CPU destination must not alias service or DMA storage.
 * bytes is the job's declared period size. */
int dma_service_copy_period(struct dma_service *,unsigned,uint64_t,void *,size_t);
/* Only init's private worker receives EL1t through the startup port hook. */
BaseType_t dma_service_task_privileged(TaskFunction_t, void *);
#endif
