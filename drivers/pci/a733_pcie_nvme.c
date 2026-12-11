/* Register layout, queue setup and command fields follow the pinned GPL-2.0+
 * U-Boot polled driver (drivers/nvme/nvme.c and nvme.h); see source.json. */
#include "a733_pcie_nvme.h"
#include "a733_range.h"
#include "dma_address_width.h"
#include <string.h>
#define PAGE DEVICE_MEMORY_PAGE
#define ADMIN_DEPTH 2u /* One admin command plus the empty SQ entry. */
#define PRP_ENTRIES (PAGE / sizeof(uint64_t))
#define NLB_MAX (UINT32_C(1) << 16) /* Zero-based 16-bit Read Number of Logical Blocks. */
#define CC_ENABLE UINT32_C(0x00460001) /* EN, 4 KiB pages, NVM, IOSQES 6, IOCQES 4. */
#define CC_SHUTDOWN (CC_ENABLE|UINT32_C(0x4000)) /* SHN normal. */
#define AQA ((ADMIN_DEPTH-1)<<16|(ADMIN_DEPTH-1))
enum { FUNCTION,CHECK,CONFIGURE,ENABLING,IDENTIFY_CONTROLLER,IDENTIFY_NAMESPACE,
    QUEUES,CREATE_CQ,CREATE_SQ,READY,READ,DONE,DELETE_SQ,DELETE_CQ,SHUTDOWN,
    SHUTDOWN_WAIT,STOP,PORT,STOPPED };
enum { ASQ,ACQ,IOSQ,IOCQ,IDENTIFY,DATA };
static volatile uint32_t *region(const struct a733_pcie_nvme *n,unsigned index)
{return (volatile uint32_t *)(n->memory.cpu+n->offsets[index]);}
static uint64_t physical(const struct a733_pcie_nvme *n,unsigned index)
{return n->memory.physical+n->offsets[index];}
static size_t pages(size_t bytes)
{return bytes/PAGE+(bytes%PAGE!=0);}
static uint8_t byte(const struct a733_pcie_nvme *n,unsigned at)
{return ((const volatile uint8_t *)region(n,IDENTIFY))[at];}
static uint32_t doorbell(const struct a733_pcie_nvme *n,unsigned queue,unsigned completion)
{return 0x1000+(2*queue+completion)*n->stride;}
static int rd(struct a733_pcie_nvme *n,uint32_t offset,uint32_t *v)
{return a733_pcie_function_read(&n->function,0,offset,v);}
static int wr(struct a733_pcie_nvme *n,uint32_t offset,uint32_t v)
{uint32_t got;return a733_pcie_function_write(&n->function,0,offset,v)&&rd(n,offset,&got)&&got==v;}
static void fail(struct a733_pcie_nvme *n)
{n->failed=1;if(n->lease.generation)(void)device_memory_retain(n->pool,n->lease);}
static void clear(volatile uint32_t *base,size_t bytes)
{for(size_t i=0;i<bytes/sizeof(*base);++i)base[i]=0;}
/* The one command each stage may submit. Returns its queue, or -1. */
static int build_admin(const struct a733_pcie_nvme *n,uint32_t c[16])
{
    unsigned opcode,prp=0;
    for(unsigned i=0;i<16;++i)c[i]=0;
    switch(n->stage){
    case IDENTIFY_CONTROLLER:opcode=6;prp=IDENTIFY;c[10]=1;break;
    case IDENTIFY_NAMESPACE:opcode=6;prp=IDENTIFY;c[1]=n->config.namespace_id;break;
    case QUEUES:opcode=9;c[10]=7;break; /* Number of Queues: one SQ and one CQ. */
    case CREATE_CQ:
        opcode=5;prp=IOCQ;c[10]=(n->depth-1)<<16|1;
        c[11]=(n->function.config.irq!=A733_PCIE_IRQ_POLL?2u:0)|1u; /* Vector 0, contiguous. */
        break;
    case CREATE_SQ:opcode=1;prp=IOSQ;c[10]=(n->depth-1)<<16|1;c[11]=1u<<16|1u;break;
    case DELETE_SQ:opcode=0;c[10]=1;break;
    case DELETE_CQ:opcode=4;c[10]=1;break;
    default:return 0;
    }
    c[0]=opcode|(uint32_t)n->command_id<<16;
    if(prp){c[6]=(uint32_t)physical(n,prp);c[7]=(uint32_t)(physical(n,prp)>>32);}
    return 1;
}
static int submit_admin(struct a733_pcie_nvme *n,uint64_t now)
{
    uint32_t c[16];
    if(!build_admin(n,c))return 0;
    volatile uint32_t *entry=region(n,ASQ)+16*n->tail[0];
    for(unsigned i=0;i<16;++i)entry[i]=c[i];
    unsigned next=(n->tail[0]+1)%ADMIN_DEPTH;
    if(!a733_pcie_function_write(&n->function,0,doorbell(n,0,0),next))return 0;
    n->tail[0]=(uint16_t)next;n->pending=1;n->deadline=now+n->config.timeout_us;return 1;
}
/* The controller-status read after phase observation supplies the native
 * barriers before reading the rest of the entry and the corresponding data. */
static int completion(struct a733_pcie_nvme *n,unsigned q,uint32_t *entry2,uint32_t *entry3)
{
    volatile uint32_t *entry=region(n,q?IOCQ:ACQ)+4*n->head[q];
    uint32_t status;
    if(((entry[3]>>16)&1)!=n->phase[q])return 0;
    if(!rd(n,0x1c,&status)||(status&0xf)!=1)return -1;
    *entry2=entry[2];*entry3=entry[3];
    return (*entry2>>16)==q&&!(*entry3>>17)?1:-1;
}
static int ack(struct a733_pcie_nvme *n,unsigned q,unsigned depth)
{
    unsigned next=(n->head[q]+1)%depth;
    n->cq_ack=1;
    if(!a733_pcie_function_write(&n->function,0,doorbell(n,q,1),next))return -1;
    n->cq_ack=0;
    if(!next)n->phase[q]^=1;
    n->head[q]=(uint16_t)next;
    return 1;
}
static int complete_admin(struct a733_pcie_nvme *n)
{
    uint32_t dw2,dw3;
    int result=completion(n,0,&dw2,&dw3);
    if(result<=0)return result;
    if((uint16_t)dw3!=n->command_id||(uint16_t)dw2!=n->tail[0]||ack(n,0,ADMIN_DEPTH)<0)return -1;
    n->pending=0;++n->command_id;
    return 1;
}
/* NVMe Base 2.0c section 4.1.1. PRP2 points directly to the second data
 * page for two-page transfers. For longer transfers it points to a list.
 * A non-final list page uses its last entry to point to the next list page. */
static int build_read(const struct a733_pcie_nvme *n,unsigned index,uint32_t c[16],int publish)
{
    const struct a733_pcie_nvme_read_request *r=&n->config.reads[index].request;
    size_t offset=n->data_stride*index;
    uint64_t data=physical(n,DATA)+offset;
    size_t remaining=pages((size_t)r->blocks<<n->identity.lba_shift)-1;
    uint64_t list_address=data+n->data_pages*PAGE;
    uint64_t prp2=remaining>1?list_address:remaining?data+PAGE:0;
    memset(c,0,16*sizeof(*c));
    c[0]=2|(uint32_t)(uint16_t)(n->io_id+index)<<16;
    c[1]=n->config.namespace_id;
    c[6]=(uint32_t)data;c[7]=(uint32_t)(data>>32);
    c[8]=(uint32_t)prp2;c[9]=(uint32_t)(prp2>>32);
    c[10]=(uint32_t)r->lba;c[11]=(uint32_t)(r->lba>>32);c[12]=r->blocks-1;
    if(remaining<=1)return 1;
    volatile uint64_t *list=(volatile uint64_t *)(n->memory.cpu+n->offsets[DATA]+offset+n->data_pages*PAGE);
    data+=PAGE;
    while(remaining){
        size_t entries=remaining>PRP_ENTRIES?PRP_ENTRIES-1:remaining;
        for(size_t j=0;j<entries;++j,data+=PAGE){
            if(publish)list[j]=data;
            else if(list[j]!=data)return 0;
        }
        remaining-=entries;
        if(remaining){
            list_address+=PAGE;
            if(publish)list[PRP_ENTRIES-1]=list_address;
            else if(list[PRP_ENTRIES-1]!=list_address)return 0;
            list+=PRP_ENTRIES;
        }
    }
    return 1;
}
static int entry_matches(const volatile uint32_t *entry,const uint32_t command[16])
{
    for(unsigned i=0;i<16;++i)
        if(entry[i]!=command[i])return 0;
    return 1;
}
static int step_reads(struct a733_pcie_nvme *n,uint64_t now)
{
    if(!n->in_flight){
        unsigned tail=n->tail[1];
        for(unsigned i=0;i<n->batch_count;++i){
            uint32_t command[16];
            if(!build_read(n,i,command,1))return 0;
            volatile uint32_t *entry=region(n,IOSQ)+16*tail;
            for(unsigned j=0;j<16;++j)entry[j]=command[j];
            tail=(tail+1)%n->depth;
        }
        if(!a733_pcie_function_write(&n->function,0,doorbell(n,1,0),tail))return 0;
        n->tail[1]=(uint16_t)tail;
        n->in_flight=n->batch_count;
        n->deadline=now+n->config.timeout_us;
        return 1;
    }
    while(n->in_flight){
        uint32_t dw2,dw3;
        int result=completion(n,1,&dw2,&dw3);
        if(result<=0)return !result&&now<n->deadline;
        unsigned index=(uint16_t)(dw3-n->io_id);
        /* Every submitted CID must complete before SQ entries are reused.
         * SQHD may already cover other commands in the same batch. */
        if(index>=n->batch_count||n->config.reads[index].done||
           (uint16_t)dw2>=n->depth||ack(n,1,n->depth)<0)return 0;
        n->config.reads[index].done=1;
        --n->in_flight;
    }
    n->io_id=(uint16_t)(n->io_id+n->batch_count);
    n->stage=DONE;
    return 1;
}
static void text(const struct a733_pcie_nvme *n,char *out,unsigned at,unsigned bytes)
{for(unsigned i=0;i<bytes;++i)out[i]=(char)byte(n,at+i);}
static uint32_t word(const struct a733_pcie_nvme *n,unsigned at)
{return byte(n,at)|(uint32_t)byte(n,at+1)<<8|(uint32_t)byte(n,at+2)<<16|(uint32_t)byte(n,at+3)<<24;}
/* Record one admin result and choose the next stage. */
static int completed(struct a733_pcie_nvme *n)
{
    struct a733_pcie_nvme_identity *id=&n->identity;
    switch(n->stage){
    case IDENTIFY_CONTROLLER:
        id->vendor=(uint16_t)(byte(n,0)|byte(n,1)<<8);
        id->subsystem_vendor=(uint16_t)(byte(n,2)|byte(n,3)<<8);
        text(n,id->serial,4,20);text(n,id->model,24,40);text(n,id->firmware,64,8);
        id->mdts=byte(n,77);id->version=word(n,80);id->namespaces=word(n,516);
        if(id->vendor!=n->config.vendor||id->namespaces<n->config.namespace_id)return 0;
        clear(region(n,IDENTIFY),PAGE);n->stage=IDENTIFY_NAMESPACE;return 1;
    case IDENTIFY_NAMESPACE: {
        /* NVM Command Set 1.0c, Figures 97 and 98. FLBAS splits the six-bit
         * format index around the metadata placement bit. Require an entry for
         * the reported index before using its size to build the DMA list. */
        id->blocks=word(n,0)|(uint64_t)word(n,4)<<32;
        unsigned flbas=byte(n,26),last_format=byte(n,25);
        unsigned format=(flbas&0xf)|((flbas&0x60)>>1);
        if(!id->blocks||last_format>0x3f||format>last_format)return 0;
        uint32_t lbaf=word(n,128+4*format);
        id->lba_shift=(lbaf>>16)&255;
        if((lbaf&0xffff)||id->lba_shift<9||id->lba_shift>=sizeof(size_t)*8)return 0;
        /* MDTS is a power of two in units of CAP.MPSMIN. check() requires
         * MPSMIN=0 (4 KiB). MDTS=0 declares no controller size limit. */
        size_t bytes=n->config.read_bytes;
        if(id->mdts&&id->mdts<sizeof(bytes)*8-12){
            size_t mdts=(size_t)PAGE<<id->mdts;
            if(bytes>mdts)bytes=mdts;
        }
        size_t blocks=bytes>>id->lba_shift;
        if(blocks>NLB_MAX)blocks=NLB_MAX;
        if(blocks>id->blocks)blocks=(size_t)id->blocks;
        if(!blocks)return 0;
        id->max_read_blocks=(uint32_t)blocks;
        n->stage=QUEUES;return 1;
    }
    case QUEUES:n->stage=CREATE_CQ;return 1;
    case CREATE_CQ:n->stage=CREATE_SQ;return 1;
    case CREATE_SQ:n->stage=READY;return 1;
    case DELETE_SQ:n->stage=DELETE_CQ;return 1;
    case DELETE_CQ:n->stage=SHUTDOWN;return 1;
    default:return 0;
    }
}
/* A cold controller with the NVM command set, 4 KiB pages and doorbells
 * inside BAR0. CAP.TO bounds enabling in 500 ms units. */
static int check(struct a733_pcie_nvme *n)
{
    uint32_t lo,hi,version,cc,status;
    if(!rd(n,0,&lo)||!rd(n,4,&hi)||!rd(n,8,&version)||!rd(n,0x14,&cc)||!rd(n,0x1c,&status))return 0;
    uint64_t cap=(uint64_t)hi<<32|lo;
    n->stride=UINT32_C(4)<<((cap>>32)&15);n->ready_us=((cap>>24)&255)*UINT64_C(500000);
    /* CAP.MQES is zero-based. The SQ keeps one entry empty to tell full
     * from empty (NVMe Base 2.0c section 3.3.2.6). */
    if(n->depth>(cap&0xffff)+1||!n->ready_us||!((cap>>37)&1)||((cap>>48)&15)||version<0x00010000u||cc||status||
       n->function.bars[0].bytes<0x1000+4*n->stride)return 0;
    n->stage=CONFIGURE;return 1;
}
/* Admin queues, then memory and bus mastering to the device, then enable. */
static int configure(struct a733_pcie_nvme *n,uint64_t now)
{
    uint64_t sq=physical(n,ASQ),cq=physical(n,ACQ);
    if(!wr(n,0x24,AQA)||!wr(n,0x28,(uint32_t)sq)||!wr(n,0x2c,(uint32_t)(sq>>32))||
       !wr(n,0x30,(uint32_t)cq)||!wr(n,0x34,(uint32_t)(cq>>32)))return 0;
    struct device_memory_allocation *a=device_memory_lookup(n->pool,n->lease);
    if(!a||a->state!=DEVICE_MEMORY_CPU)return 0;
    a->state=DEVICE_MEMORY_DEVICE;
    if(!a733_pcie_function_master(&n->function,1)||!a733_pcie_function_write(&n->function,0,0x14,CC_ENABLE))return 0;
    n->deadline=now+n->ready_us;n->stage=ENABLING;return 1;
}
static int step(struct a733_pcie_nvme *n)
{
    uint64_t now=n->function.port->last_now;uint32_t status;
    switch(n->stage){
    case CHECK:return check(n);
    case CONFIGURE:return configure(n,now);
    case ENABLING:
        if(!rd(n,0x1c,&status)||(status&2))return 0;
        if(status&1)n->stage=IDENTIFY_CONTROLLER;
        return (status&1)||now<n->deadline;
    case READY:case DONE:return rd(n,0x1c,&status)&&(status&0xf)==1;
    case READ:return step_reads(n,now);
    case SHUTDOWN:
        if(!a733_pcie_function_write(&n->function,0,0x14,CC_SHUTDOWN))return 0;
        n->deadline=now+n->config.timeout_us;n->stage=SHUTDOWN_WAIT;return 1;
    case SHUTDOWN_WAIT:
        /* Shutdown complete: no further queue or data DMA; then clear BME. */
        if(!rd(n,0x1c,&status)||(status&2))return 0;
        if(((status>>2)&3)!=2)return now<n->deadline;
        if(!a733_pcie_function_master(&n->function,0))return 0;
        n->stage=STOP;return 1;
    default:
        if(!n->pending)return submit_admin(n,now);
        int r=complete_admin(n);
        if(r<0)return 0;
        if(!r)return now<n->deadline;
        return completed(n);
    }
}
int a733_pcie_nvme_init(struct a733_pcie_nvme *n,struct a733_pcie *p,
    const struct a733_pcie_nvme_config *c,struct device_memory_pool *pool,
    const struct a733_pcie_irq_ops *irq)
{
    if(!n||n->self||!p||p->self!=p||!c||!c->identity||!c->timeout_us||c->timeout_us>30000000||
       !c->namespace_id||c->namespace_id==UINT32_MAX||!pool||!pool->initialized||
       pool->memory_type!=DEVICE_MEMORY_NON_CACHEABLE||!c->reads||
       !c->read_concurrency||c->read_concurrency>UINT16_MAX||c->read_bytes<512||
       !a733_ranges_disjoint(n,sizeof(*n),c,sizeof(*c))||!a733_ranges_disjoint(n,sizeof(*n),pool,sizeof(*pool))||
       !a733_ranges_disjoint(n,sizeof(*n),(void *)pool->backing.cpu,pool->backing.bytes)||
       !a733_ranges_disjoint(n,sizeof(*n),p,sizeof(*p))||a733_pcie_output_outside(p,n,sizeof(*n))!=1)return 0;
    size_t state_bytes=c->read_concurrency*sizeof(*c->reads);
    if(!a733_ranges_disjoint(c->reads,state_bytes,n,sizeof(*n))||
       !a733_ranges_disjoint(c->reads,state_bytes,p,sizeof(*p))||
       !a733_ranges_disjoint(c->reads,state_bytes,pool,sizeof(*pool))||
       !a733_ranges_disjoint(c->reads,state_bytes,(void *)pool->backing.cpu,pool->backing.bytes)||
       a733_pcie_output_outside(p,c->reads,state_bytes)!=1)return 0;
    unsigned depth=c->read_concurrency+1;
    size_t data_pages=pages(c->read_bytes),list_pages=data_pages<=2?0:(data_pages-3)/(PRP_ENTRIES-1)+1;
    size_t io_cq=(2+pages(depth*64))*PAGE,identify=io_cq+pages(depth*16)*PAGE,data=identify+PAGE;
    if(data>pool->backing.bytes||
       data_pages+list_pages>(pool->backing.bytes-data)/PAGE/c->read_concurrency)return 0;
    size_t stride=(data_pages+list_pages)*PAGE,needed=data+c->read_concurrency*stride;
    *n=(struct a733_pcie_nvme){.self=n,.pool=pool,.config=*c,.phase={1,1},.depth=depth,
        .offsets={0,PAGE,2*PAGE,io_cq,identify,data},.data_pages=data_pages,.data_stride=stride};
    /* Queue bases and PRP entries carry 64 bits, but the root port's inbound
     * width is unknown: a pool above 4 GiB could reach another address. */
    if(!device_memory_acquire(pool,p->config.owner,needed,&n->lease,&n->memory)||
       n->memory.cpu!=n->memory.physical||
       !a733_extent_within(0,DMA_ADDRESS_32BIT_LIMIT,n->memory.physical,n->memory.bytes)){
        if(n->lease.generation)(void)device_memory_release(pool,n->lease);
        n->self=NULL;return 0;
    }
    const struct a733_pcie_function_config f={.identity=c->identity,.vendor=c->vendor,
        .device=c->device,.class_code=A733_PCIE_NVME_CLASS,.function=c->function,.irq=c->irq,
        .vectors=c->vectors,.write_allowed=a733_pcie_nvme_write_allowed,.driver=n};
    if(!a733_pcie_function_init(&n->function,p,&f,pool,irq)){
        (void)device_memory_release(pool,n->lease);n->self=NULL;return 0;
    }
    clear(region(n,ASQ),data);
    return 1;
}
enum a733_pcie_result a733_pcie_nvme_poll(struct a733_pcie_nvme *n)
{
    if(!n||n->self!=n)return A733_PCIE_INVALID;
    if(n->failed)return A733_PCIE_RETAINED;
    if(n->stage==STOPPED)return A733_PCIE_STOPPED;
    struct a733_pcie_function *f=&n->function;struct a733_pcie *p=f->port;
    enum a733_pcie_result r;
    if(n->stage==FUNCTION||n->stage==STOP){
        r=a733_pcie_function_poll(f);
        if(r==A733_PCIE_READY&&n->stage==FUNCTION)n->stage=CHECK;
        else if(r==A733_PCIE_STOPPED&&n->stage==STOP)n->stage=PORT;
        else if(r!=A733_PCIE_PENDING&&r!=A733_PCIE_BUSY){fail(n);return A733_PCIE_RETAINED;}
        return A733_PCIE_PENDING;
    }
    if(n->stage==PORT){
        r=a733_pcie_stop(p,p->config.lifetime_deadline);
        if(r==A733_PCIE_STOPPED){
            (void)device_memory_retain(n->pool,n->lease);n->stage=STOPPED;return A733_PCIE_STOPPED;
        }
        if(r!=A733_PCIE_PENDING&&r!=A733_PCIE_BUSY){fail(n);return A733_PCIE_RETAINED;}
        return A733_PCIE_PENDING;
    }
    uint32_t events=0;
    r=a733_pcie_function_begin(f,p->config.lifetime_deadline,&events);
    if(r!=A733_PCIE_READY){
        if(r!=A733_PCIE_BUSY&&r!=A733_PCIE_PENDING){fail(n);return A733_PCIE_RETAINED;}
        return A733_PCIE_PENDING;
    }
    n->events|=events;
    r=a733_pcie_function_end(f,step(n));
    if(r!=A733_PCIE_READY&&r!=A733_PCIE_BUSY){fail(n);return A733_PCIE_RETAINED;}
    if(n->stage==STOP&&!a733_pcie_function_stop(f)){fail(n);return A733_PCIE_RETAINED;}
    return n->stage==READY||n->stage==DONE?A733_PCIE_READY:A733_PCIE_PENDING;
}
static int output_allowed(const struct a733_pcie_nvme *n,void *out,size_t bytes)
{
    return n&&n->self==n&&bytes&&a733_ranges_disjoint(out,bytes,n,sizeof(*n))&&
        a733_ranges_disjoint(out,bytes,n->config.reads,n->config.read_concurrency*sizeof(*n->config.reads))&&
        a733_ranges_disjoint(out,bytes,n->pool,sizeof(*n->pool))&&
        a733_ranges_disjoint(out,bytes,(void *)n->pool->backing.cpu,n->pool->backing.bytes)&&
        a733_pcie_output_outside(n->function.port,out,bytes)==1;
}
enum a733_pcie_result a733_pcie_nvme_identity(struct a733_pcie_nvme *n,struct a733_pcie_nvme_identity *out)
{
    if(!output_allowed(n,out,sizeof(*out)))return A733_PCIE_INVALID;
    if(n->failed)return A733_PCIE_RETAINED;
    if(n->stage!=READY&&n->stage!=DONE)return A733_PCIE_PENDING;
    *out=n->identity;return A733_PCIE_READY;
}
int a733_pcie_nvme_submit_reads(struct a733_pcie_nvme *n,
    const struct a733_pcie_nvme_read_request *requests,unsigned count)
{
    if(!n||n->self!=n||n->failed||n->stage!=READY||!requests||!count||count>n->config.read_concurrency)return 0;
    size_t bytes=count*sizeof(*requests);
    if(!a733_ranges_disjoint(requests,bytes,n->config.reads,n->config.read_concurrency*sizeof(*n->config.reads))||
       !a733_ranges_disjoint(requests,bytes,(void *)n->pool->backing.cpu,n->pool->backing.bytes))return 0;
    for(unsigned i=0;i<count;++i){
        uint32_t blocks=requests[i].blocks;
        if(!blocks||blocks>n->identity.max_read_blocks||requests[i].lba>n->identity.blocks-blocks)return 0;
    }
    for(unsigned i=0;i<count;++i)
        n->config.reads[i]=(struct a733_pcie_nvme_read_state){.request=requests[i]};
    n->batch_count=count;n->unread=count;n->stage=READ;
    return 1;
}
int a733_pcie_nvme_read(struct a733_pcie_nvme *n,uint64_t lba)
{
    if(!n||n->self!=n||n->stage!=READY)return 0;
    struct a733_pcie_nvme_read_request request={lba,(size_t)A733_PCIE_NVME_BYTES>>n->identity.lba_shift};
    return a733_pcie_nvme_submit_reads(n,&request,1);
}
enum a733_pcie_result a733_pcie_nvme_copy_read(struct a733_pcie_nvme *n,unsigned index,void *out,size_t bytes)
{
    if(!output_allowed(n,out,bytes))return A733_PCIE_INVALID;
    if(n->failed)return A733_PCIE_RETAINED;
    if(n->stage!=DONE)return A733_PCIE_PENDING;
    if(index>=n->batch_count||!n->config.reads[index].done||
       bytes!=((size_t)n->config.reads[index].request.blocks<<n->identity.lba_shift))return A733_PCIE_INVALID;
    /* DONE follows all phase observations and their acquire barriers.
     * Completed data stays owned by this batch until the last copy. */
    const void *data=(const void *)(n->memory.cpu+n->offsets[DATA]+n->data_stride*index);
    memcpy(out,data,bytes);
    n->config.reads[index].done=0;
    if(!--n->unread)n->stage=READY;
    return A733_PCIE_READY;
}
enum a733_pcie_result a733_pcie_nvme_copy(struct a733_pcie_nvme *n,uint8_t out[4096])
{
    return a733_pcie_nvme_copy_read(n,0,out,A733_PCIE_NVME_BYTES);
}
int a733_pcie_nvme_shutdown(struct a733_pcie_nvme *n)
{
    if(!n||n->self!=n||n->failed||(n->stage!=READY&&n->stage!=DONE))return 0;
    n->stage=DELETE_SQ;return 1;
}
int a733_pcie_nvme_write_allowed(const void *driver,unsigned bar,uint32_t offset,uint32_t v)
{
    const struct a733_pcie_nvme *n=driver;
    if(!n||n->self!=n||n->failed||bar||!n->stride)return 0;
    uint64_t sq=physical(n,ASQ),cq=physical(n,ACQ);
    switch(offset){
    case 0x14:return (n->stage==CONFIGURE&&v==CC_ENABLE)||(n->stage==SHUTDOWN&&v==CC_SHUTDOWN);
    case 0x24:return n->stage==CONFIGURE&&v==AQA;
    case 0x28:return n->stage==CONFIGURE&&v==(uint32_t)sq;
    case 0x2c:return n->stage==CONFIGURE&&v==(uint32_t)(sq>>32);
    case 0x30:return n->stage==CONFIGURE&&v==(uint32_t)cq;
    case 0x34:return n->stage==CONFIGURE&&v==(uint32_t)(cq>>32);
    default:break;
    }
    if(offset==doorbell(n,0,0)){
        uint32_t command[16];
        return !n->pending&&v==(n->tail[0]+1u)%ADMIN_DEPTH&&build_admin(n,command)&&
               entry_matches(region(n,ASQ)+16*n->tail[0],command);
    }
    if(offset==doorbell(n,0,1))return n->cq_ack&&n->pending&&v==(n->head[0]+1u)%ADMIN_DEPTH;
    if(offset==doorbell(n,1,0)){
        unsigned tail=n->tail[1];
        if(n->stage!=READ||n->in_flight||v!=(tail+n->batch_count)%n->depth)return 0;
        for(unsigned i=0;i<n->batch_count;++i){
            uint32_t command[16];
            if(!build_read(n,i,command,0)||!entry_matches(region(n,IOSQ)+16*tail,command))return 0;
            tail=(tail+1)%n->depth;
        }
        return n->batch_count!=0;
    }
    if(offset==doorbell(n,1,1))return n->cq_ack&&n->in_flight&&v==(n->head[1]+1u)%n->depth;
    return 0;
}
