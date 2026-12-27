/* Compile once per linked sequence decoder. Each executor keeps its typed job
 * and callbacks, sharing only the serialized owner and its DMA reservations. */
#include "video_decode_private.h"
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
static uint32_t sequence_bytes[A733_H264_BUFFERS];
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
static uint32_t sequence_bytes[HEVC_BUFFERS];
static void *hevc_parser;
static int hevc_reference;
#endif
enum { SEQUENCE_SPANS=sizeof(sequence_bytes)/sizeof(sequence_bytes[0]) };
static struct {
    uint8_t *output;
    sequence_run run;
    unsigned pictures,completed,dma_pending;
} sequence;

static uint8_t *sequence_alias(unsigned i)
{
    return (uint8_t *)(uintptr_t)vd.spans[i].physical;
}
static int sequence_admit(void *cookie,const struct a733_video_platform_config *c,
                          const sequence_job *job,uint64_t deadline,uint64_t *token)
{
    (void)cookie;(void)job;(void)deadline;
    return vd_admit(c,token);
}
static int sequence_attach(void *cookie,uint64_t token,const sequence_job *job,uint64_t deadline)
{
    (void)cookie;(void)deadline;
    if(token!=VD_TOKEN||!job||vd.attached)return -1;
    for(unsigned i=0;i<SEQUENCE_SPANS;++i)
        if(job->buffers[i].iova!=vd.spans[i].iova||job->buffers[i].bytes!=vd.spans[i].bytes)
            return -1;
    const int attached=os_iommu_attach(A733_VIDEO_DEC_MASTERS,vd.spans,SEQUENCE_SPANS);
    vd.attached=attached==1||attached==OS_IOMMU_ATTACH_RETAINED;
    return attached==1?1:-1;
}

/* The executor first observes completion and the final MB/CTB count, disables
 * the codec IRQ and acknowledges its status. An idle read and a group scan
 * of both IOMMU masters complete the same drain check as JPEG. */
static int sequence_drained(uint64_t token)
{
    if(token!=VD_TOKEN)return -1;
    if(video_unit_enter(NULL,vd.limit)!=1)return 0;
    uint32_t status=0;
    const int read=a733_video_platform_native_read(NULL,VE+SEQ_STATUS,&status);
    (void)video_unit_leave(NULL);
    if(read!=1||(status&(SEQ_BUSY|15u)))return -1;
    if(os_iommu_scan_group(A733_VIDEO_DEC_MASTERS)!=1)return -1;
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
           a733_video_platform_native_read,cookie,&mask)!=1)return -1;
    vd.seq_done.frame[sequence.completed].trigger=ss_counter_ticks();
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
    struct ss_video_decode_sequence_done *r=&vd.seq_done;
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
    const sequence_job *job=&sequence.run.job;
    const struct a733_h264_config *c=&job->config;
    const unsigned slot=job->pictures[picture].slot;
    uint8_t *out=sequence.output+(size_t)picture*vd.seq_done.picture_bytes;
    for(unsigned i=A733_H264_Y;i<=A733_H264_C;++i){
        const unsigned shift=i==A733_H264_C;
        const uint32_t stride=job->stride>>shift,height=c->height>>shift;
        const uint32_t width=c->visible_width>>shift,rows=c->visible_height>>shift;
        const uint32_t bytes=sequence_bytes[i]/2;
        const uint8_t *plane=sequence_alias(i)+slot*bytes;
        if(!aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)plane,bytes)||
           !sequence_tail(plane,stride*height*(1+shift),bytes))return -1;
        plane+=(c->crop_top>>shift)*stride+(c->crop_left>>shift);
        for(unsigned k=0;k<=shift;++k){
            out=vd_copy_plane(out,plane,stride,width,rows);
            if(!k&&shift)plane+=stride*height;
        }
    }
    return sequence_publish(token,picture,sequence.run.status);
}
static int initialize_sequence(const struct a733_video_platform_config *config)
{
    static const struct a733_h264_platform_ops ops={video_unit_now,sequence_admit,sequence_attach,sequence_copy,
        video_unit_enter,video_unit_leave,a733_video_platform_native_read,sequence_write};
    return a733_h264_platform_init(&vd.platform.SEQ_PLATFORM,config,&ops,NULL);
}
static int sequence_parse(sequence_job *job,const uint8_t *input,size_t bytes)
{
    if(vd.seq_job.first_picture_bytes||vd.seq_job.codec!=SS_VIDEO_DECODE_H264||
       !a733_h264_parse(job,input,bytes,vd.attached?&sequence.run:NULL,sequence_bytes))return 0;
    const struct a733_h264_config *c=&job->config;
    if(vd.attached&&(c->width!=sequence.run.job.config.width||c->height!=sequence.run.job.config.height))return 0;
    sequence.pictures=job->count;
    vd.seq_done.width=c->visible_width;
    vd.seq_done.height=c->visible_height;
    vd.seq_done.picture_bytes=c->visible_width*c->visible_height*3/2;
    return timely()&&!stopping();
}
static size_t fill_input(size_t previous)
{
    const sequence_job *job=&sequence.run.job;
    const struct a733_h264_picture *p=&job->pictures[sequence.run.picture_index];
    uint8_t *input=sequence_alias(A733_H264_INPUT);
    memcpy(input,job->input+p->slice_offset,p->slice_bytes);
    if(p->slice_bytes<previous)memset(input+p->slice_bytes,0,previous-p->slice_bytes);
    const size_t changed=p->slice_bytes>previous?p->slice_bytes:previous;
    return (changed+63)&~(size_t)63;
}
static int sequence_next(void)
{
    sequence_run *run=&sequence.run;
    const size_t previous=run->job.pictures[run->picture_index].slice_bytes;
    if(!a733_h264_next(run))return 0;
    return aarch64_device_cache(AARCH64_CACHE_CLEAN,(uintptr_t)sequence_alias(A733_H264_INPUT),fill_input(previous));
}
/* Return the cache range for the first input, or zero on refusal. */
static size_t sequence_start(sequence_job *job)
{
    /* A continuation requires a copied predecessor on this open. Its read-only
     * slot is zero beyond the last slice until the mapping changes. */
    const sequence_run *run=&sequence.run;
    const struct a733_h264_span *input=&job->buffers[A733_H264_INPUT],*old=&run->job.buffers[A733_H264_INPUT];
    size_t previous=0;
    if(job->continuation)
        previous=input->iova==old->iova&&input->bytes==old->bytes?
            run->job.pictures[run->picture_index].slice_bytes:input->bytes;
    sequence.run=(sequence_run){0};
    if(!a733_h264_begin(&sequence.run,a733_video_platform_h264_ops(),&vd.platform.SEQ_PLATFORM,job,vd.limit))return 0;
    const size_t changed=fill_input(previous);
    if(job->continuation)return changed;
    for(unsigned i=A733_H264_Y;i<=A733_H264_C;++i){
        uint32_t used=job->stride*job->config.height>>(i==A733_H264_C);
        uint32_t bytes=sequence_bytes[i]/2;
        for(unsigned slot=0;slot<2;++slot)
            memset(sequence_alias(i)+slot*bytes+used,VD_POISON,bytes-used);
    }
    return input->bytes;
}
#else
static int sequence_copy(void *cookie,uint64_t token,unsigned picture,uint64_t deadline)
{
    (void)cookie;(void)deadline;
    if(picture>=sequence.pictures||picture!=sequence.completed)return -1;
    const int retired=sequence_drained(token);
    if(retired!=1)return retired;
    const struct a733_hevc_plan *plan=&sequence.run.job.plan;
    const struct a733_hevc_layout *layout=&sequence.run.layout;
    unsigned slot=HEVC_OUTPUT0+(plan->first_slot^picture);
    const uint8_t *out=sequence_alias(slot);
    const uint32_t capacity=sequence_bytes[slot];
    if(!aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)out,capacity)||
       !sequence_tail(out,layout->luma*3/2,capacity))return -1;
    uint8_t *dst=sequence.output+(size_t)picture*vd.seq_done.picture_bytes;
    dst=vd_copy_plane(dst,out+layout->y_offset,layout->stride,layout->visible_width,layout->visible_height);
    vd_copy_plane(dst,out+layout->uv_offset,layout->stride,layout->visible_width,layout->visible_height/2);
    const int published=sequence_publish(token,picture,sequence.run.status);
    if(published==1&&sequence.completed==sequence.pictures)hevc_reference=1;
    return published;
}
static int initialize_sequence(const struct a733_video_platform_config *config)
{
    static const struct a733_hevc_platform_ops ops={video_unit_now,sequence_admit,sequence_attach,sequence_copy,
        video_unit_enter,video_unit_leave,a733_video_platform_native_read,sequence_write};
    return a733_hevc_platform_init(&vd.platform.SEQ_PLATFORM,config,&ops,NULL);
}
static int sequence_parse(sequence_job *job,const uint8_t *input,size_t bytes)
{
    if(vd.seq_job.codec!=SS_VIDEO_DECODE_HEVC)return 0;
    const size_t parser_bytes=a733_hevc_parser_bytes();
    job->continuation=!vd.seq_job.first_picture_bytes;
    const struct a733_hevc_plan *previous=NULL;
    if(job->continuation){
        if(!vd.attached||!hevc_reference||sequence.run.state!=HEVC_COPIED)return 0;
        previous=&sequence.run.job.plan;
    }else{
        /* A fresh VPS replaces the previous parameter sets, even on refusal. */
        hevc_reference=0;
        if(!hevc_parser)hevc_parser=os_owner_memory(parser_bytes,0,OS_MEMORY_CACHED);
    }
    if(!hevc_parser||!a733_hevc_parse(input,bytes,vd.seq_job.first_picture_bytes,hevc_parser,
                                       parser_bytes,previous,&job->plan))return 0;
    const struct a733_hevc_plan *active=&sequence.run.job.plan;
    if(vd.attached&&(job->plan.width!=active->width||job->plan.height!=active->height))return 0;
    struct a733_hevc_layout layout;
    if(!a733_hevc_layout(&job->plan,&layout))return 0;
    for(unsigned i=0;i<HEVC_BUFFERS;++i){
        if(vd.attached&&i<=HEVC_INPUT1&&layout.bytes[i]<=vd.spans[i].bytes)
            layout.bytes[i]=vd.spans[i].bytes;
        sequence_bytes[i]=layout.bytes[i];
    }
    job->input=input;
    job->input_bytes=bytes;
    sequence.pictures=job->plan.count;
    vd.seq_done.width=layout.visible_width;
    vd.seq_done.height=layout.visible_height;
    vd.seq_done.picture_bytes=layout.visible_width*layout.visible_height*3/2;
    return 1;
}
static size_t sequence_start(sequence_job *job)
{
    sequence.run=(sequence_run){0};
    if(!a733_hevc_begin(&sequence.run,a733_video_platform_hevc_ops(),&vd.platform.SEQ_PLATFORM,job,vd.limit))return 0;
    hevc_reference=0;
    for(unsigned i=0;i<sequence.pictures;++i){
        const struct a733_hevc_picture *p=&job->plan.pictures[i];
        uint8_t *input=sequence_alias(HEVC_INPUT0+i);
        memcpy(input,job->input+p->offset,p->bytes);
        if(job->continuation)memset(input+p->bytes,0,sequence_bytes[HEVC_INPUT0+i]-p->bytes);
    }
    if(!job->continuation){
        /* A later P picture can use either slot, even after an IDR alone. */
        const size_t used=sequence.run.layout.luma*3/2;
        for(unsigned slot=HEVC_OUTPUT0;slot<=HEVC_OUTPUT1;++slot)
            memset(sequence_alias(slot)+used,VD_POISON,sequence_bytes[slot]-used);
    }
    return sequence_bytes[HEVC_INPUT0];
}
static int sequence_next(void){return a733_hevc_next(&sequence.run);}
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
        struct a733_iommu_span *span=&vd.spans[i];
        struct os_iommu_iova *range=&vd.ranges[i];
        if(span->physical&&span->bytes!=bytes){
            /* After drain the next slice may need a larger read-only input.
             * Keep every reference and scratch span mapped until close. */
            if(vd.attached&&access!=A733_IOMMU_READ)return 0;
            if(range->masters&&os_iommu_release(range)!=1)return -1;
            if(!os_owner_private_memory_release(sequence_alias(i)))return -1;
            *span=(struct a733_iommu_span){0};
        }
        if(span->physical){
            if(!job->continuation)memset(sequence_alias(i),0,bytes);
        }
        else{
            void *memory=os_owner_memory_below(bytes,4096,OS_MEMORY_CACHED,A733_IOMMU_PHYSICAL_LIMIT);
            if(!memory)return 0;
            *span=(struct a733_iommu_span){0,(uintptr_t)memory,bytes,access};
        }
        if(!range->masters){
            if(os_iommu_iova(bytes,alignment,&span->iova,range,A733_VIDEO_DEC_MASTERS,alignment)!=1)return 0;
            if(vd.attached&&os_iommu_map(span,1,A733_VIDEO_DEC_MASTERS)!=1)return -1;
        }
        job->buffers[i].iova=span->iova;
        job->buffers[i].bytes=bytes;
    }
    return 1;
}
static int sequence_fail(unsigned step)
{
    /* An expired software wait does not prove VE DMA stopped. Retain its
     * spans and let the failure path hold the board until WDT0 resets it. */
    if(sequence.dma_pending)vd.platform.SEQ_PLATFORM.decoder.unit.uncertain=1;
    return vd_fault(step,(uint32_t)sequence.run.state<<16|sequence.run.index);
}
static int sequence_arm(void)
{
    uint32_t irq[3];
    if(!vd_gic_words(irq)||((irq[0]|irq[1]|irq[2])&VD_INTID_BIT))return 0;
    atomic_store_explicit(&vd.irq_seen,0,memory_order_relaxed);
    atomic_store_explicit(&vd.armed,1,memory_order_release);
    return os_owner_gic_enable(&vd.gic);
}
static int sequence_wait(unsigned picture)
{
    (void)os_owner_wait(vd_ready,NULL,vd.limit);
    if(atomic_load_explicit(&vd.irq_seen,memory_order_acquire)!=1)return 0;
    vd.seq_done.frame[picture].irq=vd.irq_ticks;
    return 1;
}

static int decode_pixels(const uint8_t *src,uint8_t *dst)
{
    if(vd.platform.SEQ_PLATFORM.bound)return refuse(VD_STEP_DECODE,0);
    vd.seq_done.requested=ss_counter_ticks();
    sequence_job job={0};
    if(!sequence_parse(&job,src,vd.seq_job.input_bytes))
        return refuse(VD_STEP_DECODE_INPUT,1);
    if(vd.seq_job.output_bytes<(size_t)sequence.pictures*vd.seq_done.picture_bytes)
        return refuse(VD_STEP_DECODE_OUTPUT,0);
    uint32_t irq[3];
    if(!vd_gic_words(irq)||((irq[0]|irq[1]|irq[2])&VD_INTID_BIT))
        return refuse(VD_STEP_DECODE_IRQ,0);
    const int mapped=sequence_memory(&job);
    if(mapped!=1)return mapped<0?vd_fault(VD_STEP_DECODE_MEMORY,0):refuse(VD_STEP_DECODE_MEMORY,0);
    sequence.completed=0;
    sequence.output=dst;
    const size_t input_bytes=sequence_start(&job);
    if(!input_bytes)return refuse(VD_STEP_DECODE_INPUT,2);
    /* Both codecs refill only the first input on continuation. HEVC always
     * publishes the entire zero-padded input, including after growth. */
    const unsigned publish=job.continuation?1:SEQUENCE_SPANS;
    for(unsigned i=0;i<publish;++i){
        const struct a733_iommu_span *s=&vd.spans[i];
        const enum aarch64_cache_op op=s->access==A733_IOMMU_READ?AARCH64_CACHE_CLEAN:AARCH64_CACHE_CLEAN_INVALIDATE;
        if(!aarch64_device_cache(op,(uintptr_t)s->physical,i?s->bytes:input_bytes))
            return refuse(VD_STEP_DECODE_MEMORY,i);
    }
    for(;;){
        if(!timely()||stopping())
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
            if(sequence.completed==sequence.pictures){
                /* The final copy passed both drain checks and the executor's
                 * deadline check. Keep VE0 prepared and its reference spans mapped
                 * until close. Only the job and its deadline end here. */
                vd.platform.SEQ_PLATFORM.bound=0;
                vd.platform.SEQ_PLATFORM.decoder.unit.deadline=0;
                return 1;
            }
            if(sequence_next())continue;
            return sequence_fail(VD_STEP_DECODE_STATUS);
        }
        if(state==sequence.run.state&&index==sequence.run.index){
            if(state==SEQ_WAIT&&!(sequence.run.status&1u))return sequence_fail(VD_STEP_DECODE_STATUS);
            /* Header flush exposes only a VLD busy bit. Precise waits also
             * bound retries when the register registry is busy. */
            os_owner_sleep_us(10);
        }
    }
}

const struct vd_sequence_ops SEQ_OPS={initialize_sequence,decode_pixels};
