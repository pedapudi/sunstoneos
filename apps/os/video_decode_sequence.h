/* The selected finite decoder uses the common owner, leases and stop path. */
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
enum { VGA_Y=640*480, VGA_C=VGA_Y/2, VGA_C_SLOT=(VGA_C+4095)&~4095 };
static const uint32_t vga_bytes[]={A733_H264_VGA_INPUT_BYTES,2*VGA_Y,2*VGA_C_SLOT,0x22000,
                                   2*A733_H264_VGA_MV_SLOT_BYTES,A733_H264_NEIGHBOR_BYTES};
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
static uint32_t sequence_bytes[HEVC_BUFFERS];
static void *hevc_parser;
static int hevc_reference;
#endif
enum { SEQUENCE_SPANS=sizeof(sequence_bytes)/sizeof(sequence_bytes[0]) };
static struct {
    struct a733_iommu_span spans[SEQUENCE_SPANS];
    struct os_iommu_iova ranges[SEQUENCE_SPANS];
    uint8_t *output;
    sequence_run run;
#if SUNSTONE_VDEC_CODEC == 264
    uint32_t frame_bytes[SS_VIDEO_DECODE_MAX_PICTURES];
#endif
    unsigned pictures,completed,dma_pending;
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
 * IOMMU scans complete the same drain proof used by the JPEG path. */
static int sequence_drained(uint64_t token)
{
    if(token!=VD_TOKEN)return -1;
    if(video_unit_enter(NULL,vd.limit)!=1)return 0;
    uint32_t status=0;
    const int read=a733_video_platform_native_read(NULL,VE+SEQ_STATUS,&status);
    (void)video_unit_leave(NULL);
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
           a733_video_platform_native_read,cookie,&mask)!=1)return -1;
    vd.done.frame[sequence.completed].trigger=ss_counter_ticks();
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
    vd_result *r=&vd.done;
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
    if(sequence.run.job.profile==A733_H264_VGA_STREAM){
        const unsigned slot=picture&1;
        const uint8_t *y=sequence_alias(A733_H264_Y)+slot*VGA_Y;
        const uint8_t *c=sequence_alias(A733_H264_C)+slot*VGA_C_SLOT;
        if(!aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)y,VGA_Y)||
           !aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)c,VGA_C_SLOT)||
           !sequence_tail(c,VGA_C,VGA_C_SLOT))return -1;
        uint8_t *out=sequence.output+(size_t)picture*A733_H264_VGA_OUTPUT_BYTES;
        memcpy(out,y,VGA_Y);
        memcpy(out+VGA_Y,c,VGA_C);
        return sequence_publish(token,picture,sequence.run.status);
    }
    const uint8_t *y=sequence_alias(A733_H264_Y)+picture*A733_H264_SLOT_BYTES;
    const uint8_t *c=sequence_alias(A733_H264_C)+picture*A733_H264_SLOT_BYTES;
    if(!aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)y,A733_H264_SLOT_BYTES)||
       !aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)c,A733_H264_SLOT_BYTES)||
       !sequence_tail(y,64*32,A733_H264_SLOT_BYTES)||!sequence_tail(c,32*16*2,A733_H264_SLOT_BYTES))return -1;
    uint8_t *out=sequence.output+(size_t)picture*A733_H264_OUTPUT_BYTES;
    for(unsigned row=0;row<32;++row)memcpy(out+row*48,y+row*64,48);
    for(unsigned plane=0;plane<2;++plane)
        for(unsigned row=0;row<16;++row)memcpy(out+1536+plane*384+row*24,c+plane*512+row*32,24);
    return sequence_publish(token,picture,sequence.run.status);
}
static int initialize_sequence(const struct a733_video_platform_config *config)
{
    static const struct a733_h264_platform_ops ops={video_unit_now,sequence_admit,sequence_attach,sequence_copy,
        video_unit_enter,video_unit_leave,a733_video_platform_native_read,sequence_write};
    return a733_h264_platform_init(&vd.platform,config,&ops,NULL);
}
/* Each access unit repeats the parameter sets. Emulation prevention
 * excludes the SPS start code from the encoded slice. Validate the whole
 * group before admitting its IDR, including the frame numbers of all P slices. */
static int parse_vga(sequence_job *job,const uint8_t *input,size_t bytes)
{
    size_t config=0;
    unsigned count=0;
    if(bytes<5||bytes>SS_VIDEO_DECODE_MAX_PICTURES*A733_H264_VGA_INPUT_BYTES||
       input[0]||input[1]||input[2]||input[3]!=1)return 0;
    for(size_t at=0;at<bytes;){
        if(count==SS_VIDEO_DECODE_MAX_PICTURES||!timely()||stopping())return 0;
        size_t end=at+5;
        while(end+4<bytes){
            if(end-at>A733_H264_VGA_INPUT_BYTES)return 0;
            if(!input[end]&&!input[end+1]&&!input[end+2]&&input[end+3]==1&&(input[end+4]&31)==7)break;
            ++end;
        }
        if(end+4>=bytes)end=bytes;
        struct a733_h264_picture picture;
        size_t prefix;
        if(!a733_h264_parse_stream(A733_H264_VGA_STREAM,input+at,end-at,count,&picture,&prefix))return 0;
        if(count&&(prefix!=config||memcmp(input,input+at,config)))return 0;
        config=prefix;
        sequence.frame_bytes[count++]=end-at;
        at=end;
    }
    job->profile=A733_H264_VGA_STREAM;
    job->input=input;
    job->input_bytes=A733_H264_VGA_INPUT_BYTES;
    sequence.pictures=count;
    vd.done.picture_bytes=A733_H264_VGA_OUTPUT_BYTES;
    return 1;
}
static int sequence_parse(sequence_job *job,const uint8_t *input,size_t bytes,
                          struct a733_h264_sequence *parsed)
{
    if(vd.job.first_picture_bytes)return 0;
    if(vd.job.codec==SS_VIDEO_DECODE_H264_VGA)return parse_vga(job,input,bytes);
    if(vd.job.codec!=SS_VIDEO_DECODE_H264||bytes>A733_H264_INPUT_BYTES||!a733_h264_parse_sequence(input,bytes,parsed))return 0;
    for(unsigned i=0;i<parsed->count;++i)
        if(parsed->pictures[i].width!=48||parsed->pictures[i].height!=32)return 0;
    job->input=input;
    job->input_bytes=bytes;
    sequence.pictures=parsed->count;
    vd.done.picture_bytes=A733_H264_OUTPUT_BYTES;
    return 1;
}
static void vga_fill(void)
{
    const struct a733_h264_picture *p=&sequence.run.picture;
    memcpy(sequence_alias(A733_H264_INPUT),sequence.run.job.input+p->slice_offset,p->slice_bytes);
}
static int vga_next(void)
{
    /* COPIED follows both drain checks. Refill just the input slot, preserving
     * the previous picture, its motion vectors and the shared decoder state. */
    sequence_run *run=&sequence.run;
    const size_t previous=run->picture.slice_bytes;
    run->job.input+=run->frame_bytes;
    if(a733_h264_stream_next(run,sequence.frame_bytes[sequence.completed],sequence.completed)!=1)return 0;
    uint8_t *input=sequence_alias(A733_H264_INPUT);
    const size_t bytes=run->picture.slice_bytes;
    vga_fill();
    if(bytes<previous)memset(input+bytes,0,previous-bytes);
    const size_t changed=bytes>previous?bytes:previous;
    return aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)input,(changed+63)&~(size_t)63);
}
static int sequence_start(sequence_job *job,const struct a733_h264_sequence *parsed)
{
    if(job->profile==A733_H264_VGA_STREAM){
        if(!a733_h264_stream_begin(&sequence.run,a733_video_platform_h264_ops(),&vd.platform,job,
                                   sequence.frame_bytes[0],vd.limit))return 0;
        vga_fill();
        for(unsigned i=0;i<2;++i)
            memset(sequence_alias(A733_H264_C)+i*VGA_C_SLOT+VGA_C,VD_POISON,VGA_C_SLOT-VGA_C);
        return 1;
    }
    for(unsigned i=0;i<parsed->count;++i){
        const struct a733_h264_picture *p=&parsed->pictures[i];
        memcpy(sequence_alias(A733_H264_INPUT)+i*A733_H264_SLOT_BYTES,job->input+p->slice_offset,p->slice_bytes);
        memset(sequence_alias(A733_H264_Y)+i*A733_H264_SLOT_BYTES+64*32,VD_POISON,A733_H264_SLOT_BYTES-64*32);
        memset(sequence_alias(A733_H264_C)+i*A733_H264_SLOT_BYTES+32*16*2,VD_POISON,A733_H264_SLOT_BYTES-32*16*2);
    }
    return a733_h264_begin(&sequence.run,a733_video_platform_h264_ops(),&vd.platform,job,vd.limit);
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
    uint8_t *dst=sequence.output+(size_t)picture*vd.done.picture_bytes;
    for(unsigned plane=0;plane<2;++plane){
        const uint8_t *src=out+plane*layout->luma;
        for(unsigned row=0;row<(plan->height>>plane);++row){
            memcpy(dst,src+row*layout->stride,plan->width);
            dst+=plan->width;
        }
    }
    const int published=sequence_publish(token,picture,sequence.run.status);
    if(published==1&&sequence.completed==sequence.pictures)hevc_reference=1;
    return published;
}
static int initialize_sequence(const struct a733_video_platform_config *config)
{
    static const struct a733_hevc_platform_ops ops={video_unit_now,sequence_admit,sequence_attach,sequence_copy,
        video_unit_enter,video_unit_leave,a733_video_platform_native_read,sequence_write};
    return a733_hevc_platform_init(&vd.platform,config,&ops,NULL);
}
static int sequence_parse(sequence_job *job,const uint8_t *input,size_t bytes)
{
    if(vd.job.codec!=SS_VIDEO_DECODE_HEVC)return 0;
    const size_t parser_bytes=a733_hevc_parser_bytes();
    job->continuation=!vd.job.first_picture_bytes;
    const struct a733_hevc_plan *previous=NULL;
    if(job->continuation){
        if(!vd.attached||!hevc_reference||sequence.run.state!=HEVC_COPIED)return 0;
        previous=&sequence.run.job.plan;
    }else{
        /* A fresh VPS replaces the previous parameter sets, even on refusal. */
        hevc_reference=0;
        if(!hevc_parser)hevc_parser=os_owner_memory(parser_bytes,0,OS_MEMORY_CACHED);
    }
    if(!hevc_parser||!a733_hevc_parse(input,bytes,vd.job.first_picture_bytes,hevc_parser,
                                       parser_bytes,previous,&job->plan))return 0;
    struct a733_hevc_layout layout;
    if(!a733_hevc_layout(&job->plan,&layout))return 0;
    for(unsigned i=0;i<HEVC_BUFFERS;++i){
        if(vd.attached&&i<=HEVC_INPUT1&&layout.bytes[i]<=sequence.spans[i].bytes)
            layout.bytes[i]=sequence.spans[i].bytes;
        if(vd.attached&&layout.bytes[i]!=sequence.spans[i].bytes)return 0;
        sequence_bytes[i]=layout.bytes[i];
    }
    job->input=input;
    job->input_bytes=bytes;
    sequence.pictures=job->plan.count;
    vd.done.width=job->plan.width;
    vd.done.height=job->plan.height;
    vd.done.picture_bytes=job->plan.width*job->plan.height*3/2;
    return 1;
}
static int sequence_start(sequence_job *job)
{
    if(!a733_hevc_begin(&sequence.run,a733_video_platform_hevc_ops(),&vd.platform,job,vd.limit))return 0;
    hevc_reference=0;
    const size_t used=sequence.run.layout.luma*3/2;
    for(unsigned i=0;i<sequence.pictures;++i){
        const struct a733_hevc_picture *p=&job->plan.pictures[i];
        uint8_t *input=sequence_alias(HEVC_INPUT0+i);
        memcpy(input,job->input+p->offset,p->bytes);
        if(job->continuation)memset(input+p->bytes,0,sequence_bytes[HEVC_INPUT0+i]-p->bytes);
        const unsigned slot=HEVC_OUTPUT0+(job->plan.first_slot^i);
        memset(sequence_alias(slot)+used,VD_POISON,sequence_bytes[slot]-used);
    }
    return 1;
}
static int sequence_next(void){return a733_hevc_next(&sequence.run);}
#endif

static int sequence_memory(sequence_job *job)
{
    const uint32_t *sizes=sequence_bytes;
#if SUNSTONE_VDEC_CODEC == 264
    if(job->profile==A733_H264_VGA_STREAM)sizes=vga_bytes;
#endif
    for(unsigned i=0;i<SEQUENCE_SPANS;++i){
        const uint32_t bytes=sizes[i];
        unsigned alignment=4096,access=A733_IOMMU_READ|A733_IOMMU_WRITE;
#if SUNSTONE_VDEC_CODEC == 264
        if(i==A733_H264_NEIGHBOR)alignment=16384;
        if(i==A733_H264_INPUT)access=A733_IOMMU_READ;
#else
        if(i==HEVC_INPUT0||i==HEVC_INPUT1)access=A733_IOMMU_READ;
#endif
        /* The H.264 profiles differ at the first span. Refuse a size change
         * while mapped. After close, replace mismatched pages individually
         * so an allocation failure can leave either size at each index. */
        struct a733_iommu_span *span=&sequence.spans[i];
        if(span->physical&&span->bytes!=bytes){
            if(sequence.ranges[i].masters||!os_owner_private_memory_release(sequence_alias(i)))return 0;
            span->physical=0;
        }
        if(span->physical)memset(sequence_alias(i),0,bytes);
        else{
            void *memory=os_owner_memory_below(bytes,4096,OS_MEMORY_CACHED,A733_IOMMU_PHYSICAL_LIMIT);
            if(!memory)return 0;
            *span=(struct a733_iommu_span){0,(uintptr_t)memory,bytes,access};
        }
        if(!sequence.ranges[i].masters&&
           os_iommu_iova(bytes,alignment,&span->iova,&sequence.ranges[i],A733_VIDEO_DEC_MASTERS,alignment)!=1)
            return 0;
        job->buffers[i].iova=span->iova;
        job->buffers[i].bytes=bytes;
    }
    return 1;
}
static int sequence_fail(unsigned step)
{
    /* An expired software wait does not prove VE DMA stopped. Retain its
     * spans and let the failure path hold the board until WDT0 resets it. */
    if(sequence.dma_pending)vd.platform.decoder.unit.uncertain=1;
    return fault(step,(uint32_t)sequence.run.state<<16|sequence.run.index);
}
static int sequence_arm(void)
{
    uint32_t irq[3];
    if(!gic_words(irq)||((irq[0]|irq[1]|irq[2])&VD_INTID_BIT))return 0;
    atomic_store_explicit(&vd.irq_seen,0,memory_order_relaxed);
    atomic_store_explicit(&vd.armed,1,memory_order_release);
    return os_owner_gic_enable(&vd.gic);
}
static int sequence_wait(unsigned picture)
{
    (void)os_owner_wait(decode_ready,NULL,vd.limit);
    if(atomic_load_explicit(&vd.irq_seen,memory_order_acquire)!=1)return 0;
    vd.done.frame[picture].irq=vd.irq_ticks;
    return 1;
}

static int decode_pixels(const uint8_t *src,uint8_t *dst)
{
    if(vd.platform.bound)return refuse(VD_STEP_DECODE,0);
    vd.done.requested=ss_counter_ticks();
    sequence_job job={0};
#if SUNSTONE_VDEC_CODEC == 264
    struct a733_h264_sequence parsed;
    if(!sequence_parse(&job,src,vd.job.input_bytes,&parsed))
#else
    if(!sequence_parse(&job,src,vd.job.input_bytes))
#endif
        return refuse(VD_STEP_DECODE_INPUT,1);
    if(vd.job.output_bytes<(size_t)sequence.pictures*vd.done.picture_bytes)
        return refuse(VD_STEP_DECODE_OUTPUT,0);
    uint32_t irq[3];
    if(!gic_words(irq)||((irq[0]|irq[1]|irq[2])&VD_INTID_BIT))
        return refuse(VD_STEP_DECODE_IRQ,0);
    if(!sequence_memory(&job))return refuse(VD_STEP_DECODE_MEMORY,0);
    sequence.run=(sequence_run){0};
    sequence.completed=0;
    sequence.output=dst;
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
                 * deadline check. Keep VE0 prepared and its fixed spans mapped
                 * until close. Only the job and its deadline end here. */
                vd.platform.bound=0;
                vd.platform.decoder.unit.deadline=0;
                return 1;
            }
#if SUNSTONE_VDEC_CODEC == 264
            if(job.profile==A733_H264_VGA_STREAM&&vga_next())continue;
#else
            if(a733_hevc_next(&sequence.run))continue;
#endif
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
