/* Exercise the real DI301 service (apps/os/deinterlace.c) against a model of the engine, its CCU words, the IOMMU
 * and the application's memory:
 * - the open's order: module gate closed, bus gate closed with the reset asserted, DE_SYS reset released, DI reset
 *   released, the 300 MHz word with the gate closed, bus gate, module gate; a held DE_SYS lease refuses it untouched;
 * - the register program at 640 x 480 against the words that drivers/deinterlace/a733_deinterlace.c generated from the
 *   pinned vendor configuration (the table below; the WEAVE set ran on the board), device addresses translated;
 * - the model engine, written from the register fields of di301_reg.h, performs the weave through the IOMMU model, so
 *   WEAVE of an interleaved frame and of separate field buffers at 640 x 480 and 720 x 576 produce the woven frame;
 * - MOTION's flag buffers: read one, write the other, swap per run, zeroed by RESTART and a size change;
 * - read-only input and writable output mappings, every application mapping returned after each run, the cache
 *   maintenance around the run;
 * - refusals, a lost finish recovered by the engine reset, an engine that stays busy (close resets the block
 *   before detaching the master), and a queued open after a permanent fault.
 * The owner's calls run in line here; the queue itself is apps/os/device-owner.c. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#include "sunstone_app.h"
#define SUNSTONE_OS_H
#define configTICK_RATE_HZ 1000   /* include/FreeRTOSConfig.h; this check's FreeRTOS.h stub has no configuration */
#define vTaskSuspend(t) abort()
#include "../apps/os/os-services.h"
enum os_pck_media_client { OS_PCK_DEINTERLACE = 4 };
static int started, readied;
static int os_service_open(enum os_service s){(void)s;started=1;return 0;}
static void os_service_ready(enum os_service s){(void)s;readied=1;}
static unsigned os_pck_media_client(enum os_pck_media_client r){assert(r==OS_PCK_DEINTERLACE);return 9;}
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
struct a733_pin_handoff;
#include "../apps/os/deinterlace.c"
#include "../apps/os/de-sys.c"
/* One model task: the users' mutex is a flag, which no call may find taken. */
static int mutex_taken;
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s){return s;}
BaseType_t xSemaphoreTake(SemaphoreHandle_t m,TickType_t t){assert(m&&t==portMAX_DELAY&&!mutex_taken);mutex_taken=1;return pdTRUE;}
BaseType_t xSemaphoreGive(SemaphoreHandle_t m){assert(m&&mutex_taken);mutex_taken=0;return pdTRUE;}

void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
int sunstone_deadline_register(void){return 1;}
TaskHandle_t os_guarded_task_create_runtime(TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StaticTask_t *task,UBaseType_t affinity,StackType_t **stack)
{
    assert(words==4096&&stack);
    assert(entry==deinterlace_task&&!strcmp(name,"os-deinterlace")&&!arg&&priority==4&&
           affinity==a733_rt_effective_app_mask()&&task==&owner_tcb);
    return task;
}

/* --- the platform model ---------------------------------------------------------------------------------------------- */
static uint64_t now_us;
/* Boot left the DI clocked at another rate and the DE_SYS reset at its reset value, released (manual 4.1.6.113). */
static uint32_t di_clk=UINT32_C(0x80000005),di_bgr=0x10001,de_sys=0x10000;
/* The DE and the G2D, which boot left running: the DE clocked and released, the G2D's gates open. */
static uint32_t de_clk=UINT32_C(0x80000000),de_bgr=0x10001,g2d_clk=UINT32_C(0x80000000),g2d_bgr=0x10001;
static uint32_t regs[0x2100/4];
/* parents_held: the DI's shared parent lease. de_sys_leased: the DE_SYS users' one lease (apps/os/de-sys.c).
 * foreign: a registry client that is not a DE_SYS user holds DE_SYS. */
static int parents_held,de_sys_leased,foreign,domain_on,gic_enabled,engine_hangs,reset_clears_busy=1,soft_resets;
static unsigned engine_runs,notifications;
static int early_irq,busy_irq,fail_domain;
static void engine(void);
static int fail_hard_reset,fail_enable,fail_mask,fail_return;
static uint32_t trace[32];static unsigned traced;
static void record(uint32_t step){assert(traced<32);trace[traced++]=step;}
static int di_alive(void){return (di_bgr&(RESET|BUS_GATE))==(RESET|BUS_GATE)&&(di_clk&CLK_GATE);}
uint32_t os_owner_rd(uintptr_t a)
{
    switch(a){
    case CCU:return UINT32_C(0xf8636300);            /* PLL_REF N 100, M 100: 24 MHz */
    case 0x07090160:return UINT32_C(0x10000002);     /* DCXO enabled, 24 MHz */
    case CCU+0xa0:return UINT32_C(0xfe106300);       /* PERI0 N 100, P0 2: 1.2 GHz */
    case PERI0_STATUS:return UINT32_C(0x0a300000);
    case DI_CLK:return di_clk;
    case DI_BGR:return di_bgr;
    case DE_SYS_BGR:return de_sys;
    }
    assert(a>=DI&&a<DI+sizeof regs&&di_alive());
    return regs[(a-DI)/4];
}
static void engine_reset(void){memset(regs,0,sizeof regs);}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    assert(a>=DI&&a<DI+sizeof regs&&!(a&3)&&di_alive());
    const unsigned i=(a-DI)/4;
    if(a==DI_INT&&!v&&fail_mask)return;  /* The device interrupt remains enabled. */
    if(a==DI_STATUS){regs[i]&=~(v&FINISH);return;}
    if(a==DI_START&&(v&1)){
        assert(!(regs[i]&1)&&!(regs[DI_STATUS/4-DI/4]&BUSY));
        assert(gic_enabled&&(regs[(DI_INT-DI)/4]&FINISH));
        regs[i]=1;regs[(DI_STATUS-DI)/4]|=BUSY;record(100);
        if(early_irq)engine();
        return;
    }
    if(a==DI_RESET){
        if(v>>31){++soft_resets;if(reset_clears_busy){regs[(DI_START-DI)/4]=0;regs[(DI_STATUS-DI)/4]&=~BUSY;}}
        return;
    }
    regs[i]=v;
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    uint32_t *r=a==DI_CLK?&di_clk:a==DI_BGR?&di_bgr:a==DE_SYS_BGR?&de_sys:a==CCU+0xa00?&de_clk:a==CCU+0xa04?&de_bgr:
                a==CCU+0xa40?&g2d_clk:a==CCU+0xa44?&g2d_bgr:NULL;
    assert(r);
    /* The DE's and the G2D's words: only the first use's gate closing writes them, under the users' mutex. */
    if(r==&de_clk||r==&de_bgr||r==&g2d_clk||r==&g2d_bgr){
        assert(mutex_taken&&de_sys_leased&&!value&&(mask==CLK_GATE||mask==BUS_GATE));
        if(mask==BUS_GATE)assert(!(*(r==&de_bgr?&de_clk:&g2d_clk)&CLK_GATE));   /* module gate first */
        *r&=~mask;return 1;
    }
    const uint32_t next=(*r&~mask)|(value&mask);
    if(a==DI_CLK){
        /* The rate changes only with the gate closed. */
        if((next^*r)&CLK_SOURCE_M)assert(!(*r&CLK_GATE)&&!(next&CLK_GATE));
        if(!(next&CLK_GATE)&&(*r&CLK_GATE))record(1);
        if((next^*r)&CLK_SOURCE_M){assert(next==CLK_300M);record(5);}
        if((next&CLK_GATE)&&!(*r&CLK_GATE)){assert((di_bgr&(RESET|BUS_GATE))==(RESET|BUS_GATE));record(7);}
    }
    if(a==DI_BGR){
        if(fail_hard_reset&&(*r&RESET)&&!(next&RESET))return 0;
        if(!(next&RESET)&&(*r&RESET)){assert(!(di_clk&CLK_GATE)&&!(next&BUS_GATE));record(2);engine_reset();}
        if((next&RESET)&&!(*r&RESET)){assert(de_sys&RESET);record(4);}
        if((next&BUS_GATE)&&!(*r&BUS_GATE)){assert(next&RESET);record(6);}
    }
    if(a==DE_SYS_BGR){
        /* Under the users' lease; an assertion only by the helper, under its mutex, with every block's gates closed. */
        assert(de_sys_leased&&((next&RESET)||mutex_taken));
        if(!(next&RESET))assert(!(de_clk&CLK_GATE)&&!(de_bgr&BUS_GATE)&&!(g2d_clk&CLK_GATE)&&!(g2d_bgr&BUS_GATE)&&
                                !(di_clk&CLK_GATE)&&!(di_bgr&BUS_GATE));
        if((next&RESET)!=(*r&RESET))record(next&RESET?3:8);
    }
    *r=next;
    return 1;
}
uint64_t os_owner_now_us(void){return now_us;}
void os_owner_sleep_us(uint64_t us){now_us+=us;}
void os_owner_notify_from_isr(const struct os_owner *o){assert(o==&owner);++notifications;}

/* The application's memory: aligned host buffers standing for extents ss_memory_acquire returned. */
struct extent { uint8_t *base; uint64_t bytes; unsigned access; };
static struct extent extents[8];static unsigned nextents;
static uint8_t *take(uint64_t bytes,unsigned access)
{
    uint8_t *p=aligned_alloc(4096,(size_t)bytes);assert(p);memset(p,0x5a,(size_t)bytes);
    extents[nextents++]=(struct extent){p,bytes,access};return p;
}
static unsigned buffer_holds;
int os_large_hold(uint64_t address,unsigned required,struct os_large_hold *hold)
{
    for(unsigned i=0;i<nextents;++i){
        const uint64_t b=(uintptr_t)extents[i].base;
        if(address>=b&&address-b<extents[i].bytes&&(extents[i].access&required)==required){
            assert(!hold->buffer.cell);
            *hold=(struct os_large_hold){.buffer={b,extents[i].bytes,1,(void *)&extents[i]},.access=extents[i].access};
            ++buffer_holds;
            return 1;
        }
    }
    return 0;
}
int os_large_drop(struct os_large_hold *hold)
{
    if(hold->buffer.cell){
        assert(buffer_holds&&(!(regs[(DI_STATUS-DI)/4]&BUSY)||!di_alive()));
        --buffer_holds;
        *hold=(struct os_large_hold){0};
    }
    return 1;
}

/* The IOMMU: reserved ranges and the spans mapped for master 9. */
static struct os_iommu_iova *ranges[32];static unsigned nranges;
static struct a733_iommu_span spans[32];static unsigned nspans;
static int attached_model;static uint64_t next_iova=0x10000000;
static struct a733_iommu_owner iommu_record;
int os_iommu_iova(uint64_t bytes,uint64_t align,uint64_t *iova,struct os_iommu_iova *range,uint16_t masters,
                  uint64_t guard)
{
    assert(masters==1u<<MASTER&&!guard&&!(bytes&4095)&&bytes&&!range->masters&&align==4096);
    next_iova=(next_iova+align-1)&~(align-1);
    *range=(struct os_iommu_iova){.iova=next_iova,.bytes=bytes,.masters=masters};
    *iova=next_iova;next_iova+=bytes+0x100000;
    assert(nranges<32);ranges[nranges++]=range;
    return 1;
}
static void add_spans(const struct a733_iommu_span *s,unsigned n)
{
    for(unsigned i=0;i<n;++i){
        int reserved=0;
        for(unsigned k=0;k<nranges;++k)
            reserved|=ranges[k]->iova==s[i].iova&&s[i].bytes<=ranges[k]->bytes&&!ranges[k]->mapped.bytes;
        assert(reserved&&!(s[i].physical&4095)&&!(s[i].bytes&4095));
        for(unsigned k=0;k<nranges;++k)if(ranges[k]->iova==s[i].iova)ranges[k]->mapped=s[i];
        spans[nspans++]=s[i];
    }
}
int os_iommu_attach(uint16_t masters,const struct a733_iommu_span *s,unsigned n)
{assert(masters==1u<<MASTER&&!attached_model&&di_alive());attached_model=1;add_spans(s,n);return 1;}
int os_iommu_map(const struct a733_iommu_span *s,unsigned n,uint16_t masters)
{assert(masters==1u<<MASTER&&attached_model);add_spans(s,n);return 1;}
static void forget(struct os_iommu_iova *r)
{
    for(unsigned k=0;k<nspans;++k)if(spans[k].iova==r->iova){spans[k]=spans[--nspans];break;}
    for(unsigned k=0;k<nranges;++k)if(ranges[k]==r){ranges[k]=ranges[--nranges];break;}
    *r=(struct os_iommu_iova){0};
}
int os_iommu_release(struct os_iommu_iova *r)
{
    if(!r->masters)return 1;
    /* Nothing is unmapped while the engine may still reach it. */
    assert(!(regs[(DI_STATUS-DI)/4]&BUSY)||!di_alive());
    forget(r);return 1;
}
int os_iommu_detach(uint16_t masters)
{
    assert(masters==1u<<MASTER&&attached_model);
    /* The engine is idle or held in reset before its master returns to bypass. */
    assert(!di_alive()||!(regs[(DI_STATUS-DI)/4]&BUSY));
    record(9);
    while(nranges)forget(ranges[0]);
    attached_model=0;return 1;
}
int os_iommu_scan(unsigned master,struct a733_iommu_owner_fault *f){assert(master==MASTER);*f=(struct a733_iommu_owner_fault){0};return 1;}
const struct a733_iommu_owner *os_iommu_owner(void){return &iommu_record;}
static uint8_t *device(uint32_t iova,uint64_t bytes,unsigned write)
{
    for(unsigned k=0;k<nspans;++k)
        if(iova>=spans[k].iova&&iova+bytes<=spans[k].iova+spans[k].bytes){
            const int flags=spans[k].iova==di.flag_iova[0]||spans[k].iova==di.flag_iova[1];
            assert(spans[k].access==(A733_IOMMU_READ|(write||flags?A733_IOMMU_WRITE:0)));
            return (uint8_t *)(uintptr_t)(spans[k].physical+(iova-spans[k].iova));
        }
    fprintf(stderr,"unmapped device address %#x + %llu\n",iova,(unsigned long long)bytes);abort();
}
static uint64_t device_address(const void *host)
{
    const uint64_t p=(uintptr_t)host;
    for(unsigned k=0;k<nspans;++k)if(p>=spans[k].physical&&p<spans[k].physical+spans[k].bytes)
        return spans[k].iova+(p-spans[k].physical);
    abort();
}
static unsigned flag_memory;
void *os_owner_memory(uint64_t bytes,uint64_t align,unsigned attributes)
{
    assert(bytes==FLAG_BYTES&&align==4096&&attributes==OS_MEMORY_DEVICE);
    ++flag_memory;void *p=aligned_alloc(4096,(size_t)bytes);memset(p,0,(size_t)bytes);return p;
}
int os_owner_private_memory_release(void *p){assert(flag_memory);--flag_memory;free(p);return 1;}
static unsigned cleaned,flushed,invalidated;
int aarch64_device_cache_rect(enum aarch64_cache_op op,uintptr_t cpu,size_t row_bytes,size_t stride,size_t rows)
{
    assert(cpu&&row_bytes&&stride>=row_bytes&&rows);
    if(op==AARCH64_CACHE_CLEAN)++cleaned;else if(op==AARCH64_CACHE_CLEAN_INVALIDATE)++flushed;else ++invalidated;
    return 1;
}

/* The engine: a job finishes during START or while the owner waits. It reads the job from the registers as di301_reg.h
 * names them, weaves frame 1's fields into the DIT output through the IOMMU, and, for MOTION, reads the input flags
 * and writes the output flags (a marker: the model does not compute motion). */
static uint32_t r32(unsigned off){return regs[off/4];}
static uint32_t flag_in_seen,flag_out_seen;
static void engine(void)
{
    const unsigned w=(r32(0x30)&0x7ff)+1,h=(r32(0x30)>>16&0x7ff)+1;
    assert(r32(0x20)==1||r32(0x20)==3);
    assert((r32(0x24)&0x80100010)==0x80100010&&(r32(0x34)&0x00010010)==0x00010010);
    const uint32_t pitch=r32(0x40)>>16,cpitch=r32(0x44)>>16,out_pitch=r32(0x70),out_cpitch=r32(0x74);
    for(unsigned y=0;y<h;++y){
        const uint32_t src=r32((y&1)?0xc0:0xb0)+(y/2)*pitch;
        memcpy(device(r32(0x110)+y*out_pitch,w,1),device(src,w,0),w);
    }
    for(unsigned y=0;y<h/2;++y){
        const uint32_t src=r32((y&1)?0xc4:0xb4)+(y/2)*cpitch;
        memcpy(device(r32(0x114)+y*out_cpitch,w,1),device(src,w,0),w);
    }
    if(r32(0x20)==3){
        const uint32_t stride=r32(0x80),bytes=stride*h;
        assert((r32(0x24)&0x10001001)==0x10001001&&r32(0x1000)==MD_PARA);
        const uint8_t *in=device(r32(0x120),bytes,0);uint8_t *out=device(r32(0x124),bytes,1);
        flag_in_seen=r32(0x120);flag_out_seen=r32(0x124);
        out[0]=(uint8_t)(in[0]+1);
        /* Frame 2 is read too. */
        (void)device(r32(0xd0)+(h/2-1)*r32(0x50),w,0);(void)device(r32(0xe4)+(h/4-1)*r32(0x54),w,0);
    }
    regs[(DI_START-DI)/4]=0;regs[(DI_STATUS-DI)/4]=(regs[(DI_STATUS-DI)/4]&~BUSY)|FINISH;
    ++engine_runs;now_us+=1710;
    if(busy_irq)regs[(DI_STATUS-DI)/4]|=BUSY;
    os_deinterlace_irq();
    assert(!(r32(0x18)&FINISH));
    regs[(DI_STATUS-DI)/4]&=~BUSY;
}
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{
    if(early_irq)assert(ready(context));
    if(!ready(context)&&di_alive()&&(r32(0x10)&1)&&!engine_hangs)engine();
    if(ready(context))return 1;
    now_us=until;return 0;
}
int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    if(exclusive){
        assert(id==DE_SYS_OWNER&&!shared&&exclusive==A733_CLOCK_DE_SYS);
        if(foreign||de_sys_leased)return 0;
        de_sys_leased=1;*t=(struct a733_clock_token){.id=2,.owner=id,.exclusive=exclusive};return 1;
    }
    assert(id==OWNER_ID&&!parents_held&&(shared&A733_CLOCK_PERI0)&&!(shared&A733_CLOCK_DE_SYS)&&domain_on);
    parents_held=1;*t=(struct a733_clock_token){.id=1,.owner=id,.shared=shared};return 1;
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    if(t->id&&t->id==(unsigned)fail_return)return 0;
    if(t->id==2){assert(de_sys_leased&&!(de_sys&RESET));de_sys_leased=0;}
    else if(t->id){assert(t->id==1&&parents_held);parents_held=0;}
    *t=(struct a733_clock_token){0};return 1;
}
int os_owner_gic_enable(const struct gicv3_spi *g){assert(g->intid==84);gic_enabled=1;return !fail_enable;}
int os_owner_gic_disable(const struct gicv3_spi *g){assert(g->intid==84);if(fail_mask)return 0;gic_enabled=0;return 1;}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner&&o->task);return dispatch(op,arg);}
/* The device owner's start, open and fault (apps/os/device-owner.c, checked by checks/device-owner.c): a service that has
 * reported a fault refuses every open, and is ready only after an open that succeeded. */
static unsigned faults,fault_step;
int os_owner_start(struct os_owner *o){(void)o;return !faults&&os_service_open(OS_SERVICE_DEINTERLACE)>=0;}
/* The time the call adds to the owner's bound, which the caller certifies its wait to (device-owner.h). */
static uint64_t last_extra;
int os_owner_call_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra){last_extra=extra;return os_owner_call(o,op,arg);}
int os_owner_open_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra)
{
    if(!os_owner_start(o))return -1;
    const int r=os_owner_call_for(o,op,arg,extra);
    if(r==1)os_service_ready(OS_SERVICE_DEINTERLACE);
    return r;
}
int os_owner_open(struct os_owner *o,unsigned op,void *arg){return os_owner_open_for(o,op,arg,0);}
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
void os_owner_begin(struct os_owner *o){(void)o;}
/* The owner task itself never runs in the model: the calls run in line. */
struct os_owner_call *os_owner_next(struct os_owner *o){(void)o;abort();}
unsigned os_owner_call_op(const struct os_owner_call *c){(void)c;abort();}
void *os_owner_call_arg(const struct os_owner_call *c){(void)c;abort();}
void os_owner_finish(struct os_owner_call *c,int result){(void)c;(void)result;abort();}
void os_owner_closed(struct os_owner *o,int result){(void)o;(void)result;abort();}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&owner&&who==OS_QUIESCE_DEINTERLACE&&service==OS_SERVICE_DEINTERLACE);return 1;}
static int registered;
int os_owner_domain_register(struct os_owner_domain *d,const struct os_owner *o,unsigned domain,uint64_t id)
{assert(d==&di.domain&&o==&owner&&domain==1&&id==OWNER_ID);registered=1;return 1;}
int os_owner_domain_on(struct os_owner_domain *d,unsigned pck_client,uint64_t limit,uint32_t *detail)
{
    assert(d==&di.domain&&registered&&pck_client==9&&limit==OS_NO_DEADLINE_US&&di.de_sys);
    *detail=0;record(10);
    if(fail_domain)return 0;
    domain_on=1;return 1;
}

/* --- the reference: the words drivers/deinterlace/a733_deinterlace.c generated from the pinned vendor configuration
 * at 640 x 480 (a733_deinterlace_commands with mode 1 and mode 2, masked by a733_deinterlace_words), with its fixed
 * device addresses: frame 1 at 0x10000000, the output at 0x10400000, frame 2 at 0x10800000, the input flags at
 * 0x10c00000 and the output flags at 0x10c20000. WEAVE submitted the first 34 words; the board ran them. ---------- */
static const struct { uint32_t offset, mask, weave, motion; } reference[]={
 {0x020,0x0000000f,0x00000001,0x00000003},{0x024,0x91111111,0x80100010,0x90101011},
 {0x028,0xffffffff,0,0},{0x02c,0xffffffff,0,0},{0x030,0x07ff07ff,0x01df027f,0x01df027f},
 {0x034,0x10033333,0x00010010,0x00010110},{0x038,0x00000001,0,0},
 {0x040,0xffffffff,0x05000000,0x05000000},{0x044,0xffffffff,0x05000000,0x05000000},{0x048,0xffffffff,0x05000000,0x05000000},
 {0x070,0x0000ffff,0x280,0x280},{0x074,0x0000ffff,0x280,0x280},{0x078,0x0000ffff,0x280,0x280},
 {0x0b0,0xffffffff,0x10000000,0x10000000},{0x0b4,0xffffffff,0x1004b000,0x1004b000},{0x0b8,0xffffffff,0,0},{0x0bc,0x00ffffff,0,0},
 {0x0c0,0xffffffff,0x10000280,0x10000280},{0x0c4,0xffffffff,0x1004b280,0x1004b280},{0x0c8,0xffffffff,0,0},{0x0cc,0x00ffffff,0,0},
 {0x110,0xffffffff,0x10400000,0x10400000},{0x114,0xffffffff,0x1044b000,0x1044b000},{0x118,0xffffffff,0,0},{0x11c,0x00ffffff,0,0},
 {0x2000,0x01110731,0x01000720,0x01010731},{0x2004,0x30ffff00,0x30058000,0x30058000},
 {0x2008,0x1fff010f,0x04300000,0x04300000},{0x200c,0x71f3ffff,0x514240ac,0x514240ac},
 {0x2010,0x33373337,0x22000000,0x22000000},{0x2014,0x07ff07ff,0x027f0000,0x027f0000},
 {0x2018,0x07ff07ff,0x01df0000,0x01df0000},{0x201c,0x07ff07ff,0x027f0000,0x027f0000},{0x2020,0x07ff07ff,0x01df0000,0x01df0000},
 /* MOTION only. */
 {0x050,0x0000ffff,0,0x500},{0x054,0x0000ffff,0,0x500},{0x058,0x0000ffff,0,0x500},{0x080,0x0000ffff,0,0xa0},
 {0x0d0,0xffffffff,0,0x10800000},{0x0d4,0xffffffff,0,0x1084b000},{0x0d8,0xffffffff,0,0},{0x0dc,0x00ffffff,0,0},
 {0x0e0,0xffffffff,0,0x10800280},{0x0e4,0xffffffff,0,0x1084b280},{0x0e8,0xffffffff,0,0},{0x0ec,0x00ffffff,0,0},
 {0x120,0xffffffff,0,0x10c00000},{0x124,0xffffffff,0,0x10c20000},{0x128,0x0000ffff,0,0},
 {0x1000,0x7f3fffff,0,0x21360c04},{0x1024,0x07ff07ff,0,0x027f0000},{0x1028,0x07ff07ff,0,0x01df0000}};
/* The reference's device addresses, translated to the model's for the same bytes. */
static uint8_t *frame1,*frame2,*output;
static uint32_t translate(uint32_t offset,uint32_t value)
{
    if(!value)return 0;
    if(offset==0x120)return (uint32_t)di.flag_iova[0];
    if(offset==0x124)return (uint32_t)di.flag_iova[1];
    const struct {uint32_t at;uint8_t *host;} bases[]={{0x10000000,frame1},{0x10400000,output},{0x10800000,frame2}};
    for(unsigned i=0;i<3;++i)
        if(value>=bases[i].at&&value<bases[i].at+0x400000)return (uint32_t)device_address(bases[i].host+(value-bases[i].at));
    return value;
}
static uint32_t snapshot[0x2100/4];
static void check_program(int motion)
{
    for(unsigned i=0;i<sizeof reference/sizeof *reference;++i){
        const uint32_t want=translate(reference[i].offset,motion?reference[i].motion:reference[i].weave);
        const uint32_t got=snapshot[reference[i].offset/4]&reference[i].mask;
        if(got!=want){fprintf(stderr,"%s word %#x: %#x, reference %#x\n",motion?"MOTION":"WEAVE",reference[i].offset,got,want);abort();}
    }
}

/* --- pictures ------------------------------------------------------------------------------------------------------ */
static void fill(uint8_t *f,unsigned w,unsigned h,unsigned stride,unsigned seed)
{
    for(unsigned y=0;y<h*3/2;++y)for(unsigned x=0;x<w;++x)f[y*stride+x]=(uint8_t)(x*7+y*13+seed);
}
static int woven(const uint8_t *out,const uint8_t *frame,unsigned w,unsigned h,unsigned stride)
{
    for(unsigned y=0;y<h*3/2;++y)if(memcmp(out+y*stride,frame+y*stride,w))return 0;
    return 1;
}
static struct ss_deinterlace_job job(unsigned method,unsigned w,unsigned h,const uint8_t *f,const uint8_t *next,uint8_t *o)
{
    struct ss_deinterlace_job j={.method=method,.width=w,.height=h,.out_y=(uintptr_t)o,.out_uv=(uintptr_t)o+w*h,
                                 .out_stride=w,.out_chroma_stride=w};
    j.picture=ss_deinterlace_interleaved((uintptr_t)f,(uintptr_t)f+w*h,w);
    if(next)j.next=ss_deinterlace_interleaved((uintptr_t)next,(uintptr_t)next+w*h,w);
    return j;
}
static void run_ok(const struct ss_deinterlace_job *j,struct ss_deinterlace_done *d)
{
    const unsigned c=cleaned,f=flushed,runs=engine_runs;
    assert(ss_deinterlace_run(j,d)==1&&last_extra==run_bound_us(j));
    assert(engine_runs==runs+1&&d->status==FINISH&&d->engine_us==1710);
    /* Inputs cleaned (4 planes a picture), the output flushed before the run and again after it. */
    assert(cleaned-c==(j->method==SS_DEINTERLACE_MOTION?8u:4u)&&flushed-f==4u);
    /* Every application mapping returned; only the flag buffers stay. */
    for(unsigned k=0;k<nspans;++k)assert(spans[k].iova==di.flag_iova[0]||spans[k].iova==di.flag_iova[1]);
}

int main(void)
{
    assert(os_deinterlace_start()==1&&registered&&owner.bound_us>=OS_OWNER_POWER_US+4u*OS_OWNER_LEASE_US);
    assert(!owner.task&&os_deinterlace_launch()==1&&owner.task==&owner_tcb);
    uint8_t *in=take(0x400000,SS_ACCESS_READ|SS_ACCESS_WRITE),*out=take(0x200000,SS_ACCESS_READ|SS_ACCESS_WRITE);
    uint8_t *ro=take(0x200000,SS_ACCESS_READ);
    struct ss_deinterlace_done d;
    struct ss_deinterlace_job j;
    /* Before an open every run is refused. */
    frame1=in;frame2=in+0x100000;output=out;
    fill(frame1,640,480,640,1);fill(frame2,640,480,640,2);
    j=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,out);
    assert(ss_deinterlace_run(&j,&d)==-1);
    /* A registry client that is not a DE_SYS user holds DE_SYS: the open is refused before any CCU write, with its
     * parents returned and no use counted. */
    foreign=1;
    assert(ss_deinterlace_open()==-1&&traced==0&&di.fault==F_CLOCK&&!parents_held&&!users&&!di.de_sys&&started&&!readied&&!faults);
    foreign=0;di.fault=0;
    /* The open from boot's state (the DE, the DI and the G2D left running, DE_SYS released): the first use closes
     * every block's module and bus gates (the DI's module gate is 1) and asserts the shared reset (8), before domain 1
     * (10); then the order of di_clk_enable after a held reset (2), the DE_SYS release (3) among it. */
    assert(ss_deinterlace_open()==1&&started&&readied&&parents_held&&de_sys_leased&&users==1&&gic_enabled);
    static const uint32_t order[]={1,8,10,2,3,4,5,6,7};
    assert(traced==sizeof order/sizeof *order&&!memcmp(trace,order,sizeof order));
    assert(!(de_clk&CLK_GATE)&&!(de_bgr&BUS_GATE)&&!(g2d_clk&CLK_GATE)&&!(g2d_bgr&BUS_GATE));
    assert(di_clk==(CLK_GATE|CLK_300M)&&di_bgr==(RESET|BUS_GATE)&&(de_sys&RESET)&&r32(0x14)==FINISH);
    assert(ss_deinterlace_open()==1&&traced==9);

    /* WEAVE of an interleaved frame: the program equals the reference, the output equals the frame. */
    memset(out,0,0x200000);
    regs[(DI_STATUS-DI)/4]=FINISH;   /* a stale finish, which the run clears before its program */
    traced=0;
    j=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,out);
    early_irq=1;
    assert(ss_deinterlace_run(&j,&d)==1&&woven(out,frame1,640,480,640));
    assert(notifications==1&&engine_runs==1);
    early_irq=0;
    out[0]^=1;
    assert(!woven(out,frame1,640,480,640));
    assert(d.status==FINISH&&d.engine_us==1710&&nspans==0);
    /* A lost finish: the engine reset recovers the block and the planes are unmapped. */
    engine_hangs=1;now_us=0;
    assert(ss_deinterlace_run(&j,&d)==-1&&soft_resets==1&&!di.faulted&&nspans==0&&!buffer_holds&&di.fault==F_TIMEOUT);
    engine_hangs=0;di.fault=0;
    /* The bound of that lost finish: 640*480*4.02/300 us, ten times, plus 1 ms. */
    assert(d.engine_us==run_bound_us(&j)&&d.engine_us==(uint32_t)(640u*480u*402u/30000u*10u+1000u));
    /* The program of a WEAVE run against the reference. */
    {
        /* Map the same planes so that device addresses resolve for the comparison. */
        di.nregions=0;
        assert(picture_planes(&j.picture,640,480)&&plane(j.out_y,640,640,480,1)&&plane(j.out_uv,640,640,240,1));
        assert(map(0)==1);
        struct word words[WORDS];
        const unsigned n=program(words,&j);
        assert(n==WORDS);
        memset(snapshot,0,sizeof snapshot);
        for(unsigned i=0;i<n;++i){assert(!(words[i].value&~words[i].mask));snapshot[words[i].offset/4]=words[i].value;}
        check_program(0);
        assert(unmap());
    }
    run_ok(&j,&d);

    /* WEAVE of separate field buffers at 720 x 576 with their own pitches, the output at a wider stride. */
    {
        const unsigned w=720,h=576,fp=768,os=800;
        uint8_t *frame=in+0x200000,*top=in+0x300000,*bottom=top+fp*h*3/4+4096;
        fill(frame,w,h,w,3);
        for(unsigned y=0;y<h/2;++y){memcpy(top+y*fp,frame+2*y*w,w);memcpy(bottom+y*fp,frame+(2*y+1)*w,w);}
        for(unsigned y=0;y<h/4;++y){
            memcpy(top+fp*h/2+y*fp,frame+w*h+2*y*w,w);memcpy(bottom+fp*h/2+y*fp,frame+w*h+(2*y+1)*w,w);}
        memset(out,0,0x200000);
        struct ss_deinterlace_job s={.method=SS_DEINTERLACE_WEAVE,.width=w,.height=h,
            .picture={(uintptr_t)top,(uintptr_t)top+fp*h/2,(uintptr_t)bottom,(uintptr_t)bottom+fp*h/2,fp,fp},
            .out_y=(uintptr_t)out,.out_uv=(uintptr_t)out+os*h,.out_stride=os,.out_chroma_stride=os};
        run_ok(&s,&d);
        for(unsigned y=0;y<h;++y)assert(!memcmp(out+y*os,frame+y*w,w));
        for(unsigned y=0;y<h/2;++y)assert(!memcmp(out+os*h+y*os,frame+w*h+y*w,w));
        assert(r32(0x30)==((h-1)<<16|(w-1))&&r32(0x40)==fp<<16&&r32(0x70)==os&&r32(0x2014)==(w-1)<<16);
    }

    /* MOTION: the program equals the reference; the flags alternate and carry from run to run. */
    j=job(SS_DEINTERLACE_MOTION,640,480,frame1,frame2,out);
    j.flags=SS_DEINTERLACE_RESTART;
    {
        /* The flag buffers are taken and reserved at the first MOTION run; compare its program first. */
        engine_hangs=1;
        assert(ss_deinterlace_run(&j,&d)==-1&&flag_memory==2&&!di.faulted);
        engine_hangs=0;di.fault=0;
        di.nregions=0;
        assert(picture_planes(&j.picture,640,480)&&picture_planes(&j.next,640,480)&&
               plane(j.out_y,640,640,480,1)&&plane(j.out_uv,640,640,240,1));
        assert(map(0)==1);
        di.dir=0;
        struct word words[WORDS];
        const unsigned n=program(words,&j);
        assert(n==WORDS);
        memset(snapshot,0,sizeof snapshot);
        for(unsigned i=0;i<n;++i){assert(!(words[i].value&~words[i].mask));snapshot[words[i].offset/4]=words[i].value;}
        check_program(1);
        assert(unmap());
    }
    run_ok(&j,&d);
    assert(flag_in_seen==(uint32_t)di.flag_iova[0]&&flag_out_seen==(uint32_t)di.flag_iova[1]&&di.dir==1);
    assert(di.flags[1][0]==1);
    j.flags=0;
    run_ok(&j,&d);
    assert(flag_in_seen==(uint32_t)di.flag_iova[1]&&flag_out_seen==(uint32_t)di.flag_iova[0]&&di.dir==0);
    assert(di.flags[0][0]==2);
    /* A WEAVE between keeps the history; RESTART zeroes it. */
    j.method=SS_DEINTERLACE_WEAVE;run_ok(&j,&d);
    assert(r32(0x20)==1&&r32(0x1000)==0&&r32(0x120)==0&&r32(0x24)==0x80100010);
    j.method=SS_DEINTERLACE_MOTION;run_ok(&j,&d);
    assert(di.flags[1][0]==3&&di.dir==1);
    j.flags=SS_DEINTERLACE_RESTART;run_ok(&j,&d);
    assert(di.flags[1][0]==1&&di.flags[0][0]==0);
    /* BOTTOM_FIRST sets the field order. */
    j.flags=SS_DEINTERLACE_BOTTOM_FIRST;run_ok(&j,&d);
    assert(r32(0x38)==1);

    /* Refusals, each before any mapping or register write. */
    const unsigned runs=engine_runs;
    struct ss_deinterlace_job bad;
    bad=job(SS_DEINTERLACE_WEAVE,642,480,frame1,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,640,482,frame1,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,2052,480,frame1,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,640,1284,frame1,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,28,480,frame1,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(3,640,480,frame1,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,out);bad.flags=4;assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,out);bad.out_stride=600;assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,out);bad.picture.pitch=70000;assert(ss_deinterlace_run(&bad,&d)==-1);
    /* The output in read-only memory, an input in no application memory, a plane running past its memory. */
    bad=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,ro);assert(ss_deinterlace_run(&bad,&d)==-1);
    static uint8_t outside[4096];
    bad=job(SS_DEINTERLACE_WEAVE,640,480,outside,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    bad=job(SS_DEINTERLACE_WEAVE,640,480,in+0x400000-640*480,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    /* MOTION without a next picture in memory. */
    bad=job(SS_DEINTERLACE_MOTION,640,480,frame1,NULL,out);assert(ss_deinterlace_run(&bad,&d)==-1);
    assert(engine_runs==runs&&nspans==2&&!di.faulted);
    /* A read-only input is mapped read-only: the model engine asserts the access of every byte it reads. */
    memcpy(ro,frame1,640*480*3/2);
    j=job(SS_DEINTERLACE_WEAVE,640,480,ro,NULL,out);run_ok(&j,&d);assert(woven(out,frame1,640,480,640));
    /* A stray finish with nothing armed is only counted. */
    regs[(DI_STATUS-DI)/4]|=FINISH;os_deinterlace_irq();
    assert(atomic_load(&di.stray)==1&&!(r32(0x18)&FINISH));

    /* An engine that stays busy through its reset: FAULT, its planes stay mapped, later runs are refused, and the
     * close resets the block before it detaches the master. */
    engine_hangs=1;reset_clears_busy=0;
    j=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,out);
    assert(ss_deinterlace_run(&j,&d)==-1&&di.faulted&&nspans>2&&buffer_holds>0&&faults==1);
    engine_hangs=0;
    assert(ss_deinterlace_run(&j,&d)==-1);
    traced=0;
    fail_hard_reset=1;
    assert(ss_deinterlace_close()==-1&&attached_model&&buffer_holds>0&&nspans>2);
    fail_hard_reset=0;
    assert(ss_deinterlace_close()==1&&!buffer_holds);
    /* Reset with the gates closed (1, 2), then the detach (9), then the shared DE_SYS reset (8). */
    static const uint32_t fault_close[]={1,2,9,8};
    assert(traced==sizeof fault_close/sizeof *fault_close&&!memcmp(trace,fault_close,sizeof fault_close));
    assert(!parents_held&&!de_sys_leased&&!users&&!gic_enabled&&!attached_model&&!nspans&&!nranges&&!flag_memory&&di_bgr==0&&!(di_clk&CLK_GATE));
    assert(ss_deinterlace_close()==1);
    reset_clears_busy=1;
    /* The fault was reported once, and its service offers no device; the rest runs as after a restart. */
    assert(faults==1&&ss_deinterlace_open()==-1);
    di.faulted=faults=0;

    /* DE_SYS shared with another user (the display or the G2D, played here through the same helper): opened first by
     * the other, the DI's open releases nothing new and its close leaves the shared reset released and the lease held;
     * the other's last put asserts the reset and returns the lease. */
    unsigned other=0;
    assert(os_de_sys_get(&other)==1&&other&&users==1&&de_sys_leased);
    assert(os_owner_update(DE_SYS_BGR,RESET,RESET));          /* the other's bring-up releases the reset */
    traced=0;
    assert(ss_deinterlace_open()==1&&users==2);
    /* A joining use writes no register: no pulse of the shared reset (8, 3). From the held reset the close left
     * (gates closed, the 300 MHz word kept) only the DI's own reset and gates change. */
    static const uint32_t joined[]={10,4,6,7};
    assert(traced==sizeof joined/sizeof *joined&&!memcmp(trace,joined,sizeof joined));
    j=job(SS_DEINTERLACE_WEAVE,640,480,frame1,NULL,out);run_ok(&j,&d);
    traced=0;
    assert(ss_deinterlace_close()==1&&users==1&&de_sys_leased&&(de_sys&RESET)&&!parents_held);
    static const uint32_t left[]={9,1,2};
    assert(traced==sizeof left/sizeof *left&&!memcmp(trace,left,sizeof left));
    traced=0;
    assert(os_de_sys_put(&other)==1&&!other&&!users&&!de_sys_leased&&!(de_sys&RESET)&&traced==1&&trace[0]==8);
    /* The DI first and the other joining: the DI's close is not the last, the other's put is. */
    assert(ss_deinterlace_open()==1&&os_de_sys_get(&other)==1&&users==2);
    traced=0;
    /* No run, so no master to detach: the DI's gates and reset only. */
    assert(ss_deinterlace_close()==1&&users==1&&(de_sys&RESET)&&de_sys_leased&&traced==2&&trace[0]==1&&trace[1]==2);
    assert(os_de_sys_put(&other)==1&&!users&&!de_sys_leased&&!(de_sys&RESET));
    /* A repeated put or get by one user changes nothing. */
    assert(os_de_sys_put(&other)==1&&!users);

    /* Reopen and close cleanly: the detach with the engine idle and clocked, then gates and reset. */
    traced=0;
    assert(ss_deinterlace_open()==1);
    j=job(SS_DEINTERLACE_MOTION,640,480,frame1,frame2,out);run_ok(&j,&d);
    assert(di.flags[1][0]==1);   /* the history restarted at the open */
    traced=0;
    assert(ss_deinterlace_close()==1);
    static const uint32_t close_order[]={9,1,2,8};
    assert(traced==sizeof close_order/sizeof *close_order&&!memcmp(trace,close_order,sizeof close_order));
    assert(!parents_held&&!de_sys_leased&&!users&&!flag_memory&&!nranges&&ss_deinterlace_run(&j,&d)==-1);
    struct ss_deinterlace_info info;
    assert(ss_deinterlace_info(&info)==1&&info.module_hz==0);
    /* Idle close has already detached and returned history before its local reset. Each retry must preserve
     * the remaining leases and must not repeat the detach or free the flags twice. */
    traced=0;
    assert(ss_deinterlace_open()==1);
    run_ok(&j,&d);
    traced=0;
    /* Split os_owner_open_for across the failed close and cleanup retries ahead of OPEN in the queue. */
    assert(os_owner_start(&owner));
    fail_hard_reset=1;
    assert(ss_deinterlace_close()==-1&&faults&&!attached_model&&!flag_memory&&!nranges&&!gic_enabled);
    assert(parents_held&&users==1&&di.de_sys&&de_sys_leased&&(di_bgr&BUS_GATE)&&!(di_clk&CLK_GATE));
    assert(ss_deinterlace_run(&j,&d)==-1&&!buffer_holds);
    fail_hard_reset=0;fail_return=2;
    assert(ss_deinterlace_close()==-1&&parents_held&&users==1&&di.de_sys&&de_sys_leased&&!di_bgr);
    fail_return=1;
    assert(ss_deinterlace_close()==-1&&parents_held&&!users&&!di.de_sys&&!de_sys_leased);
    fail_return=0;
    assert(ss_deinterlace_close()==1&&!parents_held&&!di.clock.id);
    assert(os_owner_call_for(&owner,CALL_OPEN,NULL,0)==-1&&!parents_held&&!users&&!gic_enabled);
    assert(traced==sizeof close_order/sizeof *close_order&&!memcmp(trace,close_order,sizeof close_order));

    /* An unconfirmed mask keeps the engine accessible to a handler and its mappings intact. */
    di.faulted=faults=0;traced=0;
    assert(ss_deinterlace_open()==1);
    run_ok(&j,&d);
    fail_mask=1;
    assert(ss_deinterlace_close()==-1&&faults&&gic_enabled&&di_alive()&&r32(0x14)==FINISH&&attached_model&&flag_memory==2);
    assert(ss_deinterlace_run(&j,&d)==-1&&!buffer_holds);
    fail_mask=0;
    assert(ss_deinterlace_close()==1&&!parents_held&&!users&&!attached_model&&!flag_memory);

    /* BUSY at the interrupt invalidates a finish even if the owner later reads idle. */
    di.faulted=faults=di.fault=0;traced=0;
    assert(ss_deinterlace_open()==1);
    const unsigned before=notifications;
    busy_irq=1;
    assert(ss_deinterlace_run(&j,&d)==-1&&d.status==(BUSY|FINISH)&&notifications==before+1);
    assert(faults&&fault_step==F_FINISH&&buffer_holds&&nspans>2);
    busy_irq=0;
    assert(ss_deinterlace_close()==1&&!attached_model&&!buffer_holds&&!nspans);

    /* A denied domain request must leave the shared reset asserted and release its lease. */
    di.faulted=faults=di.fault=domain_on=0;traced=0;fail_domain=1;
    assert(ss_deinterlace_open()==-1&&di.fault==F_DOMAIN&&traced==1&&trace[0]==10);
    assert(!users&&!de_sys_leased&&!parents_held&&!(de_sys&RESET)&&!di_alive()&&!gic_enabled);
    fail_domain=0;

    /* A failed enable can leave a routed interrupt. No job was admitted, but the clock sequence still needs
     * to unwind once the mask and local reset succeed. */
    di.faulted=faults=0;traced=0;fail_enable=fail_mask=1;
    assert(ss_deinterlace_open()==-1&&faults&&gic_enabled&&di_alive()&&parents_held&&users==1);
    fail_enable=fail_mask=0;
    assert(ss_deinterlace_close()==1&&!gic_enabled&&!di_alive()&&!di_bgr&&!parents_held&&!users);
    di.faulted=faults=0;traced=0;fail_enable=fail_hard_reset=1;
    assert(ss_deinterlace_open()==-1&&faults&&!gic_enabled&&(di_bgr&BUS_GATE)&&parents_held&&users==1);
    fail_enable=fail_hard_reset=0;
    assert(ss_deinterlace_close()==1&&!di_bgr&&!parents_held&&!users);
    puts("PASS deinterlace-service");
    return 0;
}
