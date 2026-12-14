#include "a733_dma_pool_session.h"
#include "sunstone_stack_callbacks.h"
#include "aarch64_device_memory.h"
#include "a733_mapping_check.h"
#include "a733_i2s_platform.h"
#include "a733_task_context.h"
#include "app_region.h"
#include "dma_address_width.h"
#ifdef SUNSTONE_A733_OS
#include "sunstone_deadline.h"
#include "sunstone_task_stack.h"
#endif

_Static_assert(A733_DMA_CHANNELS<=DMA_SERVICE_JOBS,"one job per selected channel");

static struct a733_dma_pool_session *instance;
static struct device_memory_pool *owned_pool;
static struct device_memory_lease owned_lease;
static struct device_memory_extent owned_extent, pool_extent;
static struct device_memory_allocation owned_record;
static struct device_memory_pool *ledger_pool;
static struct device_memory_extent client_data, ram_banks[3];
static unsigned creating_bootstrap;
/* Storage outside the image that the OS gave the session for its state: zero bytes until it does. */
static uintptr_t storage_base;
static size_t storage_bytes;
static void bootstrap(void *);

static int privileged(void)
{ uint64_t v; __asm__ volatile("mrs %0,CurrentEL":"=r"(v)); return v==4; }
static int image(const void *p,size_t bytes,int write)
{
    /* Identity-mapped write-back memory, inner shareable, on every page. */
    static const struct a733_mapping_rule rules[2]={
        {A733_MAPPING_READ,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1},
        {A733_MAPPING_WRITE,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1}};
    uintptr_t start=(uintptr_t)p;
    const int in_image=start>=0x41000000 && start<0x42000000 && bytes && bytes<=0x42000000-start;
    const int in_storage=storage_bytes && start>=storage_base && start-storage_base<storage_bytes && bytes &&
        bytes<=storage_bytes-(start-storage_base);
    if(!(in_image || in_storage) ||
       !a733_ranges_disjoint_nonempty(p,bytes,(const void *)pool_extent.cpu,pool_extent.bytes)) return 0;
    return a733_mapping_check_pages(aarch64_device_translate,start,start,bytes,&rules[write!=0]);
}
int a733_dma_pool_session_storage(const void *p,size_t bytes)
{
    static const struct a733_mapping_rule writable={A733_MAPPING_WRITE,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1};
    uintptr_t start=(uintptr_t)p;
    if(!privileged() || xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED || instance || storage_bytes ||
       !bytes || start%4096 || bytes%4096 || bytes>UINTPTR_MAX-start ||
       (start<0x42200000 && start+bytes>0x41000000)) return 0;
    if(!a733_mapping_check_pages(aarch64_device_translate,start,start,bytes,&writable)) return 0;
    storage_base=start;storage_bytes=bytes;
    return 1;
}
int a733_dma_pool_session_backing(struct device_memory_pool *pool,void *data,size_t bytes)
{
    static const struct a733_mapping_rule writable={A733_MAPPING_WRITE,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1};
    if(!privileged() || xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED || instance || ledger_pool ||
       !pool || !pool->initialized || pool->memory_type!=DEVICE_MEMORY_WRITE_BACK) return 0;
    const struct device_memory_extent p=pool->backing;
    uintptr_t start=(uintptr_t)data;
    /* Shared device leases cannot overlap the image or its monitor. */
    if(p.cpu<APP_REGION_FLOOR || p.cpu!=p.physical || p.physical>=A733_DMA0_DESCRIPTOR_LIMIT ||
       p.bytes>A733_DMA0_DESCRIPTOR_LIMIT-p.physical ||
       !a733_mapping_check_pages(aarch64_device_translate,p.cpu,p.physical,p.bytes,&writable)) return 0;
    if(bytes){
        if(start<APP_REGION_FLOOR || (start|bytes)%DEVICE_MEMORY_PAGE || start>=A733_DMA0_DATA_LIMIT ||
           bytes>A733_DMA0_DATA_LIMIT-start ||
           !a733_ranges_disjoint_nonempty(data,bytes,(const void *)p.cpu,p.bytes) ||
           !a733_mapping_check_pages(aarch64_device_translate,start,start,bytes,&writable)) return 0;
        client_data=(struct device_memory_extent){start,start,bytes};
    }else if(data)return 0;
    ledger_pool=pool;
    return 1;
}
static int same_extent(struct device_memory_extent a,struct device_memory_extent b)
{ return a.cpu==b.cpu && a.physical==b.physical && a.bytes==b.bytes; }
static int contains(struct device_memory_extent e,uintptr_t start,size_t bytes)
{ return start>=e.cpu && bytes<=e.bytes && start-e.cpu<=e.bytes-bytes; }
static size_t stream_bank(const struct a733_dma_pool_session *s)
{
    return DEVICE_MEMORY_PAGE+s->periods*s->period_stride;
}
/* The stream's part of the allocation: its banks and the RX staging period. The RAM-copy part follows it. */
static size_t streams_bytes(const struct a733_dma_pool_session *s)
{
    return s->periods?s->count*stream_bank(s)+s->rx_staging_bytes:0;
}
static size_t allocation_bytes(const struct a733_dma_pool_session *s)
{
    return streams_bytes(s)+(size_t)s->ram_count*DEVICE_MEMORY_PAGE*(client_data.bytes?1:3);
}
/* Whether [cpu, cpu+bytes) lies in one of the RAM-copy banks (descriptors, sources, destinations). */
static int ram_range(const struct a733_dma_pool_session *s,uintptr_t cpu,size_t bytes)
{
    return s->ram_count&&(contains(ram_banks[0],cpu,bytes)||contains(ram_banks[1],cpu,bytes)||
        contains(ram_banks[2],cpu,bytes));
}
static size_t mapping_bytes(const struct a733_dma_pool_session *s)
{
    /* The DMA mapper owns complete cache lines. */
    return (s->period_bytes+63u)&~(size_t)63u;
}
static int parent(const struct a733_dma_pool_session *s)
{
    if(!s || s!=instance || !s->admitted || s->pool!=owned_pool ||
       s->lease.pool!=owned_lease.pool || s->lease.slot!=owned_lease.slot ||
       s->lease.owner!=owned_lease.owner || s->lease.generation!=owned_lease.generation ||
       !same_extent(s->extent,owned_extent) || !owned_pool || !owned_pool->initialized ||
       !same_extent(owned_pool->backing,pool_extent) ||
       owned_lease.slot>=owned_pool->allocation_capacity) return 0;
    /* This exact permanent slot has no writers after boot. Other consumers may
     * mutate their slots under the common pool serialization contract. */
    const struct device_memory_allocation *r=&owned_pool->allocations[owned_lease.slot];
    return r->owner==owned_record.owner && r->generation==owned_record.generation &&
        r->first==owned_record.first && r->pages==owned_record.pages &&
        r->state==DEVICE_MEMORY_DEVICE && s->count && s->count<=DMA_SERVICE_JOBS &&
        owned_extent.bytes==allocation_bytes(s) &&
        (s->periods ? (s->count==1 || s->count==2) && s->periods>=2 && s->periods<=A733_I2S_STREAM_PERIODS &&
                      s->count+s->ram_count<=DMA_SERVICE_JOBS : s->ram_count==s->count);
}
static int exact_mapping(struct a733_dma_pool_session *s,const struct a733_dma_mapping *m)
{
    if(!parent(s) || !m || (unsigned)m->access>A733_DMA_DESCRIPTORS) return 0;
    if(!s->periods || ram_range(s,(uintptr_t)m->cpu,m->bytes)){
        unsigned bank=m->access==A733_DMA_DESCRIPTORS?0:m->access==A733_DMA_READ?1:2;
        const struct device_memory_extent e=ram_banks[bank];
        uintptr_t cpu=(uintptr_t)m->cpu;
        return m->bytes==DEVICE_MEMORY_PAGE && !(cpu%DEVICE_MEMORY_PAGE) &&
            contains(e,cpu,m->bytes) && m->bus==e.physical+cpu-e.cpu &&
            a733_dma_native_operations.validate_mapping(&s->native,m);
    }
    if((uintptr_t)m->cpu<owned_extent.cpu)return 0;
    size_t off=(uintptr_t)m->cpu-owned_extent.cpu;
    const size_t stride=stream_bank(s);
    if(off>=s->count*stride || m->bus!=owned_extent.physical+off)return 0;
    unsigned bank=(unsigned)(off/stride);
    off%=stride;
    enum a733_dma_access role=s->count==2?(bank?A733_DMA_READ:A733_DMA_WRITE):
        s->direction==A733_I2S_RECEIVE?A733_DMA_WRITE:A733_DMA_READ;
    if(m->access==A733_DMA_DESCRIPTORS){
        if(!((off==0 && m->bytes==DEVICE_MEMORY_PAGE) ||
             (off%64==0 && off/64<s->periods && m->bytes==64)))return 0;
    }else if(off<DEVICE_MEMORY_PAGE || (off-DEVICE_MEMORY_PAGE)%s->period_stride ||
             m->bytes!=mapping_bytes(s) || m->access!=role)return 0;
    return a733_dma_native_operations.validate_mapping(&s->native,m);
}
static _Noreturn void fail(struct a733_dma_pool_session *s)
{
    if(s==instance && s) {
        atomic_store_explicit(&s->state,A733_DMA_POOL_FAILED,memory_order_release);
        if(s->native.fatal) SS_STACK_CALL(a733_dma_pool_config.fatal, s->native.fatal)(s->native.fatal_cookie);
    }
    __builtin_trap();
}
static void worker_owner(struct a733_dma_pool_session *s)
{
    if(!privileged() || !parent(s) || xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING ||
       xTaskGetCurrentTaskHandle()!=s->service.worker || !a733_dma_startup_ready(&s->startup) ||
       atomic_load_explicit(&s->startup.clock->failed,memory_order_acquire) ||
       atomic_load_explicit(&s->startup.registry->failed,memory_order_acquire) ||
       atomic_load_explicit(&s->startup.locks->retained,memory_order_acquire)) fail(s);
}
static uint32_t read_reg(void *cookie,uintptr_t address)
{ struct a733_dma_pool_session *s=cookie;worker_owner(s);return a733_dma_native_operations.read(&s->native,address); }
static void write_reg(void *cookie,uintptr_t address,uint32_t value)
{ struct a733_dma_pool_session *s=cookie;worker_owner(s);a733_dma_native_operations.write(&s->native,address,value); }
static void cache(void *cookie,enum a733_dma_cache operation,void *cpu,size_t bytes)
{
    struct a733_dma_pool_session *s=cookie;worker_owner(s);
    if(!s->periods || ram_range(s,(uintptr_t)cpu,bytes)){
        uintptr_t start=(uintptr_t)cpu;
        if(bytes!=DEVICE_MEMORY_PAGE || start%DEVICE_MEMORY_PAGE || !ram_range(s,start,bytes))fail(s);
        a733_dma_native_operations.cache(&s->native,operation,cpu,bytes);
        return;
    }
    if((uintptr_t)cpu<owned_extent.cpu) fail(s);
    size_t off=(uintptr_t)cpu-owned_extent.cpu;
    const size_t bank_bytes=stream_bank(s);
    if(off>=s->count*bank_bytes || bytes>owned_extent.bytes-off)fail(s);
    const size_t local=off%bank_bytes;
    if(local>=DEVICE_MEMORY_PAGE){
        if((local-DEVICE_MEMORY_PAGE)%s->period_stride || bytes!=mapping_bytes(s))fail(s);
    }else if(!((!local&&bytes==DEVICE_MEMORY_PAGE) ||
               (bytes==64&&local%64==0&&local/64<s->periods)))fail(s);
    a733_dma_native_operations.cache(&s->native,operation,cpu,bytes);
}
static void barrier(void *cookie)
{ struct a733_dma_pool_session *s=cookie;worker_owner(s);a733_dma_native_operations.barrier(&s->native); }
static uint64_t ticks(void *cookie)
{ struct a733_dma_pool_session *s=cookie;worker_owner(s);return a733_dma_native_operations.ticks(&s->native); }
static int mapping(void *cookie,const struct a733_dma_mapping *m)
{
    if(!privileged()) return 0;
    if(xTaskGetSchedulerState()==taskSCHEDULER_RUNNING) worker_owner(cookie);
    return exact_mapping(cookie,m);
}
static int fifo(void *cookie,const struct a733_dma_endpoint *endpoint,enum a733_dma_access access)
{
    struct a733_dma_pool_session *s=cookie;
    if(!privileged() || !parent(s) || !s->periods)return 0;
    if(xTaskGetSchedulerState()==taskSCHEDULER_RUNNING)worker_owner(s);
    return a733_dma_native_operations.validate_fifo(&s->native,endpoint,access);
}
static const struct a733_dma_operations operations={read_reg,write_reg,cache,barrier,ticks,mapping,fifo};

BaseType_t a733_dma_pool_task_privileged(TaskFunction_t entry,void *argument)
{
    return (creating_bootstrap && entry==bootstrap && argument==instance) ||
        dma_service_task_privileged(entry,argument) ? pdTRUE : pdFALSE;
}
static int prepared(void *cookie,uintptr_t controller,uint16_t channels)
{
    struct a733_dma_pool_session *s=cookie;
    if(!parent(s)) return -1;
    return a733_dma_startup_prepared(&s->startup,controller,channels);
}
static void bootstrap(void *argument)
{
    struct a733_dma_pool_session *s=argument;
#ifdef SUNSTONE_A733_OS
    if(!sunstone_deadline_register())fail(s);
#endif
    if(s==instance && atomic_load_explicit(&s->state,memory_order_acquire)==A733_DMA_POOL_WAITING) {
        for(;;) {
            uint64_t now;
            uint64_t limit=atomic_load_explicit(&s->startup.return_deadline,memory_order_acquire);
            if(!parent(s) || !a733_counter_clock_now(s->startup.clock,&now) ||
               now>=s->startup.handoff.allowed.deadline_us||(limit&&now>=limit)) break;
            unsigned stage=s->startup.platform.stage;
            enum a733_dma_platform_result r=a733_dma_startup_poll(&s->startup);
            if(r==A733_DMA_PLATFORM_RETAINED) break;
            if(r==A733_DMA_PLATFORM_READY) {
                enum dma_service_result a=dma_service_activate(&s->service);
                if(a==DMA_SERVICE_OK) {
                    atomic_store_explicit(&s->state,A733_DMA_POOL_READY,memory_order_release);
                    dma_service_notify_clients(&s->service);
                    (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
                    if(!atomic_load_explicit(&s->retire_requested,memory_order_acquire)||
                       !dma_service_retired(&s->service))fail(s);
                    if(!a733_counter_clock_now(s->startup.clock,&now)||now>UINT64_MAX-50000)fail(s);
                    uint64_t deadline=now+50000;
                    limit=atomic_load_explicit(&s->startup.return_deadline,memory_order_acquire);
                    if(limit&&limit<deadline)deadline=limit;
                    for(;;){
                        r=a733_dma_startup_retire(&s->startup,deadline);
                        if(r==A733_DMA_PLATFORM_RETAINED)fail(s);
                        if(r==A733_DMA_PLATFORM_READY)break;
#ifdef SUNSTONE_A733_OS
                        now=sunstone_deadline_now_us();
                        if(now>=deadline||sunstone_deadline_wait_until(deadline-now<1000?deadline:now+1000)<0)fail(s);
#else
                        vTaskDelay(1);
#endif
                    }
                    atomic_store_explicit(&s->retired,1,memory_order_release);
                    dma_service_notify_clients(&s->service);
                    vTaskSuspend(NULL);fail(s);
                }
                if(a!=DMA_SERVICE_BUSY) break;
            }
#ifdef SUNSTONE_A733_OS
            if(stage!=s->startup.platform.stage)continue;
            uint64_t end=s->startup.handoff.allowed.deadline_us;
            if(limit&&limit<end)end=limit;
            now=sunstone_deadline_now_us();
            if(now>=end)break;
            uint64_t sample=a733_dma_platform_sample_at(&s->startup.platform);
            if(sample<=now)sample=end-now<1000?end:now+1000;
            if(sample>end)sample=end;
            if(sunstone_deadline_wait_until(sample)<0)break;
#else
            (void)stage;vTaskDelay(1);
#endif
        }
        /* Runtime failure keeps the immutable allocation DEVICE. No concurrent
         * pool mutation or release occurs on this fault path. */
        atomic_store_explicit(&s->state,A733_DMA_POOL_FAILED,memory_order_release);
        dma_service_notify_clients(&s->service);
    }
    vTaskSuspend(NULL);fail(s);
}
int a733_dma_pool_session_return_limit(struct a733_dma_pool_session *s,uint64_t deadline)
{
    if(!s||s!=instance||!deadline||
       !a733_task_context_owner_el1(s->service.clients[0].task)||!parent(s))return -1;
    unsigned state=atomic_load_explicit(&s->state,memory_order_acquire);
    if(state!=A733_DMA_POOL_WAITING&&state!=A733_DMA_POOL_READY)return -1;
    uint64_t now,expected=0;
    if(!a733_counter_clock_now(s->startup.clock,&now)||now>=deadline)return -1;
    return atomic_compare_exchange_strong_explicit(&s->startup.return_deadline,&expected,deadline,
        memory_order_release,memory_order_relaxed)||expected==deadline?1:-1;
}
int a733_dma_pool_session_retire(struct a733_dma_pool_session *s)
{
    if(!s||s!=instance||
       atomic_load_explicit(&s->state,memory_order_acquire)!=A733_DMA_POOL_READY||
       !dma_service_retired(&s->service))return -1;
    if(atomic_load_explicit(&s->retired,memory_order_acquire))return 1;
    if(!atomic_exchange_explicit(&s->retire_requested,1,memory_order_acq_rel))
        xTaskNotifyGive(s->bootstrap);
    return 0;
}
static int initialize(struct a733_dma_pool_session *s,const struct a733_dma_pool_config *c,
    const struct dma_service_i2s_stream_profile *stream,unsigned periods,unsigned period_bytes,unsigned supervised)
{
    if(!privileged() || xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED || !s || !c ||
       instance || (uintptr_t)s%_Alignof(struct a733_dma_pool_session) ||
       (uintptr_t)c%_Alignof(struct a733_dma_pool_config) ||
       !a733_ranges_disjoint_nonempty(s,sizeof(*s),c,sizeof(*c))) return 0;
    struct device_memory_pool *pool=ledger_pool?ledger_pool:a733_memory_reservations_init();
    if(!pool)return 0;
    if(!ledger_pool && (pool->backing.cpu<0x41000000 || pool->backing.cpu>=0x42000000 ||
       pool->backing.physical!=pool->backing.cpu || pool->backing.bytes>=0x42000000-pool->backing.cpu)) return 0;
    pool_extent=pool->backing;
    if(!image(s,sizeof(*s),1) || !image(c,sizeof(*c),0) || s->admitted || s->count ||
       s->startup.initialized || s->native.initialized || s->service.initialized ||
       !c->handoff || !c->clock || !c->registry || !c->locks || !c->fatal ||
       !c->drain_ticks || c->drain_ticks>INT64_MAX || !c->copy_bytes || c->copy_bytes>4096 ||
       c->copy_bytes%4 || !c->priority || c->priority>=configMAX_PRIORITIES ||
       !c->affinity || (c->affinity>>configNUMBER_OF_CORES)) return 0;
    const void *objects[]={s,c,c->handoff,c->clock,c->registry,c->locks,pool};
    const size_t sizes[]={sizeof(*s),sizeof(*c),sizeof(*c->handoff),sizeof(*c->clock),
        sizeof(*c->registry),sizeof(*c->locks),sizeof(*pool)};
    const size_t alignments[]={_Alignof(struct a733_dma_pool_session),_Alignof(struct a733_dma_pool_config),
        _Alignof(struct a733_dma_handoff),_Alignof(struct a733_counter_clock),
        _Alignof(struct a733_clock_leases),_Alignof(struct a733_platform_locks),_Alignof(struct device_memory_pool)};
    for(unsigned i=0;i<sizeof(objects)/sizeof(objects[0]);++i) {
        if((uintptr_t)objects[i]%alignments[i] || !image(objects[i],sizes[i],i!=1 && i!=2)) return 0;
        for(unsigned j=0;j<i;++j)
            if(!a733_ranges_disjoint_nonempty(objects[i],sizes[i],objects[j],sizes[j])) return 0;
    }
    /* Read the holder table description only after admitting the registry. */
    const struct a733_clock_leases *registry=c->registry;
    const struct a733_clock_holder *holders=registry->holders;
    size_t holder_bytes;
    if(!registry->initialized || (uintptr_t)holders%_Alignof(struct a733_clock_holder) ||
       __builtin_mul_overflow(sizeof(*holders),registry->holder_count,&holder_bytes) ||
       !image(holders,holder_bytes,1)) return 0;
    for(unsigned i=0;i<sizeof(objects)/sizeof(objects[0]);++i)
        if(!a733_ranges_disjoint_nonempty(objects[i],sizes[i],holders,holder_bytes)) return 0;
    /* A stream session's own channels are the service channels that are not RAM-copy channels; a RAM-only session
     * copies on every service channel. Checked before the startup takes the handoff. */
    const uint16_t ram_channels=stream?c->ram_channels:c->handoff->service_channels;
    const uint16_t stream_channels=stream?(uint16_t)(c->handoff->service_channels&~ram_channels):0;
    if((!stream && c->ram_channels) || (ram_channels&~c->handoff->service_channels)) return 0;
    if(!image((const void *)(uintptr_t)c->fatal,4,0) ||
       (c->fatal_cookie && !image(c->fatal_cookie,1,1)) ||
       !(supervised?a733_dma_startup_supervised_init(&s->startup,c->handoff,c->clock,c->registry,c->locks):
         a733_dma_startup_init(&s->startup,c->handoff,c->clock,c->registry,c->locks))) return 0;
    if(stream){
        struct a733_i2s_plan plan;
        uint16_t channels=stream_channels;
        if(!image(stream,sizeof(*stream),0) || !stream->stream.cookie ||
           !image(stream->stream.cookie,sizeof(struct a733_i2s_platform),1) ||
           periods<2 || periods>A733_I2S_STREAM_PERIODS || !period_bytes || period_bytes>A733_DMA_MAX_SEGMENT_BYTES ||
           (stream->stream.cyclic && period_bytes%64) ||
           !channels || (stream->duplex?
             (!image(stream,2*sizeof(*stream),0) || stream[0].stream.direction!=A733_I2S_RECEIVE ||
              !dma_service_i2s_stream_pair(&stream[0],&stream[1]) || __builtin_popcount(channels)!=2):
             (channels&(channels-1))) ||
           !a733_i2s_plan(&stream->stream.format,&plan) || period_bytes%plan.frame_bytes ||
           period_bytes%(plan.dma_width*8) ||
           (unsigned)stream->stream.direction>A733_I2S_TRANSMIT)return 0;
        s->periods=periods;s->period_bytes=period_bytes;s->direction=stream->stream.direction;
        s->period_stride=(period_bytes+DEVICE_MEMORY_PAGE-1)&~(size_t)(DEVICE_MEMORY_PAGE-1);
        if(stream->stream.cyclic&&stream->stream.direction==A733_I2S_RECEIVE)
            s->rx_staging_bytes=s->period_stride;
    }
    s->count=(unsigned)__builtin_popcount(stream?stream_channels:ram_channels);
    s->ram_count=(unsigned)__builtin_popcount(ram_channels);
    s->copy_bytes=c->copy_bytes;
    const size_t bank=(size_t)s->ram_count*DEVICE_MEMORY_PAGE;
    if(ledger_pool && client_data.bytes!=2*bank)return 0;
    if(!device_memory_acquire(pool,c->handoff->allowed.owner,allocation_bytes(s),
                              &s->lease,&s->extent)) return 0;
    instance=s;owned_pool=pool;owned_lease=s->lease;owned_extent=s->extent;
    s->pool=pool;s->admitted=1;
    struct device_memory_allocation *record=device_memory_lookup(pool,s->lease);
    record->state=DEVICE_MEMORY_DEVICE;owned_record=*record;
    /* Two windows per stream channel (descriptors, periods) and three for the RAM-copy channels. */
    static struct dma_memory_window windows[7];
    unsigned window_count=0,ports_count=0;
    static struct dma_fifo_port ports[2];
    if(stream){
        unsigned width=stream->stream.format.container_bits/8;
        for(unsigned j=0;j<s->count;++j){
            if(stream[j].stream.rx_staging||stream[j].stream.rx_staging_bytes||
               (stream[j].stream.cyclic&&period_bytes%64))goto failed;
            s->stream_profiles[j]=stream[j];
            if(stream[j].stream.direction==A733_I2S_RECEIVE&&s->rx_staging_bytes){
                const size_t offset=s->count*stream_bank(s);
                s->stream_profiles[j].stream.rx_staging=(void *)(s->extent.cpu+offset);
                s->stream_profiles[j].stream.rx_staging_bytes=s->rx_staging_bytes;
            }
            enum a733_i2s_direction direction=stream[j].stream.direction;
            enum a733_dma_access role=direction==A733_I2S_RECEIVE?A733_DMA_WRITE:A733_DMA_READ;
            uintptr_t base=s->extent.cpu+j*stream_bank(s);
            uint64_t physical=s->extent.physical+j*stream_bank(s);
            uintptr_t port=direction==A733_I2S_RECEIVE?A733_I2S0_RXFIFO:A733_I2S0_TXFIFO;
            windows[window_count++]=(struct dma_memory_window){base,physical,4096,DMA_MEMORY_ROLE(A733_DMA_DESCRIPTORS)};
            windows[window_count++]=(struct dma_memory_window){base+DEVICE_MEMORY_PAGE,physical+DEVICE_MEMORY_PAGE,periods*s->period_stride,DMA_MEMORY_ROLE(role)};
            ports[ports_count++]=(struct dma_fifo_port){port,3,1u<<width,1u<<8,
                direction==A733_I2S_RECEIVE?A733_DMA_READ:A733_DMA_WRITE};
        }
    }
    if(s->ram_count){
        /* The RAM-copy banks: descriptors after the stream's part of the allocation, then the source and destination
         * pages in the backing's data span or after the descriptors. */
        const uintptr_t descriptors=s->extent.cpu+streams_bytes(s);
        const uint64_t descriptors_physical=s->extent.physical+streams_bytes(s);
        struct device_memory_extent data=client_data;
        if(!data.bytes)data=(struct device_memory_extent){descriptors+bank,descriptors_physical+bank,2*bank};
        ram_banks[0]=(struct device_memory_extent){descriptors,descriptors_physical,bank};
        ram_banks[1]=(struct device_memory_extent){data.cpu,data.physical,bank};
        ram_banks[2]=(struct device_memory_extent){data.cpu+bank,data.physical+bank,bank};
        const enum a733_dma_access roles[]={A733_DMA_DESCRIPTORS,A733_DMA_READ,A733_DMA_WRITE};
        for(unsigned i=0;i<3;++i)
            windows[window_count++]=(struct dma_memory_window){ram_banks[i].cpu,ram_banks[i].physical,bank,DMA_MEMORY_ROLE(roles[i])};
    }
    if(!a733_dma_native_init(&s->native,c->handoff->controller,c->handoff->controller,
        windows,window_count,ports_count?ports:NULL,ports_count,c->fatal,c->fatal_cookie))goto failed;
    if(stream){
        const unsigned width=stream->stream.format.container_bits/8;
        unsigned channel=0;
        for(unsigned j=0;j<s->count;++j){
            enum a733_i2s_direction direction=stream[j].stream.direction;
            enum a733_dma_access role=direction==A733_I2S_RECEIVE?A733_DMA_WRITE:A733_DMA_READ;
            uintptr_t base=s->extent.cpu+j*stream_bank(s);
            uint64_t physical=s->extent.physical+j*stream_bank(s);
            uintptr_t port=direction==A733_I2S_RECEIVE?A733_I2S0_RXFIFO:A733_I2S0_TXFIFO;
            struct a733_dma_mapping *maps=j?s->duplex_mappings:s->stream_mappings;
            struct a733_dma_segment *segments=&s->segments[j*A733_I2S_STREAM_PERIODS];
            while(!(stream_channels&(1u<<channel)))++channel;
            for(unsigned i=0;i<periods;++i){
                const size_t offset=DEVICE_MEMORY_PAGE+i*s->period_stride;
                uintptr_t cpu=base+offset;uint64_t bus=physical+offset;
                maps[i]=(struct a733_dma_mapping){(void *)cpu,bus,mapping_bytes(s),role};
                struct a733_dma_endpoint ram={bus,0,width,8},device={port,3,width,8};
                segments[i]=(struct a733_dma_segment){direction==A733_I2S_RECEIVE?device:ram,
                    direction==A733_I2S_RECEIVE?ram:device,period_bytes};
                if(!exact_mapping(s,&maps[i]))goto failed;
            }
            s->jobs[j]=(struct dma_service_job){.kind=DMA_SERVICE_I2S_STREAM,.channel=channel++,.stream=&s->stream_profiles[j],
                .transfer={{(void *)base,physical,4096,A733_DMA_DESCRIPTORS},segments,periods,maps,periods}};
            if(!exact_mapping(s,&s->jobs[j].transfer.descriptors) ||
               !a733_i2s_stream_valid(&s->stream_profiles[j].stream,&s->jobs[j].transfer))goto failed;
        }
    }
    {
        /* The RAM-copy jobs follow the stream's, one per RAM-copy channel. */
        const unsigned first=stream?s->count:0;
        unsigned job=first;
        for(unsigned ch=0;ch<A733_DMA_CHANNELS;++ch) if(ram_channels&(1u<<ch)) {
            size_t off=(job-first)*4096u;
            uintptr_t desc=ram_banks[0].cpu+off,src=ram_banks[1].cpu+off,dst=ram_banks[2].cpu+off;
            uint64_t physical=ram_banks[0].physical+off,read=ram_banks[1].physical+off,write=ram_banks[2].physical+off;
            s->ram_segments[job-first]=(struct a733_dma_segment){{read,0,4,8},{write,0,4,8},s->copy_bytes};
            s->mappings[job][0]=(struct a733_dma_mapping){(void *)src,read,4096,A733_DMA_READ};
            s->mappings[job][1]=(struct a733_dma_mapping){(void *)dst,write,4096,A733_DMA_WRITE};
            s->jobs[job]=(struct dma_service_job){.kind=DMA_SERVICE_RAM,.channel=ch,
                .transfer={{(void *)desc,physical,4096,A733_DMA_DESCRIPTORS},
                           &s->ram_segments[job-first],1,s->mappings[job],2}};
            if(!exact_mapping(s,&s->jobs[job].transfer.descriptors) ||
               !exact_mapping(s,&s->mappings[job][0]) || !exact_mapping(s,&s->mappings[job][1])) goto failed;
            ++job;
        }
    }
#ifdef SUNSTONE_A733_OS
    const uint32_t bootstrap_words = OS_TASK_STACK_WORDS(bootstrap, A733_DMA_POOL_BOOT_STACK);
    StackType_t *bootstrap_stack=os_guarded_task_stack(bootstrap_words);
    if(!bootstrap_stack)goto failed;
#else
    const uint32_t bootstrap_words = A733_DMA_POOL_BOOT_STACK;
    StackType_t *bootstrap_stack=s->bootstrap_stack;
#endif
    creating_bootstrap=1;
    s->bootstrap=xTaskCreateStaticAffinitySet(bootstrap,"dma-boot",bootstrap_words,s,
        c->priority,bootstrap_stack,&s->bootstrap_state,c->affinity);
    creating_bootstrap=0;
    if(!s->bootstrap || !a733_dma_startup_bind_task(&s->startup,s->bootstrap)) goto failed;
    struct dma_service_protected protected[5];
    unsigned protected_count=0;
    if(ledger_pool){
        protected[protected_count++]=(struct dma_service_protected){0x41000000,0x41000000,0x1200000};
    }else{
        protected[protected_count++]=(struct dma_service_protected){0x41000000,0x41000000,pool_extent.cpu-0x41000000};
        protected[protected_count++]=(struct dma_service_protected){pool_extent.cpu+pool_extent.bytes,
            pool_extent.physical+pool_extent.bytes,0x42000000-pool_extent.cpu-pool_extent.bytes};
        protected[protected_count++]=(struct dma_service_protected){0x42000000,0x42000000,0x200000};
    }
    if(storage_bytes)protected[protected_count++]=(struct dma_service_protected){storage_base,storage_base,storage_bytes};
    if(s->rx_staging_bytes){
        const size_t offset=s->count*stream_bank(s);
        protected[protected_count++]=(struct dma_service_protected){
            s->extent.cpu+offset,s->extent.physical+offset,s->rx_staging_bytes};
    }
    const struct dma_service_activation activation={s->bootstrap,SS_STACK_BIND(dma_service_activation.prepared, prepared),s};
    SS_STACK_TABLE(a733_dma_operations.read, operations, read);
    SS_STACK_TABLE(a733_dma_operations.write, operations, write);
    SS_STACK_TABLE(a733_dma_operations.cache, operations, cache);
    SS_STACK_TABLE(a733_dma_operations.barrier, operations, barrier);
    SS_STACK_TABLE(a733_dma_operations.ticks, operations, ticks);
    SS_STACK_TABLE(a733_dma_operations.validate_mapping, operations, validate_mapping);
    SS_STACK_TABLE(a733_dma_operations.validate_fifo, operations, validate_fifo);
    if(!dma_service_init_deferred(&s->service,&operations,s,c->handoff->controller,
        c->handoff->service_channels,c->drain_ticks,s->jobs,(stream?s->count:0)+s->ram_count,protected,protected_count,
        c->priority,c->affinity,&activation)) goto failed;
    atomic_store_explicit(&s->state,A733_DMA_POOL_WAITING,memory_order_release);
    return 1;
failed:
    device_memory_retain(pool,s->lease);
    atomic_store_explicit(&s->state,A733_DMA_POOL_FAILED,memory_order_release);
    return 0;
}

int a733_dma_pool_session_init(struct a733_dma_pool_session *s,const struct a733_dma_pool_config *c)
{return initialize(s,c,NULL,0,0,0);}
int a733_dma_pool_session_supervised_init(struct a733_dma_pool_session *s,const struct a733_dma_pool_config *c)
{return initialize(s,c,NULL,0,0,1);}
int a733_dma_pool_session_stream_init(struct a733_dma_pool_session *s,const struct a733_dma_pool_config *c,
    const struct dma_service_i2s_stream_profile *profile,unsigned periods,unsigned bytes)
{return profile?initialize(s,c,profile,periods,bytes,0):0;}
int a733_dma_pool_session_stream_supervised_init(struct a733_dma_pool_session *s,const struct a733_dma_pool_config *c,
    const struct dma_service_i2s_stream_profile *profile,unsigned periods,unsigned bytes)
{return profile?initialize(s,c,profile,periods,bytes,1):0;}
