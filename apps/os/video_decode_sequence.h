/* The two finite stream diagnostics use the video decoder service's normal
 * power, clock, interrupt, IOMMU and returning lifetime. */
#include "../h264/return-check.h"

#if SUNSTONE_VDEC_CODEC == 264
typedef struct a733_h264_job sequence_job;
typedef struct a733_h264_run sequence_run;
#define SEQ_POLL a733_h264_poll
#define SEQ_INIT A733_H264_INIT
#define SEQ_TRIGGER A733_H264_TRIGGER
#define SEQ_WAIT A733_H264_WAIT
#define SEQ_STATUS 0x228u
#define SEQ_COMMAND 0x224u
#define SEQ_BUSY A733_H264_BUSY_MASK
static const uint32_t sequence_bytes[]={8192,8192,8192,0x21000,8192,0xc000};
#else
typedef struct a733_hevc_job sequence_job;
typedef struct a733_hevc_run sequence_run;
#define SEQ_POLL a733_hevc_poll
#define SEQ_INIT HEVC_INIT
#define SEQ_TRIGGER HEVC_TRIGGER
#define SEQ_WAIT HEVC_WAIT
#define SEQ_STATUS 0x538u
#define SEQ_COMMAND 0x534u
#define SEQ_BUSY A733_HEVC_BUSY_MASK
static const uint32_t sequence_bytes[]={A733_HEVC_INPUT_SLOT,A733_HEVC_INPUT_SLOT,
    A733_HEVC_OUTPUT_SLOT,A733_HEVC_OUTPUT_SLOT,A733_HEVC_MV_SLOT,A733_HEVC_MV_SLOT,
    A733_HEVC_NEIGHBOR_SLOT,A733_HEVC_ENTRY_SLOT};
#endif
enum { SEQUENCE_SPANS=sizeof(sequence_bytes)/sizeof(sequence_bytes[0]) };
static struct {
    struct a733_iommu_span spans[SEQUENCE_SPANS];
    struct os_iommu_iova ranges[SEQUENCE_SPANS];
    struct vdec_sequence_report *report;
    sequence_run run;
    unsigned pictures,completed,started,dma_pending;
} sequence;

static int sequence_has_ranges(void)
{
    for(unsigned i=0;i<SEQUENCE_SPANS;++i)
        if(sequence.ranges[i].masters)return 1;
    return 0;
}

static uint8_t *sequence_alias(unsigned i)
{
    return (uint8_t *)(uintptr_t)sequence.spans[i].physical;
}
static int sequence_admit(void *cookie,const struct a733_video_platform_config *c,
                          const sequence_job *job,uint64_t deadline,uint64_t *token)
{
    (void)cookie;(void)job;(void)deadline;
    return admit_decoder(c,token);
}
static int sequence_attach(void *cookie,uint64_t token,const sequence_job *job,uint64_t deadline)
{
    (void)cookie;(void)deadline;
    if(token!=VD_TOKEN||!job||vd.attached)return -1;
    for(unsigned i=0;i<SEQUENCE_SPANS;++i)
        if(job->buffers[i].iova!=sequence.spans[i].iova||job->buffers[i].bytes!=sequence.spans[i].bytes)
            return -1;
    const int attached=os_iommu_attach(A733_VIDEO_DEC_MASTERS,sequence.spans,SEQUENCE_SPANS);
    vd.attached=attached==1||attached==OS_IOMMU_ATTACH_RETAINED;
    return attached==1?1:-1;
}

static int sequence_faults_clear(void)
{
    struct a733_iommu_owner_fault faults[2];
    const int first=os_iommu_scan(6,&faults[0]);
    const int second=os_iommu_scan(7,&faults[1]);
    return first==1&&second==1;
}

/* The executor first observes completion and the final MB/CTB count, disables
 * the codec IRQ and acknowledges its status. A subsequent idle read and two
 * IOMMU scans complete the same drain proof used by the returning JPEG path. */
static int sequence_drained(uint64_t token)
{
    if(token!=VD_TOKEN)return -1;
    if(op_enter(NULL,vd.limit)!=1)return 0;
    uint32_t status=0;
    const int read=a733_video_platform_native_read(NULL,VE+SEQ_STATUS,&status);
    (void)op_leave(NULL);
    if(read!=1||(status&(SEQ_BUSY|15u)))return -1;
    if(!sequence_faults_clear())return -1;
    sequence.dma_pending=0;
    return 1;
}

/* The binding holds the register lock here. The launcher stamp excludes
 * lease acquisition and address admission, and includes the ordered store. */
static int sequence_write(void *cookie,uintptr_t address,unsigned width,uint32_t value)
{
    if(address!=VE+SEQ_COMMAND||width!=4||value!=8)
        return a733_video_platform_native_write(cookie,address,width,value);
    uint32_t mask;
    if(sequence.completed>=sequence.pictures||
       a733_video_platform_write_policy(address,width,value,
           SS_STACK_BIND(a733_video_platform.write_policy_read, a733_video_platform_native_read),cookie,&mask)!=1)return -1;
    sequence.report->frame[sequence.completed].trigger=ss_counter_ticks();
    return a733_video_unit_native_write(address,width,mask,value);
}

static int sequence_tail(const uint8_t *p,size_t used,size_t capacity)
{
    for(size_t i=used;i<capacity;++i)if(p[i]!=VD_POISON)return 0;
    return 1;
}
static int sequence_publish(uint64_t token,unsigned picture,uint32_t status)
{
    /* Read both masters again after the copy and before publishing it. */
    sequence.dma_pending=1;
    const int retired=sequence_drained(token);
    if(retired!=1)return retired;
    struct vdec_sequence_report *r=sequence.report;
    r->frame[picture].status=status;
    r->frame[picture].copied=ss_counter_ticks();
    r->pictures=++sequence.completed;
    r->stray=atomic_load(&vd.stray);
    return 1;
}

#if SUNSTONE_VDEC_CODEC == 264
static int sequence_copy(void *cookie,uint64_t token,uint64_t deadline)
{
    (void)cookie;(void)deadline;
    const int retired=sequence_drained(token);
    if(retired!=1)return retired;
    const unsigned picture=sequence.run.picture_index;
    const uint8_t *y=sequence_alias(A733_H264_Y)+picture*A733_H264_SLOT_BYTES;
    const uint8_t *c=sequence_alias(A733_H264_C)+picture*A733_H264_SLOT_BYTES;
    if(!aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)y,A733_H264_SLOT_BYTES)||
       !aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)c,A733_H264_SLOT_BYTES)||
       !sequence_tail(y,64*32,A733_H264_SLOT_BYTES)||!sequence_tail(c,32*16*2,A733_H264_SLOT_BYTES))return -1;
    uint8_t *out=(uint8_t *)(sequence.report+1)+(size_t)picture*A733_H264_OUTPUT_BYTES;
    for(unsigned row=0;row<32;++row)memcpy(out+row*48,y+row*64,48);
    for(unsigned plane=0;plane<2;++plane)
        for(unsigned row=0;row<16;++row)memcpy(out+1536+plane*384+row*24,c+plane*512+row*32,24);
    return sequence_publish(token,picture,sequence.run.status);
}
static int initialize_sequence(const struct a733_video_platform_config *config)
{
    static const struct a733_h264_platform_ops ops={op_now,sequence_admit,sequence_attach,sequence_copy,
        op_enter,op_leave,a733_video_platform_native_read,sequence_write};
    SS_STACK_TABLE(a733_video_unit_ops.now_us, ops, now_us);
    SS_STACK_TABLE(a733_video_unit_ops.enter, ops, enter);
    SS_STACK_TABLE(a733_video_unit_ops.leave, ops, leave);
    SS_STACK_TABLE(a733_video_unit_ops.read, ops, read);
    SS_STACK_TABLE(a733_video_unit_ops.write, ops, write);
    SS_STACK_TABLE(a733_h264_platform_ops.admit, ops, admit);
    SS_STACK_TABLE(a733_h264_platform_ops.memory, ops, memory);
    SS_STACK_TABLE(a733_h264_platform_ops.copied, ops, copied);
    return a733_h264_platform_init(&vd.platform,config,&ops,NULL);
}
static int sequence_parse(sequence_job *job,const uint8_t *input,size_t bytes,
                          struct a733_h264_sequence *parsed)
{
    if(!bytes||bytes>A733_H264_INPUT_BYTES||!a733_h264_parse_sequence(input,bytes,parsed))return 0;
    for(unsigned i=0;i<parsed->count;++i)
        if(parsed->pictures[i].width!=48||parsed->pictures[i].height!=32)return 0;
    job->input=input;
    job->input_bytes=bytes;
    sequence.pictures=parsed->count;
    return 1;
}
static int sequence_start(sequence_job *job,const struct a733_h264_sequence *parsed)
{
    for(unsigned i=0;i<parsed->count;++i){
        const struct a733_h264_picture *p=&parsed->pictures[i];
        memcpy(sequence_alias(A733_H264_INPUT)+i*A733_H264_SLOT_BYTES,job->input+p->slice_offset,p->slice_bytes);
        memset(sequence_alias(A733_H264_Y)+i*A733_H264_SLOT_BYTES+64*32,VD_POISON,A733_H264_SLOT_BYTES-64*32);
        memset(sequence_alias(A733_H264_C)+i*A733_H264_SLOT_BYTES+32*16*2,VD_POISON,A733_H264_SLOT_BYTES-32*16*2);
    }
    return a733_h264_begin(&sequence.run,a733_video_platform_h264_ops(),&vd.platform,job,vd.limit);
}
#define SEQUENCE_PICTURE_BYTES A733_H264_OUTPUT_BYTES
#else
static int sequence_copy(void *cookie,uint64_t token,unsigned picture,uint64_t deadline)
{
    (void)cookie;(void)deadline;
    if(picture>1||picture!=sequence.completed)return -1;
    const int retired=sequence_drained(token);
    if(retired!=1)return retired;
    const uint8_t *out=sequence_alias(HEVC_OUTPUT0+picture);
    if(!aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)out,A733_HEVC_OUTPUT_SLOT)||
       !sequence_tail(out,A733_HEVC_PICTURE_BYTES,A733_HEVC_OUTPUT_SLOT))return -1;
    memcpy((uint8_t *)(sequence.report+1)+(size_t)picture*A733_HEVC_PICTURE_BYTES,out,A733_HEVC_PICTURE_BYTES);
    return sequence_publish(token,picture,sequence.run.status);
}
static int initialize_sequence(const struct a733_video_platform_config *config)
{
    static const struct a733_hevc_platform_ops ops={op_now,sequence_admit,sequence_attach,sequence_copy,
        op_enter,op_leave,a733_video_platform_native_read,sequence_write};
    SS_STACK_TABLE(a733_video_unit_ops.now_us, ops, now_us);
    SS_STACK_TABLE(a733_video_unit_ops.enter, ops, enter);
    SS_STACK_TABLE(a733_video_unit_ops.leave, ops, leave);
    SS_STACK_TABLE(a733_video_unit_ops.read, ops, read);
    SS_STACK_TABLE(a733_video_unit_ops.write, ops, write);
    SS_STACK_TABLE(a733_hevc_platform_ops.admit, ops, admit);
    SS_STACK_TABLE(a733_hevc_platform_ops.memory, ops, memory);
    SS_STACK_TABLE(a733_hevc_platform_ops.copied, ops, copied);
    return a733_hevc_platform_init(&vd.platform,config,&ops,NULL);
}
static int sequence_parse(sequence_job *job,const uint8_t *input,size_t bytes)
{
    if(bytes<=4||bytes>4+2u*A733_HEVC_INPUT_SLOT)return 0;
    uint32_t first;
    memcpy(&first,input,sizeof(first));
    input+=4;
    bytes-=4;
    if(!first||first>=bytes)return 0;
    const uint64_t ranges[]={0,first,first,bytes-first};
    const size_t parser_bytes=a733_hevc_parser_bytes();
    void *workspace=os_owner_memory(parser_bytes,0,OS_MEMORY_CACHED);
    if(!workspace)return 0;
    const int parsed=a733_hevc_parse(input,bytes,ranges,workspace,parser_bytes,&job->plan);
    if(!os_owner_private_memory_release(workspace)||!parsed)return 0;
    job->input=input;
    job->input_bytes=bytes;
    sequence.pictures=2;
    return 1;
}
static int sequence_start(sequence_job *job)
{
    for(unsigned i=0;i<sequence.pictures;++i){
        const struct a733_hevc_picture *p=&job->plan.pictures[i];
        memcpy(sequence_alias(HEVC_INPUT0+i),job->input+p->offset,p->bytes);
        memset(sequence_alias(HEVC_OUTPUT0+i)+A733_HEVC_PICTURE_BYTES,VD_POISON,
               A733_HEVC_OUTPUT_SLOT-A733_HEVC_PICTURE_BYTES);
    }
    return a733_hevc_begin(&sequence.run,a733_video_platform_hevc_ops(),&vd.platform,job,vd.limit);
}
#define SEQUENCE_PICTURE_BYTES A733_HEVC_PICTURE_BYTES
#endif

static int sequence_memory(sequence_job *job)
{
    for(unsigned i=0;i<SEQUENCE_SPANS;++i){
        const uint32_t bytes=sequence_bytes[i];
        unsigned alignment=4096,access=A733_IOMMU_READ|A733_IOMMU_WRITE;
#if SUNSTONE_VDEC_CODEC == 264
        if(i==A733_H264_NEIGHBOR)alignment=16384;
        if(i==A733_H264_INPUT)access=A733_IOMMU_READ;
#else
        if(i==HEVC_INPUT0||i==HEVC_INPUT1)access=A733_IOMMU_READ;
#endif
        void *memory=os_owner_memory_below(bytes,4096,OS_MEMORY_CACHED,A733_IOMMU_PHYSICAL_LIMIT);
        uint64_t iova=0;
        if(!memory||os_iommu_iova(bytes,alignment,&iova,&sequence.ranges[i],A733_VIDEO_DEC_MASTERS,alignment)!=1)
            return 0;
        sequence.spans[i]=(struct a733_iommu_span){iova,(uintptr_t)memory,bytes,access};
        job->buffers[i].iova=iova;
        job->buffers[i].bytes=bytes;
    }
    return 1;
}
static int sequence_fail(unsigned step)
{
    /* An expired software wait does not prove VE DMA stopped. Retain its
     * spans and let the supervised failure path hold the board for recovery. */
    if(sequence.dma_pending)vd.platform.decoder.unit.uncertain=1;
    return fail(step,(uint32_t)sequence.run.state<<16|sequence.run.index);
}
static int sequence_arm(void)
{
    uint32_t irq[3];
    if(!gic_words(irq)||((irq[0]|irq[1]|irq[2])&VD_INTID_BIT))return 0;
    atomic_store_explicit(&vd.irq_seen,0,memory_order_relaxed);
    atomic_store_explicit(&vd.armed,1,memory_order_release);
    int armed=0;
    do {
        armed=gicv3_spi_rearm(&vd.gic);
        if(!armed)pause_us(10);
    } while(!armed&&timely());
    return armed==1;
}
static int sequence_wait(unsigned picture)
{
    while(!atomic_load_explicit(&vd.irq_seen,memory_order_acquire)){
        if(!timely()||atomic_load_explicit(&vd.dev.quiesce_wanted,memory_order_acquire))return 0;
        (void)sunstone_deadline_wait_until(vd.limit);
    }
    if(atomic_load_explicit(&vd.irq_seen,memory_order_acquire)!=1)return 0;
    sequence.report->frame[picture].irq=vd.irq_ticks;
    return 1;
}

static int do_decode(void)
{
    os_device_clear_fault(&vd.dev);
    vd.limit=os_media_return_clip(vd.job_deadline,board.session.deadline_us);
    if(sequence.started||!timely())return refuse(VD_STEP_DECODE,0);
    unsigned inputs=0,outputs=0;
    const struct ss_input_fact *in=os_session_inputs(&inputs);
    const struct ss_output_fact *out=os_session_outputs(&outputs);
    if(inputs!=1||outputs!=1||!in||!out)return refuse(VD_STEP_DECODE_INPUT,0);
    sequence.report=(void *)(uintptr_t)out->address;
    const uint64_t requested=ss_counter_ticks();
    sequence_job job={0};
#if SUNSTONE_VDEC_CODEC == 264
    struct a733_h264_sequence parsed;
    if(!sequence_parse(&job,(const void *)(uintptr_t)in->address,in->bytes,&parsed))
#else
    if(!sequence_parse(&job,(const void *)(uintptr_t)in->address,in->bytes))
#endif
        return refuse(VD_STEP_DECODE_INPUT,1);
    if(out->bytes<sizeof(*sequence.report)+(size_t)sequence.pictures*SEQUENCE_PICTURE_BYTES)
        return refuse(VD_STEP_DECODE_OUTPUT,0);
    uint32_t irq[3];
    if(!gic_words(irq)||((irq[0]|irq[1]|irq[2])&VD_INTID_BIT))
        return refuse(VD_STEP_DECODE_IRQ,0);
    sequence.started=1;
    if(!sequence_memory(&job))return refuse(VD_STEP_DECODE_MEMORY,0);
    sequence.report->requested=requested;
    sequence.report->picture_bytes=SEQUENCE_PICTURE_BYTES;
#if SUNSTONE_VDEC_CODEC == 264
    if(!sequence_start(&job,&parsed))return refuse(VD_STEP_DECODE_INPUT,2);
#else
    if(!sequence_start(&job))return refuse(VD_STEP_DECODE_INPUT,2);
#endif
    for(unsigned i=0;i<SEQUENCE_SPANS;++i){
        const struct a733_iommu_span *s=&sequence.spans[i];
        if(!aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)s->physical,s->bytes))
            return refuse(VD_STEP_DECODE_MEMORY,i);
    }
    for(;;){
        if(!timely()||atomic_load_explicit(&vd.dev.quiesce_wanted,memory_order_acquire))
            return sequence_fail(VD_STEP_DECODE_TIMEOUT);
        const unsigned state=sequence.run.state,index=sequence.run.index;
#if SUNSTONE_VDEC_CODEC == 264
        const unsigned picture=sequence.run.picture_index;
#else
        const unsigned picture=sequence.run.picture;
#endif
        if(state==SEQ_INIT)sequence.dma_pending=1;
        if(state==SEQ_TRIGGER&&!sequence_arm())return sequence_fail(VD_STEP_DECODE_GIC);
        if(state==SEQ_WAIT&&!sequence_wait(picture))return sequence_fail(VD_STEP_DECODE_TIMEOUT);
        const int rc=SEQ_POLL(&sequence.run);
        if(rc<0)return sequence_fail(VD_STEP_DECODE_RUN);
        if(rc==1){
            if(sequence.completed==sequence.pictures)return 1;
#if SUNSTONE_VDEC_CODEC == 265
            if(a733_hevc_next(&sequence.run))continue;
#endif
            return sequence_fail(VD_STEP_DECODE_STATUS);
        }
        if(state==sequence.run.state&&index==sequence.run.index){
            if(state==SEQ_WAIT&&!(sequence.run.status&1u))return sequence_fail(VD_STEP_DECODE_STATUS);
            /* Header flush exposes only a VLD busy bit. Precise waits also
             * bound retries when the register registry is busy. */
            pause_us(10);
        }
    }
}
