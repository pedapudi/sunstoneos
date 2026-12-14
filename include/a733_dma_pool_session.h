#ifndef SUNSTONE_A733_DMA_POOL_SESSION_H
#define SUNSTONE_A733_DMA_POOL_SESSION_H
#include "a733_memory_reservations.h"
#include "a733_dma_startup.h"
#include "dma_service.h"

#define A733_DMA_POOL_BOOT_STACK 3072u
enum a733_dma_pool_state { A733_DMA_POOL_EMPTY, A733_DMA_POOL_WAITING,
    A733_DMA_POOL_READY, A733_DMA_POOL_FAILED };
struct a733_dma_pool_config {
    const struct a733_dma_handoff *handoff;
    struct a733_counter_clock *clock;
    struct a733_clock_leases *registry;
    struct a733_platform_locks *locks;
    uint64_t drain_ticks;
    unsigned copy_bytes; /* 4..4096, a multiple of four; one job per selected channel. */
    UBaseType_t priority, affinity;
    void (*fatal)(void *);
    void *fatal_cookie;
    /* A stream session's RAM-copy channels: the channels of handoff->service_channels that carry RAM-copy jobs beside
     * the I2S stream, so that one DMA0 owner serves both clients. Zero in a RAM-only session (every service channel is
     * a RAM-copy channel there) and in a stream session without copies. */
    uint16_t ram_channels;
};
/* Private platform-lifetime storage. Zero once, never copy or reinitialize.
 * Its parent allocation remains DEVICE forever, including completed/reaped
 * jobs and runtime failures. CPU access follows the service's per-job protocol.
 * No runtime pool operation, release, or allocator state transition occurs.
 * Boot may expose a const pointer to atomic state for client observation and
 * copy its admitted buffer pointers into a separate immutable client view. */
struct a733_dma_pool_session {
    struct a733_dma_native native;
    struct a733_dma_startup startup;
    struct dma_service service;
    struct device_memory_pool *pool;
    struct device_memory_lease lease;
    struct device_memory_extent extent;
    struct dma_service_job jobs[DMA_SERVICE_JOBS];
    struct a733_dma_segment segments[DMA_SERVICE_JOBS];
    struct a733_dma_segment ram_segments[DMA_SERVICE_JOBS];
    struct dma_service_i2s_stream_profile stream_profiles[2];
    struct a733_dma_mapping mappings[DMA_SERVICE_JOBS][2];
    struct a733_dma_mapping stream_mappings[A733_I2S_STREAM_PERIODS];
    struct a733_dma_mapping duplex_mappings[A733_I2S_STREAM_PERIODS];
    unsigned periods,period_bytes;
    size_t period_stride,rx_staging_bytes;
    enum a733_i2s_direction direction;
    /* count: the stream's channels in a stream session, the RAM-copy channels otherwise. ram_count: the RAM-copy
     * channels in either session; their jobs follow the stream's (job count + i), or start at 0 without a stream. */
    unsigned count, ram_count, copy_bytes, admitted;
    atomic_uint state;
    atomic_uint retire_requested, retired;
    TaskHandle_t bootstrap;
    StaticTask_t bootstrap_state;
#ifndef SUNSTONE_A733_OS
    StackType_t bootstrap_stack[A733_DMA_POOL_BOOT_STACK];
#endif
};
/* Call at EL1 during serialized boot before scheduling or secondary allocation.
 * Borrow the ONE initialized counter/registry/lock set for the image. All input,
 * session and provider storage must be disjoint, identity mapped image memory
 * outside the linker pool. The handoff is copied; other objects remain private
 * and immutable for platform lifetime. fatal_cookie, if present, refers to
 * private image state whose complete allocation stays outside the pool.
 * Real external exclusion, alias control, coherent caches and admitted recovery
 * must already be established. The default entry requires watchdog recovery;
 * the explicit supervised stream entry retains state for manual power removal. This constructor cannot establish them.
 * Creates the actual deferred worker and its only privileged bootstrap task.
 * Three pages per selected DMA0 channel: descriptors, source, destination.
 * Failure after acquisition retains the parent and prohibits another instance.
 * The acquired clock token remains private and permanently held; no runtime
 * publication/release may replace it. Atomic common-provider faults stop the
 * worker before its next device/cache operation through the nonreturning fatal
 * handler. Every parent and active transfer remains reserved on that path.
 */
/* Storage outside the image for the session's own state, its configuration and the objects it borrows: identity-mapped
 * write-back, inner-shareable pages, outside 0x41000000 to 0x42200000, given once at EL1 before the scheduler and before
 * any session. The session then accepts state there as it accepts image memory, and its DMA service refuses transfers
 * into those pages as it refuses them into the image. */
int a733_dma_pool_session_storage(const void *,size_t bytes);
/* Give the OS session its private write-back descriptor/stream pool. RAM copy
 * supplies a separate, identity-mapped source and destination span so an EL0
 * mapping of the data cannot expose descriptors. Stream callers pass no data.
 * Both reservations last through the session, including retained failures. */
int a733_dma_pool_session_backing(struct device_memory_pool *,void *data,size_t data_bytes);
int a733_dma_pool_session_init(struct a733_dma_pool_session *,
                              const struct a733_dma_pool_config *);
/* The RAM-copy session of a supervised lifetime: the handoff carries A733_DMA_HANDOFF_SUPERVISED, and state is
 * retained for manual power removal, as in the supervised stream entry. */
int a733_dma_pool_session_supervised_init(struct a733_dma_pool_session *,
                              const struct a733_dma_pool_config *);
/* I2S0 consumer of the same native singleton and DMA worker. One descriptor
 * page and one disjoint page-rounded allocation per declared period. The
 * config's ram_channels add RAM-copy jobs beside the stream on the same worker
 * and interrupt: one descriptor page each, after the stream's allocation, and
 * a source and a destination page each, in the backing's data span when the
 * backing gave one (two pages per RAM-copy channel) or after the descriptors. Payloads
 * hold whole frames and 8-access bursts within the DMA0 byte count. The
 * profile and cookie live in protected storage. Direction selects the FIFO.
 * The provider supplies the cyclic RX staging span outside the DMA windows.
 * Duplex takes two profiles with duplex=1, RX first and TX second, and two
 * channels. Each direction has its own descriptor and payload allocations.
 * stream_mappings is RX and duplex_mappings is TX. The allocation stays
 * reserved for the image lifetime. */
int a733_dma_pool_session_stream_init(struct a733_dma_pool_session *,
    const struct a733_dma_pool_config *,const struct dma_service_i2s_stream_profile *,
    unsigned periods,unsigned period_bytes);
int a733_dma_pool_session_stream_supervised_init(struct a733_dma_pool_session *,
    const struct a733_dma_pool_config *,const struct dma_service_i2s_stream_profile *,
    unsigned periods,unsigned period_bytes);
/* Use with the private FreeRTOS port's task-privilege hook. Only the exact
 * bootstrap creation and existing service worker creation receive EL1t. */
BaseType_t a733_dma_pool_task_privileged(TaskFunction_t, void *);
/* The bound client 0 calls from EL1 task context to publish the supervisor's
 * absolute return deadline once. Repeating that deadline succeeds; changing
 * it, an expired deadline or another task is refused. Returns 1 or -1.
 * The limit covers pending startup and final verification, without changing
 * the admitted startup configuration or opening a service channel. */
int a733_dma_pool_session_return_limit(struct a733_dma_pool_session *,uint64_t);
/* After normal CLOSE and dma_service_retired: wake the original bootstrap
 * to verify the final platform, then wait for its last-access acknowledgment.
 * No pool, clock token or descriptor allocation is released. */
int a733_dma_pool_session_retire(struct a733_dma_pool_session *);
#endif
