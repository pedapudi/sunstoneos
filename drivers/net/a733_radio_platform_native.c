#include "sunstone_stack_callbacks.h"
#include "a733_radio_platform_native.h"
#include "a733_platform_locks.h"
#include "task.h"
#include "a733_mmio.h"
#include "a733_task_context.h"
#include "a733_mapping_check.h"
#ifdef SUNSTONE_A733_OS
#include "owner-memory.h"
#else
#include "a733_memory_uncached.h"
#endif
#include "sunxi_sdio.h"
#if INCLUDE_xTaskGetSchedulerState != 1 || INCLUDE_xTaskGetCurrentTaskHandle != 1 || INCLUDE_xSemaphoreGetMutexHolder != 1
#error "Radio native binding requires scheduler-state, task and mutex-owner APIs"
#endif
static int current(void *cookie)
{
    struct a733_radio_platform_native *n=cookie;
    /* Never admit ISR or critical code, or any task but the owner. */
    return n && n->initialized && a733_task_context_owner_el1((TaskHandle_t)n->owner_task);
}

static int now(void *cookie,uint64_t *v)
{
    struct a733_radio_platform_native *n=cookie;
    return current(n)&&a733_platform_lock_live(n->locks)&&SS_STACK_LOAD(a733_platform_locks.now, n->locks->now)(n->locks->context,v);
}
/* The clock and the dynamic bound with one reading, without the owner check: the platform calls it only inside a
 * controller call whose owner it has checked (a733_radio_platform.c host_time). Outside a return the bound is zero
 * (a733_platform_lock_live). */
static int now_owned(void *cookie,uint64_t *v)
{
    struct a733_radio_platform_native *n=cookie;
    struct a733_platform_locks *l=n->locks;
    if(!SS_STACK_LOAD(a733_platform_locks.now, l->now)(l->context,v))return 0;
    const uint64_t limit=l->deadline?SS_STACK_LOAD(a733_platform_locks.deadline, l->deadline)(l->context):0;
    return !limit||*v<limit;
}
static int admit(void *cookie,const struct a733_radio_platform_config *c,const struct a733_clock_token *t)
{
    struct a733_radio_platform_native *n=cookie;
    if(!current(n))return -1;
    int r=SS_STACK_LOAD(a733_radio_platform_native.admit, n->admit)(n->admission_cookie,c,t);
    SS_STACK_EMPTY_IF_DEAD(a733_radio_platform_native.extension, a733_radio_platform_native_extend);
    return r==1&&n->extension?SS_STACK_LOAD(a733_radio_platform_native.extension, n->extension)(n->extension_cookie,c,t):r;
}
static int enter(void *cookie,uint64_t deadline)
{
    struct a733_radio_platform_native *n=cookie;
    if(!current(n))return -1;
    /* Return to the owner after one scheduler tick of contention, including
     * waits admitted before a return request. The transaction keeps its bound. */
    return a733_platform_lock_step(n->locks,A733_PLATFORM_REGISTER_LOCK,deadline);
}
static void leave(void *cookie)
{
    struct a733_radio_platform_native *n=cookie;
    a733_platform_lock_leave(n->locks,A733_PLATFORM_REGISTER_LOCK);
}
static void retain(void *cookie)
{
    struct a733_radio_platform_native *n=cookie;
    configASSERT(a733_platform_lock_retain(n->locks,A733_PLATFORM_REGISTER_LOCK)==1);
}
static int allowed(struct a733_radio_platform_native *n,uintptr_t a,unsigned writing)
{
    if(!current(n)||!a733_platform_lock_live(n->locks)||!a733_radio_platform_native_address(a,writing))return 0;
    if(a>=UINT32_C(0x04021000)&&a<=UINT32_C(0x04021300))return 1;
    return !(atomic_load_explicit(&n->locks->retained,memory_order_acquire)&1u)&&
        xSemaphoreGetMutexHolder(n->locks->mutex[A733_PLATFORM_REGISTER_LOCK])==(TaskHandle_t)n->owner_task;
}
static int read32(void *cookie,uintptr_t a,uint32_t *v)
{
    struct a733_radio_platform_native *n=cookie;
    if(!v||!allowed(n,a,0))return 0;
    *v=a733_mmio_read32_dsb_sy_both(a);return 1;
}
static int write32(void *cookie,uintptr_t a,uint32_t v)
{
    struct a733_radio_platform_native *n=cookie;
    if(!allowed(n,a,1))return 0;
    if(a==UINT32_C(0x03400198)) {
        if(v!=4)return 0;
    } else if(a==UINT32_C(0x02002d10)||a==UINT32_C(0x02002d1c)) {
        uint32_t mask=a==UINT32_C(0x02002d10)?UINT32_C(0x87001f1f):UINT32_C(0x10001);
        if(a==UINT32_C(0x02002d10)) {
            /* Identification: SYS24M / 30. The bus points (a733_radio_platform.c
             * points): PERI0 400 MHz / 8, / 4 and / 1, and PERI0 300 MHz / 1.
             * The platform owns and verifies the parent lease; both gate states
             * occur during its checked clock transition. */
            uint32_t clock=v&(mask&~UINT32_C(0x80000000));
            if(clock!=29&&clock!=UINT32_C(0x01000007)&&clock!=UINT32_C(0x01000003)&&
               clock!=UINT32_C(0x01000000)&&clock!=UINT32_C(0x02000000))return 0;
        }
        a733_mmio_dsb_sy();
        uint32_t old=a733_mmio_read32(a);
        if((old^v)&~mask)return 0;
    }
    a733_mmio_write32_dsb_sy_both(a,v);return 1;
}
/* SDC1's registers, plainly: the platform calls these only inside a controller call whose entry checked the owner
 * and the deadline (a733_radio_platform.c host_access). The address stays checked against SDC1's block. */
static int sdc1(uintptr_t a){return a>=UINT32_C(0x04021000)&&a<=UINT32_C(0x04021300)&&!(a&3u);}
static int read_owned(void *cookie,uintptr_t a,uint32_t *v)
{
    (void)cookie;
    if(!v||!sdc1(a))return 0;
    *v=a733_mmio_read32(a);return 1;
}
static int write_owned(void *cookie,uintptr_t a,uint32_t v)
{
    (void)cookie;
    if(!sdc1(a))return 0;
    a733_mmio_write32(a,v);return 1;
}
static int barrier(void *cookie)
{
    struct a733_radio_platform_native *n=cookie;
    if(!current(n)||!a733_platform_lock_live(n->locks))return 0;
    a733_mmio_dsb_sy();return 1;
}
/* Clean before a transfer, invalidate after a read: whole lines of a buffer inside one admitted region. */
static int radio_dma_sync(void *cookie,uint8_t *buffer,size_t bytes,unsigned phase)
{
    struct a733_radio_platform_native *n=cookie;
    uintptr_t a=(uintptr_t)buffer;
    size_t span=(bytes+63u)&~(size_t)63u;
    if(!current(n)||!bytes||span<bytes||(a&63u)||(phase!=SUNXI_SDIO_DMA_BEFORE&&phase!=SUNXI_SDIO_DMA_AFTER))return 0;
    for(unsigned i=0;i<n->dma_region_count;++i) {
        uintptr_t base=(uintptr_t)n->dma_regions[i].base;
        size_t size=n->dma_regions[i].bytes;
        if(a>=base&&span<=size&&a-base<=size-span)
            return aarch64_device_cache(phase==SUNXI_SDIO_DMA_BEFORE?AARCH64_CACHE_CLEAN:AARCH64_CACHE_INVALIDATE,a,span)==1;
    }
    return 0;
}
/* Construction is single-threaded: before the scheduler starts, or afterwards on the owner task itself, which has not
 * started the device yet (the OS image builds the radio on its owner task at the radio service's first open). */
static int constructing(const void *owner)
{return xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED||(owner&&xTaskGetCurrentTaskHandle()==(TaskHandle_t)owner);}
int a733_radio_platform_native_dma(struct a733_radio_platform_native *n,
    const struct a733_radio_dma_region *regions,unsigned count)
{
    static const struct a733_mapping_rule wb={A733_MAPPING_WRITE,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1};
    const size_t list=SUNXI_SDIO_DMA_DESCRIPTORS*sizeof(struct sunxi_mmc_dma_descriptor);
    if(!n||!n->initialized||n->operations.dma||!regions||!count||count>A733_RADIO_DMA_REGIONS||
        !constructing(n->owner_task))return 0;
    for(unsigned i=0;i<count;++i) {
        uintptr_t a=(uintptr_t)regions[i].base;
        size_t b=regions[i].bytes;
        if(!a||!b||((a|b)&63u)||b>UINTPTR_MAX-a||(uint64_t)a+b>(UINT64_C(1)<<34)||
            !a733_mapping_check_pages(aarch64_device_translate,a,a,b,&wb))return 0;
    }
#ifdef SUNSTONE_A733_OS
    /* IDMAC stores a 32-bit word address. The session owns this descriptor
     * table for the life of the radio and never releases it at runtime. */
    uintptr_t descriptors=(uintptr_t)os_owner_memory_below(list,64,OS_MEMORY_DEVICE,UINT64_C(1)<<34);
    if(!descriptors)return 0;
#else
    struct device_memory_pool *pool=a733_memory_uncached_init();
    struct device_memory_extent extent;
    if(!pool||device_memory_acquire(pool,UINT64_C(0x53443144),list,&n->dma_lease,&extent)!=1)return 0;
    if(extent.cpu!=extent.physical||extent.bytes<list||(extent.cpu&63u)||(uint64_t)extent.cpu+list>(UINT64_C(1)<<34))return 0;
    uintptr_t descriptors=extent.cpu;
#endif
    for(unsigned i=0;i<count;++i)n->dma_regions[i]=regions[i];
    n->dma_region_count=count;
    n->operations.dma=(volatile struct sunxi_mmc_dma_descriptor *)descriptors;
    n->operations.dma_sync=SS_STACK_BIND(a733_radio_platform_ops.dma_sync, radio_dma_sync);
    return 1;
}
int a733_radio_platform_native_init(struct a733_radio_platform_native *n,
    struct a733_platform_locks *locks,void *task,
    int (*admission)(void *,const struct a733_radio_platform_config *,const struct a733_clock_token *),void *cookie)
{
    if(!n||n->initialized||!locks||!locks->initialized||!task||!admission)return 0;
    n->locks=locks;n->owner_task=task;n->admit=admission;n->admission_cookie=cookie;
    n->operations = (struct a733_radio_platform_ops){
        .now_us = SS_STACK_BIND(a733_radio_platform_ops.now_us, now),
        .current = SS_STACK_BIND(a733_radio_platform_ops.current, current),
        .admit = SS_STACK_BIND(a733_radio_platform_ops.admit, admit),
        .enter = SS_STACK_BIND(a733_radio_platform_ops.enter, enter),
        .leave = SS_STACK_BIND(a733_radio_platform_ops.leave, leave),
        .retain = SS_STACK_BIND(a733_radio_platform_ops.retain, retain),
        .read = SS_STACK_BIND(a733_radio_platform_ops.read, read32),
        .write = SS_STACK_BIND(a733_radio_platform_ops.write, write32),
        .barrier = SS_STACK_BIND(a733_radio_platform_ops.barrier, barrier),
        .read_owned = SS_STACK_BIND(a733_radio_platform_ops.read_owned, read_owned),
        .write_owned = SS_STACK_BIND(a733_radio_platform_ops.write_owned, write_owned),
        .now_owned = SS_STACK_BIND(a733_radio_platform_ops.now_owned, now_owned),
    };
    n->initialized=1;return 1;
}
int a733_radio_platform_native_extend(struct a733_radio_platform_native *n,
    int (*admission)(void *,const struct a733_radio_platform_config *,const struct a733_clock_token *),void *cookie)
{
    if(!n||!n->initialized||n->extension||!admission||!constructing(n->owner_task))return 0;
    n->extension=admission;n->extension_cookie=cookie;return 1;
}
