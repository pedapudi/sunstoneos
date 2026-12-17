/* Video encoder service (include/sunstone_video_encode.h, docs/designs/video-encode.md). One
 * device owner (apps/os/device-owner.h), priority 3 pinned to CPU 5, does every register access through the encoder platform binding
 * (drivers/video/a733_video_encode_platform.c) and its JPEG executor (drivers/video/a733_video_jpeg_encode.c). Open is
 * the binding's a733_video_encoder_open: it requests PCK600 domain 3 through the shared power-domain owner, and its cold
 * start opens the encoder's MBUS clock gate, releases reset, opens the bus gate, programs PLL_VE1 to 624 MHz and opens
 * the module gate and reads the encoder identity. The JPEG and H.264 executors read the application's input directly.
 * JPEG writes to the application output, and H.264 writes to the owner's bitstream ring. INTID 80 wakes the owner
 * to check completion. Close masks INTID 80 and retires master 3 and the encoder's clock and reset resources. */
#include "sunstone_accel_obs.h"
#include "os.h"
#include "media-deadline.h"
#include "sunstone_stack_callbacks.h"
#include "os-task.h"
#include "a733_rt_partition.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "board.h"
#include "a733_gpu_resources.h"
#include "a733_platform_locks.h"
#include "a733_power_domains.h"
#include "a733_video_encode_platform.h"
#include "a733_video_h264_encode.h"
#include "cpu-return.h"
#include "media-deadline.h"
#include "device-owner.h"
#include "dma_address_width.h"
#include "aarch64_device_memory.h"
#include "iommu.h"
#include "owner-memory.h"
#include "app_large.h"
#include "a733_storage_digest.h"
#include "quiesce.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "sunstone_video_encode.h"
#include <stdatomic.h>
#include <string.h>
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
/* The board record (apps/venc-check/record.h): only the venc-check image fills and returns it. */
#include "../venc-check/record.h"
#define RECORD(...) __VA_ARGS__
#else
#define RECORD(...)
#endif

#define CCU UINT32_C(0x02002000)
#define R_CCU UINT32_C(0x07010000)
#define RTC UINT32_C(0x07090000)
#define GICD UINT32_C(0x03400000)
#define VE UINT32_C(0x01c10000)
#define PCK3 UINT32_C(0x07063000)
#define VE_INTID 80u
#define VE_OWNER UINT64_C(0x5645450000000001) /* "VEE", lease owner of the rail, clocks and domain row */
#define VE_MODULE UINT32_C(0x81000000)         /* CCU 0xa80: gate, mux 1 (PLL_VE1), divider 1 */
#define VE_MODULE_HZ UINT32_C(624000000)       /* the vendor point, A733_VIDEO_VENDOR_HZ */
#define VE_CPU 5u                              /* an A55 core: not core 0 (tick, SPIs, PMIC task), 4 (decoder), 6 or 7 */
#define VE_PRIORITY 3u                         /* scheduler band 1 */
#define VE_BUSY_US 500u /* the block after the binding gives up on a busy registry or register lock */
#define VE_GUARD 4096u /* an unmapped page on each side of every encoder buffer, in memory and in device addresses */
#define VE_TOKEN VE_OWNER
#define VE_IRQ_ARMED UINT64_MAX
#ifdef __aarch64__
#define VE_DSB() __asm__ volatile("dsb sy":::"memory")
#else
#define VE_DSB() __atomic_thread_fence(__ATOMIC_SEQ_CST) /* the host check (checks/os-venc-service.c) has no Device memory */
#endif
/* The service's format numbers (include/sunstone_video_encode.h) against the executor's (a733_video_jpeg_encode.h). */
static const uint32_t format_of[]={[SS_VIDEO_FORMAT_NV12]=A733_JPEG_FORMAT_NV12+1u,[SS_VIDEO_FORMAT_NV21]=A733_JPEG_FORMAT_NV21+1u,
    [SS_VIDEO_FORMAT_I420]=A733_JPEG_FORMAT_I420+1u,[SS_VIDEO_FORMAT_YV12]=A733_JPEG_FORMAT_YV12+1u};
/* The application's open and close, dispatched by a direct call on their kind (apps/os/device-owner.h). The pictures are
 * not calls: the owner works the stream's queue of its own (stream_run), which is why it takes calls with os_owner_take. */
enum {CALL_OPEN,CALL_CLOSE};
struct ve_call {struct ss_video_encode_stream_config config;uint64_t deadline;};
/* The service's phase. A FAULT service gets one close (do_close); the close returns it to CLOSED, or leaves it FAULT. */
enum {VE_CLOSED,VE_OPEN,VE_FAULT};
/* Fault steps (ss_video_encode_fault). Steps below VE_STEP_WRITES write nothing, so a refusal there leaves the encoder
 * as it was. */
enum {
    VE_STEP_NONE, VE_STEP_RAIL, VE_STEP_CLOCK, VE_STEP_PCK, VE_STEP_SUPPLY, VE_STEP_CONFIG, VE_STEP_ENTRY_WORDS,
    VE_STEP_ENTRY, VE_STEP_ROW, VE_STEP_ROW_TIMEOUT,
    /* An encode refused before the executor starts: the encoder and the IOMMU are as the open left them. */
    VE_STEP_ENCODE, VE_STEP_ENCODE_INPUT, VE_STEP_ENCODE_OUTPUT, VE_STEP_ENCODE_MEMORY, VE_STEP_ENCODE_IRQ,
    VE_STEP_ENCODE_PARAMS, VE_STEP_ENCODE_SMALL,
    VE_STEP_WRITES=24, VE_STEP_COLD, VE_STEP_STARTED_WORDS,
    /* An encode that failed once the executor started (value: its state << 16 | index, or the word named). */
    VE_STEP_ENCODE_RUN, VE_STEP_ENCODE_GIC, VE_STEP_ENCODE_TIMEOUT, VE_STEP_ENCODE_STATUS, VE_STEP_ENCODE_DRAIN,
    VE_STEP_ENCODE_IOMMU_FAULT, VE_STEP_ENCODE_GUARD, VE_STEP_ENCODE_RESULT_LATE,
    VE_STEP_CLOSE=40, VE_STEP_CLOSED_WORDS, VE_STEP_CLOSE_GIC, VE_STEP_CLOSE_DETACH
};
/* One mapped extent of an application region: its CPU address (the region's memory is identity-mapped, so also its
 * physical address), the device address reserved for it with an unmapped page on each side, and its whole pages. */
struct ve_buffer {uint8_t *cpu;uint64_t iova;uint32_t mapped,used;struct os_iommu_iova range;};
/* The application mapping contains requests and published answers. */
struct ve_record {
    struct ss_video_encode_job job;
    uint64_t until;
    struct ss_video_encode_done done;
    int result;
};
/* The owner keeps two prepared pictures private: the active picture and the
 * one it prepares while the encoder is running. */
enum {VE_WORK_SLOTS=2};
struct ve_slot {
    struct ss_video_encode_job job;
    struct ss_video_encode_done done;
    int result;                     /* 1 encoded, -1 refused or failed */
    unsigned prepared;              /* 0 not yet, 1 prepared, 2 refused */
    uint64_t ticket;                /* nonzero, names the loaded submission */
    uint8_t *src,*dst;
    uint32_t in_pages,out_cap;
    struct a733_jpeg_encode_job exec; /* the executor's view of the picture, set when it is prepared */
    uint64_t in_iova,out_iova,begin_ticks,prepare_ticks,until;
    uint32_t au_bytes;              /* H.264: the access unit the owner copied out */
};
/* The H.264 stream's owner state (docs/designs/video-encode.md, "The H.264 service"): the executor on the shared encoder, the
 * buffers of the library's allocation, and the position in the coded sequence. */
struct ve_h264 {
    struct a733_h264_encode_platform plat;
    struct a733_h264_encode_run run;
    struct ve_buffer scratch[8]; /* the executor's ring, two reconstruction, two auxiliary and two line buffers and the miscellaneous one */
    uint32_t width,height,stride,format,picture_bytes;
    uint8_t headers[A733_H264_ENCODE_HEADERS_MAX];
    unsigned hlen,allocated,started,ordinal;
    struct ve_slot *cur;
    uint32_t overflow;
};
/* The application's memory that holds a buffer: an extent it took with ss_memory_acquire, named by its base address. */
struct large_slot {uint64_t base,bytes;unsigned access;};
static struct os_owner owner;
static struct {
    struct os_owner_domain domain; /* the PCK600 domain 3 row and the rail token the binding is given */
    struct a733_encode_platform_config config;
    struct a733_encode_platform platform;
    struct a733_jpeg_encode_run run;
    struct ve_record *queue;
    struct ve_slot *work;
    struct ss_video_encode_stream_config stream;
    struct ve_buffer buffer[2]; /* the application's input and output regions, mapped whole: cpu, device address, bytes */
    uint64_t region[2];
    _Atomic uint64_t submitted,finished,reaped;
    atomic_uint started;
    unsigned primed;
    struct a733_jpeg_encode_job prev; /* the last picture started, once primed */
    int single;
    unsigned requested_codec;  /* producer writes it before publishing the first submission */
    unsigned codec;            /* owner latches it after acquiring that submission */
    struct ve_h264 h264;
    struct ss_video_encode_done last;
    struct gicv3_spi gic;
    uint32_t writes,drain_step,drain_value;
    unsigned attached;
    atomic_uint irq_count,stray;
    _Atomic uint64_t irq_completion; /* zero disarmed, VE_IRQ_ARMED waiting, otherwise the IRQ timestamp */
    uint64_t pck_token;
    unsigned pck_client,initialized,closed; /* closed: the encoder is closed for this power lifetime */
    RECORD(struct venc_check_record info;)
    /* The phase and the fault: the owner task writes them; the application reads the phase (submit) and the fault.
     * close_started: a close has begun since the open; a FAULT service gets one. */
    atomic_uint phase;
    unsigned close_started;
    _Atomic uint64_t fault; /* step << 32 | value of the first fault since the open */
    uint32_t fault_order;
    uint64_t submit_refusal; /* synchronous diagnostic owned by the submitting task */
    uint64_t limit;
    TaskHandle_t waiter;
} ve={.gic={GICD,VE_INTID}};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(video_encode, owner_tcb);

static uint64_t now_us(void){return os_owner_now_us();}
static uint64_t lease_now(void){uint64_t t=0;return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;}
static uint64_t owner_us(void){uint64_t t=0;return a733_pmic_now(&providers.shared.pmic,&t)==1?t:0;}
/* A job is bounded by the deadline its caller gives; with none (0) it waits for the encoder's interrupt, and a stop
 * ends that wait (media-deadline.h). */
static uint64_t bound_work_deadline(uint64_t requested){return os_media_job_deadline(requested);}
static uint64_t close_deadline(void){return os_media_close_deadline(lease_now());}
static int timely(void){uint64_t t=lease_now();return t&&t<ve.limit&&board_live(NULL);}
static int stopping(void){return os_quiesce_requested(&owner.quiesce);}
static int opening(void){return !stopping()&&timely();}
static void pause_us(uint32_t us){os_owner_sleep_us(us);}
#define VE_SITE 0x961u /* the board fault site the quiesce reports */
static uint32_t fault_step(void){return (uint32_t)(atomic_load(&ve.fault)>>32);}
static uint32_t fault_value(void){return (uint32_t)atomic_load(&ve.fault);}
static void clear_fault(void){atomic_store(&ve.fault,0);}
/* A refusal made before any write: records the step and value and leaves the phase to the caller. Returns -1. */
static int refuse(unsigned step,uint32_t value){atomic_store(&ve.fault,(uint64_t)step<<32|value);return -1;}
/* The fault record the quiesce reports: this service's site, the first fault's step and value. */
static void report(void)
{
    (void)os_quiesce_fault_at(&owner.quiesce,ve.fault_order,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|VE_SITE,
        fault_step()<<24|(fault_value()&0xffffff),SUNSTONE_CRUMB_HERE());
}
/* A failure: keeps the first fault and enters FAULT. Outside a stop the OS records it at once, which makes the service
 * unavailable (os_quiesce_fault_at). In a stop the service's close follows (stop_close), and reports the fault only if
 * the close does not return the service to CLOSED: a close that failed, or the refusal of an unit whose failure was
 * uncertain, which no close settles (a733_video_encoder_close). Returns -1. */
static int fail(unsigned step,uint32_t value)
{
    uint64_t none=0;
    (void)atomic_compare_exchange_strong(&ve.fault,&none,(uint64_t)step<<32|value);
    atomic_store(&ve.phase,VE_FAULT);
    (void)a733_fault_order_take(&ve.fault_order);
    if(!os_quiesce_stopping(&owner.quiesce))report();
    return -1;
}
/* The bound on the owner's answer to the row, as the decoder's (apps/os/video_decode.c, row_bound). */
static uint64_t row_bound(uint64_t *supply,uint64_t *verified)
{
    const unsigned w=a733_power_authority_load(&providers.shared.rails.authority);
    if(w&(A733_POWER_SUPPLY_DONE|A733_POWER_DCDC2_VERIFIED)){
        if(!*verified)*verified=a733_power_row_deadline(&providers.domains,owner_us(),ve.limit);
        return *verified;
    }
    if(!*supply)*supply=a733_power_supply_deadline(&providers.domains,ve.limit);
    return *supply;
}

/* --- the binding's native callbacks ----------------------------------------------------------------------------- */
static int op_now(void *cookie,uint64_t *out){(void)cookie;*out=lease_now();return *out?1:-1;}
static int op_spin_now(void *cookie,uint64_t *out){(void)cookie;*out=now_us();return 1;}
static int op_enter(void *cookie,uint64_t d)
{(void)cookie;return a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,d)==1?1:0;}
static int op_leave(void *cookie){(void)cookie;a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 1;}

/* --- the binding's encode callbacks (include/a733_video_encode_platform.h) ------------------------------------------ */
static int admit(void *cookie,const struct a733_encode_platform_config *c,const struct a733_jpeg_encode_job *j,
    uint64_t d,uint64_t *token)
{
    (void)cookie;(void)j;(void)d;
    if(!token||(*token&&*token!=VE_TOKEN)||c->owner!=VE_OWNER||!board_live(NULL))return -1;
    *token=VE_TOKEN;
    return 1;
}
static int h264_memory(uint64_t token,const struct a733_h264_encode_job *j);
/* Master 3 attached with the application's two regions, mapped whole once: the input read-only, the output read and write
 * (the part writes the entropy data after the CPU's header). The job's extents lie inside them. */
static int memory(void *cookie,uint64_t token,const struct a733_jpeg_encode_job *j,uint64_t d)
{
    (void)cookie;(void)d;
    const struct ve_buffer *b=ve.buffer;
    if(ve.codec==SS_VIDEO_CODEC_H264+1u)return h264_memory(token,(const struct a733_h264_encode_job *)(const void *)j);
    if(token!=VE_TOKEN||j->input_iova<b[0].iova||j->input_iova+j->input_capacity>b[0].iova+b[0].mapped||
       j->output_iova<b[1].iova||j->output_iova+j->output_capacity>b[1].iova+b[1].mapped)return -1;
    if(ve.attached)return 1;
    const struct a733_iommu_span spans[2]={
        {b[0].iova,(uintptr_t)b[0].cpu,b[0].mapped,A733_IOMMU_READ},
        {b[1].iova,(uintptr_t)b[1].cpu,b[1].mapped,A733_IOMMU_READ|A733_IOMMU_WRITE}};
    const int attached=os_iommu_attach(A733_VIDEO_ENC_MASTERS,spans,2);
    ve.attached=attached==1||attached==OS_IOMMU_ATTACH_RETAINED;
    return attached==1?1:-1;
}
/* Check master 3 after the executor acknowledges completion and reads the bit count.
 * Output cache maintenance follows before the CPU accesses the device's bytes. */
static int copied(void *cookie,uint64_t token,size_t bytes,uint64_t d)
{
    (void)cookie;(void)d;(void)bytes;
    if(token!=VE_TOKEN)return -1;
    struct a733_iommu_owner_fault f;
    const int scan=os_iommu_scan(3,&f);
    RECORD(ve.info.encode.scan=(uint32_t)scan;
        _Static_assert(sizeof(f)==sizeof(ve.info.encode.iommu_fault),"the fault words fit the record");
        memcpy(ve.info.encode.iommu_fault,&f,sizeof(f));)
    if(scan!=1){
        ve.drain_step=scan==0?VE_STEP_ENCODE_IOMMU_FAULT:VE_STEP_ENCODE_DRAIN;
        ve.drain_value=f.micro_status&0xffffffu;
        return -1;
    }
    VE_DSB();
    return 1;
}
static int logged_many(void *v,uint64_t token,const uint32_t (*pairs)[2],unsigned n,uint64_t d)
{
    const int r=SS_STACK_CALL(a733_encode_platform_jpeg_ops.write_many, a733_encode_platform_jpeg_ops()->write_many)
        (v,token,pairs,n,d);
    if(r==1)for(unsigned i=0;i<n;++i){
        RECORD(if(ve.writes<VENC_CHECK_LOG){ve.info.encode.log[ve.writes][0]=pairs[i][0];ve.info.encode.log[ve.writes][1]=pairs[i][1];})
        ++ve.writes;
    }
    return r;
}
/* The executor's write, logged: every encoder write of the picture, in order. */
static int logged_write(void *v,uint64_t token,uint32_t off,uint32_t value,uint64_t d)
{
    const int r=SS_STACK_CALL(a733_encode_platform_jpeg_ops.write, a733_encode_platform_jpeg_ops()->write)
        (v,token,off,value,d);
    if(r==1){
        RECORD(if(ve.writes<VENC_CHECK_LOG){ve.info.encode.log[ve.writes][0]=off;ve.info.encode.log[ve.writes][1]=value;})
        ++ve.writes;
    }
    return r;
}

#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
static const uintptr_t words[VENC_CHECK_WORDS]={
    [VENC_CHECK_CCU_PLL_REF]=CCU,[VENC_CHECK_RTC_OSC]=RTC+0x160,[VENC_CHECK_CCU_AHB]=CCU+0x500,
    [VENC_CHECK_CCU_NSI]=CCU+0x580,[VENC_CHECK_CCU_MBUS]=CCU+0x588,[VENC_CHECK_CCU_PLL_VE1]=CCU+0x240,
    [VENC_CHECK_CCU_PLL_VE1_P0]=CCU+0x248,[VENC_CHECK_CCU_PLL_VE1_P1]=CCU+0x24c,
    [VENC_CHECK_CCU_GATES]=CCU+0x1918,[VENC_CHECK_CCU_STATUS]=CCU+0x1998,
    [VENC_CHECK_CCU_MODULE]=CCU+0xa80,[VENC_CHECK_CCU_BGR]=CCU+0xa8c,[VENC_CHECK_CCU_AHB_GATES]=CCU+0x5c0,
    [VENC_CHECK_CCU_MBUS_GATES]=CCU+0x5e0,[VENC_CHECK_CCU_MCLK_GATES]=CCU+0x5e4,
    [VENC_CHECK_RCCU_PCK]=R_CCU+0x1ac,[VENC_CHECK_PCK_POLICY]=PCK3,[VENC_CHECK_PCK_STATUS]=PCK3+8,
    [VENC_CHECK_GICD_ENABLE]=GICD+0x100+4*(VE_INTID/32),[VENC_CHECK_GICD_PENDING]=GICD+0x200+4*(VE_INTID/32),
    [VENC_CHECK_GICD_ACTIVE]=GICD+0x300+4*(VE_INTID/32)};
/* The recorded words, read under the register lock through the binding's read allowlist; read only. */
static int read_words(uint32_t *out)
{
    if(!timely()||op_enter(NULL,ve.limit)!=1)return 0;
    unsigned ok=1;
    for(unsigned i=0;i<VENC_CHECK_WORDS&&ok;++i)ok=a733_encode_native_read(NULL,words[i],&out[i])==1;
    (void)op_leave(NULL);
    return ok;
}
#endif
static int tokens(void)
{
    while(!ve.domain.rail.id){
        enum a733_rail_result r=a733_rail_acquire(&providers.shared.rails,VE_OWNER,A733_RAIL_BIT(A733_RAIL_DCDC2),0,
            OS_NO_DEADLINE_US,&ve.domain.rail);
        if(r==A733_RAIL_BUSY&&opening()){pause_us(50);continue;}
        if(r!=A733_RAIL_READY&&r!=A733_RAIL_PENDING)return refuse(VE_STEP_RAIL,r);
    }
    for(;;){
        enum a733_rail_result r=a733_rail_poll(&providers.shared.rails,&ve.domain.rail);
        if(r==A733_RAIL_READY)break;
        if((r!=A733_RAIL_BUSY&&r!=A733_RAIL_PENDING)||!opening())return refuse(VE_STEP_RAIL,r);
        pause_us(50);
    }
    static const uint32_t fabric[3]=A733_BOARD_FABRIC,fabric_hz[3]=A733_BOARD_FABRIC_HZ;
    struct a733_encode_platform_config *c=&ve.config;
    if(!c->owner){
        *c=(struct a733_encode_platform_config){.clocks=&providers.shared.clocks,.power=&providers.shared.gpu,
            .owner=VE_OWNER,.handoff=os_boot()->generation,.module=VE_MODULE,.module_hz=VE_MODULE_HZ,
            .start=A733_VIDEO_COLD_NS_ROM,.row=&ve.domain.row};
        memcpy(c->fabric,fabric,sizeof(c->fabric));memcpy(c->fabric_hz,fabric_hz,sizeof(c->fabric_hz));
    }
    a733_clock_mask_t scopes;
    if(!a733_encode_platform_scopes(c,&scopes))return refuse(VE_STEP_CONFIG,1);
    while(!c->clock.id){
        enum a733_clock_result r=a733_clock_acquire(c->clocks,VE_OWNER,scopes,a733_encode_platform_exclusive(c),
            OS_NO_DEADLINE_US,&c->clock);
        if(r==A733_CLOCK_BUSY&&opening()){pause_us(50);continue;}
        if(r!=A733_CLOCK_OK)return refuse(VE_STEP_CLOCK,r);
    }
    while(!ve.pck_token){
        ve.pck_client=os_pck_media_client(OS_PCK_VIDEO_ENCODE);
        struct a733_gpu_power_resources ready={0};
        enum a733_gpu_resource_result r=a733_gpu_resources_acquire(c->power,ve.pck_client,
            A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,OS_NO_DEADLINE_US,&ve.pck_token,&ready);
        if(r==A733_GPU_RESOURCE_BUSY&&opening()){ve.pck_token=0;pause_us(50);continue;}
        if(r==A733_GPU_RESOURCE_FAULT)return fail(VE_STEP_PCK,r|ve.pck_client<<8);
        if(r!=A733_GPU_RESOURCE_OK){ve.pck_token=0;return refuse(VE_STEP_PCK,r|ve.pck_client<<8);}
    }
    c->power_client=ve.pck_client;
    c->pck=(struct a733_gpu_resource_lease){ve.pck_token,A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,
        A733_GPU_RESOURCE_STABLE};
    if(!ve.initialized){
        static const struct a733_encode_platform_ops platform_ops={op_now,admit,memory,copied,op_enter,op_leave,
            a733_encode_native_read,a733_encode_native_write,op_spin_now,a733_encode_native_write_batch};
        if(!a733_video_unit_native_map())return refuse(VE_STEP_CONFIG,3);
        SS_STACK_TABLE(a733_video_unit_ops.now_us, platform_ops, now_us);
        SS_STACK_TABLE(a733_video_unit_ops.enter, platform_ops, enter);
        SS_STACK_TABLE(a733_video_unit_ops.leave, platform_ops, leave);
        SS_STACK_TABLE(a733_video_unit_ops.read, platform_ops, read);
        SS_STACK_TABLE(a733_video_unit_ops.write, platform_ops, write);
        SS_STACK_TABLE(a733_video_unit_ops.spin_now_us, platform_ops, spin_now_us);
        SS_STACK_TABLE(a733_video_unit_ops.write_batch, platform_ops, write_batch);
        SS_STACK_TABLE(a733_encode_platform_ops.admit, platform_ops, admit);
        SS_STACK_TABLE(a733_encode_platform_ops.memory, platform_ops, memory);
        SS_STACK_TABLE(a733_encode_platform_ops.copied, platform_ops, copied);
        if(!a733_encode_platform_init(&ve.platform,c,&platform_ops,NULL))return refuse(VE_STEP_CONFIG,2);
        ve.initialized=1;
    }
    return 1;
}
static void copy_record(void)
{
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
    const struct a733_video_encoder *p=&ve.platform.encoder;
    struct venc_check_record *i=&ve.info;
    i->cold=p->cold;
    i->feature=p->unit.identity[0];i->identity_high=p->unit.identity[1];i->identity_low=p->unit.identity[2];
    i->version_high=(uint32_t)(p->version>>32);i->version_low=(uint32_t)p->version;
    i->cold_phase=p->cold_step;
    i->failed=p->unit.failed|p->unit.locked<<1|p->unit.uncertain<<2|p->unit.late<<3;
    i->fault_step=fault_step();i->fault_value=fault_value();
    i->measured=providers.domains.measure_transitions;
    if(a733_power_domain_state(&ve.domain.row)!=A733_POWER_ROW_PENDING)i->transition=ve.domain.row.transition;
    if(a733_power_authority_load(&providers.shared.rails.authority)&A733_POWER_DCDC2_VERIFIED){
        i->owner_started_us=providers.domains.started_at;i->owner_verified_us=providers.domains.verified_at;
    }
#endif
}
/* A fault after the first write: the service enters FAULT with the binding's failing access in the record, keeps its
 * leases and gates, and starts nothing new. Its close, from the application or the quiesce, then runs once. */
static int fault(unsigned step,uint32_t value)
{
    RECORD(const struct a733_video_unit *u=&ve.platform.encoder.unit;
        ve.info.refused_address=(uint32_t)u->last_address;ve.info.refused_word=u->last_word;)
    copy_record();
    return fail(step,value);
}
static void release_queue(void)
{
    if(ve.queue&&os_memory_held_release(ve.queue)==SS_MEMORY_OK)ve.queue=NULL;
}
static int do_open(const struct ve_call *args)
{
    ve.close_started=0;clear_fault();
    RECORD(memset(&ve.info,0,sizeof(ve.info));ve.info.magic=VENC_CHECK_INFO_MAGIC;ve.info.bytes=sizeof(ve.info);
        ve.info.requested_ticks=ss_counter_ticks();)
    ve.limit=bound_work_deadline(args->deadline);
    if(!opening()){refuse(VE_STEP_ENTRY,0);goto refused;}
    void *memory;
    if(ve.queue){
        release_queue();
        if(ve.queue){refuse(VE_STEP_ENCODE_MEMORY,args->config.outstanding);goto refused;}
    }
    if(!ve.work)ve.work=os_owner_memory(VE_WORK_SLOTS*sizeof(*ve.work),0,OS_MEMORY_CACHED);
    if(!ve.work||os_memory_held_acquire((uint64_t)args->config.outstanding*sizeof(*ve.queue),
                                       SS_MEMORY_READ|SS_MEMORY_WRITE,&memory)!=SS_MEMORY_OK){
        refuse(VE_STEP_ENCODE_MEMORY,args->config.outstanding);
        goto refused;
    }
    ve.queue=memory;
    ve.stream=args->config;
    if(!opening()){refuse(VE_STEP_ENTRY,0);goto refused;}
    if(tokens()<0)goto refused;
    RECORD(if(!read_words(ve.info.entry)){refuse(VE_STEP_ENTRY_WORDS,0);goto refused;})
    RECORD(ve.info.row_request_us=owner_us();)
    uint64_t supply_bound=0,verified_bound=0;
    for(;;){
        struct a733_video_encoder *p=&ve.platform.encoder;
        if(stopping()){
            if(a733_video_encoder_cancel(p)!=A733_VIDEO_OPEN_REFUSED)return fault(VE_STEP_COLD,p->cold_step);
            refuse(VE_STEP_ROW_TIMEOUT,p->cold_step);
            goto refused;
        }
        const int r=a733_video_encoder_open(p,ve.limit);
        const enum a733_power_row_state s=a733_power_domain_state(&ve.domain.row);
        RECORD(if(s!=A733_POWER_ROW_IDLE&&s!=A733_POWER_ROW_PENDING&&!ve.info.row_state){
            ve.info.row_state=s;ve.info.row_seen_us=owner_us();
            ve.info.authority=a733_power_authority_load(&providers.shared.rails.authority);
        })
        if(r==1)break;
        if(r==A733_VIDEO_OPEN_REFUSED){
            const unsigned step=s==A733_POWER_ROW_IDLE?VE_STEP_ENTRY:
                s==A733_POWER_ROW_PENDING&&!p->unit.failed?VE_STEP_ROW_TIMEOUT:VE_STEP_ROW;
            copy_record();refuse(step,p->cold_step|s<<8);goto refused;
        }
        if(r<0)return fault(VE_STEP_COLD,p->cold_step|s<<8);
        if(s==A733_POWER_ROW_PENDING){
            const uint64_t bound=row_bound(&supply_bound,&verified_bound),t=owner_us();
            if(t>=bound){
                copy_record();refuse(VE_STEP_ROW_TIMEOUT,p->cold_step|s<<8);
                if(a733_video_encoder_cancel(&ve.platform.encoder)!=A733_VIDEO_OPEN_REFUSED)return fault(VE_STEP_COLD,p->cold_step|s<<8);
                goto refused;
            }
            const uint64_t at=lease_now();uint64_t wait=bound-t;
            if(at>=ve.limit)wait=0;else if(ve.limit-at<wait)wait=ve.limit-at;
            (void)sunstone_deadline_wait_until(now_us()+wait);
        }else{
            pause_us(VE_BUSY_US);
        }
    }
    RECORD(ve.info.started_ticks=ss_counter_ticks();
        if(!read_words(ve.info.started))return fault(VE_STEP_STARTED_WORDS,0);)
    copy_record();
    atomic_store(&ve.phase,VE_OPEN);
    return 1;
refused:
    release_queue();
    ve.stream.outstanding=0;
    atomic_store(&ve.phase,VE_CLOSED);
    return -1;
}
/* --- the encode ----------------------------------------------------------------------------------------------------- */
#define VE_INTID_BIT (1u<<(VE_INTID%32u))
/* The application's memory at base holding bytes at offset, writable for the output. */
static const struct large_slot *region(uint64_t base,uint64_t offset,uint32_t bytes,int write,struct large_slot *l)
{
    if(!base||!os_large_extent(base,&l->base,&l->bytes,&l->access)||l->base!=base||!(l->access&SS_ACCESS_READ)||
       (write&&!(l->access&SS_ACCESS_WRITE))||!bytes)
        return NULL;
    return offset<=l->bytes&&bytes<=l->bytes-offset?l:NULL;
}
/* The device addresses of an extent: its pages mapped between two device pages that nothing maps, so that a transfer past
 * either end faults in the IOMMU instead of reaching the next memory (os_iommu_scan after the encode). */
static int map_extent(struct ve_buffer *b,uint8_t *cpu,uint32_t mapped,uint32_t used)
{
    uint64_t iova=0;
    if(os_iommu_iova(mapped,4096,&iova,&b->range,A733_VIDEO_ENC_MASTERS,VE_GUARD)!=1)return 0;
    b->cpu=cpu;b->iova=iova;b->mapped=mapped;b->used=used;
    return 1;
}
static int gic_words(uint32_t w[3])
{
    if(op_enter(NULL,ve.limit)!=1)return 0;
    unsigned ok=1;
    for(unsigned i=0;i<3&&ok;++i)ok=a733_encode_native_read(NULL,GICD+0x100u*(i+1u)+4u*(VE_INTID/32u),&w[i])==1;
    (void)op_leave(NULL);
    return ok;
}
static void encode_record(void)
{
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
    struct venc_check_encode *i=&ve.info.encode;
    const struct a733_jpeg_encode_run *r=&ve.run;
    i->state=r->state;i->index=r->index;i->status=r->status;i->jpeg_bytes=(uint32_t)r->jpeg_bytes;i->writes=ve.writes;
    if(ve.codec==SS_VIDEO_CODEC_H264+1u){i->state=ve.h264.run.state;i->index=ve.h264.run.index;i->status=ve.h264.run.status;}
    i->width=ve.prev.width;i->height=ve.prev.height;i->input_bytes=(uint32_t)ve.prev.input_bytes;
    for(unsigned k=0;k<2;++k){i->iova[k]=(uint32_t)ve.buffer[k].iova;i->mapped[k]=ve.buffer[k].mapped;}
    i->irq_count=atomic_load(&ve.irq_count);i->stray=atomic_load(&ve.stray);
    const uint64_t irq=atomic_load(&ve.irq_completion);
    i->irq_ticks=irq==VE_IRQ_ARMED?0:irq;i->seen=i->irq_ticks!=0;
#endif
}
static int encode_fault(unsigned step,uint32_t value)
{
    os_accel_event(OS_ACCEL_ENCODER, OS_ACCEL_FAULT, 0);
    encode_record();
    return fault(step,value&0xffffffu);
}
static uint32_t at(const struct a733_jpeg_encode_run *r){return (uint32_t)r->state<<16|r->index;}
static uint64_t progress(void)
{
    const struct a733_jpeg_encode_run *r=&ve.run;
    return (uint64_t)r->state<<32|r->index;
}
/* Poll the executor until it reaches state, or ends: 1 reached, -1 failed (FAULT, or past the deadline). A poll that
 * changes nothing (a busy register lock or hold) blocks 50 us. */
static int advance_to(enum a733_jpeg_encode_state state)
{
    struct a733_jpeg_encode_run *r=&ve.run;
    while(r->state!=state){
        const uint64_t before=progress();
        if(r->state==A733_JPEG_ENCODE_COPIED||a733_jpeg_encode_poll(r)<0)return -1;
        if(progress()==before){if(!timely())return -1;pause_us(50);}
    }
    return 1;
}
/* The stream (include/sunstone_video_encode.h): pictures queue, and the owner works them in order. The first goes through
 * the executor's full sequence (identity, preparation, resets, enables, programming and quantiser); each later one starts with
 * a single batch of the 7 words that differ (the addresses, the capacity and the trigger) and finishes under one hold (status,
 * acknowledgment, bit count), and the register stores are plain stores with one barrier before the trigger. While the device
 * encodes picture n the owner prepares n+1 (header, cache lines); at the interrupt it finishes n, starts n+1 at once and
 * only then does n's remaining work (the output lines, the end-of-image marker, the hash, the answer), which overlaps n+1's
 * encode. */
static struct ve_record *record_of(uint64_t n){return &ve.queue[n%ve.stream.outstanding];}
static struct ve_slot *work_of(uint64_t n){return &ve.work[n%VE_WORK_SLOTS];}
static struct ve_slot *load_work(uint64_t n)
{
    struct ve_slot *work=work_of(n);
    if(work->ticket!=n+1u){
        const struct ve_record *record=record_of(n);
        *work=(struct ve_slot){.ticket=n+1u,.job=record->job,.until=bound_work_deadline(record->until)};
    }
    return work;
}
static void fill_geometry(struct ve_slot *f){f->done.width=f->job.width;f->done.height=f->job.height;}
/* The plane addresses use the active height, but VE reads complete 16-row
 * macroblocks. Cover the last byte of luma and of the final chroma plane. */
static uint32_t input_pages(const struct ss_video_encode_job *j,uint32_t format)
{
    const uint32_t width=(j->width+15u)&~15u,rows=(j->height+15u)&~15u;
    const uint32_t pitch=j->stride>width?j->stride:width;
    const uint32_t luma=j->stride*j->height;
    const uint32_t luma_end=pitch*rows;
    const uint32_t chroma_end=format<=A733_JPEG_FORMAT_NV21?luma+pitch*(rows/2u):
        luma+luma/4u+((pitch+1u)/2u)*(rows/2u);
    const uint32_t extent=luma_end>chroma_end?luma_end:chroma_end;
    return (extent+4095u)&~4095u;
}
/* Judge and prepare the picture: its parameters against the part, its regions against the application's ledger and the
 * regions already mapped, then the CPU's header and the caches by range. 1 prepared, -1 refused (the slot says why; nothing
 * has touched the device). */
static int frame_prepare(struct ve_slot *f,unsigned seq)
{
    const struct ss_video_encode_job *j=&f->job;
    memset(&f->done,0,sizeof(f->done));
    f->done.magic=SS_VIDEO_ENCODE_DONE_MAGIC;f->done.bytes=sizeof(f->done);
    const uint64_t from=ss_counter_ticks();
    f->begin_ticks=from;
    RECORD(if(seq==0)ve.info.encode.begin_ticks=from;)
    int r;
    /* A picture outside the part's parameters is refused, never approximated. */
    const uint32_t fmt=j->format<sizeof(format_of)/sizeof(*format_of)?format_of[j->format]:0;
    const uint32_t planes=fmt?a733_jpeg_encode_input_bytes(j->width,j->height,j->stride,fmt-1u,j->quality):0;
    if(now_us()>=f->until)r=refuse(VE_STEP_ENCODE_TIMEOUT,0);
    else if(j->codec!=SS_VIDEO_CODEC_JPEG||!planes)r=refuse(VE_STEP_ENCODE_PARAMS,j->format<<24|j->quality);
    else if(j->input_bytes<planes)r=refuse(VE_STEP_ENCODE_INPUT,2);
    else if((j->input_offset&4095)||(j->output_offset&4095)||!a733_jpeg_encode_output_valid(j->output_bytes)||
            j->input_base==j->output_base)r=refuse(VE_STEP_ENCODE_OUTPUT,3);
    else{
        f->in_pages=input_pages(j,fmt-1u);
        f->out_cap=j->output_bytes;
        f->exec=(struct a733_jpeg_encode_job){NULL,planes,0,0,f->in_pages,f->out_cap,j->width,j->height,j->stride,fmt-1u,j->quality};
        struct large_slot input_memory,output_memory;
        const struct large_slot *in=region(j->input_base,j->input_offset,f->in_pages,0,&input_memory);
        const struct large_slot *out=region(j->output_base,j->output_offset,f->out_cap,1,&output_memory);
        if(!in)r=refuse(VE_STEP_ENCODE_INPUT,0);
        else if(!out)r=refuse(VE_STEP_ENCODE_OUTPUT,0);
        else if((in->base|in->bytes|out->base|out->bytes)&4095u||in->bytes>UINT32_MAX||out->bytes>UINT32_MAX||
                in->base+in->bytes>A733_IOMMU_PHYSICAL_LIMIT||
                out->base+out->bytes>A733_IOMMU_PHYSICAL_LIMIT)r=refuse(VE_STEP_ENCODE_MEMORY,2);
        else if(ve.buffer[0].cpu&&(ve.region[0]!=j->input_base||ve.region[1]!=j->output_base))
            r=refuse(VE_STEP_ENCODE_MEMORY,3); /* one pair of regions per open */
        else{
            /* The regions are mapped whole on the first picture: a ring of pictures inside them needs no further mapping. */
            if(!ve.buffer[0].cpu){
                ve.region[0]=j->input_base;ve.region[1]=j->output_base;
                if(!map_extent(&ve.buffer[0],(uint8_t *)(uintptr_t)in->base,(uint32_t)in->bytes,(uint32_t)in->bytes)||
                   !map_extent(&ve.buffer[1],(uint8_t *)(uintptr_t)out->base,(uint32_t)out->bytes,(uint32_t)out->bytes)){
                    const int released=os_iommu_release(&ve.buffer[0].range);
                    if(released==1){
                        ve.buffer[0].cpu=NULL;
                        r=refuse(VE_STEP_ENCODE_MEMORY,0);
                    }else r=fail(VE_STEP_ENCODE_MEMORY,0);
                    f->prepared=2;return r;
                }
            }
            f->src=(uint8_t *)(uintptr_t)(in->base+j->input_offset);
            f->dst=(uint8_t *)(uintptr_t)(out->base+j->output_offset);
            f->in_iova=ve.buffer[0].iova+j->input_offset;f->out_iova=ve.buffer[1].iova+j->output_offset;
            f->exec.input=f->src;f->exec.input_iova=f->in_iova;f->exec.output_iova=f->out_iova;
            /* The CPU's file header, which the part's entropy data follows, then the caches by range: the picture cleaned to
             * memory for the device to read, and every line of the output cleaned and invalidated, so that no dirty line
             * of the application's earlier writes is written back over the file. */
            a733_jpeg_encode_header_build(f->dst,j->width,j->height,j->quality);
            RECORD(const uint64_t m0=ss_counter_ticks();)
            if(!aarch64_device_cache(AARCH64_CACHE_CLEAN,(uintptr_t)f->src,f->in_pages)||
               !aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)f->dst,f->out_cap))
                r=refuse(VE_STEP_ENCODE_MEMORY,1);
            else{
                RECORD(if(seq==0)ve.info.encode.maintenance_ticks=ss_counter_ticks()-m0;)
                f->prepared=1;f->prepare_ticks=ss_counter_ticks()-from;return 1;
            }
        }
    }
    f->prepared=2;return r;
}
/* Before a picture starts: INTID 80 is neither enabled, pending nor active, and no interrupt has arrived that no picture armed. */
static int irq_precheck(void)
{
    uint32_t g[3];
    const unsigned expect=atomic_load(&ve.started);
    if(!gic_words(g))return refuse(VE_STEP_ENCODE_IRQ,0);
    if((g[0]|g[1]|g[2])&VE_INTID_BIT||atomic_load(&ve.irq_count)>expect)
        return refuse(VE_STEP_ENCODE_IRQ,(g[0]&VE_INTID_BIT?4u:0)|(g[1]&VE_INTID_BIT?1u:0)|(g[2]&VE_INTID_BIT?2u:0)|
            atomic_load(&ve.irq_count)<<8);
    return 1;
}
/* Arm INTID 80 for the trigger about to be written. */
static int irq_arm(void)
{
    atomic_store_explicit(&ve.irq_completion,VE_IRQ_ARMED,memory_order_release);
    if(!os_owner_gic_enable(&ve.gic)){atomic_store(&ve.irq_completion,0);return encode_fault(VE_STEP_ENCODE_GIC,0);}
    return 1;
}
/* The owner changes the deadline after retiring the preceding picture and
 * before any register access for the next one. Its existing device binding
 * still covers the same token and mapped buffers. */
static int begin_picture(const struct ve_slot *f)
{
    if(now_us()>=f->until)return refuse(VE_STEP_ENCODE_TIMEOUT,0);
    ve.limit=f->until;
    if(ve.platform.encoder.bound)ve.platform.encoder.unit.deadline=ve.limit;
    return irq_precheck();
}
/* Start the device on prepared picture f with INTID 80 armed: 1 started, -1 failed after a write (the service is in FAULT)
 * or refused before one. */
static int frame_start(struct ve_slot *f,unsigned seq)
{
    const uint64_t from=ss_counter_ticks();
    if(begin_picture(f)!=1)return -1;
    const struct a733_jpeg_encode_job job=f->exec;
    struct a733_jpeg_encode_run *r=&ve.run;
    if(!ve.primed){
        static struct a733_jpeg_encode_ops logged_ops;
        logged_ops=*a733_encode_platform_jpeg_ops();
        logged_ops.write=SS_STACK_BIND(a733_jpeg_encode_ops.write, logged_write);
        logged_ops.write_many=SS_STACK_BIND(a733_jpeg_encode_ops.write_many, logged_many);
        memset(r,0,sizeof(*r));ve.writes=0;ve.drain_step=0;ve.drain_value=0;
        if(!a733_jpeg_encode_begin(r,&logged_ops,&ve.platform,&job,ve.limit))return refuse(VE_STEP_ENCODE,2);
        RECORD(const uint64_t p0=ss_counter_ticks();)
        if(advance_to(A733_JPEG_ENCODE_TRIGGER)!=1)return encode_fault(VE_STEP_ENCODE_RUN,at(r));
        RECORD(ve.info.encode.program_ticks=ss_counter_ticks()-p0;)
    }
    if(irq_arm()!=1)return -1;
    RECORD(if(seq==0)ve.info.encode.armed_ticks=ss_counter_ticks();)
    const uint64_t trigger=ss_counter_ticks();
    os_accel_event(OS_ACCEL_ENCODER, OS_ACCEL_SUBMIT, 0);
    if(!ve.primed){
        if(a733_jpeg_encode_poll(r)<0||r->state!=A733_JPEG_ENCODE_WAIT)return encode_fault(VE_STEP_ENCODE_RUN,at(r));
    }else{
        uint32_t pairs[A733_JPEG_ENCODE_FRAME_PAIRS_MAX][2];
        const unsigned np=a733_jpeg_encode_frame_pairs(&ve.prev,&job,pairs);
        if(logged_many(&ve.platform,VE_TOKEN,pairs,np,ve.limit)!=1)
            return encode_fault(VE_STEP_ENCODE_RUN,0x300);
    }
    ve.prev=job;
    f->done.trigger_ticks=trigger;
    atomic_fetch_add(&ve.started,1);
    f->prepare_ticks+=ss_counter_ticks()-from;
    RECORD(if(seq==0)ve.info.encode.trigger_ticks=trigger;)
    return 1;
}
/* On return, retire an interrupt already observed, within the shutdown
 * deadline. A picture still waiting for its interrupt goes to the fault
 * close, which resets the encoder before detaching its mappings. */
static int frame_wait(struct ve_slot *f)
{
    int wait=SUNSTONE_DEADLINE_NOTIFIED;
    for(;;){
        const int returning=stopping();
        uint64_t until=f->until;
        if(returning){
            const uint64_t end=close_deadline();
            if(end<until)until=end;
        }
        uint64_t irq=atomic_load_explicit(&ve.irq_completion,memory_order_acquire);
        if(irq==VE_IRQ_ARMED){
            if(!returning&&now_us()<until&&wait!=SUNSTONE_DEADLINE_ERROR){
                wait=sunstone_deadline_wait_until(until);
                continue;
            }
            /* Disarm and IRQ publication compete on one word. A completed
             * IRQ that won before this disarm still supplies its timestamp. */
            if(atomic_compare_exchange_strong_explicit(&ve.irq_completion,&irq,0,
                memory_order_acq_rel,memory_order_acquire))break;
        }
        if(!irq||irq>=sunstone_deadline_counter(until))break;
        f->done.irq_ticks=irq;

        /* Retire the device even when the owner woke after the result
         * deadline. The result still has to publish before that deadline. */
        const uint64_t retire=close_deadline();
        if(now_us()>=retire)break;
        f->until=until;
        ve.limit=ve.platform.encoder.unit.deadline=retire;
        if(ve.codec==SS_VIDEO_CODEC_H264+1u)ve.h264.run.deadline=retire;
        else ve.run.deadline=retire;
        return 1;
    }
    return encode_fault(VE_STEP_ENCODE_TIMEOUT,0);
}
/* After the interrupt: the status, its acknowledgment, the bit count and the fault scan. 1 finished; fills the slot's bytes
 * and status. */
static int frame_finish(struct ve_slot *f,unsigned seq,uint32_t *bytes)
{
    struct a733_jpeg_encode_run *r=&ve.run;
    if(!ve.primed){
        if(a733_jpeg_encode_poll(r)<0||r->state!=A733_JPEG_ENCODE_ACK)return encode_fault(VE_STEP_ENCODE_STATUS,r->status);
        if(advance_to(A733_JPEG_ENCODE_COPIED)!=1)
            return encode_fault(ve.drain_step?ve.drain_step:VE_STEP_ENCODE_RUN,ve.drain_step?ve.drain_value:at(r));
        *bytes=(uint32_t)r->jpeg_bytes;f->done.status=r->status;
        RECORD(ve.info.encode.finish_ticks=ss_counter_ticks();ve.info.encode.bits=r->bits;
            if(!gic_words(ve.info.encode.gic))return encode_fault(VE_STEP_ENCODE_GIC,0x100);)
        ve.primed=1;
    }else{
        uint32_t status=0,bits=0;
        if(SS_STACK_CALL(a733_encode_platform_jpeg_ops.finish, a733_encode_platform_jpeg_ops()->finish)
            (&ve.platform,VE_TOKEN,&status,&bits,ve.limit)!=1)
            return encode_fault(VE_STEP_ENCODE_STATUS,status);
        if(copied(NULL,VE_TOKEN,0,ve.limit)!=1)
            return encode_fault(ve.drain_step?ve.drain_step:VE_STEP_ENCODE_DRAIN,ve.drain_value);
        const size_t n=a733_jpeg_encode_file_bytes(bits,f->out_cap);
        if(!n)return encode_fault(VE_STEP_ENCODE_STATUS,bits);
        *bytes=(uint32_t)n;f->done.status=status;
    }
    os_accel_event(OS_ACCEL_ENCODER, OS_ACCEL_COMPLETE, 0);
    (void)seq;
    return 1;
}
/* Picture f's remaining work, after the next one has started: the output's stale lines dropped by range, the end-of-image
 * marker, the hash and the answer. */
static void frame_publish(struct ve_slot *f,unsigned seq,uint32_t n,uint64_t finish_from)
{
    int ok=n<=f->out_cap&&aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)f->dst,((size_t)n+4095u)&~(size_t)4095u);
    if(!ok){f->result=refuse(VE_STEP_ENCODE_SMALL,n);return;}
    f->dst[n-2]=0xff;f->dst[n-1]=0xd9;
    if(f->job.flags&SS_VIDEO_ENCODE_HASH)storage_digest_bytes(f->dst,n,f->done.sha256);
    if(now_us()>=f->until){f->result=refuse(VE_STEP_ENCODE_RESULT_LATE,0);return;}
    fill_geometry(f);f->done.output_bytes=n;f->done.done_ticks=ss_counter_ticks();
    f->done.sequence=seq;f->done.submit_ticks=f->begin_ticks;
    f->done.busy_ticks=f->prepare_ticks+(f->done.done_ticks-finish_from);
    f->result=1;
    RECORD(if(seq==0){ve.info.encode.output_bytes=n;ve.info.encode.done_ticks=f->done.done_ticks;
        ve.info.encode.jpeg_bytes=n;memcpy(ve.info.encode.output_sha256,f->done.sha256,32);encode_record();})
}
static void frame_done(uint64_t n,int result)
{
    struct ve_record *record=record_of(n);
    const struct ve_slot *work=work_of(n);
    record->done=work->ticket==n+1u?work->done:(struct ss_video_encode_done){0};
    record->done.sequence=(uint32_t)n;
    record->result=result;
    atomic_store_explicit(&ve.finished,n+1,memory_order_release);
    os_application_wake_task(ve.waiter);
}
/* Everything not yet finished fails: the service faulted. */
static void fail_rest(void)
{
    for(uint64_t k=atomic_load(&ve.finished);k<atomic_load(&ve.submitted);++k)frame_done(k,-1);
}
/* --- the H.264 stream (docs/designs/video-encode.md, "The H.264 service") ---------------------------------------------------
 * One coded sequence is an IDR picture and up to 29 predicted ones, which the executor (drivers/video/a733_video_h264_encode.c)
 * runs on the service's own encoder, through the binding's attach. The device writes the entropy data into a ring of the
 * owner's memory; the owner copies each access unit into the application's output region once the picture is complete. The
 * reconstructions and the ring are the owner's, sized from the stream's first picture: a stream keeps one picture size for the
 * open, which the part's reconstruction buffers fix. */
static int h264_memory(uint64_t token,const struct a733_h264_encode_job *j)
{
    const struct ve_h264 *h=&ve.h264;
    const struct ve_buffer *in=&ve.buffer[0];
    if(token!=VE_TOKEN||!h->allocated)return -1;
    for(unsigned i=A733_H264_ENCODE_INPUT0;i<=A733_H264_ENCODE_INPUT1;++i)
        if(j->buffers[i].iova<in->iova||j->buffers[i].iova+j->buffers[i].bytes>in->iova+in->mapped)return -1;
    for(unsigned i=0;i<8;++i)if(j->buffers[A733_H264_ENCODE_RING+i].iova!=h->scratch[i].iova)return -1;
    if(ve.attached)return 1;
    struct a733_iommu_span spans[9];
    spans[0]=(struct a733_iommu_span){in->iova,(uintptr_t)in->cpu,in->mapped,A733_IOMMU_READ};
    for(unsigned i=0;i<8;++i)
        spans[1+i]=(struct a733_iommu_span){h->scratch[i].iova,(uintptr_t)h->scratch[i].cpu,h->scratch[i].mapped,
            A733_IOMMU_READ|A733_IOMMU_WRITE};
    const int attached=os_iommu_attach(A733_VIDEO_ENC_MASTERS,spans,9);
    ve.attached=attached==1||attached==OS_IOMMU_ATTACH_RETAINED;
    return attached==1?1:-1;
}
/* The buffers of the library's allocation, each between two unmapped device pages. Memory comes from the ledger once and
 * stays with the owner until the OS stops, as the decoder's does. The ring is cached memory with its lines maintained by range;
 * everything else only the device touches. */
static int h264_scratch(const struct a733_h264_encode_sizes *z,uint32_t picture_bytes)
{
    /* This owner copies the complete access unit before the next picture starts. */
    const uint32_t need[8]={picture_bytes,z->recon,z->recon,z->aux,z->aux,z->line,z->line,z->misc};
    for(unsigned i=0;i<8;++i){
        const uint32_t mapped=(need[i]+4095u)&~4095u;
        const uint64_t bytes=(uint64_t)mapped+2u*VE_GUARD;
        uint8_t *a=os_owner_memory_below(bytes,4096,i?OS_MEMORY_DEVICE:OS_MEMORY_CACHED,A733_IOMMU_PHYSICAL_LIMIT);
        if(!a)return (int)(0x10u+i);
        ve.h264.scratch[i].cpu=a+VE_GUARD; /* refuse_scratch returns it */
        if(!map_extent(&ve.h264.scratch[i],a+VE_GUARD,mapped,need[i]))return (int)(0x10u+i);
    }
    /* The ledger zeroed the ring through the cache: no dirty line of it may be written back over the device's data. */
    if(!aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)ve.h264.scratch[0].cpu,ve.h264.scratch[0].mapped))return 0x30;
    return 0;
}
static int refuse_scratch(unsigned step)
{
    int released=1;
    for(unsigned i=0;i<8;++i){
        struct ve_buffer *b=&ve.h264.scratch[i];
        if(os_iommu_release(&b->range)!=1||(b->cpu&&!os_owner_private_memory_release(b->cpu-VE_GUARD)))released=0;
        else b->cpu=NULL;
    }
    return released?refuse(VE_STEP_ENCODE_MEMORY,step):fail(VE_STEP_ENCODE_MEMORY,step);
}
/* The slice header's first bytes, written by the CPU ahead of the device's entropy data. */
static int h264_prime(void *cookie,uint64_t token,unsigned ordinal,size_t cursor,uint64_t d)
{
    (void)cookie;(void)d;
    uint8_t prefix[10];
    const size_t n=a733_h264_encode_prefix(ordinal,prefix);
    if(token!=VE_TOKEN||!n||cursor+n>ve.h264.scratch[0].mapped)return -1;
    /* The device's rate table, as the library writes it before every picture. */
    a733_h264_encode_misc(ve.h264.height,ve.h264.scratch[7].cpu,ve.h264.scratch[7].used);
    VE_DSB();
    uint8_t *ring=ve.h264.scratch[0].cpu;
    memcpy(ring+cursor,prefix,n);
    return aarch64_device_cache(AARCH64_CACHE_CLEAN,((uintptr_t)(ring+cursor))&~(uintptr_t)4095,4096)?1:-1;
}
/* The picture is complete (the executor read the bit count after the acknowledgment): the fault scan, then the ring's range
 * dropped from the cache and copied, behind the parameter sets of an IDR picture, into the output. A file that does not fit the
 * output is not copied; the picture is refused when it is published, and the stream carries on. */
static int h264_copied(void *cookie,uint64_t token,unsigned ordinal,size_t first,size_t end,uint64_t d)
{
    struct ve_slot *f=ve.h264.cur;
    if(token!=VE_TOKEN||!f||first>=end)return -1;
    if(copied(cookie,token,0,d)!=1)return -1;
    const uint32_t hl=ordinal?0u:ve.h264.hlen;
    const size_t n=end-first;
    if(hl+n>f->out_cap){ve.h264.overflow=(uint32_t)(hl+n);return 1;}
    const uintptr_t at=(uintptr_t)(ve.h264.scratch[0].cpu+first);
    const size_t span=((at&4095u)+n+4095u)&~(size_t)4095u;
    if(!aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,at&~(uintptr_t)4095,span))return -1;
    memcpy(f->dst,ve.h264.headers,hl);
    memcpy(f->dst+hl,(const void *)at,n);
    f->au_bytes=(uint32_t)(hl+n);
    return 1;
}
static int h264_prepare(struct ve_slot *f,unsigned seq)
{
    struct ve_h264 *h=&ve.h264;
    const struct ss_video_encode_job *j=&f->job;
    memset(&f->done,0,sizeof(f->done));
    f->done.magic=SS_VIDEO_ENCODE_DONE_MAGIC;f->done.bytes=sizeof(f->done);
    const uint64_t from=ss_counter_ticks();
    f->begin_ticks=from;
    int r;
    struct a733_h264_encode_sizes z;
    const uint32_t fmt=j->format<sizeof(format_of)/sizeof(*format_of)?format_of[j->format]:0;
    if(now_us()>=f->until)r=refuse(VE_STEP_ENCODE_TIMEOUT,0);
    else if(j->codec!=SS_VIDEO_CODEC_H264||!fmt||!a733_h264_encode_sizes(j->width,j->height,j->stride,fmt-1u,&z)||j->quality||(j->flags&~(SS_VIDEO_ENCODE_HASH|SS_VIDEO_ENCODE_KEY)))
        r=refuse(VE_STEP_ENCODE_PARAMS,j->format<<24|j->width);
    else if(h->allocated&&(j->width!=h->width||j->height!=h->height||j->stride!=h->stride||fmt-1u!=h->format))
        r=refuse(VE_STEP_ENCODE_PARAMS,0x100u|j->width); /* one picture size per open */
    else if(j->input_bytes<z.input)r=refuse(VE_STEP_ENCODE_INPUT,2);
    else if((j->input_offset&4095)||(j->output_offset&4095)||(j->output_bytes&4095)||!j->output_bytes||j->input_base==j->output_base)
        r=refuse(VE_STEP_ENCODE_OUTPUT,3);
    else{
        f->in_pages=input_pages(j,fmt-1u);
        f->out_cap=j->output_bytes;
        struct large_slot input_memory,output_memory;
        const struct large_slot *in=region(j->input_base,j->input_offset,f->in_pages,0,&input_memory);
        const struct large_slot *out=region(j->output_base,j->output_offset,f->out_cap,1,&output_memory);
        if(!in)r=refuse(VE_STEP_ENCODE_INPUT,0);
        else if(!out||j->output_bytes>A733_H264_ENCODE_MAX_RING_BYTES||
                (ve.stream.h264_picture_bytes&&j->output_bytes>ve.stream.h264_picture_bytes))
            r=refuse(VE_STEP_ENCODE_OUTPUT,j->output_bytes);
        else if((in->base|in->bytes|out->base|out->bytes)&4095u||in->bytes>UINT32_MAX||
                in->base+in->bytes>A733_IOMMU_PHYSICAL_LIMIT||
                out->base+out->bytes>A733_IOMMU_PHYSICAL_LIMIT)r=refuse(VE_STEP_ENCODE_MEMORY,2);
        else if(ve.buffer[0].cpu&&(ve.region[0]!=j->input_base||ve.region[1]!=j->output_base))
            r=refuse(VE_STEP_ENCODE_MEMORY,3);
        else{
            if(!ve.buffer[0].cpu){
                ve.region[0]=j->input_base;ve.region[1]=j->output_base;
                if(!map_extent(&ve.buffer[0],(uint8_t *)(uintptr_t)in->base,(uint32_t)in->bytes,(uint32_t)in->bytes)){
                    ve.buffer[0].cpu=NULL;
                    r=refuse(VE_STEP_ENCODE_MEMORY,0);f->prepared=2;return r;
                }
            }
            if(!h->allocated){
                uint32_t picture_bytes=ve.stream.h264_picture_bytes;
                if(!picture_bytes)
                    picture_bytes=out->bytes>A733_H264_ENCODE_MAX_RING_BYTES?A733_H264_ENCODE_MAX_RING_BYTES:(uint32_t)out->bytes;
                const int e=h264_scratch(&z,picture_bytes);
                if(e){
                    r=refuse_scratch((uint32_t)e);f->prepared=2;return r;
                }
                h->picture_bytes=picture_bytes;h->width=j->width;h->height=j->height;h->stride=j->stride;h->format=fmt-1u;
                h->hlen=(unsigned)a733_h264_encode_headers(j->width,j->height,h->headers);
                static const struct a733_h264_encode_platform_ops ops={0,0,0,h264_prime,h264_copied,0,0,0,0};
                SS_STACK_TABLE(a733_h264_encode_platform_ops.prime, ops, prime);
                SS_STACK_TABLE(a733_h264_encode_platform_ops.copied, ops, copied);
                if(!h->hlen||!a733_h264_encode_platform_attach(&h->plat,&ve.platform.encoder,&ops,NULL)){
                    r=refuse_scratch(0x20);f->prepared=2;return r;
                }
                h->allocated=1;
            }
            f->src=(uint8_t *)(uintptr_t)(in->base+j->input_offset);
            f->dst=(uint8_t *)(uintptr_t)(out->base+j->output_offset);
            f->in_iova=ve.buffer[0].iova+j->input_offset;f->out_iova=0;
            if(!aarch64_device_cache(AARCH64_CACHE_CLEAN,(uintptr_t)f->src,f->in_pages))r=refuse(VE_STEP_ENCODE_MEMORY,1);
            else{f->prepared=1;f->prepare_ticks=ss_counter_ticks()-from;return 1;}
        }
    }
    (void)seq;
    f->prepared=2;return r;
}
static uint32_t h264_at(void){return (uint32_t)ve.h264.run.state<<16|ve.h264.run.index;}
/* Poll the executor to state; a poll that changes nothing (a busy lock, or the part's header-ready bit not yet set) blocks 10 us. */
static int h264_advance_to(enum a733_h264_encode_state state)
{
    struct a733_h264_encode_run *r=&ve.h264.run;
    while(r->state!=state){
        const uint64_t before=(uint64_t)r->state<<32|r->index;
        if(r->state==A733_H264_ENCODE_COPIED||a733_h264_encode_poll(r)<0)return -1;
        if(((uint64_t)r->state<<32|r->index)==before){if(!timely())return -1;pause_us(10);}
    }
    return 1;
}
/* Start picture f: the coded sequence's first picture runs the executor from its acquisition, a later one from its prime; both
 * end at the trigger, which is written once INTID 80 is armed. */
static int h264_start(struct ve_slot *f)
{
    struct ve_h264 *h=&ve.h264;
    const uint64_t from=ss_counter_ticks();
    if(begin_picture(f)!=1)return -1;
    h->cur=f;h->overflow=0;f->au_bytes=0;
    if(!h->started||(f->job.flags&SS_VIDEO_ENCODE_KEY)||h->ordinal+1u>=A733_H264_ENCODE_GOP_FRAMES){
        struct a733_h264_encode_job job={.input={f->src,f->src},.frames=A733_H264_ENCODE_GOP_FRAMES,.width=h->width,
            .height=h->height,.stride=h->stride,.format=h->format,.picture_bytes=h->picture_bytes};
        job.buffers[A733_H264_ENCODE_INPUT0]=job.buffers[A733_H264_ENCODE_INPUT1]=
            (struct a733_h264_encode_span){f->in_iova,f->in_pages};
        for(unsigned i=0;i<8;++i)
            job.buffers[A733_H264_ENCODE_RING+i]=(struct a733_h264_encode_span){h->scratch[i].iova,h->scratch[i].mapped};
        memset(&h->run,0,sizeof(h->run));ve.writes=0;ve.drain_step=0;ve.drain_value=0;
        if(!a733_h264_encode_begin(&h->run,a733_encode_platform_h264_ops(),&h->plat,&job,ve.limit))return refuse(VE_STEP_ENCODE,2);
        /* The encoder was bound to this owner by the first sequence (and by the open): a later sequence names the same token. */
        h->run.token=VE_TOKEN;
        h->ordinal=0;h->started=1;
    }else{
        h->run.deadline=ve.limit;
        if(!a733_h264_encode_next(&h->run,f->in_iova))return refuse(VE_STEP_ENCODE,3);
        ++h->ordinal;
    }
    if(h264_advance_to(A733_H264_ENCODE_TRIGGER)!=1)return encode_fault(VE_STEP_ENCODE_RUN,h264_at());
    if(irq_arm()!=1)return -1;
    const uint64_t trigger=ss_counter_ticks();
    os_accel_event(OS_ACCEL_ENCODER, OS_ACCEL_SUBMIT, 0);
    if(a733_h264_encode_poll(&h->run)<0||h->run.state!=A733_H264_ENCODE_WAIT)return encode_fault(VE_STEP_ENCODE_RUN,h264_at());
    f->done.trigger_ticks=trigger;
    atomic_fetch_add(&ve.started,1);
    f->prepare_ticks+=ss_counter_ticks()-from;
    return 1;
}
static int h264_finish(struct ve_slot *f)
{
    struct a733_h264_encode_run *r=&ve.h264.run;
    if(h264_advance_to(A733_H264_ENCODE_COPIED)!=1)
        return encode_fault(ve.drain_step?ve.drain_step:VE_STEP_ENCODE_STATUS,ve.drain_step?ve.drain_value:h264_at());
    f->done.status=r->status;
    /* Acknowledge the completion, so that the interrupt line is quiet before the next picture's check: write the status
     * nibble back and require it clear. The executor leaves the clearing to the next picture's own sequence, after that check. */
    const struct a733_h264_encode_ops *o=a733_encode_platform_h264_ops();
    uint32_t after=0;
    if(SS_STACK_CALL(a733_h264_encode_ops.write, o->write)(&ve.h264.plat,VE_TOKEN,0xb1c,r->status&15u,ve.limit)!=1||
       SS_STACK_CALL(a733_h264_encode_ops.read, o->read)(&ve.h264.plat,VE_TOKEN,0xb1c,&after,ve.limit)!=1||(after&15u))
        return encode_fault(VE_STEP_ENCODE_STATUS,after);
    os_accel_event(OS_ACCEL_ENCODER, OS_ACCEL_COMPLETE, 0);
    return 1;
}
static void h264_publish(struct ve_slot *f,unsigned seq,uint64_t finish_from)
{
    if(ve.h264.overflow){f->result=refuse(VE_STEP_ENCODE_SMALL,ve.h264.overflow);return;}
    if(f->job.flags&SS_VIDEO_ENCODE_HASH)storage_digest_bytes(f->dst,f->au_bytes,f->done.sha256);
    if(now_us()>=f->until){f->result=refuse(VE_STEP_ENCODE_RESULT_LATE,0);return;}
    fill_geometry(f);f->done.output_bytes=f->au_bytes;f->done.done_ticks=ss_counter_ticks();
    f->done.sequence=seq;f->done.submit_ticks=f->begin_ticks;
    f->done.flags=ve.h264.ordinal?0u:SS_VIDEO_ENCODE_DONE_KEY;
    f->done.busy_ticks=f->prepare_ticks+(f->done.done_ticks-finish_from);
    f->result=1;
    RECORD(encode_record();)
}
/* One picture, from its preparation to its answer: 1 to go on, 0 when the service faulted. The device encodes it alone: the
 * ring is copied out before the next picture starts. A picture the caller does not get ends its sequence: the next one is an
 * IDR, because a predicted picture would refer to the missing one. */
static int h264_one(uint64_t n)
{
    struct ve_slot *f=load_work(n);
    clear_fault();
    if(!f->prepared)(void)h264_prepare(f,n);
    if(f->prepared!=1){f->done.sequence=n;frame_done(n,-1);return 1;}
    if(h264_start(f)!=1){
        if(atomic_load(&ve.phase)==VE_OPEN){ve.h264.started=0;frame_done(n,-1);return 1;}
        fail_rest();return 0;
    }
    if(frame_wait(f)!=1){fail_rest();return 0;}
    const uint64_t finish_from=ss_counter_ticks();
    if(h264_finish(f)!=1){fail_rest();return 0;}
    h264_publish(f,n,finish_from);
    if(f->result!=1)ve.h264.started=0;
    frame_done(n,f->result);
    return 1;
}
static void h264_stream_run(void)
{
    while(atomic_load(&ve.phase)==VE_OPEN&&!stopping()){
        const uint64_t n=atomic_load_explicit(&ve.finished,memory_order_relaxed);
        if(n>=atomic_load_explicit(&ve.submitted,memory_order_acquire))return;
        if(!h264_one(n))return;
    }
}
/* The next JPEG header and cache maintenance must stay outside the current
 * picture's output span while the device can still write to it. */
static int jpeg_lookahead(const struct ve_slot *current,const struct ss_video_encode_job *next)
{
    if(current->job.output_base!=next->output_base)return 1;
    const uint64_t a=current->job.output_offset,b=next->output_offset;
    return a<=b?b-a>=current->out_cap:a-b>=next->output_bytes;
}
/* Work the queue until it is empty or the service faults. */
static void stream_run(void)
{
    if(atomic_load_explicit(&ve.finished,memory_order_relaxed)>=atomic_load_explicit(&ve.submitted,memory_order_acquire))return;
    if(!ve.codec)ve.codec=ve.requested_codec;
    if(ve.codec==SS_VIDEO_CODEC_H264+1u){h264_stream_run();return;}
    uint64_t n=0;
    unsigned inflight=0;
    struct ve_slot *f=NULL;
    while(atomic_load(&ve.phase)==VE_OPEN&&(inflight||!stopping())){
        if(!inflight){
            n=atomic_load_explicit(&ve.finished,memory_order_relaxed);
            if(n>=atomic_load_explicit(&ve.submitted,memory_order_acquire))return;
            f=load_work(n);
            clear_fault();
            if(!f->prepared)(void)frame_prepare(f,n);
            if(f->prepared!=1){f->done.sequence=n;frame_done(n,-1);continue;}
            if(frame_start(f,n)!=1){
                if(atomic_load(&ve.phase)==VE_OPEN){frame_done(n,-1);continue;}
                fail_rest();return;
            }
            inflight=1;
        }
        /* The device encodes picture n: prepare the next while it does. */
        struct ve_slot *g=NULL;
        const uint64_t m=n+1;
        if(!stopping()&&m<atomic_load_explicit(&ve.submitted,memory_order_acquire)){
            g=load_work(m);
            if(!g->prepared&&jpeg_lookahead(f,&g->job))(void)frame_prepare(g,m);
        }
        if(frame_wait(f)!=1){fail_rest();return;}
        const uint64_t finish_from=ss_counter_ticks();
        uint32_t bytes=0;
        if(frame_finish(f,n,&bytes)!=1){fail_rest();return;}
        unsigned chained=0;
        if(g&&g->prepared==1&&!stopping()){
            if(frame_start(g,m)!=1){
                frame_publish(f,n,bytes,finish_from);frame_done(n,f->result);
                if(atomic_load(&ve.phase)==VE_OPEN){g->done.sequence=m;frame_done(m,-1);inflight=0;continue;}
                fail_rest();return;
            }
            chained=1;
        }
        frame_publish(f,n,bytes,finish_from);frame_done(n,f->result);
        if(chained){n=m;f=g;}else inflight=0;
    }
    if(atomic_load(&ve.phase)!=VE_OPEN&&inflight)fail_rest();
}
/* The close of an open service, and the one close of a FAULT service (docs/designs/failure-return-audit.md, "A faulted
 * device service closes before it reports"): INTID 80 masked and observed masked, then the binding's vendor order,
 * module gate, bus gate, reset, then PLL_VE1, each write read back. The master is detached, which returns it to
 * bypass, only while the encoder cannot run: before the binding's close after an encode that finished, after it (reset
 * asserted) when a fault may have left the encoder running. */
static int do_close(void)
{
    const unsigned faulted=atomic_load(&ve.phase)==VE_FAULT;
    ve.close_started=1;
    ve.limit=close_deadline();
    RECORD(const uint32_t at_fault=ve.info.failed;)
    atomic_store(&ve.irq_completion,0);
    if(!os_owner_gic_disable(&ve.gic)){copy_record();return fail(VE_STEP_CLOSE_GIC,0);}
    const unsigned drained=!faulted&&(ve.codec==SS_VIDEO_CODEC_H264+1u?ve.h264.run.state==A733_H264_ENCODE_COPIED:
        ve.run.state==A733_JPEG_ENCODE_COPIED);
    if(ve.attached&&drained){
        if(os_iommu_detach(A733_VIDEO_ENC_MASTERS)!=1){copy_record();return fail(VE_STEP_CLOSE_DETACH,0);}
        ve.attached=0;
    }
    for(;;){
        const int r=a733_video_encoder_close(&ve.platform.encoder,ve.limit,faulted);
        if(r==1)break;
        if(r<0||!timely()){
            copy_record();RECORD(if(faulted)ve.info.failed=at_fault;)
            return fail(VE_STEP_CLOSE,(uint32_t)r);
        }
        if(faulted)pause_us(VE_BUSY_US);
    }
    unsigned reserved=ve.buffer[0].range.masters|ve.buffer[1].range.masters;
    for(unsigned i=0;i<8;++i)reserved|=ve.h264.scratch[i].range.masters;
    if(ve.attached||reserved){
        if(os_iommu_detach(A733_VIDEO_ENC_MASTERS)!=1){copy_record();RECORD(if(faulted)ve.info.failed=at_fault;)
            return fail(VE_STEP_CLOSE_DETACH,1);}
        ve.attached=0;
    }
    RECORD(ve.info.fault_closed=faulted;
        if(!read_words(ve.info.closed)){copy_record();return fail(VE_STEP_CLOSED_WORDS,0);}
        ve.info.closed_ticks=ss_counter_ticks();)
    copy_record();
    RECORD(if(faulted)ve.info.failed=at_fault;)
    ve.closed=1;
    if(!stopping()&&
       atomic_load_explicit(&ve.reaped,memory_order_acquire)==atomic_load(&ve.submitted))release_queue();
    atomic_store(&ve.phase,VE_CLOSED);
    return faulted?-1:1;
}
/* An open service, or a FAULT one whose close has not started. */
static int closable(void)
{
    const unsigned phase=atomic_load(&ve.phase);
    return phase==VE_OPEN||(phase==VE_FAULT&&!ve.close_started);
}
/* A FAULT service outside a stop: unavailable, and its close puts the encoder in reset with its clocks gated. */
static void contain(void)
{
    if(atomic_load(&ve.phase)==VE_FAULT&&!ve.close_started&&!os_quiesce_stopping(&owner.quiesce))(void)do_close();
}
static int same_stream(struct ss_video_encode_stream_config a,struct ss_video_encode_stream_config b)
{return a.outstanding==b.outstanding&&a.h264_picture_bytes==b.h264_picture_bytes;}
static int dispatch(unsigned call,void *arg)
{
    const struct ve_call *c=arg;
    const unsigned phase=atomic_load(&ve.phase);
    int r=-1;
    if(call==CALL_OPEN){
        if(phase==VE_CLOSED&&!ve.closed)r=do_open(c);
        else if(phase==VE_OPEN&&same_stream(c->config,ve.stream))r=1;
    }
    else if(call==CALL_CLOSE)r=closable()?do_close():phase==VE_CLOSED?1:-1;
    contain();
    return r;
}
/* A stop: an open service, or a FAULT one that has not closed, closes once. The stop is DONE when the close returned the
 * service to CLOSED, otherwise it is the fault of site 0x961 (apps/os/quiesce.h). */
static int stop_close(void)
{
    if(closable())(void)do_close();
    if(atomic_load(&ve.phase)==VE_CLOSED)return 1;
    report();
    return 0;
}
/* The owner serves calls as OS_OWNER_SERVE does (apps/os/device-owner.h), and between them works the stream's queue. */
static void os_video_encode_task(void *unused)
{
    (void)unused;
    if(sunstone_deadline_register()!=1)for(;;)vTaskSuspend(NULL);
    for(;;){
        const int stop=os_quiesce_requested(&owner.quiesce);
        if(stop&&os_quiesce_result(&owner.quiesce)==OS_QUIESCE_PENDING){os_owner_closed(&owner,stop_close());continue;}
        struct os_owner_call *const call=os_owner_take(&owner);
        if(call){
            os_owner_finish(call,stop?-1:dispatch(os_owner_call_op(call),os_owner_call_arg(call)));
            continue;
        }
        stream_run();
        contain();
        (void)sunstone_deadline_wait_until(OS_NO_DEADLINE_US);
    }
}

/* INTID 80 (VideoEngineInterupt, cedar_ve.c, for the ve2 node): this handler touches no encoder register, which the
 * owner accesses only under the platform register lock: it masks the line at the distributor and notifies the owner,
 * whose executor then reads the status and acknowledges it. An interrupt with no encode armed is counted apart. */
void os_video_encode_irq(void)
{
    (void)gicv3_spi_mask(&ve.gic);
    atomic_fetch_add_explicit(&ve.irq_count,1,memory_order_relaxed);
    uint64_t expected=VE_IRQ_ARMED;
    if(atomic_compare_exchange_strong_explicit(&ve.irq_completion,&expected,ss_counter_ticks(),
        memory_order_release,memory_order_relaxed))
        os_accel_event(OS_ACCEL_ENCODER, OS_ACCEL_SIGNAL, 0);
    else atomic_fetch_add_explicit(&ve.stray,1,memory_order_relaxed);
    os_owner_notify_from_isr(&owner);
}

int os_video_encode_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
int os_video_encode_start(void)
{
    /* The owner task exists from boot and sleeps until a call: the encoder's domain, clocks and interrupt come up in
     * the application's open and go down in its close. */
    os_accel_event(OS_ACCEL_ENCODER, OS_ACCEL_ADMIT, 0);
    if(!os_owner_register(&owner,OS_QUIESCE_VIDEO_ENCODE,OS_SERVICE_VIDEO_ENCODE))return 0;
    if(!os_owner_domain_register(&ve.domain,&owner,3,VE_OWNER))return 0;
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
    /* The first board stage (docs/power-domains.md, "A transition record sizes the 50 us spin"): the owner reads status
     * back to back from each command to its target or the 10,000 us bound. */
    if(!a733_power_domains_measure_transitions(&providers.domains))return 0;
#endif
    owner.task=os_guarded_task_create_affinity(os_video_encode_task,"os-video-encode",2048,
        NULL,VE_PRIORITY, &owner_tcb,a733_rt_driver_affinity(VE_CPU));
    return owner.task!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static int serving(void){return owner.task!=NULL;}
/* Open and close block until the owner has run them. */
static int call(unsigned op,struct ss_video_encode_stream_config config,uint64_t deadline_us)
{
    if(!serving())return -1;
    ve.submit_refusal=0;
    /* A service a fault made unavailable refuses the open: no device. */
    if(op==CALL_OPEN&&os_service_open(OS_SERVICE_VIDEO_ENCODE)<0)return -1;
    struct ve_call c={.config=config,.deadline=deadline_us};
    const int r=os_owner_call(&owner,op,&c);
    if(op==CALL_OPEN&&r==1)os_service_ready(OS_SERVICE_VIDEO_ENCODE);
    return r;
}
int ss_video_encode_caps(struct ss_video_encode_caps *out)
{
    if(!serving()||!out)return -1;
    *out=(struct ss_video_encode_caps){.formats=1u<<SS_VIDEO_FORMAT_NV12|1u<<SS_VIDEO_FORMAT_NV21|1u<<SS_VIDEO_FORMAT_I420|
        1u<<SS_VIDEO_FORMAT_YV12,.width_min=1,.width_max=A733_JPEG_ENCODE_MAX_SIDE,.height_min=1,.height_max=A733_JPEG_ENCODE_MAX_SIDE,
        .quality_min=A733_JPEG_ENCODE_QUALITY_MIN,.quality_max=A733_JPEG_ENCODE_QUALITY_MAX,
        .max_output_bytes=A733_JPEG_ENCODE_MAX_CAPACITY,.max_stride=A733_JPEG_ENCODE_MAX_SIDE,.max_pixels=A733_JPEG_ENCODE_MAX_PIXELS,
        .codecs=1u<<SS_VIDEO_CODEC_JPEG|1u<<SS_VIDEO_CODEC_H264,.h264_width_min=A733_H264_ENCODE_MIN_WIDTH,
        .h264_height_min=A733_H264_ENCODE_MIN_HEIGHT,.h264_max_macroblocks=A733_H264_ENCODE_MAX_MACROBLOCKS};
    return 1;
}
int ss_video_encode_open_stream_until(const struct ss_video_encode_stream_config *config,uint64_t deadline_us)
{
    if(!config||!config->outstanding||
       (config->h264_picture_bytes&&(config->h264_picture_bytes<4096u||
        config->h264_picture_bytes>A733_H264_ENCODE_MAX_RING_BYTES)))return -1;
    return call(CALL_OPEN,*config,deadline_us);
}
int ss_video_encode_open_stream(const struct ss_video_encode_stream_config *config)
{
    return ss_video_encode_open_stream_until(config,0);
}
int ss_video_encode_open(void)
{
    return ss_video_encode_open_stream(&(const struct ss_video_encode_stream_config){.outstanding=SS_VIDEO_ENCODE_QUEUE});
}
int ss_video_encode_close(void){return call(CALL_CLOSE,(struct ss_video_encode_stream_config){0},0);}
/* One producer task submits and reaps; the owner is the only other party. A slot is the application's until submitted and the
 * owner's until its answer is published (finished), so the two never write one slot at once. */
static int submit_refuse(unsigned step,uint32_t value)
{
    ve.submit_refusal=(uint64_t)step<<32|value;
    return -1;
}
int ss_video_encode_submit_until(const struct ss_video_encode_job *job,uint64_t deadline_us)
{
    if(!serving())return -1;
    ve.submit_refusal=0;
    if(!job||stopping()||atomic_load(&ve.phase)!=VE_OPEN)return -1;
    deadline_us=os_media_job_deadline(deadline_us);
    if(deadline_us<=now_us())return submit_refuse(VE_STEP_ENCODE_TIMEOUT,0);
    const uint64_t n=atomic_load_explicit(&ve.submitted,memory_order_relaxed);
    if(n-atomic_load_explicit(&ve.reaped,memory_order_acquire)>=ve.stream.outstanding)return 0;
    /* One codec for the open: the two keep different state in the encoder (the JPEG stream's programmed registers, the H.264
     * stream's reference pictures). */
    if(job->codec>SS_VIDEO_CODEC_H264||(ve.requested_codec&&ve.requested_codec!=job->codec+1u))
        return submit_refuse(VE_STEP_ENCODE_PARAMS,0xc0dec000u|job->codec);
    if(!ve.requested_codec)ve.requested_codec=job->codec+1u;
    struct ve_record *record=record_of(n);
    record->job=*job;
    record->until=deadline_us;
    ve.waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&ve.submitted,n+1,memory_order_release);
    xTaskNotifyGive(owner.task);
    return 1;
}
int ss_video_encode_submit(const struct ss_video_encode_job *job)
{
    return ss_video_encode_submit_until(job,0);
}
int ss_video_encode_reap(struct ss_video_encode_done *out)
{
    if(!serving()||!out)return -1;
    const uint64_t n=atomic_load_explicit(&ve.reaped,memory_order_relaxed);
    if(n>=atomic_load_explicit(&ve.finished,memory_order_acquire))return 0;
    ve.submit_refusal=0;
    const struct ve_record *record=record_of(n);
    const int r=record->result;
    *out=record->done;
    atomic_store_explicit(&ve.reaped,n+1,memory_order_release);
    return r;
}
int ss_video_encode_picture_until(const struct ss_video_encode_job *job,uint64_t deadline_us)
{
    if(!job)return -1;
    if(!ve.single){
        const int r=ss_video_encode_submit_until(job,deadline_us);
        if(r==1){ve.single=1;return 0;}
        return r;
    }
    struct ss_video_encode_done d;
    const int r=ss_video_encode_reap(&d);
    if(r==0)return 0;
    ve.single=0;ve.last=d;
    return r;
}
int ss_video_encode_picture(const struct ss_video_encode_job *job)
{
    return ss_video_encode_picture_until(job,0);
}
int ss_video_encode_done(struct ss_video_encode_done *out)
{
    if(!serving()||!out)return -1;
    if(ve.last.magic!=SS_VIDEO_ENCODE_DONE_MAGIC)return 0;
    *out=ve.last;return 1;
}
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
int venc_check_record(struct venc_check_record *out)
{
    if(!serving()||!out)return -1;
    if(ve.info.magic!=VENC_CHECK_INFO_MAGIC)return 0;
    *out=ve.info;return 1;
}
#endif
int ss_video_encode_fault(uint32_t *step,uint32_t *value)
{
    if(!serving())return -1;
    const uint64_t rejected=ve.submit_refusal;
    if(rejected&&atomic_load_explicit(&ve.phase,memory_order_acquire)==VE_OPEN){
        if(step)*step=(uint32_t)(rejected>>32);
        if(value)*value=(uint32_t)rejected;
        return 1;
    }
    const uint64_t f=atomic_load(&ve.fault);
    if(step)*step=(uint32_t)(f>>32);
    if(value)*value=(uint32_t)f;
    return f>>32?1:0;
}
/* A result of the stream is ready to reap, or the service faulted. */
static int ready(void)
{return atomic_load(&ve.finished)>atomic_load(&ve.reaped)||atomic_load(&ve.phase)==VE_FAULT;}
void ss_video_encode_wait(uint32_t wait_us)
{
    const uint64_t until=now_us()+(wait_us?wait_us:1);
    if(os_application_wait_unless(until,ready)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x7b2);
}
