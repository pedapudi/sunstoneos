/* Video encoder service (SS_DEVICE_VIDEO_ENCODE, include/sunstone_video_encode.h, docs/designs/video-encode.md). One
 * owner task, priority 3 pinned to CPU 5, does every register access through the encoder platform binding
 * (drivers/video/a733_video_encode_platform.c) and its JPEG executor (drivers/video/a733_video_jpeg_encode.c). Open is
 * the binding's a733_video_encoder_open: it requests PCK600 domain 3 through the shared power-domain owner, and its cold
 * start opens the encoder's MBUS clock gate, releases reset, opens the bus gate, programs PLL_VE1 to 624 MHz and opens
 * the module gate; it then reads the encoder identity. An encode runs one JPEG picture through the executor: the
 * application's own regions mapped for master 3 with their cache lines maintained by range (no copy of the picture or
 * the file), completion on INTID 80, then the end-of-image marker and the file's hash. Close masks INTID 80, detaches the master and runs the binding's
 * a733_video_encoder_close: module gate, bus gate, reset, then PLL_VE1 disabled; domain 3 stays ON. The service is the
 * decoder's (apps/os/video_decode.c) with the encoder's registers and one picture geometry; the two share no state. */
#include "os.h"
#include "application.h"
#include "../board/application.h"
#include "a733_gpu_resources.h"
#include "a733_platform_locks.h"
#include "a733_power_domains.h"
#include "a733_video_encode_platform.h"
#include "device-fault.h"
#include "dma_address_width.h"
#include "aarch64_device_memory.h"
#include "gicv3_spi.h"
#include "iommu.h"
#include "owner-memory.h"
#include "app_large.h"
#include "a733_storage_digest.h"
#include "quiesce.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "sunstone_notify.h"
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
/* Bound of one open, close or encode, inside the session deadline: the supply verification (5,160 + 100,000 us after
 * provider start), the domain transition (10,000 us), the PLL lock wait (about 420 us) and the register sequence. */
#define VE_CALL_US 500000u
#define VE_BUSY_US 500u /* the block after the binding gives up on a busy registry or register lock */
/* The bound on the completion interrupt after the trigger, inside the encode's own VE_CALL_US. */
#define VE_JOB_US 100000u
#define VE_GUARD 4096u /* an unmapped page on each side of every encoder buffer, in memory and in device addresses */
#define VE_TOKEN VE_OWNER
/* The one geometry of the first part: VGA NV12, quality 75 (a733_video_jpeg_encode.h). */
#define VE_WIDTH 640u
#define VE_HEIGHT 480u
#define VE_QUALITY 75u
enum op {OPEN_OP=1,CLOSE_OP,ENCODE_OP};
enum {POSTED=1,DONE=2};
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
    VE_STEP_ENCODE_IOMMU_FAULT, VE_STEP_ENCODE_GUARD,
    VE_STEP_CLOSE=40, VE_STEP_CLOSED_WORDS, VE_STEP_CLOSE_GIC, VE_STEP_CLOSE_DETACH
};
/* One mapped extent of an application region: its CPU address (the region's memory is identity-mapped, so also its
 * physical address), the device address reserved for it with an unmapped page on each side, and its whole pages. */
struct ve_buffer {uint8_t *cpu;uint64_t iova;uint32_t mapped,used;};
const struct large_slot *os_large_slot(unsigned index);
static TaskHandle_t owner;
static struct {
    struct a733_power_domain_row row;
    struct a733_rail_token rail;
    struct a733_encode_platform_config config;
    struct a733_encode_platform platform;
    struct a733_jpeg_encode_run run;
    struct ss_video_encode_jpeg job;
    struct ss_video_encode_done done;
    struct ve_buffer buffer[2]; /* input, output */
    struct gicv3_spi gic;
    uint32_t writes,drain_step,drain_value;
    unsigned encoded,attached;
    atomic_uint armed,irq_seen,irq_count,stray;
    uint64_t irq_ticks;
    uint64_t pck_token;
    unsigned pck_client,initialized,closed; /* closed: the encoder is closed for this power lifetime */
    RECORD(struct venc_check_record info;)
    struct os_device_fault dev;
    atomic_uint request;
    unsigned op;int result;
    uint64_t limit;
    TaskHandle_t waiter;
} ve={.dev={.site=0x961,.owner=&owner},.gic={GICD,VE_INTID}};
static StaticTask_t owner_tcb;
static StackType_t owner_stack[2048];

static uint64_t now_us(void){return sunstone_deadline_now_us();}
static uint64_t lease_now(void){uint64_t t=0;return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;}
static uint64_t owner_us(void){uint64_t t=0;return a733_pmic_now(&providers.shared.pmic,&t)==1?t:0;}
static uint64_t session_deadline(void){return board.session.deadline_us-10000;}
static int timely(void){uint64_t t=lease_now();return t&&t<ve.limit&&board_live(NULL);}
static void pause_us(uint32_t us){const uint64_t t=now_us()+us;while(now_us()<t)(void)sunstone_deadline_wait_until(t);}
static int refuse(unsigned step,uint32_t value){return os_device_refuse(&ve.dev,step,value);}
static int fail(unsigned step,uint32_t value){return os_device_fail(&ve.dev,step,value,ve.platform.encoder.unit.uncertain);}
static void wake_owner(void *unused){(void)unused;if(owner)xTaskNotifyGiveIndexed(owner,SS_NOTIFY_DEADLINE);}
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
    if(!token||(*token&&*token!=VE_TOKEN)||c->owner!=VE_OWNER||!os_session_admitted()||!board_live(NULL))return -1;
    *token=VE_TOKEN;
    return 1;
}
/* Master 3 attached with the two buffers, the picture read-only and the output read and write (the part writes the
 * entropy data into the buffer that holds the CPU's header). */
static int memory(void *cookie,uint64_t token,const struct a733_jpeg_encode_job *j,uint64_t d)
{
    (void)cookie;(void)d;
    const struct ve_buffer *b=ve.buffer;
    if(token!=VE_TOKEN||j->input_iova!=b[0].iova||j->output_iova!=b[1].iova||j->input_capacity!=b[0].mapped||
       j->output_capacity!=b[1].mapped)return -1;
    if(ve.attached)return 1;
    const struct a733_iommu_span spans[2]={
        {b[0].iova,(uintptr_t)b[0].cpu,b[0].mapped,A733_IOMMU_READ},
        {b[1].iova,(uintptr_t)b[1].cpu,b[1].mapped,A733_IOMMU_READ|A733_IOMMU_WRITE}};
    if(os_iommu_attach(A733_VIDEO_ENC_MASTERS,spans,2)!=1)return -1;
    ve.attached=1;
    return 1;
}
/* The executor's copy callback, called once the completion was acknowledged and the bit count read: the part stopped
 * (the executor required a clean status nibble after the acknowledgment) and master 3 has no IOMMU fault. The buffers
 * are Normal non-cacheable, so no line needs invalidating; a full barrier orders the copy-out's reads after these
 * checks. */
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
    __asm__ volatile("dsb sy":::"memory");
    return 1;
}
static int logged_many(void *v,uint64_t token,const uint32_t (*pairs)[2],unsigned n,uint64_t d)
{
    const int r=a733_encode_platform_jpeg_ops()->write_many(v,token,pairs,n,d);
    if(r==1)for(unsigned i=0;i<n;++i){
        RECORD(if(ve.writes<VENC_CHECK_LOG){ve.info.encode.log[ve.writes][0]=pairs[i][0];ve.info.encode.log[ve.writes][1]=pairs[i][1];})
        ++ve.writes;
    }
    return r;
}
/* The executor's write, logged: every encoder write of the picture, in order. */
static int logged_write(void *v,uint64_t token,uint32_t off,uint32_t value,uint64_t d)
{
    const int r=a733_encode_platform_jpeg_ops()->write(v,token,off,value,d);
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
/* The PCK600 provider client: the session's board, NPU and GPU clients are not available, and the decoder takes the
 * first of the others, so the encoder takes the second. G2D takes the highest. */
#define VE_GPU_CLIENT 7u
static unsigned pck_client(void)
{
    const struct os_session *s=os_session_admitted();
    unsigned skip=1;
    for(unsigned c=0;c<A733_GPU_RESOURCE_CLIENTS;++c)
        if(s&&c!=s->board.pck_client&&c!=VE_GPU_CLIENT&&!(os_granted(OS_GRANT_NPU)&&c==s->npu.pck_client)){
            if(skip){--skip;continue;}
            return c;
        }
    return A733_GPU_RESOURCE_CLIENTS;
}
static int tokens(void)
{
    while(!ve.rail.id){
        enum a733_rail_result r=a733_rail_acquire(&providers.shared.rails,VE_OWNER,A733_RAIL_BIT(A733_RAIL_DCDC2),0,
            session_deadline(),&ve.rail);
        if(r==A733_RAIL_BUSY&&timely()){pause_us(50);continue;}
        if(r!=A733_RAIL_READY&&r!=A733_RAIL_PENDING)return refuse(VE_STEP_RAIL,r);
    }
    for(;;){
        enum a733_rail_result r=a733_rail_poll(&providers.shared.rails,&ve.rail);
        if(r==A733_RAIL_READY)break;
        if((r!=A733_RAIL_BUSY&&r!=A733_RAIL_PENDING)||!timely())return refuse(VE_STEP_RAIL,r);
        pause_us(50);
    }
    const struct os_session *s=os_session_admitted();
    if(!s)return refuse(VE_STEP_CONFIG,0);
    struct a733_encode_platform_config *c=&ve.config;
    if(!c->owner){
        *c=(struct a733_encode_platform_config){.clocks=&providers.shared.clocks,.power=&providers.shared.gpu,
            .owner=VE_OWNER,.handoff=s->board.generation,.module=VE_MODULE,.module_hz=VE_MODULE_HZ,
            .start=A733_VIDEO_COLD_NS_ROM,.row=&ve.row};
        memcpy(c->fabric,s->board.fabric,sizeof(c->fabric));memcpy(c->fabric_hz,s->board.fabric_hz,sizeof(c->fabric_hz));
    }
    a733_clock_mask_t scopes;
    if(!a733_encode_platform_scopes(c,&scopes))return refuse(VE_STEP_CONFIG,1);
    while(!c->clock.id){
        enum a733_clock_result r=a733_clock_acquire(c->clocks,VE_OWNER,scopes,a733_encode_platform_exclusive(c),
            session_deadline(),&c->clock);
        if(r==A733_CLOCK_BUSY&&timely()){pause_us(50);continue;}
        if(r!=A733_CLOCK_OK)return refuse(VE_STEP_CLOCK,r);
    }
    while(!ve.pck_token){
        ve.pck_client=pck_client();
        if(ve.pck_client>=A733_GPU_RESOURCE_CLIENTS)return refuse(VE_STEP_PCK,0xff);
        struct a733_gpu_power_resources ready={0};
        enum a733_gpu_resource_result r=a733_gpu_resources_acquire(c->power,ve.pck_client,
            A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,session_deadline(),&ve.pck_token,&ready);
        if(r==A733_GPU_RESOURCE_BUSY&&timely()){ve.pck_token=0;pause_us(50);continue;}
        if(r==A733_GPU_RESOURCE_FAULT)return fail(VE_STEP_PCK,r|ve.pck_client<<8);
        if(r!=A733_GPU_RESOURCE_OK){ve.pck_token=0;return refuse(VE_STEP_PCK,r|ve.pck_client<<8);}
    }
    c->power_client=ve.pck_client;
    c->pck=(struct a733_gpu_resource_lease){ve.pck_token,A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,
        A733_GPU_RESOURCE_STABLE};
    if(!ve.initialized){
        static const struct a733_encode_platform_ops platform_ops={op_now,admit,memory,copied,op_enter,op_leave,
            a733_encode_native_read,a733_encode_native_write,op_spin_now};
        if(!a733_video_unit_native_map())return refuse(VE_STEP_CONFIG,3);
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
    i->fault_step=ve.dev.fault_step;i->fault_value=ve.dev.fault_value;
    i->measured=providers.domains.measure_transitions;
    if(a733_power_domain_state(&ve.row)!=A733_POWER_ROW_PENDING)i->transition=ve.row.transition;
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
static int do_open(void)
{
    os_device_open_begin(&ve.dev);
    RECORD(memset(&ve.info,0,sizeof(ve.info));ve.info.magic=VENC_CHECK_INFO_MAGIC;ve.info.bytes=sizeof(ve.info);
        ve.info.requested_ticks=ss_counter_ticks();)
    ve.limit=lease_now()+VE_CALL_US;
    if(ve.limit>session_deadline())ve.limit=session_deadline();
    if(tokens()<0)goto refused;
    RECORD(if(!read_words(ve.info.entry)){refuse(VE_STEP_ENTRY_WORDS,0);goto refused;})
    RECORD(ve.info.row_request_us=owner_us();)
    uint64_t supply_bound=0,verified_bound=0;
    for(;;){
        const int r=a733_video_encoder_open(&ve.platform.encoder,ve.limit);
        const struct a733_video_encoder *p=&ve.platform.encoder;
        const enum a733_power_row_state s=a733_power_domain_state(&ve.row);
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
    atomic_store(&ve.dev.phase,OS_DEVICE_OPEN);
    return 1;
refused:
    atomic_store(&ve.dev.phase,OS_DEVICE_CLOSED);
    return -1;
}
/* --- the encode ----------------------------------------------------------------------------------------------------- */
#define VE_INTID_BIT (1u<<(VE_INTID%32u))
/* An application large region holding bytes at offset, writable for the output. */
static const struct large_slot *region(uint32_t index,uint64_t offset,uint32_t bytes,int write)
{
    const struct large_slot *l=os_large_slot(index);
    if(!l||__atomic_load_n(&l->state,__ATOMIC_ACQUIRE)!=SS_LARGE_READY||(write&&!(l->flags&SS_LARGE_WRITE))||!bytes)
        return NULL;
    return offset<=l->bytes&&bytes<=l->bytes-offset?l:NULL;
}
/* The device addresses of an extent: its pages mapped between two device pages that nothing maps, so that a transfer past
 * either end faults in the IOMMU instead of reaching the next memory (os_iommu_scan after the encode). */
static int map_extent(struct ve_buffer *b,uint8_t *cpu,uint32_t mapped,uint32_t used)
{
    uint64_t iova=0;
    if(os_iommu_iova((uint64_t)mapped+2u*VE_GUARD,4096,&iova)!=1)return 0;
    *b=(struct ve_buffer){cpu,iova+VE_GUARD,mapped,used};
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
static uint32_t encoder_status(void)
{
    uint32_t v=0;
    if(op_enter(NULL,ve.limit)==1){(void)a733_encode_native_read(NULL,VE+0xb1c,&v);(void)op_leave(NULL);}
    return v;
}
static void encode_record(void)
{
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
    struct venc_check_encode *i=&ve.info.encode;
    const struct a733_jpeg_encode_run *r=&ve.run;
    i->state=r->state;i->index=r->index;i->status=r->status;i->jpeg_bytes=(uint32_t)r->jpeg_bytes;i->writes=ve.writes;
    i->width=VE_WIDTH;i->height=VE_HEIGHT;i->input_bytes=ve.job.input_bytes;
    for(unsigned k=0;k<2;++k){i->iova[k]=(uint32_t)ve.buffer[k].iova;i->mapped[k]=ve.buffer[k].mapped;}
    i->irq_count=atomic_load(&ve.irq_count);i->stray=atomic_load(&ve.stray);i->seen=atomic_load(&ve.irq_seen);
    i->irq_ticks=ve.irq_ticks;
#endif
}
static int encode_fault(unsigned step,uint32_t value)
{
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
/* One JPEG picture (include/sunstone_video_encode.h): the parameters checked against the part, the picture copied into
 * mapped in place for master 3 and cleaned by range, then the executor: identity, preparation (master 3 attached by
 * memory), the resets, enables, programming and the quantiser up to the trigger, INTID 80 enabled, the trigger, the
 * completion interrupt, the acknowledgment, the bit count and the fault scan. Then the output's lines dropped by range, the
 * end-of-image marker and the file's hash. */
static int do_encode(void)
{
    struct ss_video_encode_done *o=&ve.done;
    memset(o,0,sizeof(*o));
    o->magic=SS_VIDEO_ENCODE_DONE_MAGIC;o->bytes=sizeof(*o);
    os_device_clear_fault(&ve.dev);
    ve.limit=lease_now()+VE_CALL_US;
    if(ve.limit>session_deadline())ve.limit=session_deadline();
    const uint64_t begin=ss_counter_ticks();
    RECORD(ve.info.encode.begin_ticks=begin;)
    const struct ss_video_encode_jpeg *j=&ve.job;
    if(ve.encoded)return refuse(VE_STEP_ENCODE,1);
    /* The first part takes one geometry; a request outside it is refused, never approximated. */
    if(j->format!=SS_VIDEO_FORMAT_NV12||j->width!=VE_WIDTH||j->height!=VE_HEIGHT||j->quality!=VE_QUALITY)
        return refuse(VE_STEP_ENCODE_PARAMS,j->format<<24|j->quality);
    if(j->input_bytes!=A733_JPEG_ENCODE_RAW_BYTES)return refuse(VE_STEP_ENCODE_INPUT,2);
    /* The device reads and writes the application's own pages: both extents start on a page and the output is whole pages,
     * so that the device's mapping covers nothing else. */
    if((j->input_offset&4095)||(j->output_offset&4095)||(j->output_bytes&4095)||j->output_bytes<A733_JPEG_ENCODE_MIN_CAPACITY)
        return refuse(VE_STEP_ENCODE_OUTPUT,3);
    const uint32_t in_pages=(j->input_bytes+4095u)&~4095u;
    const uint32_t out_cap=j->output_bytes>A733_JPEG_ENCODE_CAPACITY?A733_JPEG_ENCODE_CAPACITY:j->output_bytes;
    const struct large_slot *in=region(j->input_region,j->input_offset,in_pages,0);
    const struct large_slot *out=region(j->output_region,j->output_offset,out_cap,1);
    if(!in)return refuse(VE_STEP_ENCODE_INPUT,0);
    if(!out)return refuse(VE_STEP_ENCODE_OUTPUT,0);
    uint8_t *src=(uint8_t *)(uintptr_t)(in->base+j->input_offset);
    uint8_t *dst=(uint8_t *)(uintptr_t)(out->base+j->output_offset);
    if((uintptr_t)src<(uintptr_t)dst+out_cap&&(uintptr_t)dst<(uintptr_t)src+in_pages)
        return refuse(VE_STEP_ENCODE_OUTPUT,1);
    if((uint64_t)(uintptr_t)src+in_pages>A733_IOMMU_PHYSICAL_LIMIT||(uint64_t)(uintptr_t)dst+out_cap>A733_IOMMU_PHYSICAL_LIMIT)
        return refuse(VE_STEP_ENCODE_MEMORY,2);
    ve.encoded=1;
    struct ve_buffer *b=ve.buffer;
    if(!map_extent(&b[0],src,in_pages,j->input_bytes)||!map_extent(&b[1],dst,out_cap,out_cap))
        return refuse(VE_STEP_ENCODE_MEMORY,0);
    /* The CPU's file header, which the part's entropy data follows, then the caches by range: the picture cleaned to memory
     * for the device to read, and every line of the output cleaned and invalidated, so that no dirty line of the
     * application's earlier writes is written back over the file. */
    memcpy(dst,a733_jpeg_encode_header,A733_JPEG_ENCODE_HEADER_BYTES);
    RECORD(const uint64_t maintenance_from=ss_counter_ticks();)
    if(!aarch64_device_cache(AARCH64_CACHE_CLEAN,(uintptr_t)src,in_pages)||
       !aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)dst,out_cap))return refuse(VE_STEP_ENCODE_MEMORY,1);
    RECORD(ve.info.encode.maintenance_ticks=ss_counter_ticks()-maintenance_from;)
    uint32_t g[3];
    if(!gic_words(g))return refuse(VE_STEP_ENCODE_IRQ,0);
    if((g[0]|g[1]|g[2])&VE_INTID_BIT||atomic_load(&ve.irq_count))
        return refuse(VE_STEP_ENCODE_IRQ,(g[0]&VE_INTID_BIT?4u:0)|(g[1]&VE_INTID_BIT?1u:0)|(g[2]&VE_INTID_BIT?2u:0)|
            atomic_load(&ve.irq_count)<<8);
    static struct a733_jpeg_encode_ops logged_ops;
    logged_ops=*a733_encode_platform_jpeg_ops();logged_ops.write=logged_write;logged_ops.write_many=logged_many;
    const struct a733_jpeg_encode_job job={b[0].cpu,A733_JPEG_ENCODE_RAW_BYTES,b[0].iova,b[1].iova,in_pages,out_cap};
    memset(&ve.run,0,sizeof(ve.run));ve.writes=0;ve.drain_step=0;ve.drain_value=0;
    if(!a733_jpeg_encode_begin(&ve.run,&logged_ops,&ve.platform,&job,ve.limit))return refuse(VE_STEP_ENCODE,2);
    struct a733_jpeg_encode_run *r=&ve.run;
    /* Everything up to the trigger. */
    RECORD(const uint64_t program_from=ss_counter_ticks();)
    if(advance_to(A733_JPEG_ENCODE_TRIGGER)!=1)return encode_fault(VE_STEP_ENCODE_RUN,at(r));
    RECORD(ve.info.encode.program_ticks=ss_counter_ticks()-program_from;)
    /* INTID 80 enabled for the trigger only: the handler masks it again on its first interrupt. */
    atomic_store(&ve.irq_seen,0);
    atomic_store_explicit(&ve.armed,1,memory_order_release);
    {
        int e=0;
        for(unsigned i=0;i<100&&!e;++i){e=gicv3_spi_rearm(&ve.gic);if(!e)pause_us(10);}
        if(e!=1){atomic_store(&ve.armed,0);return encode_fault(VE_STEP_ENCODE_GIC,(uint32_t)e);}
    }
    RECORD(ve.info.encode.armed_ticks=ss_counter_ticks();)
    const uint64_t trigger=ss_counter_ticks();
    if(a733_jpeg_encode_poll(r)<0||r->state!=A733_JPEG_ENCODE_WAIT)return encode_fault(VE_STEP_ENCODE_RUN,at(r));
    o->trigger_ticks=trigger;RECORD(ve.info.encode.trigger_ticks=trigger;)
    /* Nothing polls the encoder: the owner blocks until the handler's notification or the bound. */
    const uint64_t until=now_us()+VE_JOB_US;
    while(!atomic_load_explicit(&ve.irq_seen,memory_order_acquire)){
        if(now_us()>=until){
            if(atomic_exchange(&ve.armed,0)&&!atomic_load(&ve.irq_seen))
                return encode_fault(VE_STEP_ENCODE_TIMEOUT,encoder_status());
            while(!atomic_load_explicit(&ve.irq_seen,memory_order_acquire))pause_us(1);
            break;
        }
        (void)sunstone_deadline_wait_until(until);
    }
    o->irq_ticks=ve.irq_ticks;
    /* The first status read after the interrupt shows completion: the executor then acknowledges and reads the count. */
    if(a733_jpeg_encode_poll(r)<0||r->state!=A733_JPEG_ENCODE_ACK)return encode_fault(VE_STEP_ENCODE_STATUS,r->status);
    if(advance_to(A733_JPEG_ENCODE_COPIED)!=1)
        return encode_fault(ve.drain_step?ve.drain_step:VE_STEP_ENCODE_RUN,ve.drain_step?ve.drain_value:at(r));
    RECORD(ve.info.encode.finish_ticks=ss_counter_ticks();
        if(!gic_words(ve.info.encode.gic))return encode_fault(VE_STEP_ENCODE_GIC,0x100);)
    /* The file, in the application's region: the lines the part's writes made stale are dropped by range, then the
     * end-of-image marker that the part does not write. */
    const size_t n=r->jpeg_bytes;
    if(n>out_cap)return refuse(VE_STEP_ENCODE_SMALL,(uint32_t)n);
    if(!aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)dst,(n+4095u)&~(size_t)4095u))
        return encode_fault(VE_STEP_ENCODE_DRAIN,0x200);
    dst[n-2]=0xff;dst[n-1]=0xd9;
    storage_digest_bytes(dst,n,o->sha256);
    o->width=VE_WIDTH;o->height=VE_HEIGHT;o->output_bytes=(uint32_t)n;o->status=r->status;o->done_ticks=ss_counter_ticks();
    o->busy_ticks=(trigger-begin)+(o->done_ticks-o->irq_ticks);
    encode_record();
    RECORD(ve.info.encode.output_bytes=(uint32_t)n;ve.info.encode.done_ticks=o->done_ticks;
        memcpy(ve.info.encode.output_sha256,o->sha256,32);)
    return 1;
}
/* The close of an open service, and the one close of a FAULT service (docs/designs/failure-return-audit.md, "A faulted
 * device service closes before it reports"): INTID 80 masked and observed masked, then the binding's vendor order,
 * module gate, bus gate, reset, then PLL_VE1, each write read back. The master is detached, which returns it to
 * bypass, only while the encoder cannot run: before the binding's close after an encode that finished, after it (reset
 * asserted) when a fault may have left the encoder running. */
static int do_close(void)
{
    const unsigned faulted=os_device_close_begin(&ve.dev);
    ve.limit=lease_now()+VE_CALL_US;
    if(ve.limit>session_deadline())ve.limit=session_deadline();
    RECORD(const uint32_t at_fault=ve.info.failed;)
    {
        atomic_store(&ve.armed,0);
        int r=gicv3_spi_mask(&ve.gic);
        for(unsigned i=0;r==1&&i<200;++i){r=gicv3_spi_masked(&ve.gic);if(r==1)break;if(r==0)pause_us(10);}
        if(r!=1){copy_record();return fail(VE_STEP_CLOSE_GIC,(uint32_t)r&0xffffffu);}
    }
    const unsigned drained=!faulted&&ve.run.state==A733_JPEG_ENCODE_COPIED;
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
    if(ve.attached){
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
    atomic_store(&ve.dev.phase,OS_DEVICE_CLOSED);
    return faulted?-1:1;
}
static int closable(void){return os_device_closable(&ve.dev,1);}
static void serve(void)
{
    if(atomic_load_explicit(&ve.request,memory_order_acquire)!=POSTED)return;
    const unsigned phase=atomic_load(&ve.dev.phase);
    int r=-1;
    if(ve.op==OPEN_OP)r=phase==OS_DEVICE_CLOSED&&!ve.closed?do_open():phase==OS_DEVICE_OPEN?1:-1;
    else if(ve.op==CLOSE_OP)r=closable()?do_close():phase==OS_DEVICE_CLOSED?1:-1;
    else if(ve.op==ENCODE_OP)r=phase==OS_DEVICE_OPEN?do_encode():-1;
    ve.result=r;
    atomic_store_explicit(&ve.request,DONE,memory_order_release);
    os_application_wake_task(ve.waiter);
}
static void os_video_encode_task(void *unused)
{
    (void)unused;
    /* Every deadline wait of this task is on SS_NOTIFY_DEADLINE, which INTID 80 and the row's wake give; index 0 is
     * given only by the application's request and the quiesce, and only the block below takes it. */
    if(sunstone_deadline_register_index(SS_NOTIFY_DEADLINE)!=1)for(;;)vTaskSuspend(NULL);
    for(;;){
        serve();
        if(atomic_load(&ve.dev.quiesce_wanted)&&atomic_load(&ve.request)!=POSTED){
            if(closable())(void)do_close();
            if(atomic_load(&ve.dev.phase)==OS_DEVICE_CLOSED)atomic_store(&ve.dev.quiesced,1);
        }
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    }
}

/* INTID 80 (VideoEngineInterupt, cedar_ve.c, for the ve2 node): this handler touches no encoder register, which the
 * owner accesses only under the platform register lock: it masks the line at the distributor and notifies the owner,
 * whose executor then reads the status and acknowledges it. An interrupt with no encode armed is counted apart. */
void os_video_encode_irq(void)
{
    BaseType_t woken=pdFALSE;
    (void)gicv3_spi_mask(&ve.gic);
    atomic_fetch_add_explicit(&ve.irq_count,1,memory_order_relaxed);
    if(atomic_exchange_explicit(&ve.armed,0,memory_order_acq_rel)){
        ve.irq_ticks=ss_counter_ticks();
        atomic_store_explicit(&ve.irq_seen,1,memory_order_release);
    } else atomic_fetch_add_explicit(&ve.stray,1,memory_order_relaxed);
    if(owner)vTaskNotifyGiveIndexedFromISR(owner,SS_NOTIFY_DEADLINE,&woken);
    portYIELD_FROM_ISR(woken);
}

int os_video_encode_task_privileged(void (*entry)(void *),void *context){return !context&&entry==os_video_encode_task;}
int os_video_encode_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
static enum os_quiesce_result quiesce_step(struct os_quiesce *q){return os_device_quiesce_step(&ve.dev,q);}
static struct os_quiesce video_encode_quiesce={.owner=OS_QUIESCE_VIDEO_ENCODE,.order=OS_QUIESCE_DEVICES,.step=quiesce_step};
int os_video_encode_start(void)
{
    const struct ss_grant *grant=ss_grant();
    if(!grant||!(grant->devices&SS_DEVICE_VIDEO_ENCODE))return 1;
    if(!os_session_admitted()||!os_quiesce_register(&video_encode_quiesce))return 0;
    if(!a733_power_domain_row_init(&ve.row,&providers.domains,3,VE_OWNER,&ve.rail))return 0;
    ve.row.wake=wake_owner;
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
    /* The first board stage (docs/power-domains.md, "A transition record sizes the 50 us spin"): the owner reads status
     * back to back from each command to its target or the 10,000 us bound. */
    if(!a733_power_domains_measure_transitions(&providers.domains))return 0;
#endif
    owner=xTaskCreateStaticAffinitySet(os_video_encode_task,"os-video-encode",sizeof(owner_stack)/sizeof(owner_stack[0]),
        NULL,VE_PRIORITY,owner_stack,&owner_tcb,1u<<VE_CPU);
    return owner!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static int granted(void){const struct ss_grant *g=ss_grant();return g&&(g->devices&SS_DEVICE_VIDEO_ENCODE)&&owner;}
static int call(unsigned op,const struct ss_video_encode_jpeg *job)
{
    if(!granted()||atomic_load(&ve.dev.quiesce_wanted))return -1;
    const unsigned state=atomic_load_explicit(&ve.request,memory_order_acquire);
    if(state==DONE){
        if(ve.op!=op)return -1;
        const int r=ve.result;
        atomic_store_explicit(&ve.request,0,memory_order_release);
        return r;
    }
    if(state==POSTED)return ve.op==op?0:-1;
    if(job)ve.job=*job;
    ve.op=op;ve.waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&ve.request,POSTED,memory_order_release);
    xTaskNotifyGive(owner);
    return 0;
}
int ss_video_encode_caps(struct ss_video_encode_caps *out)
{
    if(!granted()||!out)return -1;
    *out=(struct ss_video_encode_caps){.formats=1u<<SS_VIDEO_FORMAT_NV12,.width_min=VE_WIDTH,.width_max=VE_WIDTH,
        .height_min=VE_HEIGHT,.height_max=VE_HEIGHT,.quality_min=VE_QUALITY,.quality_max=VE_QUALITY,
        .max_output_bytes=A733_JPEG_ENCODE_CAPACITY};
    return 1;
}
int ss_video_encode_open(void){return call(OPEN_OP,NULL);}
int ss_video_encode_close(void){return call(CLOSE_OP,NULL);}
int ss_video_encode_jpeg(const struct ss_video_encode_jpeg *job){return job?call(ENCODE_OP,job):-1;}
int ss_video_encode_done(struct ss_video_encode_done *out)
{
    if(!granted()||!out)return -1;
    if(atomic_load(&ve.request)==POSTED||ve.done.magic!=SS_VIDEO_ENCODE_DONE_MAGIC)return 0;
    *out=ve.done;return 1;
}
#ifdef SUNSTONE_VIDEO_ENCODE_MEASURE
int venc_check_record(struct venc_check_record *out)
{
    if(!granted()||!out)return -1;
    if(atomic_load(&ve.request)==POSTED||ve.info.magic!=VENC_CHECK_INFO_MAGIC)return 0;
    *out=ve.info;return 1;
}
#endif
int ss_video_encode_fault(uint32_t *step,uint32_t *value)
{
    if(!granted())return -1;
    if(step)*step=ve.dev.fault_step;
    if(value)*value=ve.dev.fault_value;
    return ve.dev.fault_step?1:0;
}
static int ready(void)
{const unsigned r=atomic_load(&ve.request);return r==DONE||(r!=POSTED&&atomic_load(&ve.dev.phase)==OS_DEVICE_FAULT);}
void ss_video_encode_wait(uint32_t wait_us)
{
    const uint64_t until=now_us()+(wait_us?wait_us:1);
    if(os_application_wait_unless(until,ready)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x7b2);
}
