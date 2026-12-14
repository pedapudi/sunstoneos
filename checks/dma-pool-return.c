/* Real pool, startup and service tasks; modeled A733 registers and DMA bus. */
#include "a733_dma_pool.h"
#include "a733_dma_regs.h"
#include "a733_i2s_platform.h"
#include "platform.h"
#include <string.h>

#define CCU 0x02002000u
#define DMA 0x04601000u
static struct a733_counter_clock clock_source;
static struct a733_clock_leases registry;
static struct a733_platform_locks locks;
static struct a733_dma_pool owner;
static uint32_t ccu[0x2000/4],dma[0x2000/4];
static StaticTask_t client_state;
static StackType_t client_stack[3072];
static uint64_t frequency,initial_deadline;
static atomic_uint_fast64_t observed_deadline;
static atomic_uint platform_reads,device_accesses;
static unsigned platform_before,device_before;
static unsigned started,moved,invalidated;
static atomic_uint mask_calls,retirement_started;
static struct a733_clock_token saved_token;
static struct a733_dma_platform_config saved_config;
static struct device_memory_allocation saved_allocation;
static struct a733_i2s_platform stream_binding;
static enum a733_i2s_resource_result unused_acquire(void *v,const struct a733_i2s_plan *p,uint64_t d)
{(void)v;(void)p;(void)d;platform_panic("unopened stream acquired",0);}
static enum a733_i2s_resource_result unused_resource(void *v,uint64_t d)
{(void)v;(void)d;platform_panic("unopened stream resource",0);}
static int unused_now(void *v,uint64_t *n)
{(void)v;(void)n;platform_panic("unopened stream clock",0);}
static int unused_read(void *v,uintptr_t a,uint32_t *n)
{(void)v;(void)a;(void)n;platform_panic("unopened stream read",0);}
static int unused_write(void *v,uintptr_t a,uint32_t n)
{(void)v;(void)a;(void)n;platform_panic("unopened stream write",0);}
static const struct dma_service_i2s_stream_profile stream_profile={
    .stream={{24576000,16000,0,16,32,1,0},
        {{unused_acquire,unused_resource,unused_resource,unused_now,unused_read,unused_write},unused_resource},
        &stream_binding,A733_I2S_RECEIVE,10000,1,A733_I2S_ROUTE_I2S0,NULL,0}};
extern const struct a733_dma_operations __real_a733_dma_native_operations;
static void client(void *);
extern BaseType_t __real_a733_dma_pool_task_privileged(TaskFunction_t,void *);
BaseType_t __wrap_a733_dma_pool_task_privileged(TaskFunction_t entry,void *argument)
{
    return (!argument&&entry==client)?pdTRUE:
        __real_a733_dma_pool_task_privileged(entry,argument);
}
/* Case 6 runs its copy on channel 1, the RAM-copy channel beside the I2S stream's channel 0, as job 1. */
#define COPY (DMA_RETURN_CASE==6?1u:0u)
#define COLD (DMA_RETURN_CASE==2||DMA_RETURN_CASE==5||DMA_RETURN_CASE==6)
static unsigned channel(unsigned offset) {return (0x100+COPY*0x40+offset)/4;}
static uint32_t *reg(uintptr_t address)
{
    if(address>=CCU && address<CCU+sizeof(ccu))return &ccu[(address-CCU)/4];
    configASSERT(address>=DMA && address<DMA+sizeof(dma));return &dma[(address-DMA)/4];
}
int __wrap_a733_dma_platform_native_read(void *cookie,uintptr_t address,uint32_t *out)
{
    (void)cookie;
    configASSERT(xTaskGetCurrentTaskHandle()==owner.bootstrap);
    configASSERT(xSemaphoreGetMutexHolder(locks.mutex[0])==owner.bootstrap);
    configASSERT(!atomic_load_explicit(&owner.retired,memory_order_acquire));
    if(retirement_started)configASSERT(dma_service_retired(&owner.service));
    ++platform_reads;*out=address==0x07090160 ? 0x10000002 : *reg(address);return 1;
}
int __wrap_a733_dma_platform_native_write(void *cookie,uintptr_t address,uint32_t value)
{
    (void)cookie;
    configASSERT(COLD&&!retirement_started);
    configASSERT(xTaskGetCurrentTaskHandle()==owner.bootstrap&&!owner.startup.retired);
    configASSERT(address==CCU+0x704||address==CCU+0x5e4||address==DMA+0x28||address==DMA+0x34||address==DMA+0x38);
    *reg(address)=value;return 1;
}
static void worker(void)
{
    configASSERT(xTaskGetCurrentTaskHandle()==owner.service.worker);
    configASSERT(!dma_service_retired(&owner.service));
    configASSERT(!atomic_load_explicit(&owner.retired,memory_order_acquire));
    ++device_accesses;
}
static uint32_t read_dma(void *cookie,uintptr_t address)
{
    configASSERT(cookie==&owner.native);worker();
    if(started&&!moved){
        const uint32_t *d=(const void *)(uintptr_t)dma[channel(8)];
        configASSERT(d==(const void *)owner.jobs[COPY].transfer.descriptors.cpu);
        configASSERT(d[1]==owner.mappings[COPY][0].bus&&d[2]==owner.mappings[COPY][1].bus&&d[3]==1024);
        memcpy((void *)(uintptr_t)d[2],(const void *)(uintptr_t)d[1],d[3]);
        dma[channel(0x38)]|=4;moved=1;
    }
    if(started&&!dma[channel(0)])dma[0x30/4]=0;
    /* The stream's channel is never opened: a read of its registers sees the cold reset values. */
    return *reg(address);
}
static void write_dma(void *cookie,uintptr_t address,uint32_t value)
{
    configASSERT(cookie==&owner.native);worker();
    configASSERT(address>=DMA+0x100+COPY*0x40&&address<DMA+0x140+COPY*0x40);
    unsigned r=address-DMA-0x100-COPY*0x40;
    if(r==0&&value){started=1;dma[0x30/4]=1u<<COPY;}
    if(r==0x38)*reg(address)&=~value;else *reg(address)=value;
}
static void cache(void *cookie,enum a733_dma_cache op,void *cpu,size_t bytes)
{
    worker();
    if(op==A733_DMA_INVALIDATE){configASSERT(moved&&!dma[channel(0)]&&!dma[0x30/4]);++invalidated;}
    __real_a733_dma_native_operations.cache(cookie,op,cpu,bytes);
}
static void barrier(void *cookie){worker();__real_a733_dma_native_operations.barrier(cookie);}
static uint64_t ticks(void *cookie){worker();return __real_a733_dma_native_operations.ticks(cookie);}
static int mapping(void *cookie,const struct a733_dma_mapping *m)
{return __real_a733_dma_native_operations.validate_mapping(cookie,m);}
static int fifo(void *cookie,const struct a733_dma_endpoint *e,enum a733_dma_access a)
{return __real_a733_dma_native_operations.validate_fifo(cookie,e,a);}
const struct a733_dma_operations __wrap_a733_dma_native_operations={
    read_dma,write_dma,cache,barrier,ticks,mapping,fifo};
extern enum a733_dma_platform_result __real_a733_dma_startup_retire(struct a733_dma_startup *,uint64_t);
enum a733_dma_platform_result __wrap_a733_dma_startup_retire(struct a733_dma_startup *startup,uint64_t deadline)
{
    uint64_t old=atomic_load_explicit(&observed_deadline,memory_order_acquire);
    configASSERT(!old||old==deadline);
    atomic_store_explicit(&observed_deadline,deadline,memory_order_release);
    return __real_a733_dma_startup_retire(startup,deadline);
}
static void preserved(void)
{
    configASSERT(!memcmp(&saved_token,&owner.startup.token,sizeof(saved_token)));
    configASSERT(!memcmp(&saved_token,&owner.startup.platform.token,sizeof(saved_token)));
    configASSERT(!memcmp(&saved_config,&owner.startup.platform.config,sizeof(saved_config)));
    configASSERT(owner.startup.handoff.allowed.deadline_us==initial_deadline);
    configASSERT(!memcmp(&saved_allocation,&owner.pool->allocations[owner.lease.slot],sizeof(saved_allocation)));
    configASSERT(saved_allocation.state==DEVICE_MEMORY_DEVICE&&device_accesses==device_before&&mask_calls==1);
}
static _Noreturn void fatal(void *unused)
{
    (void)unused;
    configASSERT(DMA_RETURN_CASE==1);
    configASSERT(retirement_started&&xTaskGetCurrentTaskHandle()==owner.bootstrap);
    configASSERT(atomic_load_explicit(&owner.state,memory_order_acquire)==A733_DMA_POOL_FAILED);
    configASSERT(!atomic_load_explicit(&owner.retired,memory_order_acquire)&&!owner.startup.retired);
    configASSERT(dma_service_retired(&owner.service)&&owner.startup.failed);
    preserved();
        configASSERT(owner.startup.retire_fault==4&&platform_reads>platform_before);
    configASSERT(owner.startup.platform.retire_fault==A733_DMA_RETIRE_CONTROLLER);
    configASSERT(owner.startup.retire_read_address==DMA+A733_DMA_REG_CPU_ROUTE);
    configASSERT(owner.startup.retire_read_result==1&&owner.startup.retire_read_value==0);
    configASSERT(owner.startup.retire_token_result==A733_CLOCK_OK);
    platform_puts("PASS DMA pool return: changed route refuses final acknowledgment\n");
    platform_exit(0);
}
static int rearm(void *cookie)
{configASSERT(cookie==&owner&&xTaskGetCurrentTaskHandle()==owner.service.worker);return 1;}
static int mask(void *cookie)
{
    configASSERT(cookie==&owner&&xTaskGetCurrentTaskHandle()==owner.service.worker);
    configASSERT(!dma_service_retired(&owner.service));
    for(unsigned i=0;i<A733_DMA_CHANNELS;++i)configASSERT(owner.service.channels[i].phase==DMA_SERVICE_CLOSED);
    ++mask_calls;return 1;
}
static struct dma_service_reply request(enum dma_service_operation op,uint64_t timeout)
{
    struct dma_service_request request={.operation=op,.job=op==DMA_SERVICE_RETIRE?0:COPY,.timeout=timeout};
    struct dma_service_reply reply;uint64_t ticket;
    configASSERT(dma_service_send(&owner.service,&request,100,&ticket));
    configASSERT(dma_service_collect(&owner.service,ticket,&reply,100));return reply;
}
static void client(void *unused)
{
    (void)unused;
    for(unsigned i=0;i<1000&&atomic_load_explicit(&owner.state,memory_order_acquire)==A733_DMA_POOL_WAITING;++i)vTaskDelay(1);
    configASSERT(atomic_load_explicit(&owner.state,memory_order_acquire)==A733_DMA_POOL_READY);
    saved_token=owner.startup.token;saved_config=owner.startup.platform.config;
    saved_allocation=owner.pool->allocations[owner.lease.slot];
    struct dma_service_reply reply={0};
    if(DMA_RETURN_CASE!=5){
        unsigned char *src=owner.mappings[COPY][0].cpu,*dst=owner.mappings[COPY][1].cpu;
        for(unsigned i=0;i<4096;++i){src[i]=(unsigned char)(i*29);dst[i]=0xa5;}
        configASSERT(request(DMA_SERVICE_OPEN,0).result==DMA_SERVICE_OK);
        configASSERT(request(DMA_SERVICE_SUBMIT,frequency/100).result==DMA_SERVICE_OK);
        for(unsigned i=0;i<1000;++i){reply=request(DMA_SERVICE_STATUS,0);if(reply.phase==DMA_SERVICE_RESULT)break;vTaskDelay(1);}
        configASSERT(reply.result==DMA_SERVICE_OK&&reply.outcome==DMA_SERVICE_COMPLETE&&invalidated==1);
        for(unsigned i=0;i<4096;++i)configASSERT(dst[i]==(i<1024?src[i]:0xa5));
        configASSERT(request(DMA_SERVICE_REAP,0).result==DMA_SERVICE_OK);
        configASSERT(request(DMA_SERVICE_CLOSE,0).phase==DMA_SERVICE_CLOSED);
    }else configASSERT(owner.periods==4&&owner.service.channels[0].phase==DMA_SERVICE_CLOSED);
    if(DMA_RETURN_CASE==6)configASSERT(owner.service.channels[0].phase==DMA_SERVICE_CLOSED&&
        owner.service.channels[0].owner==DMA_SERVICE_CLIENTS);
    configASSERT(a733_dma_pool_retire(&owner)==-1);
    struct dma_service_request retire={.operation=DMA_SERVICE_RETIRE};uint64_t ticket;
    configASSERT(dma_service_send(&owner.service,&retire,100,&ticket));
    for(unsigned i=0;i<1000&&!mask_calls;++i)vTaskDelay(1);
    configASSERT(mask_calls==1&&!dma_service_retired(&owner.service));
    configASSERT(!atomic_load_explicit(&owner.service.retirement_collected,memory_order_acquire));
    configASSERT(a733_dma_pool_retire(&owner)==-1);
    configASSERT(dma_service_collect(&owner.service,ticket,&reply,100)&&reply.result==DMA_SERVICE_OK);
    for(unsigned i=0;i<1000&&!dma_service_retired(&owner.service);++i)vTaskDelay(1);
    configASSERT(dma_service_retired(&owner.service));
    device_before=device_accesses;platform_before=platform_reads;retirement_started=1;
    if(DMA_RETURN_CASE==1)dma[0x34/4]^=1;
    uint64_t before;configASSERT(a733_counter_clock_now(&clock_source,&before));
    configASSERT(a733_dma_pool_retire(&owner)==0);
    for(unsigned i=0;i<1000&&!atomic_load_explicit(&observed_deadline,memory_order_acquire);++i)vTaskDelay(1);
    configASSERT(observed_deadline>=before+50000&&observed_deadline<before+100000);
    for(unsigned i=0;i<1000&&!atomic_load_explicit(&owner.retired,memory_order_acquire);++i)vTaskDelay(1);
    configASSERT(DMA_RETURN_CASE==0||DMA_RETURN_CASE==2||DMA_RETURN_CASE==5||DMA_RETURN_CASE==6);
    configASSERT(a733_dma_pool_retire(&owner)==1&&owner.startup.retired);
    configASSERT(!owner.startup.retire_fault&&!owner.startup.platform.retire_fault);
    configASSERT(owner.startup.retire_token_result==A733_CLOCK_OK);
    configASSERT(owner.startup.retire_deadline==observed_deadline&&platform_reads>platform_before);
    configASSERT(!owner.startup.register_held&&xSemaphoreGetMutexHolder(locks.mutex[0])==NULL);
    preserved();unsigned last=platform_reads;
    for(unsigned i=0;i<10;++i){vTaskDelay(1);configASSERT(a733_dma_pool_retire(&owner)==1);preserved();configASSERT(platform_reads==last);}
    platform_puts(DMA_RETURN_CASE==6?
        "PASS DMA pool return: one DMA0 owner copies on its RAM channel beside the I2S stream's and retires both\n":DMA_RETURN_CASE==5?
        "PASS DMA pool return: unopened stream keeps descriptor/period allocation and retires cold controller\n":DMA_RETURN_CASE==2?
        "PASS DMA pool return: cold-started controller retains admitted initial policy and verifies final routes\n":
        "PASS DMA pool return: copy, CLOSE, collected RETIRE, worker acknowledgment and final bootstrap acknowledgment\n");
    platform_exit(0);
}
void vApplicationStackOverflowHook(TaskHandle_t task,char *name)
{(void)task;platform_panic(name,0);}
void kernel_main(void)
{
    platform_init();__asm__ volatile("mrs %0,cntfrq_el0":"=r"(frequency));
    configASSERT(frequency&&frequency<=UINT32_MAX);
    configASSERT(a733_counter_clock_init(&clock_source,(uint32_t)frequency));
    static struct a733_clock_holder clock_holders[2];
    configASSERT(a733_clock_leases_init(&registry,a733_counter_clock_now,&clock_source,A733_CLOCK_HOLDERS(clock_holders)));
    configASSERT(a733_platform_locks_init(&locks,a733_counter_clock_now,&clock_source));
    uint64_t now;configASSERT(a733_counter_clock_now(&clock_source,&now));initial_deadline=now+2000000;
    struct a733_dma_handoff handoff={
        .allowed={.fabric={0x03000002,0x82000001,0x84000001},.rate_hz={200000000,400000000,200000000},
            .expected_cpu=1,.desired_cpu=1,.owner=7,.handoff=123,.deadline_us=initial_deadline},
        .controller=DMA,.evidence=123,.owned_channels=0xffff,.service_channels=1,.established=A733_DMA_HANDOFF_REQUIRED};
    if(COLD){handoff.allowed.cold=1;handoff.allowed.expected_cpu=0;handoff.allowed.route_change_mask=1;}
    if(DMA_RETURN_CASE==6){handoff.service_channels=3;handoff.allowed.desired_cpu=3;handoff.allowed.route_change_mask=3;}
    struct a733_dma_pool_config config={&handoff,&clock_source,&registry,&locks,frequency/100,1024,4,1,fatal,NULL,0};
    if(DMA_RETURN_CASE==6){
        /* A RAM-only pool takes every service channel; naming RAM channels there is refused, as is a RAM channel
         * outside the service channels. */
        config.ram_channels=2;
        configASSERT(!a733_dma_pool_init(&owner,&config));
        config.ram_channels=4;
        configASSERT(!a733_dma_pool_stream_init(&owner,&config,&stream_profile,4,8192));
        config.ram_channels=2;
    }
    configASSERT(DMA_RETURN_CASE==5||DMA_RETURN_CASE==6?
        a733_dma_pool_stream_init(&owner,&config,&stream_profile,4,8192):
        a733_dma_pool_init(&owner,&config));
    configASSERT(owner.count==1&&owner.ram_count==(DMA_RETURN_CASE==5?0u:1u)&&
        owner.extent.bytes==(DMA_RETURN_CASE==5?11u:DMA_RETURN_CASE==6?14u:3u)*4096);
    if(DMA_RETURN_CASE==6){
        /* Stream job 0 on channel 0; the copy's job 1 on channel 1, its descriptor, source and destination pages after
         * the stream's descriptor page, four periods and staging period. */
        configASSERT(owner.service.job_count==2&&owner.jobs[0].kind==DMA_SERVICE_I2S_STREAM&&owner.jobs[0].channel==0&&
            owner.jobs[1].kind==DMA_SERVICE_RAM&&owner.jobs[1].channel==1);
        configASSERT((uintptr_t)owner.jobs[1].transfer.descriptors.cpu==owner.extent.cpu+11u*4096u&&
            (uintptr_t)owner.mappings[1][0].cpu==owner.extent.cpu+12u*4096u&&
            (uintptr_t)owner.mappings[1][1].cpu==owner.extent.cpu+13u*4096u);
        const struct a733_dma_operations *ops=&owner.service.controller.operations;
        struct a733_dma_mapping wrong=owner.mappings[1][0];wrong.access=A733_DMA_WRITE;
        configASSERT(!ops->validate_mapping(&owner,&wrong));
        wrong=owner.stream_mappings[0];wrong.cpu=owner.mappings[1][1].cpu;wrong.bus=owner.mappings[1][1].bus;
        configASSERT(!ops->validate_mapping(&owner,&wrong));
        configASSERT(ops->validate_mapping(&owner,&owner.mappings[1][1])&&
            ops->validate_mapping(&owner,&owner.stream_mappings[0]));
    }
    if(DMA_RETURN_CASE==5||DMA_RETURN_CASE==6){
        const struct a733_i2s_stream_profile *profile=&owner.service.jobs[0].stream.stream;
        configASSERT((uintptr_t)profile->rx_staging==owner.extent.cpu+9u*4096u&&profile->rx_staging_bytes==8192);
        for(unsigned i=0;i<4;++i){
            const struct a733_dma_mapping *p=&owner.stream_mappings[i];
            const uint64_t offset=4096u+8192u*i;
            configASSERT((uintptr_t)p->cpu==owner.extent.cpu+offset&&p->bus==owner.extent.physical+offset&&
                p->bytes==8192&&owner.segments[i].bytes==8192);
        }
    }
    const struct dma_service_irq irq={rearm,&owner,1,frequency/configTICK_RATE_HZ};
    configASSERT(dma_service_bind_irq(&owner.service,&irq));
    configASSERT(dma_service_bind_retirement(&owner.service,mask,&owner));
    ccu[0]=0xf8000000|(99<<16)|(99<<8);
    ccu[0xa0/4]=0xfe000000|(1<<20)|(2<<16)|(99<<8)|(4<<2);
    ccu[0x1908/4]=0x8fff0fff;ccu[0x1988/4]=0x0fff0000;
    for(unsigned i=0;i<3;++i)ccu[(i==0?0x500:i==1?0x580:0x588)/4]=handoff.allowed.fabric[i];
    ccu[0x5e4/4]=0x40303;ccu[0x704/4]=0x10001;dma[0x34/4]=1;dma[0x28/4]=4;
    if(COLD){ccu[0x5e4/4]&=~1u;ccu[0x704/4]=0;dma[0x34/4]=0;dma[0x28/4]=0;}
    TaskHandle_t task=xTaskCreateStaticAffinitySet(client,"return-client",3072,NULL,2,client_stack,&client_state,2);
    configASSERT(task&&dma_service_bind(&owner.service,0,task,DMA_RETURN_CASE==6?3:1));
    vTaskStartScheduler();platform_panic("scheduler returned",0);
}
