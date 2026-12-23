/* Owner events carry no buffer references. A reader copies counters under the engine's
 * sequence number, including the open interval at the instant it reads the system counter. */
#include "sunstone_accel_obs.h"
#include "sunstone_obs_owner.h"
#include "sunstone_app.h"
#include "a733_counter_time.h"
#include <errno.h>
#include <stdatomic.h>

enum engine { GPU, NPU, DECODE, ENCODE, DMA, ENGINES };
static const enum engine engine_for[] = {GPU, GPU, GPU, GPU, NPU, DECODE, ENCODE, DMA};
static const char *const paths[] = {"accel/gpu0", "accel/npu0", "accel/video-decode0",
                                   "accel/video-encode0", "accel/dma0"};
static const bool measures_execution[ENGINES] = {[NPU]=true,[DECODE]=true,[ENCODE]=true};

struct metrics {
    _Alignas(64) atomic_uint_fast64_t seq;
    atomic_uint_fast64_t submitted, completed, faults, canceled, active, elapsed, since;
    atomic_bool admitted, timing_lost;
    struct ss_obs_writer owner;
};
static struct metrics engines[ENGINES];
static struct os_accel_queue_stats sources[OS_ACCEL_SOURCES];

#define FIELD(n,t,u,k,m) {.name=n,.type=t,.unit=u,.kind=k,.meaning=m}
#define COUNT(n,m) FIELD(n,SS_OBS_U64,"jobs",SS_OBS_COUNTER,m)
static const struct ss_obs_field fields[] = {
    FIELD("admitted",SS_OBS_BOOL,"",SS_OBS_GAUGE,"The owner has started"),
    COUNT("submissions","Jobs accepted by the owner"),
    COUNT("completions","Jobs whose completion the owner observed"),
    COUNT("faults","Accepted jobs ended by an error or reset"),
    COUNT("canceled","Accepted jobs canceled by the owner"),
    FIELD("active",SS_OBS_U64,"jobs",SS_OBS_GAUGE,"Jobs within the measured interval"),
    FIELD("occupancy_ticks",SS_OBS_U64,"ticks",SS_OBS_COUNTER,"Time with one or more owner requests in flight"),
    FIELD("busy_ticks",SS_OBS_U64,"ticks",SS_OBS_COUNTER,"Time from the hardware trigger to completion IRQ (video) or confirmed idle (NPU)")
};
enum { ADMITTED, SUBMITTED, COMPLETED, FAULTS, CANCELED, ACTIVE, OCCUPANCY, BUSY };

#define GET(m, f) atomic_load_explicit(&(m)->f, memory_order_relaxed)
#define SET(m, f, v) atomic_store_explicit(&(m)->f,(v),memory_order_relaxed)

/* These are EL1 owner paths, including SVC submission and IRQ completion on different
 * cores. Mask local IRQ while writing so an IRQ cannot interrupt its own writer. No
 * allocator, device operation or registry call runs in this section. */
static uint64_t mask_local(void)
{
    uint64_t flags=0;
#ifdef __aarch64__
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(flags) :: "memory");
#endif
    return flags;
}
static void restore_local(uint64_t flags)
{
#ifdef __aarch64__
    __asm__ volatile("msr daif, %0" :: "r"(flags) : "memory");
#else
    (void)flags;
#endif
}

static void add_active(struct metrics *m, uint64_t n, uint64_t now)
{
    if (!GET(m,active)) SET(m,since,now);
    SET(m,active,GET(m,active)+n);
}
static void close_active(struct metrics *m, uint64_t n, uint64_t now)
{
    uint64_t active=GET(m,active);
    if (!active || !n) return;
    if (n >= active) {
        SET(m,elapsed,GET(m,elapsed)+now-GET(m,since));
        SET(m,active,0);
    } else SET(m,active,active-n);
}

static void record_event(struct os_accel_queue_stats *queue, enum os_accel_source s,
                         enum os_accel_event event, uint64_t value)
{
    enum engine e=engine_for[s];
    struct metrics *m=&engines[e];
    uint64_t flags=mask_local(), seq=atomic_load_explicit(&m->seq,memory_order_relaxed);
    while ((seq&1u) || !atomic_compare_exchange_weak_explicit(&m->seq,&seq,seq+1,
                    memory_order_acquire,memory_order_relaxed)) {
        seq=atomic_load_explicit(&m->seq,memory_order_relaxed);
    }
    atomic_thread_fence(memory_order_release);
    uint64_t now=ss_counter_ticks(), count=1;
    if (event==OS_ACCEL_FENCE_BASE) {
        queue->accepted_fence=queue->observed_fence=queue->accounted_fence=value;
    } else if (event==OS_ACCEL_FENCE_SUBMIT || event==OS_ACCEL_FENCE_DONE) {
        /* The fast firmware can advance the fence before the submitting SVC returns.
         * Each side publishes its serial. Settle only their common prefix. */
        if (event==OS_ACCEL_FENCE_SUBMIT) {
            /* One doorbell commits the contiguous batch ending at value. */
            uint64_t accepted=value-queue->accepted_fence;
            queue->accepted_fence=value;
            queue->pending+=accepted; SET(m,submitted,GET(m,submitted)+accepted); add_active(m,accepted,now);
        } else queue->observed_fence=value;
        uint64_t end=queue->accepted_fence<queue->observed_fence?queue->accepted_fence:queue->observed_fence;
        if (end>queue->accounted_fence) {
            count=end-queue->accounted_fence;
            queue->accounted_fence=end;
            event=OS_ACCEL_COMPLETE;
        }
    }
    switch (event) {
    case OS_ACCEL_ADMIT: SET(m,admitted,true); break;
    case OS_ACCEL_SUBMIT:
        ++queue->pending; SET(m,submitted,GET(m,submitted)+1); add_active(m,1,now); break;
    case OS_ACCEL_SIGNAL:
        if (queue->pending) close_active(m,1,now);
        break;
    case OS_ACCEL_ABORT:
    case OS_ACCEL_FAULT:
    case OS_ACCEL_CANCEL:
    case OS_ACCEL_COMPLETE:
        if (event==OS_ACCEL_ABORT) count=queue->pending;
        if (count>queue->pending) count=queue->pending;
        queue->pending-=count;
        if (event==OS_ACCEL_COMPLETE) SET(m,completed,GET(m,completed)+count);
        else if (event==OS_ACCEL_CANCEL) SET(m,canceled,GET(m,canceled)+count);
        else {
            SET(m,faults,GET(m,faults)+count);
            if (measures_execution[e] && count) SET(m,timing_lost,true);
        }
        close_active(m,count,now);
        break;
    default: break;
    }
    atomic_store_explicit(&m->seq,seq+2,memory_order_release);
    restore_local(flags);
}

void os_accel_event(enum os_accel_source s, enum os_accel_event event, uint64_t value)
{
    record_event(&sources[s],s,event,value);
}

void os_accel_compute_event(struct os_accel_queue_stats *queue, enum os_accel_event event, uint64_t value)
{
    record_event(queue,OS_ACCEL_COMPUTE,event,value);
}

static int read_engine(void *ctx, struct os_obs_output *out)
{
    struct metrics *m=ctx;
    enum engine e=(enum engine)(m-engines);
    uint64_t seq=atomic_load_explicit(&m->seq,memory_order_acquire);
    if (seq&1u) return -EAGAIN;
    uint64_t ticks=ss_counter_ticks();
    bool admitted=GET(m,admitted);
    uint64_t active=GET(m,active);
    uint64_t elapsed=GET(m,elapsed)+(active?ticks-GET(m,since):0);
    uint64_t counters[]={GET(m,submitted),GET(m,completed),GET(m,faults),GET(m,canceled),active};
    bool lost=GET(m,timing_lost);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&m->seq,memory_order_relaxed)!=seq) return -EAGAIN;
    out->row->ticks=ticks;
    out->row->frequency=a733_counter_time_frequency();
    int r=os_obs_set(out,ADMITTED,(struct ss_obs_value){.present=true,.as.boolean=admitted});
    if (!admitted || r) return r;
    for (size_t i=0;i<sizeof counters/sizeof *counters && !r;++i)
        r=os_obs_set(out,SUBMITTED+i,(struct ss_obs_value){.present=true,.as.u64=counters[i]});
    if (!r && !lost)
        r=os_obs_set(out,measures_execution[e]?BUSY:OCCUPANCY,(struct ss_obs_value){.present=true,.as.u64=elapsed});
    return r;
}

int os_obs_owner_stats_start(void);
int os_obs_accels_start(void)
{
    for (unsigned i=0;i<ENGINES;++i) {
#ifdef SUNSTONE_OMIT_GPU
        if (i==GPU) continue;
#endif
#ifdef SUNSTONE_OMIT_NPU
        if (i==NPU) continue;
#endif
        struct ss_obs_def d={paths[i],{fields,sizeof fields/sizeof *fields},read_engine,&engines[i],NULL};
        if (os_obs_register(&d,&engines[i].owner)) return 0;
    }
    return os_obs_owner_stats_start();
}
