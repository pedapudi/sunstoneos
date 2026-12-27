#include "large-dma.h"
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The OS video encoder service (apps/os/video_encode.c) as shipped behaviour, on the host runtime (checks/host/host_rtos.h): the real
 * service owner task, the real encode binding (drivers/video/a733_video_encode_platform.c) and both executors (JPEG and H.264) run
 * against a model of the encoder's register window and its interrupt. The cold start and close of the binding are checked by
 * checks/video-encode-cold.py and are modeled here as a call that records its arguments. The application side is the test task, which
 * calls the class interface (include/sunstone_video_encode.h) as an application does.
 *
 * The device model sets the completion status and the bit count at the trigger, writes a marked entropy payload at the output position the
 * registers name (the first byte of the picture's source plane, read through the IOMMU spans that the service attached, so that
 * the order of the answers shows which picture each one is) and raises INTID 80 200 us later, unless the case withholds it.
 * Cases (argv[1]):
 *  open-close     encode JPEG, close, then open H.264 on the same owner.
 *  h264-stream    an H.264 stream of 9 pictures on one open, the queue kept full: answers in submission order with each picture's
 *                 own marked payload, the first and the requested pictures IDR with the parameter sets, the 29-picture sequence
 *                 limit; then the refusals (an odd side, a size below the minimum, another size, a quality, an output too small, the other codec).
 *  h264-memory    a stream whose buffers cannot all be mapped gives them back and starts with the next picture; a far deadline.
 *  jpeg-stream    the same for JPEG pictures of two sizes, then an H.264 picture is refused at submit.
 *  hang           the completion interrupt of the second H.264 picture never comes: that picture and every one queued after it fail, the
 *                 service is FAULT, a submit is refused, and the application's close runs the binding's close once, faulted, and answers -1.
 *  quiesce        the supervisor's quiesce step of an open service with a stream behind it: PENDING until the owner has closed the
 *                 binding, then DONE with the service CLOSED and the master detached; and of a FAULT service, which closes and reports FAULT
 *                 with the first fault kept. */
#include "host_rtos.h"
#include "os.h"
#include "../apps/os/board.h"
#include "a733_video_h264_encode.h"
#include "application.h"
#include "a733_gpu_resources.h"
#include "a733_platform_locks.h"
#include "a733_power_domains.h"
#include "a733_video_encode_platform.h"
#include "device-owner.h"
#include "os-services.h"
#include <stddef.h>
#include "dma_address_width.h"
#include "aarch64_device_memory.h"
#include "gicv3_spi.h"
#include "iommu.h"
#include "owner-memory.h"
#include "app_large.h"
#include "quiesce.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* --- what the service reaches ------------------------------------------------------------------------------------------------ */
struct board_application board;
static struct a733_gpu_resource_client encode_client={.id=16};
struct board_provider providers={
    .shared.gpu={.clients=&encode_client,.client_count=1,.initialized=1},
};
static int live=1,detached,model_closes,model_close_faulted,model_opens,iommu_scan_result=1,fail_close;
unsigned os_pck_media_client(enum os_pck_media_client role){assert(role==OS_PCK_VIDEO_ENCODE);return encode_client.id;}
const struct a733_gpu_resource_lease *a733_gpu_resources_client(
    const struct a733_gpu_resource_manager *m,unsigned id)
{
    assert(m==&providers.shared.gpu && m->client_count==1 && m->clients[0].id==id);
    return &m->clients[0].lease;
}
int board_live(void *p){(void)p;return live;}
/* The boot record names the clock handoff; the service table records the open (apps/os/services.c). */
static struct os_boot boot_record={.generation=1};
const struct os_boot *os_boot(void){return &boot_record;}
static unsigned service_opens,service_ready;
int os_service_open(enum os_service s){assert(s==OS_SERVICE_VIDEO_ENCODE);++service_opens;return 0;}
void os_service_ready(enum os_service s){assert(s==OS_SERVICE_VIDEO_ENCODE);++service_ready;}
static uint64_t model_return_deadline,model_open_ready_at,model_open_limit,model_close_limit;
static unsigned model_open_calls,model_open_cancelled;
uint64_t os_stop_deadline_us(void){return model_return_deadline;}
uint64_t ss_counter_ticks(void){return host_counter();}
/* The OS's quiesce registry (apps/os/quiesce.c) as the owner reads it: the supervisor's request, the owner's result. A fault in a
 * stop is the result FAULT with the record printed. */
int os_quiesce_register(struct os_quiesce *q){(void)q;return 1;}
int os_quiesce_requested(const struct os_quiesce *q){return (int)atomic_load(&q->requested);}
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *q){return (enum os_quiesce_result)atomic_load(&q->result);}
void os_quiesce_complete(struct os_quiesce *q){unsigned none=OS_QUIESCE_PENDING;(void)atomic_compare_exchange_strong(&q->result,&none,OS_QUIESCE_DONE);}
int os_quiesce_fault(struct os_quiesce *q,uint32_t site,uint32_t value,const void *caller)
{(void)caller;printf("quiesce fault site %#x value %#x\n",site,value);atomic_store(&q->result,OS_QUIESCE_FAULT);return 1;}
int os_service_started(enum os_service s){return s==OS_SERVICE_VIDEO_ENCODE;}
int os_quiesce_stopping(const struct os_quiesce *q){return os_quiesce_requested(q);}
int os_quiesce_recorded(const struct os_quiesce *q){(void)q;return 0;}
void os_quiesce_contained(struct os_quiesce *q){(void)q;}
int sunstone_deadline_register(void);
int os_quiesce_fault_at(struct os_quiesce *q,uint32_t order,uint32_t site,uint32_t value,const void *caller)
{(void)order;return os_quiesce_requested(q)?os_quiesce_fault(q,site,value,caller):1;}
void os_application_wake_task(TaskHandle_t t){if(t)xTaskNotifyGive(t);}
int os_application_wake_task_locked(TaskHandle_t t){assert(host_critical_depth());os_application_wake_task(t);return 1;}
int os_application_wait_unless(uint64_t until,int (*unless)(void)){
    while(!unless()){if(host_time_us()>=until)return 0;vTaskDelay(1);}return 0;}
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context){
    while(!ready(context)){if(host_time_us()>=until)return 0;vTaskDelay(1);}return 1;}
int os_application_wait_overdue(int (*ready)(void *),void *context){
    while(!ready(context))vTaskDelay(1);return 1;}
/* The device owner (apps/os/device-owner.c): its call queue, its waits, its clock lease, its GIC steps and its domain's leases are
 * the real ones, which checks/video-encode-service.py cuts out of the source. */
#include "os_priority_order.h"
int os_storage_mounted(void){return 1;}
#include "owner.inc"

/* As runtime/deadline.c: 0 for a time that the counter cannot express. */
uint64_t sunstone_deadline_counter(uint64_t until){return until>UINT64_MAX/24u?0:until*24u;}
int a733_counter_clock_now(void *c,uint64_t *t){(void)c;*t=host_time_us()+1;return 1;}
static int pmic_now(void *c,uint64_t *t){(void)c;*t=host_time_us()+1;return 1;}
int a733_platform_lock_enter(struct a733_platform_locks *l,enum a733_platform_lock w,uint64_t d){(void)l;(void)w;(void)d;return 1;}
void a733_platform_lock_leave(struct a733_platform_locks *l,enum a733_platform_lock w){(void)l;(void)w;}
static uintptr_t input_cache_at, cache_delay_at;
static size_t clean_bytes;
int aarch64_device_cache(enum aarch64_cache_op op,uintptr_t a,size_t n)
{
    if(op==AARCH64_CACHE_CLEAN){
        if(a==input_cache_at)clean_bytes=n;
        if(a==cache_delay_at){
            cache_delay_at=0;
            host_advance_us(3000);
        }
    }
    return 1;
}
enum a733_rail_result a733_rail_acquire(struct a733_rail_leases *r,uint64_t o,a733_rail_mask_t m,a733_rail_mask_t f,uint64_t d,struct a733_rail_token *t){(void)r;(void)o;(void)m;(void)f;(void)d;t->id=1;return A733_RAIL_READY;}
enum a733_rail_result a733_rail_poll(struct a733_rail_leases *r,const struct a733_rail_token *t){(void)r;(void)t;return A733_RAIL_READY;}
enum a733_clock_result a733_clock_acquire(struct a733_clock_leases *c,uint64_t o,a733_clock_mask_t s,a733_clock_mask_t x,uint64_t d,struct a733_clock_token *t){(void)c;(void)d;t->id=1;t->owner=o;t->shared=s;t->exclusive=x;return A733_CLOCK_OK;}
enum a733_clock_result a733_clock_token_status(struct a733_clock_leases *c,const struct a733_clock_token *t){(void)c;(void)t;return A733_CLOCK_OK;}
enum a733_gpu_resource_result a733_gpu_resources_status(struct a733_gpu_resource_manager *m,unsigned c,const struct a733_gpu_resource_lease *l){(void)m;(void)c;(void)l;return A733_GPU_RESOURCE_OK;}
enum a733_gpu_resource_result a733_gpu_resources_acquire(struct a733_gpu_resource_manager *m,unsigned c,unsigned r,uint64_t d,uint64_t *t,struct a733_gpu_power_resources *p){(void)m;(void)c;(void)r;(void)d;(void)p;*t=1;return A733_GPU_RESOURCE_OK;}
/* The binding's cold start and close, modeled: the encoder is opened with its identity read and closed once. */
#define a733_video_encoder_open model_encoder_open
#define a733_video_encoder_close model_encoder_close
#define a733_video_encoder_cancel model_encoder_cancel
int model_encoder_open(struct a733_video_encoder *p,uint64_t d)
{
    model_open_limit=d;
    ++model_open_calls;
    if(host_time_us()>=d)return A733_VIDEO_OPEN_REFUSED;
    if(host_time_us()<model_open_ready_at)return 0;
    ++model_opens;
    p->quiesced=p->bound=0;
    p->checked=p->admitted=1;
    p->unit.token=0x5645450000000001ull;
    p->version=1;
    return 1;
}
int model_encoder_cancel(struct a733_video_encoder *p){(void)p;++model_open_cancelled;return A733_VIDEO_OPEN_REFUSED;}
int model_encoder_close(struct a733_video_encoder *p,uint64_t d,unsigned faulted)
{
    model_close_limit=d;
    ++model_closes;
    model_close_faulted=(int)faulted;
    if(fail_close)return -1;
    p->quiesced=1;
    p->checked=p->prepared=0;
    return 1;
}
/* The interrupt controller: the line is armed by rearm and the handler masks it. */
int gicv3_spi_mask(const struct gicv3_spi *g){(void)g;return 1;}
static unsigned mask_busy, mask_reads;
static int mask_result=1;
int gicv3_spi_masked(const struct gicv3_spi *g)
{
    (void)g;
    return ++mask_reads <= mask_busy ? 0 : mask_result;
}
int gicv3_spi_rearm(const struct gicv3_spi *g){(void)g;return 1;}
/* The IOMMU owner: device addresses are handed out in order; spans are kept so the device model can read the pictures. */
static unsigned iova_failure; /* the n-th reservation from now fails */
static struct a733_iommu_span spans[16];static unsigned span_count;static uint64_t next_iova=0x10000000;
int os_iommu_iova(uint64_t bytes,uint64_t align,uint64_t *iova,struct os_iommu_iova *range,uint16_t masters,uint64_t guard)
{
    assert(masters==A733_VIDEO_ENC_MASTERS);
    (void)range;
    if(iova_failure&&!--iova_failure)return 0;
    *iova=(next_iova+guard+align-1)&~(align-1);
    next_iova=*iova+bytes+guard;
    return 1;
}
int os_iommu_release(struct os_iommu_iova *range){(void)range;return 1;}
int os_iommu_attach(uint16_t m,const struct a733_iommu_span *s,unsigned n){assert(m==A733_VIDEO_ENC_MASTERS&&n<=16);memcpy(spans,s,n*sizeof *s);span_count=n;return 1;}
int os_iommu_detach(uint16_t m){assert(m==A733_VIDEO_ENC_MASTERS);detached=1;span_count=0;return 1;}
int os_iommu_scan(unsigned m,struct a733_iommu_owner_fault *f){assert(m==3);memset(f,0,sizeof *f);return iommu_scan_result;}
static uint8_t *translate(uint64_t iova){for(unsigned i=0;i<span_count;++i)if(iova>=spans[i].iova&&iova<spans[i].iova+spans[i].bytes)return (uint8_t *)spans[i].physical+(iova-spans[i].iova);return NULL;}
static struct {void *base;size_t bytes;} owned[16];static unsigned owned_count;
/* Memory below the device's physical reach: anonymous pages in the low 2 GiB. */
void *os_owner_memory_below(uint64_t bytes,uint64_t align,unsigned attributes,uint64_t limit){(void)align;(void)attributes;(void)limit;
    void *p=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);if(p==MAP_FAILED)return NULL;
    for(unsigned i=0;i<16;++i)if(!owned[i].base){owned[i].base=p;owned[i].bytes=bytes;++owned_count;return p;}
    abort();}
int os_owner_private_memory_release(void *p)
{for(unsigned i=0;i<16;++i)if(p&&owned[i].base==p){owned[i].base=NULL;--owned_count;return munmap(p,owned[i].bytes)==0;}return 0;}
void *os_owner_memory(uint64_t bytes,uint64_t align,unsigned attributes){return os_owner_memory_below(bytes,align,attributes,0);}
static size_t queue_bytes;
static int fail_queue_alloc;
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{
    assert(access==(SS_MEMORY_READ|SS_MEMORY_WRITE));
    if(fail_queue_alloc)return SS_MEMORY_NO_SPACE;
    *base=calloc(1,bytes);
    queue_bytes=bytes;
    return *base?SS_MEMORY_OK:SS_MEMORY_NO_SPACE;
}
int os_memory_held_release(void *base){free(base);return SS_MEMORY_OK;}
/* The application's two memories, as ss_memory_acquire returned them: the pictures it reads and the files it writes. */
static struct {uintptr_t base;uint64_t bytes;} slots[2];
static unsigned buffer_holds;
int os_large_hold(uint64_t address,unsigned required,struct os_large_hold *hold)
{
    const unsigned access=SS_ACCESS_READ|SS_ACCESS_WRITE;
    for(unsigned i=0;i<2;++i)if(slots[i].base&&address>=slots[i].base&&address-slots[i].base<slots[i].bytes&&
                               (access&required)==required){
        assert(!hold->buffer.cell);
        *hold=(struct os_large_hold){.buffer={slots[i].base,slots[i].bytes,1,(void *)&slots[i]},.access=access};
        ++buffer_holds;
        return 1;
    }
    return 0;
}
static unsigned cpu_holds;
int os_large_cpu_hold(uint64_t address,unsigned required,struct os_large_hold *hold)
{
    assert(address==slots[1].base);
    ++cpu_holds;
    return os_large_hold(address,required,hold);
}
int os_large_drop(struct os_large_hold *hold)
{
    if(hold->buffer.cell){
        assert(buffer_holds&&(!span_count||detached));
        --buffer_holds;
        *hold=(struct os_large_hold){0};
    }
    return 1;
}
#define SLOT_IN 0x200000u
#define SLOT_OUT 0x100000u
static void make_slot(unsigned i,uint64_t bytes){
    void *p=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);assert(p!=MAP_FAILED);
    slots[i].base=(uintptr_t)p;slots[i].bytes=bytes;}

/* The model's functions take the place of the unit core's (the check's object comes first at link time, -Wl,--allow-multiple-definition).
 * --- the encoder's register window, model ---------------------------------------------------------------------------------- */
void os_video_encode_irq(void);
static uint32_t veregs[0x400];
static unsigned triggers,withhold_from=~0u,jpeg_payload=200u,h264_payload,irq_delay_us=200u;
static size_t input_dma_bytes;
static void raise(void *unused){(void)unused;os_video_encode_irq();}
static void put(uint32_t o,uint32_t v){
    if(o==0xb1c){veregs[o/4]&=~(v&15u);return;}
    veregs[o/4]=v;
    const int jpeg=o==0xb18&&v==0x10008,h264=o==0xb18&&v==8;
    if(!jpeg&&!h264)return;
    ++triggers;
    /* The source's marker: the first luma byte of the picture. */
    uint8_t *src=translate(veregs[0xa78/4]),*ring=translate((uint64_t)veregs[0xb80/4]<<8);
    assert(src&&ring);
    if(input_dma_bytes&&(!translate((uint64_t)veregs[0xa78/4]+input_dma_bytes-1u)||
       input_cache_at!=(uintptr_t)src||clean_bytes<input_dma_bytes))iommu_scan_result=0;
    const unsigned start=veregs[0xb88/4]/8u,count=jpeg?jpeg_payload:h264_payload?h264_payload:src[0]>=200u?5000u:150u+src[0]; /* a marker of 200 or more makes a payload that a 4 KiB output cannot hold */
    assert((uint64_t)(start+count)*8u<=veregs[0xb8c/4]);
    for(unsigned i=0;i<count;++i)ring[start+i]=(uint8_t)(i?0x55:src[0]);
    veregs[0xb90/4]=(start+count)*8u;
    veregs[0xb1c/4]=0x200u|1u;
    if(triggers<withhold_from)host_irq_at(host_time_us()+irq_delay_us,raise,NULL);
}
int a733_video_unit_native_read(uintptr_t a,uint32_t *out){*out=a>=0x01c10000u&&a<0x01c11000u?veregs[(a-0x01c10000u)/4]:0;return 1;}
int a733_video_unit_native_write(uintptr_t a,unsigned w,uint32_t owned,uint32_t v){(void)w;(void)owned;if(a>=0x01c10000u&&a<0x01c11000u)put((uint32_t)(a-0x01c10000u),v);return 1;}
int a733_video_unit_native_write_batch(uintptr_t base,const uint32_t (*p)[2],unsigned n){for(unsigned i=0;i<n;++i)put((uint32_t)(base-0x01c10000u+p[i][0]),p[i][1]);return 1;}
int a733_video_unit_native_map(void){return 1;}

static StackType_t *modeled_stack;

void *os_guarded_task_stack(uint32_t words)
{
    assert(!modeled_stack);
    modeled_stack=calloc(words,sizeof(*modeled_stack));
    return modeled_stack;
}

TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t stack,
    void *argument,UBaseType_t priority,StackType_t *memory,StaticTask_t *task,UBaseType_t affinity)
{
    assert(!space && memory==modeled_stack);
    (void)affinity;
    return xTaskCreateStatic(entry,name,stack,argument,priority,memory,task);
}
#ifndef VENC_SERVICE_SOURCE
#define VENC_SERVICE_SOURCE "../apps/os/video_encode.c"
#endif
#include VENC_SERVICE_SOURCE
#undef a733_video_encoder_open
#undef a733_video_encoder_close
#undef a733_video_encoder_cancel

/* --- the application's side -------------------------------------------------------------------------------------------------- */
#define CHECK(c) do{if(!(c)){fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#c);abort();}}while(0)
#define memory client_memory
#include "../apps/venc-check/client.h"
#undef memory
void ss_progress(void){CHECK(!model_closes);}
static void resume_for_close(void *unused)
{
    (void)unused;
    CHECK(owner.head&&os_owner_call_op(owner.head)==CALL_CLOSE);
    vTaskResume(owner.task);
}
static struct ss_video_encode_job job(unsigned k,unsigned w,unsigned h,unsigned codec,unsigned flags){
    struct ss_video_encode_job j={.input_base=slots[0].base,.output_base=slots[1].base,.input_offset=(uint64_t)(k%4)*SLOT_IN,.output_offset=(uint64_t)(k%4)*SLOT_OUT,
        .input_bytes=w*h*3/2,.output_bytes=SLOT_OUT,.format=SS_VIDEO_FORMAT_NV12,.width=w,.height=h,.quality=codec?0:75,.stride=w,.flags=flags,.codec=codec};
    return j;}
static void fill(unsigned k,unsigned w,unsigned h,uint8_t mark){memset((uint8_t *)(uintptr_t)slots[0].base+(uint64_t)(k%4)*SLOT_IN,mark,(size_t)w*h*3/2);}
static const uint8_t *out_of(unsigned k){return (const uint8_t *)(uintptr_t)slots[1].base+(uint64_t)(k%4)*SLOT_OUT;}
static void settle(void){for(unsigned i=0;i<50;++i)ss_video_encode_wait(10000);}
/* Submit n pictures with markers 10+k, keeping the queue full, and reap them in order. Returns the answers. */
static void (*verify)(unsigned k,const struct ss_video_encode_done *d,const uint8_t *au);
static void stream(unsigned n,unsigned w,unsigned h,unsigned codec,unsigned key_at,struct ss_video_encode_done *answers,int *results){
    unsigned sub=0,rea=0;
    while(rea<n){
        /* Reap before refilling any of the four input slots. */
        while(sub<n&&sub-rea<4){
            fill(sub,w,h,(uint8_t)(10+sub));
            const unsigned flags=(sub==key_at?SS_VIDEO_ENCODE_KEY:0)|(sub==0?SS_VIDEO_ENCODE_HASH:0);
            const struct ss_video_encode_job j=job(sub,w,h,codec,flags);
            const int r=ss_video_encode_submit(&j);if(r!=1){CHECK(r==0);break;}
            ++sub;
        }
        const int r=ss_video_encode_reap(&answers[rea]);
        if(r==0){ss_video_encode_wait(10000);continue;}
        results[rea]=r;
        if(r!=1){uint32_t st=0,v=0;(void)ss_video_encode_fault(&st,&v);fprintf(stderr,"picture %u answered %d, fault step %u value %#x\n",rea,r,st,v);}
        if(r==1){
            const struct ss_video_encode_done *d=&answers[rea];
            CHECK(d->sequence==rea&&d->width==w&&d->height==h);
            CHECK(d->submit_ticks<=d->trigger_ticks&&d->trigger_ticks<=d->irq_ticks&&d->irq_ticks<=d->done_ticks);
            CHECK(d->output_bytes&&d->output_bytes<=SLOT_OUT);
            uint8_t digest[32]={0};
            if(!rea)storage_digest_bytes(out_of(rea),d->output_bytes,digest);
            CHECK(!memcmp(digest,d->sha256,sizeof digest));
            if(verify)verify(rea,d,out_of(rea));
        }
        ++rea;
    }
}
static unsigned find_marker(const uint8_t *au,unsigned n,uint8_t m){for(unsigned i=0;i<n;++i)if(au[i]==m&&i>8)return i;return ~0u;}
static unsigned find_marker(const uint8_t *au,unsigned n,uint8_t m);
static void verify_h264(unsigned k,const struct ss_video_encode_done *d,const uint8_t *au){
    const int key=k==0||k==5;
    CHECK(!!(d->flags&SS_VIDEO_ENCODE_DONE_KEY)==key);
    uint8_t sets[A733_H264_ENCODE_HEADERS_MAX];
    const unsigned hl=key?(unsigned)a733_h264_encode_headers(640,480,sets):0;
    /* the access unit: the parameter sets of an IDR picture, then the slice header the CPU wrote and the device's payload with this picture's marker */
    CHECK(d->output_bytes==hl+(key?10u:9u)+150u+(10u+k));
    if(key){CHECK(!memcmp(au,sets,hl));CHECK(au[4]==0x67);}
    CHECK(au[hl+4]==(key?0x65:0x41));
    CHECK(find_marker(au,d->output_bytes,(uint8_t)(10+k))!=~0u);
}
static void verify_jpeg(unsigned k,const struct ss_video_encode_done *d,const uint8_t *au){
    CHECK(d->width==320&&d->height==240&&au[0]==0xff&&au[1]==0xd8);
    CHECK(find_marker(au,d->output_bytes,(uint8_t)(10+k))!=~0u);
}
/* The supervisor's step of the service's quiesce owner: its request, published before the step, then the step. */
static enum os_quiesce_result quiesce_step(void)
{
    atomic_store(&owner.quiesce.requested,1);
    return owner.quiesce.step(&owner.quiesce);
}
static uint64_t caller_open_deadline;
static int open_timed(void)
{
    return ss_video_encode_open_stream_until(&(const struct ss_video_encode_stream_config){.outstanding=2},caller_open_deadline);
}
static void open_in_task(void *unused){(void)unused;(void)open_timed();vTaskDelete(NULL);}
static void open_service(const struct ss_video_encode_stream_config *config){
    CHECK(os_video_encode_start()==1);
    const int r=ss_video_encode_open_stream(config);
    if(r!=1){uint32_t st=0,v=0;(void)ss_video_encode_fault(&st,&v);fprintf(stderr,"open answered %d, fault step %u value %#x\n",r,st,v);}
    CHECK(r==1);
    CHECK(service_opens&&service_ready); /* the open is recorded and the service marked running */
}
static void test(void *arg){
    const char *name=arg;
    providers.domains.self=&providers.domains;
    providers.shared.pmic.pmic_bus_ops.now=pmic_now;
    if(!strcmp(name,"open-deadline")){
        CHECK(os_video_encode_start()==1);
        const uint64_t start=sunstone_deadline_now_us();
        model_open_ready_at=start+600000u;
        caller_open_deadline=start+50000u;
        CHECK(open_timed()==-1&&model_opens==0&&ve.queue==NULL);
        CHECK(model_open_limit==caller_open_deadline);
        caller_open_deadline=start+900000u;
        CHECK(open_timed()==1&&model_opens==1&&model_open_limit==caller_open_deadline);
        CHECK(sunstone_deadline_now_us()>=model_open_ready_at);
        const uint64_t before=sunstone_deadline_now_us();
        CHECK(ss_video_encode_close()==1&&model_closes==1);
        CHECK(model_close_limit>=before+OS_FAILURE_RETURN_US&&
              model_close_limit<=sunstone_deadline_now_us()+OS_FAILURE_RETURN_US+1u);
        printf("PASS %s\n",name);
        exit(0);
    }
    if(!strcmp(name,"quiesce-open")){
        CHECK(os_video_encode_start()==1);
        const uint64_t start=sunstone_deadline_now_us();
        model_open_ready_at=start+600000u;
        caller_open_deadline=start+900000u;
        /* The open blocks in its own task; the stop comes while it waits for the row. */
        xTaskCreate(open_in_task,"open",4096,NULL,1,NULL);
        while(!model_open_calls)vTaskDelay(1);
        enum os_quiesce_result state;
        while((state=quiesce_step())==OS_QUIESCE_PENDING){
            CHECK(sunstone_deadline_now_us()<model_open_ready_at);
            vTaskDelay(1);
        }
        CHECK(state==OS_QUIESCE_DONE&&model_open_cancelled==1&&model_opens==0&&model_closes==0);
        printf("PASS %s\n",name);
        exit(0);
    }
    const struct ss_video_encode_stream_config deep={.outstanding=5};
    if(!strcmp(name,"queue-memory")){
        fail_queue_alloc=1;
        CHECK(os_video_encode_start()==1&&ss_video_encode_open_stream(&deep)==-1);
        uint32_t step=0;
        CHECK(model_opens==0&&ss_video_encode_fault(&step,NULL)==1&&step==VE_STEP_ENCODE_MEMORY);
        fail_queue_alloc=0;
        CHECK(ss_video_encode_open_stream(&deep)==1&&model_opens==1);
        CHECK(ss_video_encode_close()==1);
        printf("PASS %s\n",name);
        exit(0);
    }
    const int padded_jpeg=!strcmp(name,"jpeg-padding"),padded_h264=!strcmp(name,"h264-padding");
    const unsigned padded_width=1920,padded_height=1080,padded_rows=1088;
    const unsigned padded_extent=padded_width*(padded_height+padded_rows/2);
    const unsigned padded_pages=(padded_extent+4095u)&~4095u;
    make_slot(0,padded_jpeg||padded_h264?padded_pages:32u<<20);make_slot(1,6u<<20);
    struct ss_video_encode_stream_config config={.outstanding=4};
    if(!strcmp(name,"queue"))config=deep;
    if(!strcmp(name,"h264-capacity"))config=(struct ss_video_encode_stream_config){.outstanding=2,.h264_picture_bytes=6*SLOT_OUT};
    open_service(&config);
    CHECK(model_opens==1);
    struct ss_video_encode_caps caps;CHECK(ss_video_encode_caps(&caps)==1);
    CHECK(caps.codecs==3&&caps.h264_width_min==72&&caps.h264_height_min==48&&caps.h264_max_macroblocks==36864);
    struct ss_video_encode_done a[16];int r[16];
    if(padded_jpeg||padded_h264){
        struct ss_video_encode_job j=job(0,padded_width,padded_height,
            padded_h264?SS_VIDEO_CODEC_H264:SS_VIDEO_CODEC_JPEG,0);
        const unsigned nominal_pages=(j.input_bytes+4095u)&~4095u;
        j.input_offset=padded_pages-nominal_pages;
        input_dma_bytes=padded_extent;
        input_cache_at=slots[0].base+j.input_offset;
        CHECK(ss_video_encode_submit(&j)==1);
        struct ss_video_encode_done d;
        int q;
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        uint32_t step=0;
        CHECK(q==-1&&triggers==0&&ss_video_encode_fault(&step,NULL)==1&&step==VE_STEP_ENCODE_INPUT);
        j.input_offset=0;
        input_cache_at=slots[0].base;
        clean_bytes=0;
        CHECK(ss_video_encode_submit(&j)==1);
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        CHECK(q==1&&triggers==1&&iommu_scan_result==1&&clean_bytes>=input_dma_bytes);
        CHECK(ss_video_encode_close()==1);
    }else if(!strcmp(name,"late-owner")){
        for(unsigned i=0;i<3;++i)fill(i,640,480,(uint8_t)i+10);
        cache_delay_at=slots[0].base+2*SLOT_IN;
        const struct ss_video_encode_job warm=job(0,640,480,SS_VIDEO_CODEC_JPEG,0);
        const struct ss_video_encode_job late=job(1,640,480,SS_VIDEO_CODEC_JPEG,0);
        const struct ss_video_encode_job next=job(2,640,480,SS_VIDEO_CODEC_JPEG,0);
        const uint64_t cutoff=sunstone_deadline_now_us()+1000;
        CHECK(ss_video_encode_submit(&warm)==1);
        CHECK(ss_video_encode_submit_until(&late,cutoff)==1);
        CHECK(ss_video_encode_submit(&next)==1);
        struct ss_video_encode_done d;
        int q;
        for(unsigned i=0;i<3;++i){
            do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
            CHECK(d.sequence==i&&q==(i==1?-1:1));
            if(i==1){
                uint32_t step=0;
                CHECK(d.irq_ticks&&d.irq_ticks<cutoff*24&&!d.done_ticks&&!d.output_bytes);
                CHECK(ss_video_encode_fault(&step,NULL)==1&&step==VE_STEP_ENCODE_RESULT_LATE);
            }
        }
        CHECK(triggers==3&&cache_delay_at==0);
        CHECK(ss_video_encode_close()==1&&!model_close_faulted);
    }else if(!strcmp(name,"submit-fault")){
        const struct ss_video_encode_job j=job(0,640,480,SS_VIDEO_CODEC_JPEG,0);
        const struct ss_video_encode_job wrong=job(1,640,480,SS_VIDEO_CODEC_H264,0);
        iommu_scan_result=0;
        host_advance_us(1);
        CHECK(ss_video_encode_submit(&j)==1);
        CHECK(triggers==1);
        CHECK(ss_video_encode_submit_until(&j,sunstone_deadline_now_us())==-1);
        CHECK(ss_video_encode_submit(&wrong)==-1);
        struct ss_video_encode_done d;
        int q;
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        uint32_t step=0;
        CHECK(q==-1&&ss_video_encode_fault(&step,NULL)==1&&step==VE_STEP_ENCODE_IOMMU_FAULT);
        CHECK(model_closes==1&&model_close_faulted&&!buffer_holds);
    }else if(!strcmp(name,"close-queued")){
        /* Queue and close before the owner can take its first picture. */
        vTaskSuspend(owner.task);
        for(unsigned n=0;n<2;++n){
            struct ss_video_encode_job j=job(n,640,480,SS_VIDEO_CODEC_JPEG,0);
            CHECK(ss_video_encode_submit(&j)==1);
        }
        CHECK(!triggers&&atomic_load(&ve.finished)==0);
        host_run_at(host_time_us()+1,resume_for_close,NULL);
        CHECK(ss_video_encode_close()==1&&model_closes==1&&!triggers);
        struct ss_video_encode_done d;
        for(unsigned n=0;n<2;++n){
            CHECK(ss_video_encode_open_stream(&config)==-1&&model_opens==1);
            CHECK(ss_video_encode_reap(&d)==-1&&d.sequence==n);
        }
        CHECK(ss_video_encode_reap(&d)==0);
        CHECK(ss_video_encode_open_stream(&config)==1);
        CHECK(ss_video_encode_close()==1&&model_closes==2);
    }else if(!strcmp(name,"close-active")){
        /* Have a prepared JPEG waiting behind the first trigger when close arrives. */
        irq_delay_us=20000;
        vTaskSuspend(owner.task);
        for(unsigned n=0;n<2;++n){
            const struct ss_video_encode_job j=job(n,640,480,SS_VIDEO_CODEC_JPEG,0);
            CHECK(ss_video_encode_submit(&j)==1);
        }
        vTaskResume(owner.task);
        while(!triggers)vTaskDelay(1);
        CHECK(work_of(1)->prepared==1&&atomic_load(&ve.finished)==0);
        CHECK(ss_video_encode_close()==1&&model_closes==1&&triggers==1);
        CHECK(ss_video_encode_reap(&a[0])==1&&a[0].sequence==0);
        CHECK(ss_video_encode_reap(&a[1])==-1&&a[1].sequence==1&&!a[1].trigger_ticks);
        CHECK(!buffer_holds&&detached&&!model_close_faulted);
    }else if(!strcmp(name,"open-close")){
        const unsigned baseline=owned_count;
        verify=verify_jpeg;
        stream(1,320,240,SS_VIDEO_CODEC_JPEG,~0u,a,r);
        CHECK(r[0]==1);
        mask_reads=0;
        mask_busy=2;
        CHECK(ss_video_encode_close()==1);
        CHECK(mask_reads==3);
        CHECK(model_closes==1&&!model_close_faulted&&atomic_load(&ve.u.phase)==VU_CLOSED);
        CHECK(!span_count&&!buffer_holds);
        config.outstanding=1;
        CHECK(ss_video_encode_open_stream(&config)==1);
        verify=verify_h264;
        stream(1,640,480,SS_VIDEO_CODEC_H264,~0u,a,r);
        CHECK(r[0]==1&&model_opens==2&&triggers==2);
        CHECK(ss_video_encode_close()==1&&model_closes==2);
        CHECK(!span_count&&!buffer_holds&&owned_count==baseline);
    }else if(!strcmp(name,"close-retained")){
        stream(1,640,480,SS_VIDEO_CODEC_H264,~0u,a,r);
        CHECK(r[0]==1&&span_count==9);
        const unsigned before=owned_count;
        /* A faulted IOMMU leaves a reservation linked despite successful detach. */
        ve.h264.scratch[0].range.masters=A733_VIDEO_ENC_MASTERS;
        CHECK(ss_video_encode_close()==-1&&detached&&phase()==VU_FAULT);
        CHECK(buffer_holds==2&&owned_count==before);
        CHECK(ss_video_encode_open_stream(&config)==-1&&model_opens==1);
    }else if(!strcmp(name,"close-mask-busy")||!strcmp(name,"close-mask-enabled")){
        const unsigned busy_forever=!strcmp(name,"close-mask-busy");
        /* The owner's GIC disable (os_owner_gic_disable) observes the mask 100 times, 10 us apart, before it gives up. */
        mask_busy=busy_forever ? 200 : 2;
        mask_result=-1;
        CHECK(ss_video_encode_close()==-1);
        CHECK(mask_reads==(busy_forever ? 100u : 3u));
        CHECK(model_closes==0&&atomic_load(&ve.u.phase)==VU_FAULT);
    }else if(!strcmp(name,"h264-stream")){
        verify=verify_h264;
        stream(9,640,480,SS_VIDEO_CODEC_H264,5,a,r);
        for(unsigned k=0;k<9;++k)CHECK(r[k]==1);
        /* Refusals: each is one picture answered -1 with the step, and the stream goes on. */
        static const struct {unsigned w,h,flags,quality;const char *why;} bad[]={{642-1,480,0,0,"odd width"},{640,47,0,0,"below the minimum height"},
            {70,48,0,0,"below the minimum width"},{320,240,0,0,"another size"},{640,480,0,26,"a quality"}};
        for(unsigned i=0;i<5;++i){
            struct ss_video_encode_job j=job(9+i,bad[i].w,bad[i].h,SS_VIDEO_CODEC_H264,0);j.quality=bad[i].quality;
            fill(9+i,640,480,1);CHECK(ss_video_encode_submit(&j)==1);
            struct ss_video_encode_done d;int q;do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
            CHECK(q==-1);uint32_t step,value;CHECK(ss_video_encode_fault(&step,&value)==1&&step==VE_STEP_ENCODE_PARAMS);
        }
        {struct ss_video_encode_job j=job(14,640,480,SS_VIDEO_CODEC_H264,0);j.output_bytes=4096;fill(14,640,480,250);CHECK(ss_video_encode_submit(&j)==1);
         struct ss_video_encode_done d;int q;do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
         CHECK(q==-1);uint32_t step,value;CHECK(ss_video_encode_fault(&step,&value)==1&&step==VE_STEP_ENCODE_SMALL);}
        {struct ss_video_encode_job j=job(15,640,480,SS_VIDEO_CODEC_JPEG,0);CHECK(ss_video_encode_submit(&j)==-1);
         uint32_t step,value;CHECK(ss_video_encode_fault(&step,&value)==1&&step==VE_STEP_ENCODE_PARAMS&&(value>>12)==0xc0dec000u>>12);}
        /* The last refusal lost a coded picture that a predicted one would refer to: the next picture is an IDR. */
        fill(16,640,480,77);{struct ss_video_encode_job j=job(16,640,480,SS_VIDEO_CODEC_H264,0);CHECK(ss_video_encode_submit(&j)==1);
         struct ss_video_encode_done d;int q;do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);CHECK(q==1&&(d.flags&SS_VIDEO_ENCODE_DONE_KEY));}
        CHECK(ss_video_encode_close()==1&&model_closes==1&&detached);
    }else if(!strcmp(name,"h264-memory")){
        /* The fourth of the stream's buffers gets no device address (the input's reservation is the first): the picture is
         * refused, every buffer goes back, and the next picture starts the stream. A deadline beyond what the counter can
         * express is no deadline. */
        fill(0,640,480,10);
        struct ss_video_encode_job j=job(0,640,480,SS_VIDEO_CODEC_H264,0);
        j.output_bytes=5000;
        j.output_offset=slots[1].bytes-j.output_bytes;
        uint8_t *dst=(uint8_t *)(uintptr_t)(j.output_base+j.output_offset);
        memset(dst-1,0xa5,j.output_bytes+1);
        struct ss_video_encode_done d;int q;
        const unsigned before=owned_count;
        for(unsigned k=0;k<2;++k){
            iova_failure=k?0:5;
            CHECK(ss_video_encode_submit_until(&j,UINT64_MAX)==1);
            do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
            CHECK(q==(k?1:-1)&&owned_count==before+(k?8u:0u));
        }
        CHECK(d.flags&SS_VIDEO_ENCODE_DONE_KEY);
        CHECK(cpu_holds==1&&buffer_holds==2&&d.output_bytes<j.output_bytes);
        CHECK(dst[-1]==0xa5&&dst[d.output_bytes]==0xa5&&find_marker(dst,d.output_bytes,10)!=~0u);
        ++j.output_offset;
        CHECK(ss_video_encode_submit(&j)==1);
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        uint32_t step;
        CHECK(q==-1&&triggers==1&&ss_video_encode_fault(&step,NULL)==1&&step==VE_STEP_ENCODE_OUTPUT);
        CHECK(ss_video_encode_close()==1&&!buffer_holds);
    }else if(!strcmp(name,"h264-capacity")){
        h264_payload=2*SLOT_OUT+4096u;
        struct ss_video_encode_job j=job(0,640,480,SS_VIDEO_CODEC_H264,0);
        j.output_bytes=6*SLOT_OUT;
        for(unsigned k=0;k<3;++k){
            fill(0,640,480,(uint8_t)(k+10));
            CHECK(ss_video_encode_submit(&j)==1);
            struct ss_video_encode_done d;
            int q;
            do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
            CHECK(q==1&&d.sequence==k&&d.output_bytes>h264_payload);
            CHECK(veregs[0xb8c/4]==j.output_bytes*8u);
            CHECK(veregs[0xb84/4]-veregs[0xb80/4]==j.output_bytes/256u-1u);
            CHECK(veregs[0xb88/4]==(k?72u:80u));
            CHECK(find_marker(out_of(0),d.output_bytes,(uint8_t)(k+10))!=~0u);
        }
        CHECK(ss_video_encode_close()==1);
    }else if(!strcmp(name,"jpeg-stream")){
        verify=verify_jpeg;
        stream(6,320,240,SS_VIDEO_CODEC_JPEG,~0u,a,r);
        for(unsigned k=0;k<6;++k)CHECK(r[k]==1);
        struct ss_video_encode_job wide=job(0,640,480,SS_VIDEO_CODEC_JPEG,0);
        struct ss_video_encode_done done;
        int result;
        jpeg_payload=SLOT_OUT+4096u;
        wide.output_bytes=2*SLOT_OUT;
        CHECK(ss_video_encode_submit(&wide)==1);
        do{result=ss_video_encode_reap(&done);if(!result)ss_video_encode_wait(10000);}while(!result);
        CHECK(result==1&&done.output_bytes==A733_JPEG_ENCODE_HEADER_BYTES+jpeg_payload+2u);
        CHECK(veregs[0xb8c/4]==wide.output_bytes*8u);
        const unsigned before=triggers;
        wide.output_bytes=(UINT32_MAX/8u)+1u;
        CHECK(ss_video_encode_submit(&wide)==1);
        do{result=ss_video_encode_reap(&done);if(!result)ss_video_encode_wait(10000);}while(!result);
        uint32_t step;
        CHECK(result==-1&&triggers==before&&ss_video_encode_fault(&step,NULL)==1&&step==VE_STEP_ENCODE_OUTPUT);
        struct ss_video_encode_job j=job(6,640,480,SS_VIDEO_CODEC_H264,0);CHECK(ss_video_encode_submit(&j)==-1);
        CHECK(ss_video_encode_close()==1&&model_closes==1);
    }else if(!strcmp(name,"jpeg-alias")){
        struct ss_video_encode_job first=job(0,640,480,SS_VIDEO_CODEC_JPEG,SS_VIDEO_ENCODE_HASH);
        struct ss_video_encode_job next=job(1,320,240,SS_VIDEO_CODEC_JPEG,0);
        next.output_offset=first.output_offset;
        fill(0,640,480,10);
        fill(1,320,240,11);
        CHECK(ss_video_encode_submit(&first)==1&&ss_video_encode_submit(&next)==1);
        struct ss_video_encode_done d;
        int q;
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        CHECK(q==1&&d.sequence==0&&d.output_bytes==A733_JPEG_ENCODE_HEADER_BYTES+202u);
        uint8_t file[A733_JPEG_ENCODE_HEADER_BYTES+202u],expected[32];
        a733_jpeg_encode_header_build(file,640,480,75);
        memset(file+A733_JPEG_ENCODE_HEADER_BYTES,0x55,200u);
        file[A733_JPEG_ENCODE_HEADER_BYTES]=10;
        file[sizeof file-2]=0xff;
        file[sizeof file-1]=0xd9;
        storage_digest_bytes(file,sizeof file,expected);
        CHECK(!memcmp(expected,d.sha256,sizeof expected));
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        CHECK(q==1&&d.sequence==1&&ss_video_encode_close()==1);
    }else if(!strcmp(name,"queue")){
        CHECK(queue_bytes==5*sizeof(struct ve_record)&&(void *)ve.queue!=(void *)ve.work);
        irq_delay_us=20000;
        struct ss_video_encode_job j=job(0,640,480,SS_VIDEO_CODEC_JPEG,0);
        for(unsigned k=0;k<6;++k){
            j.input_offset=(uint64_t)k*SLOT_IN;
            j.output_offset=(uint64_t)k*SLOT_OUT;
            memset((void *)(uintptr_t)(slots[0].base+j.input_offset),(int)k,j.input_bytes);
            CHECK(ss_video_encode_submit(&j)==(k<5));
        }
        for(unsigned k=0;k<6;++k){
            struct ss_video_encode_done d;
            int q;
            do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
            CHECK(q==1&&d.sequence==k&&*((uint8_t *)(uintptr_t)slots[1].base+k*SLOT_OUT+A733_JPEG_ENCODE_HEADER_BYTES)==k);
            if(k==0)a[0]=d;
            if(k==1){
                CHECK(d.submit_ticks<a[0].irq_ticks&&d.trigger_ticks>=a[0].irq_ticks);
                CHECK(d.busy_ticks<d.trigger_ticks-d.submit_ticks);
            }
            if(k==0)CHECK(ss_video_encode_submit(&j)==1);
        }
        CHECK(ss_video_encode_close()==1&&ve.queue==NULL);
    }else if(!strcmp(name,"deadline")){
        irq_delay_us=120000u;
        fill(0,640,480,10);
        fill(1,640,480,11);
        struct ss_video_encode_job slow=job(0,640,480,SS_VIDEO_CODEC_JPEG,0);
        struct ss_video_encode_job expires=job(1,640,480,SS_VIDEO_CODEC_JPEG,0);
        const uint64_t t=sunstone_deadline_now_us();
        CHECK(ss_video_encode_submit_until(&slow,t+200000u)==1);
        CHECK(ss_video_encode_submit_until(&expires,t+50000u)==1);
        struct ss_video_encode_done d;
        int q;
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        CHECK(q==1&&d.sequence==0&&d.irq_ticks-d.trigger_ticks>=120000u*24u);
        do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);
        CHECK(q==-1&&d.sequence==1&&triggers==1);
        CHECK(ss_video_encode_submit_until(&expires,t+50000u)==-1);
        CHECK(ss_video_encode_close()==1);
    }else if(!strcmp(name,"hang-retained")){
        withhold_from=1;fail_close=1;
        fill(0,640,480,10);
        struct ss_video_encode_job j=job(0,640,480,SS_VIDEO_CODEC_JPEG,0);
        CHECK(ss_video_encode_submit_until(&j,sunstone_deadline_now_us()+10000u)==1);
        struct ss_video_encode_done d={.sequence=42};
        CHECK(reap_picture(&d)==SS_VIDEO_ENCODE_RETAINED);
        CHECK(model_close_faulted&&phase()==VU_FAULT&&!detached&&buffer_holds==2);
        CHECK(d.sequence==42&&!atomic_load(&ve.reaped)&&!atomic_load(&ve.finished));
    }else if(!strcmp(name,"hang")){
        withhold_from=2;
        for(unsigned k=0;k<4;++k){fill(k,640,480,(uint8_t)(10+k));struct ss_video_encode_job j=job(k,640,480,SS_VIDEO_CODEC_H264,0);CHECK(ss_video_encode_submit_until(&j,sunstone_deadline_now_us()+10000u)==1);}
        int q[4];struct ss_video_encode_done d;
        for(unsigned k=0;k<4;++k){do{q[k]=ss_video_encode_reap(&d);if(!q[k])ss_video_encode_wait(10000);}while(!q[k]);}
        CHECK(q[0]==1&&q[1]==-1&&q[2]==-1&&q[3]==-1);
        uint32_t step,value;CHECK(ss_video_encode_fault(&step,&value)==1&&step==VE_STEP_ENCODE_TIMEOUT);
        CHECK(atomic_load(&ve.u.phase)==VU_CLOSED);
        struct ss_video_encode_job j=job(4,640,480,SS_VIDEO_CODEC_H264,0);CHECK(ss_video_encode_submit(&j)==-1);
        CHECK(model_closes==1&&model_close_faulted==1&&detached&&!buffer_holds);
        CHECK(ss_video_encode_open_stream(&config)==-1&&model_opens==1);
        CHECK(ss_video_encode_fault(&step,&value)==1&&step==VE_STEP_ENCODE_TIMEOUT); /* the first fault is kept */
    }else if(!strcmp(name,"quiesce")){
        stream(3,640,480,SS_VIDEO_CODEC_H264,~0u,a,r);
        unsigned passes=0;enum os_quiesce_result s;
        while((s=quiesce_step())==OS_QUIESCE_PENDING){CHECK(++passes<200);vTaskDelay(1);}
        CHECK(s==OS_QUIESCE_DONE&&model_closes==1&&!model_close_faulted&&detached);
        CHECK(atomic_load(&ve.u.phase)==VU_CLOSED);
    }else if(!strcmp(name,"quiesce-active")){
        withhold_from=1;
        fill(0,640,480,10);
        const struct ss_video_encode_job j=job(0,640,480,SS_VIDEO_CODEC_JPEG,0);
        CHECK(ss_video_encode_submit(&j)==1);
        while(!triggers)vTaskDelay(1);
        const uint64_t begin=sunstone_deadline_now_us();
        model_return_deadline=begin+700000u;
        enum os_quiesce_result state;
        while((state=quiesce_step())==OS_QUIESCE_PENDING){
            CHECK(sunstone_deadline_now_us()<model_return_deadline);
            vTaskDelay(1);
        }
        struct ss_video_encode_done d;
        CHECK(state==OS_QUIESCE_DONE&&model_closes==1&&model_close_faulted&&model_close_limit==model_return_deadline);
        CHECK(ss_video_encode_reap(&d)==-1);
    }else if(!strcmp(name,"quiesce-fault")){
        withhold_from=2;
        for(unsigned k=0;k<2;++k){fill(k,640,480,(uint8_t)(10+k));struct ss_video_encode_job j=job(k,640,480,SS_VIDEO_CODEC_H264,0);CHECK(ss_video_encode_submit_until(&j,sunstone_deadline_now_us()+10000u)==1);}
        struct ss_video_encode_done d;int q;for(unsigned k=0;k<2;++k){do{q=ss_video_encode_reap(&d);if(!q)ss_video_encode_wait(10000);}while(!q);}
        CHECK(atomic_load(&ve.u.phase)==VU_CLOSED&&!buffer_holds);
        unsigned passes=0;enum os_quiesce_result s;
        while((s=quiesce_step())==OS_QUIESCE_PENDING){CHECK(++passes<200);vTaskDelay(1);}
        CHECK(model_closes==1&&model_close_faulted==1);
        CHECK(s==OS_QUIESCE_FAULT||s==OS_QUIESCE_DONE);
        printf("faulted quiesce ends %s\n",s==OS_QUIESCE_FAULT?"FAULT":"DONE");
    }
    printf("PASS %s\n",name);
    exit(0);
}
int main(int argc,char **argv){
    if(argc<2)return 2;
    host_timer_handler(sunstone_deadline_irq);
    host_rtos_run(test,argv[1],1,10000000);
    return 0;
}
