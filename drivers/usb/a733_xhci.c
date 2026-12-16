/* SPDX-License-Identifier: Apache-2.0 */
/* xHCI 1.2 sections4.6,4.9,4.10,4.11.2.2,5.4/5.5,6.2/6.4/6.5.
 * Ordered NC DMA is supplied by the native owner. Never reclaim this parent. */
#include "a733_xhci.h"
#include "sunstone_stack_callbacks.h"
#include "a733_range.h"
#include "dma_address_width.h"
#include <string.h>
#include <limits.h>
#if SUNSTONE_USB_HOST_GENERIC
#include "usb-host-memory.h"
#endif
#define BIT(n) (UINT32_C(1)<<(n))
#define TYPE(n) ((uint32_t)(n)<<10)
#define IOC BIT(5)
#if SUNSTONE_USB_HOST_GENERIC
#define ISOCH_BASE A733_XHCI_DATA_OFFSET
#define EVENT_OFFSET A733_USB_EVENT_OFFSET
#define ERST_OFFSET 8192u
#define EVENT_BYTES (A733_XHCI_CONTROL_BYTES-EVENT_OFFSET)
#define SCRATCH_BASE A733_XHCI_SCRATCH_BASE
/* Device j's block: input and device context pages, then one ring page and
 * the bounce pages of each endpoint. The first A733_XHCI_HEAD_DEVICES blocks
 * precede the public data pool and the rest follow it. */
static uint32_t block_offset(unsigned j)
{
    return j<A733_XHCI_HEAD_DEVICES?A733_XHCI_DEVICE_BASE+j*A733_XHCI_DEVICE_BYTES:
        A733_XHCI_TAIL_BASE+(j-A733_XHCI_HEAD_DEVICES)*A733_XHCI_DEVICE_BYTES;
}
static uint32_t input_offset(unsigned j){return block_offset(j);}
static uint32_t device_offset(unsigned j){return block_offset(j)+4096;}
static uint32_t ring_offset(unsigned j,unsigned i){return block_offset(j)+8192+4096*i;}
static uint32_t bounce_offset(unsigned j,unsigned i)
{return block_offset(j)+8192+4096*SUNSTONE_USB_HOST_ENDPOINTS+4096*A733_XHCI_DMA_BUFFERS*i;}
#define DEVICE_ENDPOINTS 1u
#else
#define EVENT_OFFSET 8192u
#define ERST_OFFSET 12288u
#define EVENT_BYTES 4096u
#define RING_BASE (16384u+A733_XHCI_DEVICES*8192u)
#define BOUNCE_BASE (RING_BASE+A733_XHCI_DMA_ENDPOINTS*4096u)
#define ISOCH_BASE (BOUNCE_BASE+A733_XHCI_DMA_ENDPOINTS*A733_XHCI_DMA_BUFFERS*4096u)
#define SCRATCH_BASE 98304u
static uint32_t input_offset(unsigned j){return 16384+8192*j;}
static uint32_t device_offset(unsigned j){return 20480+8192*j;}
static uint32_t ring_offset(unsigned j,unsigned i){return RING_BASE+4096*(j*2+i);}
static uint32_t bounce_offset(unsigned j,unsigned i){return BOUNCE_BASE+4096*A733_XHCI_DMA_BUFFERS*(j*2+i);}
#define DEVICE_ENDPOINTS 2u
#endif
/* Shared NC pages: bulk reserved/completed/queued, ISO queued/borrowed. */
enum { DMA_FREE,DMA_RESERVED,DMA_COMPLETE,DMA_QUEUED,DMA_ISO_QUEUED,DMA_ISO_BORROWED };
static uint64_t dma_token_sequence;
/* A lease token carries its buffer's index in the low TOKEN_INDEX_BITS, so a return finds the buffer at once instead of
 * searching the pool (3,072 buffers with the USB ledger memory); the sequence above it keeps every token unique, so a
 * stale or forged token still fails the comparison with the one stored for that buffer. */
#define TOKEN_INDEX_BITS 12u
_Static_assert(A733_XHCI_ISOCH_BUFFERS<=(1u<<TOKEN_INDEX_BITS),"lease token index field");
static uint64_t lease_token(unsigned buffer)
{
    uint64_t old=__atomic_load_n(&dma_token_sequence,__ATOMIC_RELAXED);
    do{if(old>=(UINT64_MAX>>TOKEN_INDEX_BITS))return 0;}
    while(!__atomic_compare_exchange_n(&dma_token_sequence,&old,old+1,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
    return (old+1)<<TOKEN_INDEX_BITS|buffer;
}
static unsigned token_buffer(uint64_t token){return (unsigned)(token&((1u<<TOKEN_INDEX_BITS)-1));}
/* The generic profile's shared buffer pool, taken and given in constant time. A refill took the lowest free buffer by
 * scanning from the first, past every queued and borrowed one: about 255 per TD with the 254-TD ring at 1920x1080,
 * work set by the ring's depth rather than the data. A free buffer is on free_list or at or above fresh, never both,
 * and every buffer whose held state goes to zero is given back here, so the list never holds more than the pool. The
 * legacy profile keeps one buffer per TD slot and does not use the list. */
static unsigned buffer_take(struct a733_xhci_isoch *s)
{
    if(s->free_count)return s->free_list[--s->free_count];
    return s->fresh<A733_XHCI_ISOCH_BUFFERS?s->fresh++:A733_XHCI_ISOCH_BUFFERS;
}
static int buffer_available(const struct a733_xhci_isoch *s)
{return s->free_count||s->fresh<A733_XHCI_ISOCH_BUFFERS;}
static void buffer_give(struct a733_xhci_isoch *s,unsigned i)
{
    const unsigned was=s->held[i];
    s->held[i]=0;s->owner[i]=0;s->token[i]=0;
    if(SUNSTONE_USB_HOST_GENERIC&&was)s->free_list[s->free_count++]=(uint16_t)i;
}
#define MAX_OFFSET UINT32_C(0x8000)
#define BUSY_US 2000u /* Longest provider BUSY repeated inside one access. */
/* How long one platform observation admits register accesses (admitted()): about a pass of the owner, which takes
 * tens to a few hundred microseconds at 1920x1080 MJPEG. It bounds how long register access can follow a provider's
 * failure; the bound is policy, not hardware safety (no such failure faults a register access). */
#define PASS_US 1000u
enum { P_CAP,P_EXT,P_HALTED,P_RESET,P_RESET_WAIT,P_MEMORY,P_DCBAA,P_COMMAND,
       P_ERST_SIZE,P_ERST_BASE,P_ERDP,P_IMAN,P_CONFIG,P_RUN,P_RUNNING,P_POWER,P_ACTIVE };
/* Bound on the controller's reset, from the first CNR poll to HCRST and CNR clear. Its purpose is containment: a
 * controller that never leaves reset is reported failed, with the phase and registers in its deadline source, and the
 * platform gates its block and holds it in reset (a733_usb2_platform.c block_off), instead of the USB host waiting on it
 * forever. The value is Linux's xHCI reset timeout, XHCI_RESET_LONG_USEC (10 s, drivers/usb/host/xhci.h; xhci_gen_setup
 * and resume use it), taken as the reference value, not as a hardware figure. A good reset takes about 80 us on both
 * board ports (entries 1797286364428859124-90f4e46d, 1797286364783595838-141d3fde). The resets that never completed
 * waited on a USB2 PHY that had not started; the platform's core soft reset now waits on the same PHY clock and faults
 * at 200 ms (a733_usb2_platform.c GLOBAL), before HCRST is written. */
#define HCRST_US 10000000u
enum { S_NONE,S_DRAIN,S_RESET_WAIT,S_CHECK_HALTED,S_DISABLE_IRQ,S_HALT,S_HALT_WAIT,S_DONE };
/* 40 us at 250 ns per unit, the Linux xhci-plat interval. */
#define IMOD_INTERVAL 160u
/* An isochronous TD completes every service interval whether or not the camera sent data (at 1920x1080 MJPEG, 8000 a
 * second, 83% of them empty). Each still writes its event, which carries its length and status, but only one TD in
 * ISOCH_BATCH_FRACTION of the ring interrupts: the others set BEI (Block Event Interrupt, Isoch TRB bit 9, xHCI 1.2
 * section 6.4.1.3), as pinned Linux xhci_queue_isoc_tx does for every TD of an URB but its last. The batch follows the
 * ring, not a frame rate: the ring's depth is sized from the negotiated frame and payload (camera_depth_fits in
 * a733_xhci_tinyusb.c) and covers depth service intervals, so an eighth of it is an eighth of that cover at any
 * interval. When a batch's interrupt comes, seven eighths of the cover are still queued, which is the margin the owner
 * has to take the batch and refill before the controller runs dry: 27.8 ms at 254 x 125 us, against owner passes of
 * a few hundred microseconds. A frame's last payload waits at most one batch for its interrupt (3.9 ms there, as
 * Linux's 32-packet UVC URBs at 125 us). Every completion as its own interrupt, or IMOD alone at 1 ms, held core 0 for
 * most of each second (entries 1797271342483293493-2be26cc0, 1797288933461058735-5c205c85). */
#define ISOCH_BATCH_FRACTION 8u
#define BEI BIT(9)
#define HALT_US 16000u /* xHCI 1.2 section 5.4.1 Run/Stop maximum halt latency. */
#define STATUS_FAULT (BIT(2)|BIT(11)|BIT(12)) /* HSE, CNR, HCE. */
enum { C_ENABLE=9,C_DISABLE=10,C_ADDRESS=11,C_CONFIGURE=12,C_EVALUATE=13,C_RESET_ENDPOINT=14,C_STOP=15,C_SET_DEQUEUE=16 };
#define DETACH_US 5000000u /* Teardown bound; pinned Linux XHCI_CMD_DEFAULT_TIMEOUT. */
#define COMMAND_US 5000000u /* Command ring bound; pinned Linux XHCI_CMD_DEFAULT_TIMEOUT. */
#define ISOCH_US 100000u /* Bound between isochronous ring events while TDs are on the ring. */
#define PORT_CHANGES UINT32_C(0xfe0000)
#define PRESERVE (UINT32_C(0xe000000)|UINT32_C(0xc000)|BIT(9)|UINT32_C(0x1e0)) /* PORTSC RWS fields. */
enum { T_NORMAL=1,T_SETUP=2,T_DATA=3,T_STATUS=4,T_ADDRESS_STATUS=5 };
enum { CONTROL_IDLE,CONTROL_SETUP,CONTROL_DATA,CONTROL_STATUS };
static uint32_t get32(const void *v)
{const uint8_t *p=v;return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static void put32(void *v,uint32_t n)
{uint8_t *p=v;for(unsigned i=0;i<4;++i)p[i]=(uint8_t)(n>>(8*i));}
static void put64(void *v,uint64_t n)
{put32(v,(uint32_t)n);put32((uint8_t *)v+4,(uint32_t)(n>>32));}
static int outside(const struct a733_xhci *x,const void *p,size_t bytes)
{
    return p&&a733_ranges_disjoint(x,sizeof(*x),p,bytes)&&a733_ranges_disjoint(x->pool,sizeof(*x->pool),p,bytes)&&
        a733_ranges_disjoint((void *)x->extent.cpu,x->extent.bytes,p,bytes)&&SS_STACK_CALL(a733_xhci.outside, x->ops.outside)(x->context,p,bytes)==1;
}
static int owner(const struct a733_xhci *x)
{return x&&x->self==x&&!x->notifying&&SS_STACK_CALL(a733_xhci.current, x->ops.current)(x->context)==1;}
static void notify(struct a733_xhci *x,enum a733_xhci_event event,unsigned address,unsigned ep,unsigned bytes,unsigned result)
{
    const struct a733_xhci_notice n={event,x->generation,address,ep,bytes,result};
    x->notifying=1;SS_STACK_CALL(a733_xhci.notice, x->ops.notice)(x->context,&n);x->notifying=0;
}
static int fault_at(struct a733_xhci *x,unsigned line)
{
    if(x->failed)return 0;
    if(!x->fault_line)x->fault_line=line;
    x->failed=1;x->connected=0;
    for(unsigned j=0;j<a733_xhci_device_count(x);++j)for(unsigned i=0;i<a733_xhci_endpoint_count(&x->devices[j]);++i){x->devices[j].endpoints[i].caller=NULL;x->devices[j].endpoints[i].aborted=1;}
    (void)device_memory_retain(x->pool,x->memory);
    if(x->announced&&!x->removed){x->removed=1;notify(x,A733_XHCI_REMOVE,x->devices[0].address,0,0,2);}
    return 0;
}
#define fault(x) fault_at(x,__LINE__)
/* BUSY is metadata contention: before a bounded operation begins, the poll
 * returns it. Inside the operation, checked() repeats the observation without
 * MMIO until the deadline. A refused or expired guard after an I/O or
 * publication retains its uncertain externally visible state. */
/* The DMA memory is still the controller's and the deadline has not passed: what reading or ordering that memory
 * needs. 1, or -1 with the refusal recorded. */
static int memory_held(struct a733_xhci *x,uint64_t deadline)
{
    uint64_t now;struct device_memory_extent e;enum device_memory_state s;
#define GUARD_REFUSE(why) do{if(!x->guard_fault)x->guard_fault=(why);return -1;}while(0)
    if(x->failed||!device_memory_describe(x->pool,x->memory,&e,&s)||s!=DEVICE_MEMORY_DEVICE||
       e.cpu!=x->extent.cpu||e.physical!=x->extent.physical||e.bytes!=x->extent.bytes)GUARD_REFUSE(1);
    if(SS_STACK_CALL(a733_xhci.now, x->ops.now)(x->context,&now)!=1)GUARD_REFUSE(2);
    if(!a733_deadline_admit(now,&x->last_now,deadline))GUARD_REFUSE(3);
#undef GUARD_REFUSE
    return 1;
}
static int guard(struct a733_xhci *x,uint64_t deadline)
{
    uint64_t now;
#define GUARD_REFUSE(why) do{if(!x->guard_fault)x->guard_fault=(why);return -1;}while(0)
    if(memory_held(x,deadline)!=1)return -1;
    int live=SS_STACK_CALL(a733_xhci.live, x->ops.live)(x->context,x->generation,deadline);
    if(live!=0&&live!=1)GUARD_REFUSE(4);
    if(live==1)x->admitted_until=x->last_now+PASS_US;
    if(SS_STACK_CALL(a733_xhci.now, x->ops.now)(x->context,&now)!=1||!a733_deadline_admit(now,&x->last_now,deadline))GUARD_REFUSE(5);
#undef GUARD_REFUSE
    return live;
}
/* Repeat a BUSY observation without MMIO for at most BUSY_US of counter time
 * and never past the deadline, which guard() enforces. A provider can stay
 * BUSY while it waits for a lock this caller holds, so a longer BUSY fails
 * like a refusal. Submission and configuration calls use it too, because
 * their callers treat refusal as a lost session. The stop retries the same
 * way: BUSY is contention for the platform lock, not a controller fault, and
 * the retry only observes again (no access is repeated) within the stop's own
 * deadline. Without it a BUSY between a stop step's guard and one of its reads
 * refused the halt (all-services on 3-1, entry 1797287210020494421-4ead1d07:
 * quiesce 0x801, fault line in checked()). */
static int settled(struct a733_xhci *x,uint64_t deadline)
{
    int live=guard(x,deadline);const uint64_t start=x->last_now;
    while(!live&&x->last_now-start<BUSY_US)live=guard(x,deadline);
    return live;
}
/* A fresh observation, before a caller's buffer is copied or a lease is handed out. */
static int checked(struct a733_xhci *x)
{if(settled(x,x->deadline)!=1)return fault(x);return 1;}
/* A register access needs the platform observed in this pass, not around itself. The observation (the platform's
 * live check) finds a provider's failure. None of those failures changes the controller's clocks, resets, route or
 * supplies; the one hardware action, Type-C dropping connector VBUS, cannot fault a register access
 * (a733_usb2_platform.c providers_live). So observing it before and after every access contained nothing more, and
 * cost 6,000 guards a second at 1920x1080 MJPEG, 2.8% of core 0 (entry 1797292334152152022-7f530c8d). An access made
 * within PASS_US of the last successful observation needs only the deadline. A later one observes again, so every
 * entry point that reaches the registers is covered without each naming it, and a revocation stops register access
 * within PASS_US. */
static int admitted(struct a733_xhci *x)
{
    uint64_t now;
    if(x->failed||SS_STACK_CALL(a733_xhci.now, x->ops.now)(x->context,&now)!=1||
       !a733_deadline_admit(now,&x->last_now,x->deadline))return fault(x);
    return now<x->admitted_until||checked(x);
}
static int rd(struct a733_xhci *x,uint32_t offset,uint32_t *out)
{return offset<MAX_OFFSET&&!(offset&3)&&admitted(x)&&SS_STACK_CALL(a733_xhci.read32, x->ops.read32)(x->context,offset,out)==1;}
static int wr(struct a733_xhci *x,uint32_t offset,uint32_t v)
{return offset<MAX_OFFSET&&!(offset&3)&&admitted(x)&&SS_STACK_CALL(a733_xhci.write32, x->ops.write32)(x->context,offset,v)==1;}
static int wr64(struct a733_xhci *x,uint32_t offset,uint64_t v)
{return offset<MAX_OFFSET-7&&!(offset&7)&&admitted(x)&&SS_STACK_CALL(a733_xhci.write64, x->ops.write64)(x->context,offset,v)==1;}
/* A barrier orders the CPU's view of the DMA memory and touches no controller register, so it needs that memory
 * still held and the deadline not passed, not the platform observation a register access needs (guard's live: clock,
 * rail, PMIC and Type-C state). Every isochronous TD crosses several barriers (its event, its acquire and release), and
 * with that observation on both sides of each the owner spent about 120 us per TD at 1920x1080 MJPEG, against the
 * 125 us the controller takes to fill one (entry 1797270808354364522-c4474b1e: 17 guards per event). A platform lost
 * meanwhile is found by the next register access, which every pass makes. */
static int barrier(struct a733_xhci *x)
{
    if(memory_held(x,x->deadline)!=1)return fault(x);
    return SS_STACK_CALL(a733_xhci.barrier, x->ops.barrier)(x->context)==1&&(memory_held(x,x->deadline)==1||fault(x));
}
static unsigned dci(unsigned address)
{return (address&15)?2*(address&15)+!!(address&128):1;}
static struct a733_xhci_device *device_address(struct a733_xhci *x,unsigned address)
{
    if(!x||x->self!=x||x->stop_phase||address>127)return NULL;
    if(!address)return x->default_device<a733_xhci_device_count(x)&&!x->devices[x->default_device].zero_retired&&
        !x->devices[x->default_device].detach?&x->devices[x->default_device]:NULL;
    for(unsigned i=0;i<a733_xhci_device_count(x);++i)if(x->devices[i].address==address&&!x->devices[i].detach)return &x->devices[i];
    return NULL;
}
static int borrowed(const struct a733_xhci *x,unsigned j)
{
    for(unsigned i=0;i<A733_XHCI_ISOCH_BUFFERS;++i){
        unsigned owner=x->isoch.owner[i],state=x->isoch.held[i];
        if(owner&&(owner-1)/A733_XHCI_ENDPOINTS==j&&
           (state==DMA_RESERVED||state==DMA_COMPLETE||state==DMA_ISO_BORROWED))return 1;
    }
    return 0;
}
/* A record under teardown keeps its logical address only for repeated detach
 * or abort requests; new requests never reach it. */
static int detaching(const struct a733_xhci *x,unsigned address)
{
    for(unsigned i=0;i<a733_xhci_device_count(x);++i)if(x->devices[i].detach&&x->devices[i].address==address)return 1;
    return 0;
}
/* The record that owns a slot, including one under teardown. */
static struct a733_xhci_device *slot_record(struct a733_xhci *x,unsigned slot)
{
    for(unsigned i=0;slot&&i<a733_xhci_device_count(x);++i)if(x->devices[i].slot==slot)return &x->devices[i];
    return NULL;
}
static struct a733_xhci_endpoint *endpoint(struct a733_xhci_device *d,unsigned address)
{
    if(!(address&15))return &d->endpoints[0];
    for(unsigned i=1;i<a733_xhci_endpoint_count(d);++i)if(d->endpoints[i].opened&&d->endpoints[i].address==address)return &d->endpoints[i];
    return NULL;
}
#if SUNSTONE_USB_HOST_GENERIC
static void endpoint_dma_release(struct a733_xhci *x,struct a733_xhci_device *d)
{
    for(unsigned i=1;i<d->endpoint_count;++i){
        struct a733_xhci_endpoint *e=&d->endpoints[i];
        unsigned pair=e->dma_pair-1;
        memset(e->ring,0,4096);memset(e->bounce,0,4096);
        x->dma_pairs[pair/64]&=~(UINT64_C(1)<<(pair%64));
    }
    if(d->endpoints!=&d->ep0)usb_host_free(d->endpoints);
}

static struct a733_xhci_endpoint *endpoint_dma_acquire(struct a733_xhci *x,struct a733_xhci_device *d)
{
    if(d->endpoint_count==A733_XHCI_ENDPOINTS)return NULL;
    unsigned pair=0;
    while(pair<A733_XHCI_DMA_SHARED&&(x->dma_pairs[pair/64]&(UINT64_C(1)<<(pair%64))))++pair;
    if(pair==A733_XHCI_DMA_SHARED)return NULL;
    if(d->endpoint_count==d->endpoint_capacity){
        unsigned capacity=2*d->endpoint_capacity;
        if(capacity>A733_XHCI_ENDPOINTS)capacity=A733_XHCI_ENDPOINTS;
        struct a733_xhci_endpoint *new_table=usb_host_alloc(capacity*sizeof(*new_table));
        if(!new_table)return NULL;
        memcpy(new_table,d->endpoints,d->endpoint_count*sizeof(*new_table));
        if(d->endpoints!=&d->ep0)usb_host_free(d->endpoints);
        d->endpoints=new_table;
        d->endpoint_capacity=capacity;
    }
    const unsigned record=pair/(SUNSTONE_USB_HOST_ENDPOINTS-1);
    const unsigned index=pair%(SUNSTONE_USB_HOST_ENDPOINTS-1)+1;
    const size_t ring=ring_offset(record,index),bounce=bounce_offset(record,index);
    uint8_t *base=(void *)x->extent.cpu;
    struct a733_xhci_endpoint *e=&d->endpoints[d->endpoint_count++];
    *e=(struct a733_xhci_endpoint){.ring=(void *)(base+ring),.ring_pa=x->extent.physical+ring,
        .bounce=base+bounce,.bounce_pa=x->extent.physical+bounce,.cycle=1,.ring_trbs=A733_XHCI_SERIAL_RING_TRBS,.dma_pair=pair+1};
    x->dma_pairs[pair/64]|=UINT64_C(1)<<(pair%64);
    return e;
}
#endif

/* Fixed context pair and EP0/data ring and bounce pages of one device record. */
static void pages(struct a733_xhci *x,unsigned j)
{
    uint8_t *p=(void *)x->extent.cpu;uint64_t base=x->extent.physical;struct a733_xhci_device *d=&x->devices[j];
    d->input=p+input_offset(j);d->input_pa=base+input_offset(j);
    d->device=p+device_offset(j);d->device_pa=base+device_offset(j);
#if SUNSTONE_USB_HOST_GENERIC
    d->endpoints=&d->ep0;
    d->endpoint_count=d->endpoint_capacity=1;
#endif
    for(unsigned i=0;i<DEVICE_ENDPOINTS;++i){
        struct a733_xhci_endpoint *e=&d->endpoints[i];
        e->ring=(void *)(p+ring_offset(j,i));e->ring_pa=base+ring_offset(j,i);
        e->bounce=p+bounce_offset(j,i);e->bounce_pa=base+bounce_offset(j,i);e->cycle=1;e->ring_trbs=A733_XHCI_SERIAL_RING_TRBS;
    }
}
/* xHCI 1.2 sections 4.9.4, 5.5.2.3.3, 6.5. Segment backing is
 * contiguous in this layout, but each ERST entry ends at a 64 KiB boundary. */
static int event_layout(struct a733_xhci *x,unsigned trbs)
{
    const unsigned trb_bytes=sizeof(*x->events);
    unsigned capacity=EVENT_BYTES/trb_bytes;
#if SUNSTONE_USB_HOST_GENERIC
    /* A controller with one ERST entry can still consume a ring of up to
     * 4096 TRBs when the ring starts at the next 64 KiB boundary. */
    const unsigned room=(unsigned)(65536-(x->event_pa&65535))/trb_bytes;
    if(x->erst_max==1&&trbs>room){
        if(trbs>65536/trb_bytes||room>capacity)return 0;
        x->events+=room;x->event_pa+=room*trb_bytes;
        capacity-=room;
    }
#endif
    unsigned filled=0;
    while(filled<trbs){
        const uint64_t address=x->event_pa+(uint64_t)filled*trb_bytes;
        const unsigned room=(unsigned)(65536-(address&65535))/trb_bytes;
        unsigned count=trbs-filled;
        if(count>room)count=room;
        if(count<16)count=16;
        unsigned segment=x->event_segments;
        if(segment==64/16||segment==x->erst_max||count>room||filled+count>capacity)return 0;
        uint8_t *entry=x->erst+16*segment;
        put64(entry,address);put32(entry+8,count);
        ++x->event_segments;filled+=count;
    }
    x->event_trbs=filled;
    return 1;
}
static uint64_t event_dequeue(const struct a733_xhci *x,unsigned flags)
{
    const uint64_t pointer=x->event_pa+16*x->event_index;
    unsigned segment=(unsigned)((pointer>>16)-(x->event_pa>>16));
    return pointer|(segment&7u)|flags;
}

static int layout(struct a733_xhci *x)
{
    uint8_t *p=(void *)x->extent.cpu;uint64_t base=x->extent.physical;
    memset(p,0,A733_XHCI_MEMORY_BYTES);
    x->dcbaa=p;x->dcbaa_pa=base;
    x->commands=(void *)(p+4096);x->command_pa=base+4096;
    x->events=(void *)(p+EVENT_OFFSET);x->event_pa=base+EVENT_OFFSET;
    x->erst=p+ERST_OFFSET;x->erst_pa=base+ERST_OFFSET;
    x->scratch=x->erst+64;
    /* One completion per admitted endpoint, one active command and one
     * extra Force Stopped Event if that command races a normal IOC. An
     * isochronous endpoint can retire all its submitted TDs and post an
     * overrun. A root port cannot post another change until its existing
     * event is retired and its PORTSC change bits are acknowledged. */
    const unsigned slots=x->cap_slots<A733_XHCI_DEVICES?x->cap_slots:A733_XHCI_DEVICES;
    unsigned endpoints=slots*A733_XHCI_ENDPOINTS;
    if(endpoints>A733_XHCI_DMA_ENDPOINTS)endpoints=A733_XHCI_DMA_ENDPOINTS;
    if(!event_layout(x,endpoints+x->cap_ports+A733_XHCI_ISOCH_MAX_TDS+3))return 0;
    if(x->scratchpads){put64(x->dcbaa,x->erst_pa+64);for(unsigned i=0;i<x->scratchpads;++i)put64(x->scratch+8*i,base+SCRATCH_BASE+4096*i);}
    x->command_cycle=x->event_cycle=1;
    /* Fixed pages avoid cached aliases and keep every DMA pointer stable. */
    _Static_assert(SCRATCH_BASE+8*4096<=(SUNSTONE_USB_HOST_GENERIC?A733_XHCI_DATA_OFFSET:A733_XHCI_MEMORY_BYTES),"retained parent extent");
    _Static_assert((A733_XHCI_ISOCH_MAX_TDS+2)*sizeof(struct a733_xhci_trb)<=4096,"ring extent");
    _Static_assert(A733_XHCI_TRANSFER_BYTES<=4096,"bounce extent");
#if SUNSTONE_USB_HOST_GENERIC
    if(slots>1){
        struct a733_xhci_device *devices=usb_host_zalloc(slots*sizeof(*devices));
        if(!devices)return 0;
        x->devices=devices;
        x->device_count=slots;
    }
#endif
    for(unsigned j=0;j<a733_xhci_device_count(x);++j)pages(x,j);
    return barrier(x);
}
/* Disable Slot completion returns the slot's contexts, rings and bounce pages
 * to software. Clear them in place for a later device; the parent remains
 * DEVICE-owned and no pointer moves. */
static int reclaim(struct a733_xhci *x,unsigned j)
{
    uint8_t *p=(void *)x->extent.cpu;struct a733_xhci_device *d=&x->devices[j];
    /* A borrowed page must never be cleared or reassigned under its reader. */
    for(unsigned k=0;k<A733_XHCI_ISOCH_BUFFERS;++k){
        unsigned owner=x->isoch.owner[k];
        if(owner&&(owner-1)/A733_XHCI_ENDPOINTS==j){
            if(SUNSTONE_USB_HOST_GENERIC)memset((uint8_t *)x->extent.cpu+ISOCH_BASE+k*A733_XHCI_ISOCH_PACKET,0,A733_XHCI_ISOCH_PACKET);
            buffer_give(&x->isoch,k);
        }
    }
    if(x->isoch.device==j+1){
        /* Other devices may retain bulk pages in this shared pool. */
        x->isoch.device=x->isoch.requested=x->isoch.head=x->isoch.count=x->isoch.done=x->isoch.skip=0;
        x->isoch.depth=x->isoch.endpoint=0;
#if SUNSTONE_USB_HOST_GENERIC
        usb_host_free(x->isoch.td);x->isoch.td=NULL;
#else
        memset(x->isoch.td,0,sizeof(x->isoch.td));
#endif
    }
    if(d->slot)put64(x->dcbaa+8*d->slot,0);
    memset(p+input_offset(j),0,8192);
    for(unsigned i=0;i<DEVICE_ENDPOINTS;++i){
        memset(p+ring_offset(j,i),0,4096);
        memset(p+bounce_offset(j,i),0,4096*A733_XHCI_DMA_BUFFERS);
    }
#if !SUNSTONE_USB_HOST_GENERIC
    if(x->extra_endpoint_owner==j+1){
        memset(p+RING_BASE+6*4096,0,4096);memset(p+BOUNCE_BASE+6*4096,0,4096);x->extra_endpoint_owner=0;
    }
#endif
#if SUNSTONE_USB_HOST_GENERIC
    endpoint_dma_release(x,d);
#endif
    memset(d,0,sizeof(*d));pages(x,j);
    if(x->default_device==j)x->default_device=0;
    return barrier(x);
}
/* Revoke every caller destination now. A TD already on its ring stays owned
 * by the controller until its completion or Stop Endpoint resolves it. An
 * Address Device in flight queues no TD; teardown waits for its completion. */
static void detach(struct a733_xhci *x,struct a733_xhci_device *d)
{
    uint64_t prior=d->deadline;
    unsigned pending=d->port_ready&&d->port_ready!=3;
    /* Adopt a Stop/Reset Endpoint already issued by a recovery or a cancel. Its completion still validates the same
     * endpoint state. */
    if(d->recovering&&x->command_device==(unsigned)(d-x->devices)+1&&
       (x->command_kind==C_STOP||x->command_kind==C_RESET_ENDPOINT))d->stopping=d->recovering;
    d->detach=1;d->deadline=x->last_now+DETACH_US;
    if(x->stop_phase&&pending&&prior&&prior<d->deadline)d->deadline=prior;
    for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i){
        struct a733_xhci_endpoint *e=&d->endpoints[i];e->caller=NULL;
        if(x->stop_phase&&i&&e->opened&&!e->configured&&
           e->deadline&&e->deadline<d->deadline)d->deadline=e->deadline;
        /* A cancel's TD is still on its ring; teardown stops it as any other. */
        if((e->pending==10||e->pending==11)&&e->pending_trb)e->pending=2;
        if((e->pending!=2||!e->pending_trb)&&e->pending!=6)e->pending=0;
        e->cancel=e->error=e->cancel_bytes=e->quiet=0;
    }
    if(x->isoch.device==(unsigned)(d-x->devices)+1)x->isoch.requested=0;
}
/* A hub's teardown includes every device below it, at any tier. */
static void detach_tree(struct a733_xhci *x,struct a733_xhci_device *d)
{
    detach(x,d);
    for(unsigned more=1;more;){
        more=0;
        for(unsigned j=0;j<a733_xhci_device_count(x);++j){
            struct a733_xhci_device *c=&x->devices[j],*p=c->parent?slot_record(x,c->parent):NULL;
            if(c->port_ready&&!c->detach&&p&&p->detach){detach(x,c);more=1;}
        }
    }
}
/* No bound record names this record's slot as its parent hub. */
static int childless(const struct a733_xhci *x,unsigned j)
{
    const struct a733_xhci_device *d=&x->devices[j];
    for(unsigned k=0;d->slot&&k<a733_xhci_device_count(x);++k)
        if(k!=j&&x->devices[k].port_ready&&x->devices[k].parent==d->slot&&
           !(x->stop_phase&&x->devices[k].detach==3))return 0;
    return 1;
}
/* Publish payload before the cycle bit. The last entry is an owned Link TRB.
 * A ring holds one outstanding TD, or the admitted depth of one-TRB
 * isochronous TDs, so a slot is reused only after its completion. The caller
 * orders the cycle bit before its doorbell (ring() does it for one TRB). */
static int ring_queue(struct a733_xhci *x,struct a733_xhci_trb *trbs,uint64_t pa,unsigned entries,unsigned *index,unsigned *cycle,
    uint64_t parameter,uint32_t status,uint32_t control,uint64_t *published)
{
    unsigned at=*index,c=*cycle;struct a733_xhci_trb *t=&trbs[at];
    t->control=control|(c^1u);t->parameter_lo=(uint32_t)parameter;t->parameter_hi=(uint32_t)(parameter>>32);t->status=status;
    if(at==entries-2) {
        struct a733_xhci_trb *link=&trbs[entries-1];
        link->control=TYPE(6)|BIT(1)|(c^1u);link->parameter_lo=(uint32_t)pa;link->parameter_hi=(uint32_t)(pa>>32);link->status=0;
        if(!barrier(x))return 0;link->control=TYPE(6)|BIT(1)|c;
    }
    if(!barrier(x))return 0;t->control=control|c;
    *published=pa+at*16;
    if(at==entries-2){*index=0;*cycle=c^1u;}else *index=at+1;
    return 1;
}
static int ring(struct a733_xhci *x,struct a733_xhci_trb *trbs,uint64_t pa,unsigned entries,unsigned *index,unsigned *cycle,
    uint64_t parameter,uint32_t status,uint32_t control,uint64_t *published)
{return ring_queue(x,trbs,pa,entries,index,cycle,parameter,status,control,published)&&barrier(x);}
static int command(struct a733_xhci *x,struct a733_xhci_device *d,unsigned kind,uint32_t flags)
{
    if(x->command_kind)return 0;
    /* A command that does not complete within COMMAND_US is a host fault; transfers carry no host deadline. */
    const uint64_t bound=x->last_now+COMMAND_US;
    x->command_kind=kind;x->command_device=(unsigned)(d-x->devices)+1;x->command_deadline=x->deadline<bound?x->deadline:bound;
    if(!ring(x,x->commands,x->command_pa,A733_XHCI_SERIAL_RING_TRBS,&x->command_index,&x->command_cycle,
       kind==C_ENABLE||kind==C_DISABLE||kind==C_RESET_ENDPOINT||kind==C_STOP?0:kind==C_SET_DEQUEUE?
         (d->endpoints[d->recovering-1].ring_pa+16*d->endpoints[d->recovering-1].index)|d->endpoints[d->recovering-1].cycle:d->input_pa,
       0,TYPE(kind)|flags,&x->command_pointer))return 0;
    return wr(x,x->doorbell,0);
}
static void ep_context(struct a733_xhci *x,struct a733_xhci_device *d,struct a733_xhci_endpoint *e)
{
    uint8_t *p=d->input+(e->number+1)*x->context_bytes;
    /* USB2 high-bandwidth services use Max Burst for transactions per interval. */
    unsigned periodic=e->transfer_type==3||e->transfer_type==1;
    unsigned type=e->number==1?4:e->transfer_type==3?(e->direction?7:3):e->transfer_type==1?5:e->direction?6:2;
    if(periodic)put32(p,e->interval<<16);
    put32(p+4,(e->packet<<16)|(e->burst<<8)|(type<<3)|(e->transfer_type==1?0:3u<<1));
    put64(p+8,(e->ring_pa+16*e->index)|e->cycle);
    put32(p+16,e->number==1?8:periodic?((e->packet*(e->burst+1))<<16)|e->packet:4096);
}
static void address_context(struct a733_xhci *x,struct a733_xhci_device *d)
{
    memset(d->input,0,33*x->context_bytes);put32(d->input+4,3);
    uint8_t *slot=d->input+x->context_bytes;
    put32(slot,(1u<<27)|(d->speed<<20)|d->route);put32(slot+4,x->usb2_port<<16);
    if(d->parent&&d->speed<3){
        /* Only high-speed USB2 hubs are admitted, so the parent is the TT hub. */
        const struct a733_xhci_device *parent=slot_record(x,d->parent);
        put32(slot,get32(slot)|(parent&&parent->hub_mtt?BIT(25):0));
        put32(slot+8,d->parent|(d->parent_port<<8));
    }
    d->endpoints[0].number=1;d->endpoints[0].packet=d->speed==4?512:d->speed==3?64:8;ep_context(x,d,&d->endpoints[0]);
}
static int configure(struct a733_xhci *x,struct a733_xhci_device *d)
{
    if(!barrier(x))return 0;
    /* Copy the four defined Slot Context words only. Hardware-private tail
     * words in 32/64-byte output contexts remain zero in the input context. */
    memset(d->input,0,33*x->context_bytes);memcpy(d->input+x->context_bytes,d->device,16);
    unsigned mask=0,maximum=1;
    for(unsigned i=1;i<a733_xhci_endpoint_count(d);++i) {
        struct a733_xhci_endpoint *e=&d->endpoints[i];
        if(!e->opened)continue;if(e->number>maximum)maximum=e->number;
        if(!e->configured){mask|=BIT(e->number);ep_context(x,d,e);}
    }
    if(!mask&&(!d->hub||d->hub_configured))return 0;
    put32(d->input+4,mask|1);uint8_t *slot=d->input+x->context_bytes;
    put32(slot,(get32(slot)&~UINT32_C(0xf8000000))|(maximum<<27));
    if(d->hub){
        if(!d->hub_ports)return 0;
        put32(slot,get32(slot)|BIT(26)|(d->hub_mtt?BIT(25):0));
        put32(slot+4,(get32(slot+4)&0xffffffu)|(d->hub_ports<<24));
        put32(slot+8,(get32(slot+8)&~(3u<<16))|(d->hub_ttt<<16));
    }
    d->command_mask=mask;d->configure_pending=1;
    return command(x,d,C_CONFIGURE,d->slot<<24);
}
static int submit_endpoint(struct a733_xhci *x,struct a733_xhci_device *d,struct a733_xhci_endpoint *e)
{
    if(e->kind==T_ADDRESS_STATUS) {
        if(!d->address_status||!checked(x))return 0;
        unsigned ep=e->address;e->pending=0;e->caller=NULL;d->control_stage=CONTROL_IDLE;
        d->address=d->pending_address;d->pending_address=0;d->address_status=0;
        notify(x,A733_XHCI_TRANSFER,0,ep,0,0);return 1;
    }
    uint64_t parameter=e->dma_active?x->extent.physical+ISOCH_BASE+(e->dma_active-1)*A733_XHCI_ISOCH_PACKET+e->dma_offset:e->bounce_pa;uint32_t control=TYPE(e->kind)|IOC,status=e->length;
    if(e->kind==T_SETUP) {
        parameter=(uint64_t)get32(d->setup)|((uint64_t)get32(d->setup+4)<<32);
        control|=BIT(6)|(d->control_length?(d->control_in?3u:2u)<<16:0);status=8;
    } else if(e->kind==T_STATUS) {parameter=0;status=0;control|=e->direction?BIT(16):0;}
    else {
        if(e->direction)control|=BIT(2);
        if(e->kind==T_DATA&&e->direction)control|=BIT(16);
    }
    e->pending=2;
    if(!ring(x,e->ring,e->ring_pa,e->ring_trbs,&e->index,&e->cycle,parameter,status,control,&e->pending_trb))return 0;
    return wr(x,x->doorbell+d->slot*4,e->number);
}
/* Where a Halted or Stopped endpoint's ring continues, with its cycle state in bit 0. The controller may stop on the
 * Link TRB after the last entry (xHCI 1.2 section 4.11.5.1): the next TD is then the ring's first, in the other cycle. */
static uint64_t ring_position(const struct a733_xhci_endpoint *e,const uint8_t *context)
{
    const uint64_t dequeue=((uint64_t)get32(context+8)|((uint64_t)get32(context+12)<<32))&~UINT64_C(14);
    return (dequeue&~UINT64_C(1))==e->ring_pa+16*(e->ring_trbs-1)?e->ring_pa|((dequeue&1)^1):dequeue;
}
/* A TD on a Halted or Stopped endpoint whose dequeue pointer still addresses
 * it has ended without a completion; the controller no longer executes it. */
static int finished(struct a733_xhci *x,struct a733_xhci_device *d,struct a733_xhci_endpoint *e)
{
    const uint8_t *c=d->device+e->number*x->context_bytes;unsigned state=get32(c)&7;
    const uint64_t dequeue=ring_position(e,c)&~UINT64_C(1);
    if((state!=2&&state!=3)||dequeue!=e->pending_trb)return 0;
    e->pending=0;e->pending_trb=0;return 1;
}
/* Position, counted from head, of the queued TD whose TRB is pointer, or
 * the admitted depth when no queued TD has it. */
static unsigned isoch_position(const struct a733_xhci_isoch *s,uint64_t pointer)
{
    for(unsigned k=s->done;pointer&&k<s->count;++k)if(s->td[(s->head+k)%s->depth].trb==pointer)return k;
    return s->depth;
}
/* The controller passed the queued TDs before position k without data. */
static void isoch_skip(struct a733_xhci_isoch *s,unsigned k)
{
    for(;s->done<k;++s->done){s->td[(s->head+s->done)%s->depth].state=3;++s->dropped;}
}
/* After a stop, the TDs still on an isochronous ring end without completions
 * when the dequeue pointer addresses one of them, or the enqueue position. TDs
 * the controller skipped without an event end the same way. */
static int isoch_finished(struct a733_xhci *x,struct a733_xhci_device *d,struct a733_xhci_endpoint *e)
{
    struct a733_xhci_isoch *s=&x->isoch;
    const uint8_t *c=d->device+e->number*x->context_bytes;
    const uint64_t dequeue=ring_position(e,c)&~UINT64_C(1);
    if((get32(c)&7)!=3||(isoch_position(s,dequeue)==s->depth&&dequeue!=e->ring_pa+16*e->index))return 0;
    while(s->done<s->count){s->td[(s->head+s->done)%s->depth].state=3;++s->done;}
    e->pending=0;return 1;
}
/* Isochronous ring events follow the pinned Linux handle_tx_event. Success and
 * short packets carry data; transaction, babble and split errors end the TD
 * without data and the stream continues (xHCI 1.2 section 4.10.2.8).
 * A Missed Service Error names the last missed TD, or none (section 4.10.3.2):
 * every queued TD up to the named one ends without data. A controller may skip
 * further TDs without an event, so until the next other event, that event may
 * name a later TD and the TDs before it end without data.
 * Ring Overrun (completion code 15) names where the controller found the ring
 * empty (section 4.10.3.1): the enqueue position, the oldest queued TD when a
 * refill came late, a later TD after missed intervals, or none on pre-1.1
 * controllers. The enqueue position and no pointer say nothing about queued
 * TDs, so they are accepted only when no TD is queued or the controller is
 * skipping. The controller removed the endpoint from its schedule, so while TDs
 * remain the core rings the doorbell again. */
static int isoch_event(struct a733_xhci *x,struct a733_xhci_device *d,struct a733_xhci_endpoint *e,
    unsigned code,unsigned residual,uint64_t pointer)
{
    struct a733_xhci_isoch *s=&x->isoch;
    unsigned k=isoch_position(s,pointer);
    if(code==15){
        if((!pointer||pointer==e->ring_pa+16*e->index)&&(s->done==s->count||s->skip))k=s->count;
        else if(!pointer||k==s->depth||(k>s->done&&!s->skip))return 0;
        if(pointer){isoch_skip(s,k);s->skip=0;}
        ++s->overruns;
        if(s->done==s->count){e->pending=0;return 1;}
        e->deadline=x->last_now+ISOCH_US;
        return d->detach||wr(x,x->doorbell+d->slot*4,e->number);
    }
    if(code>=26&&code<=28)
        return d->detach&&d->stopping==s->endpoint+1&&pointer>=e->ring_pa&&pointer<e->ring_pa+16*e->ring_trbs;
    if(code==23){
        s->skip=1;
        if(!pointer)return 1;
        if(k==s->depth)return 0;
        isoch_skip(s,k+1);
    }else{
        if(k==s->depth||(k>s->done&&!s->skip))return 0;
        isoch_skip(s,k);s->skip=0;
        unsigned i=(s->head+s->done)%s->depth;
        if(!d->detach&&code==1&&!residual){s->td[i].bytes=e->packet*(e->burst+1);s->td[i].state=2;}
        else if(!d->detach&&code==13&&residual<=e->packet*(e->burst+1)){s->td[i].bytes=e->packet*(e->burst+1)-residual;s->td[i].state=2;}
        else if(code==1||code==13||code==3||code==4||code==36){s->td[i].state=3;++s->dropped;}
        else return 0;
        ++s->done;
    }
    if(s->done==s->count)e->pending=0;
    else e->deadline=x->last_now+ISOCH_US;
    return 1;
}
/* The isochronous bound runs from the last ring activity the core observed.
 * It expires only when the event ring holds no further event, so a late poll
 * first consumes what the controller posted while the owner was away. Outside
 * interrupt service the poll consumes no events, so waiting events would hold
 * the bound open until an interrupt arrives; it expires instead. */
static int isoch_expired(struct a733_xhci *x)
{
    const struct a733_xhci_isoch *s=&x->isoch;
    if(!s->device)return 0;
    const struct a733_xhci_device *d=&x->devices[s->device-1];const struct a733_xhci_endpoint *e=&d->endpoints[s->endpoint];
    if(d->detach||e->pending!=6||x->last_now<e->deadline)return 0;
    if(x->irq_mode&&!x->irq_service)return 1;
    if(!barrier(x))return 1;
    return (x->events[x->event_index].control&1)!=x->event_cycle;
}
/* Queue one-packet Isoch TDs (ISP, IOC, Start Isoch ASAP) until every entry
 * is in use, then ring the endpoint once. */
static int isoch_refill(struct a733_xhci *x,struct a733_xhci_device *d,struct a733_xhci_endpoint *e)
{
    struct a733_xhci_isoch *s=&x->isoch;
    if(e->pending!=6)e->deadline=x->last_now+ISOCH_US;
    const unsigned batch=s->depth/ISOCH_BATCH_FRACTION?s->depth/ISOCH_BATCH_FRACTION:1;
    while(s->count<s->depth){
        unsigned i=(s->head+s->count)%s->depth;
        unsigned buffer=i;
        if(SUNSTONE_USB_HOST_GENERIC)buffer=buffer_take(s);
        else while(buffer<A733_XHCI_ISOCH_BUFFERS&&s->held[buffer])++buffer;
        if(buffer==A733_XHCI_ISOCH_BUFFERS)break;
        s->td[i].buffer=buffer;s->held[buffer]=DMA_ISO_QUEUED;
        /* BEI except on the last TD of each batch of ring slots. A refill that leaves the ring short (no free buffer)
         * lets its last TD interrupt as well, as the slot that ends its batch may stay empty; one that fills the ring
         * queues every batch end. */
        unsigned bei=0;
        if(SUNSTONE_USB_HOST_GENERIC&&(i+1)%batch&&(s->count+1==s->depth||buffer_available(s)))bei=BEI;
        s->owner[buffer]=(unsigned)(d-x->devices)*A733_XHCI_ENDPOINTS+(unsigned)(e-d->endpoints)+1;
        if(!ring_queue(x,e->ring,e->ring_pa,e->ring_trbs,&e->index,&e->cycle,(SUNSTONE_USB_HOST_GENERIC?x->extent.physical+ISOCH_BASE:e->bounce_pa)+buffer*A733_XHCI_ISOCH_PACKET,e->packet*(e->burst+1),
           TYPE(5)|IOC|BIT(2)|BIT(31)|(e->burst<<16)|bei,&s->td[i].trb))return 0;
        s->td[i].state=1;s->td[i].bytes=0;++s->count;
    }
    /* One barrier for the batch orders every queued cycle bit before the doorbell. */
    e->pending=s->count>s->done?6:0;
    return !e->pending||(barrier(x)&&wr(x,x->doorbell+d->slot*4,e->number));
}
/* Refill the open isochronous ring when the class has taken TDs from it: -1 on failure, 1 when TDs were queued. */
static int isoch_top_up(struct a733_xhci *x)
{
    if(!x->isoch.requested||x->isoch.count>=x->isoch.depth)return 0;
    struct a733_xhci_device *d=&x->devices[x->isoch.device-1];
    struct a733_xhci_endpoint *e=&d->endpoints[x->isoch.endpoint];
    if(d->detach||d->port_ready!=3||!e->configured||e->aborted)return 0;
    const unsigned before=x->isoch.count;
    return !isoch_refill(x,d,e)?-1:x->isoch.count>before;
}
/* Whether the next event is a completion on the open isochronous endpoint (Transfer Event TRB, xHCI 1.2 section
 * 6.4.2.1: slot ID in bits 31:24 of the control word, endpoint ID in bits 20:16). Only a hint for the drain loops:
 * event_step reads the event again after its own barrier and decides from that, so no barrier here. */
static int isoch_next(struct a733_xhci *x)
{
    if(!x->isoch.requested)return 0;
    const uint32_t control=x->events[x->event_index].control;
    const struct a733_xhci_device *d=&x->devices[x->isoch.device-1];
    return (control&1)==x->event_cycle&&((control>>10)&63)==32&&(control>>24)==d->slot&&
        ((control>>16)&31)==d->endpoints[x->isoch.endpoint].number;
}
/* Under teardown, a TD may still finish by itself, by a halting error or by
 * the requested stop. No completion reaches the class. A forced stop event may
 * name another TRB of the stopped ring (pinned Linux handle_tx_event). */
static int detached_event(struct a733_xhci_device *d,unsigned number,unsigned code,uint64_t pointer)
{
    for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i){
        struct a733_xhci_endpoint *e=&d->endpoints[i];
        if(!number||e->number!=number)continue;
        unsigned stopped=code>=26&&code<=28;
        if(stopped&&d->stopping!=i+1&&e->pending!=11)return 0;
        if((e->pending==2||e->pending==10||e->pending==11)&&pointer==e->pending_trb&&
           (stopped||code==1||code==3||code==4||code==6||code==13||code==36)){e->pending=0;e->pending_trb=0;return 1;}
        return stopped&&pointer>=e->ring_pa&&pointer<e->ring_pa+16*e->ring_trbs;
    }
    return 0;
}
/* A TD ended by a transaction error (code 4), babble (3), a split transaction error (36) or, on a bulk or interrupt
 * endpoint of a generic device, a STALL (6) leaves its endpoint Halted (xHCI 1.2 section 4.10.2.3). The endpoint is
 * recovered at once, as pinned Linux xhci_handle_halted_endpoint does after its retries: Reset Endpoint, then Set TR
 * Dequeue past the TD (section 4.6.8), one endpoint per device at a time. The caller then gets the error with the
 * bytes the device moved before it. Clearing the device's side of the halt belongs to the class layer, which knows
 * when the device can take a request. Nothing here waits on the device, so a device that left mid-transfer is
 * recovered the same way before its port change tears it down. */
static int halted(struct a733_xhci *x,struct a733_xhci_device *d,struct a733_xhci_endpoint *e,unsigned code,unsigned residual)
{
    const unsigned requested=e->kind==T_SETUP?8:e->length,index=(unsigned)(e-d->endpoints)+1;
    if(residual>requested||!barrier(x))return 0;
    const unsigned state=get32(d->device+e->number*x->context_bytes)&7,bytes=e->number==1?0:requested-residual;
    ++d->halts;d->halt_code=code;d->halt_endpoint=e->address;d->halt_state=state;
    if(state!=2)return 0;
    if(e->caller&&e->direction&&bytes){
        if(!outside(x,e->caller,e->length)||!checked(x))return 0;
        memcpy(e->caller,e->bounce,bytes);
    }
    e->caller=NULL;e->error=code==6?1:2;e->cancel_bytes=bytes;
    if(d->recovering){e->pending=5;return 1;} /* Queued behind the device's current recovery. */
    d->recovering=index;e->pending=3;return 1;
}
static int transfer_event(struct a733_xhci *x,const struct a733_xhci_trb *event)
{
    unsigned slot=event->control>>24,number=(event->control>>16)&31,code=event->status>>24,residual=event->status&0xffffff;
    uint64_t pointer=(uint64_t)event->parameter_lo|((uint64_t)event->parameter_hi<<32);
    struct a733_xhci_device *d=NULL;
    for(unsigned i=0;i<a733_xhci_device_count(x);++i)if(x->devices[i].slot==slot)d=&x->devices[i];
    if((event->control&BIT(2))||!slot||!d)return 0;
    if(x->isoch.device==(unsigned)(d-x->devices)+1&&number&&d->endpoints[x->isoch.endpoint].number==number)
        return isoch_event(x,d,&d->endpoints[x->isoch.endpoint],code,residual,pointer);
    if(d->detach)return detached_event(d,number,code,pointer);
    struct a733_xhci_endpoint *e=NULL;
    for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i)if(d->endpoints[i].number==number&&
        (d->endpoints[i].pending==2||d->endpoints[i].pending==10||d->endpoints[i].pending==11))e=&d->endpoints[i];
    if(!e&&(code==26||code==27))for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i){
        /* A cancel's stop that found its TD already completed may still name a TRB of the ring (pinned Linux
         * handle_tx_event ignores it). */
        const struct a733_xhci_endpoint *c=&d->endpoints[i];
        if(c->number==number&&c->cancel&&!c->pending&&d->recovering==i+1)
            return pointer>=c->ring_pa&&pointer<c->ring_pa+16*c->ring_trbs;
    }
    if(!e||e->pending_trb!=pointer||e->aborted)return 0;
    const unsigned index=(unsigned)(e-d->endpoints)+1,cancelling=e->pending;
    if(code==26||code==27){
        /* The cancel's Stop Endpoint stopped the TD: Stopped carries the residual, Stopped - Length Invalid none. */
        if(cancelling!=11)return 0;
        unsigned requested=e->kind==T_SETUP?8:e->length;
        if(code==26&&residual>requested)return 0;
        e->cancel_bytes=code==26&&!e->direction?requested-residual:0;return 1;
    }
    if(cancelling==10&&(code==3||code==4||code==6||code==36)){
        /* The TD ended by an error before the cancel's stop was issued: the halted endpoint is recovered without a
         * stop, and its caller gets the error. */
        e->caller=NULL;e->error=code==6?1:2;e->pending=5;
        if(d->recovering==index)d->recovering=0;
        if(e->number==1)d->control_stage=CONTROL_IDLE;
        return 1;
    }
    if(cancelling==11&&(code==3||code==4||code==6||code==36)){
        /* The stop then completes on a Halted endpoint (Context State Error), which recovers it. */
        e->caller=NULL;e->error=code==6?1:2;return 1;
    }
    if(code==6){
        /* Recover an addressed EP0 request or one bulk STALL armed by READ10.
         * Revoke the destination and preserve the TD pointer/deadline. EP0
         * notifies after Reset/Dequeue; bulk notifies after Reset so the class
         * can clear the device before Dequeue. No stalled payload is copied. */
        if(!d->address||(d->recovering&&number!=1))return 0;
        if(number==1){
            if(!SUNSTONE_USB_HOST_GENERIC){
                static const uint8_t max_lun[8]={0xa1,0xfe,0,0,0,0,1,0};
                if(d->speed<3||d->speed>4||memcmp(d->setup,max_lun,8))return 0;
            }
            if(d->control_stage==CONTROL_IDLE||
               (e->kind!=T_SETUP&&e->kind!=T_DATA&&e->kind!=T_STATUS))return 0;
            /* Another endpoint's cancel holds the device's recovery: this one follows it and reports the STALL. */
            if(d->recovering){e->caller=NULL;e->error=1;e->cancel=1;e->pending=5;return 1;}
        }else if(!d->read_recovery){
            if(!SUNSTONE_USB_HOST_GENERIC||(e->transfer_type!=2&&e->transfer_type!=3)||e->kind!=T_NORMAL)return 0;
            return halted(x,d,e,code,residual);
        }else {
            if(e->transfer_type!=2||e->kind!=T_NORMAL)return 0;
            d->read_recovery=0;
        }
        e->caller=NULL;
        if(!barrier(x)||(get32(d->device+number*x->context_bytes)&7)!=2)return 0;
        d->recovering=(unsigned)(e-d->endpoints)+1;e->pending=3;return 1;
    }
    if(code==3||code==4||code==36)return halted(x,d,e,code,residual);
    if(code!=1&&code!=13)return 0;
    unsigned requested=e->kind==T_SETUP?8:e->length;
    if(residual>requested||(code==1&&residual)||(code==13&&(!e->direction||e->kind==T_SETUP||e->kind==T_STATUS)))return 0;
    unsigned bytes=requested-residual;
    if(!barrier(x))return 0;
    if(e->dma_active){
        unsigned i=e->dma_active-1;
        if(e->dma_shared){if(!x->isoch.references[i])return 0;--x->isoch.references[i];}
        else x->isoch.held[i]=DMA_COMPLETE;
        e->dma_active=e->dma_shared=e->dma_offset=0;
    }
    if(e->caller&&e->direction) {
        if(!outside(x,e->caller,e->length)||!checked(x))return 0;
        memcpy(e->caller,e->bounce,bytes);
    }
    unsigned ep=e->address,address=d->address;
    if(e->kind==T_SETUP){d->control_stage=d->control_length?CONTROL_DATA:CONTROL_STATUS;ep=0;}
    else if(e->kind==T_DATA)d->control_stage=CONTROL_STATUS;
    else if(e->kind==T_STATUS)d->control_stage=CONTROL_IDLE;
    e->caller=NULL;e->pending=0;e->pending_trb=0;
    /* A TD that finished before its cancel's stop was issued needs no stop; one already stopping ends at the stop's
     * completion. */
    if(cancelling==10){e->cancel=0;if(d->recovering==index)d->recovering=0;}
    if(e->quiet){
        /* TinyUSB already ended this request: its remaining stages will not follow. */
        if(e->number==1)d->control_stage=CONTROL_IDLE;
        if(cancelling==10)e->quiet=0;
        return 1;
    }
    notify(x,A733_XHCI_TRANSFER,address,ep,bytes,0);return 1;
}
static int command_event(struct a733_xhci *x,const struct a733_xhci_trb *event)
{
    uint64_t pointer=(uint64_t)event->parameter_lo|((uint64_t)event->parameter_hi<<32);
    unsigned slot=event->control>>24,kind=x->command_kind,code=event->status>>24;
    if(!x->command_device||x->command_device>a733_xhci_device_count(x))return 0;
    struct a733_xhci_device *d=&x->devices[x->command_device-1];
    /* Context State Error is accepted only for a stop that raced a halt, and
     * Transaction Error only for Address Device: a device that left, or one that does not accept its address. */
    if(!kind||pointer!=x->command_pointer||
       (code!=1&&(kind!=C_STOP||code!=19)&&(kind!=C_ADDRESS||code!=4||(!d->detach&&!d->pending_address)))||!slot||slot>x->cap_slots||slot>a733_xhci_device_count(x)||
       (kind!=C_ENABLE&&slot!=d->slot))return 0;
    x->command_kind=0;x->command_pointer=0;
    if(kind==C_ENABLE) {
        for(unsigned i=0;i<a733_xhci_device_count(x);++i)if(x->devices[i].slot==slot)return 0;d->slot=slot;put64(x->dcbaa+8*slot,d->device_pa);d->port_ready=2;return 1;
    }
    if(!barrier(x))return 0;
    if((kind==C_STOP&&d->detach)||(kind==C_RESET_ENDPOINT&&d->stopping)){
        /* A stop that raced a halt leaves the endpoint Halted for a reset. */
        if(d->detach!=1||!d->stopping)return 0;
        struct a733_xhci_endpoint *e=&d->endpoints[d->stopping-1];d->stopping=0;
        unsigned state=get32(d->device+e->number*x->context_bytes)&7;
        if(state!=3&&(code!=19||state!=2))return 0;
        if(e->pending==6)return isoch_finished(x,d,e);
        return e->pending!=2||finished(x,d,e);
    }
    if(kind==C_DISABLE){
        if(d->detach!=2)return 0;
        /* Disable Slot proves controller ownership ended. App leases survive
         * until release, while on-ring pages can be discarded now. */
        unsigned j=(unsigned)(d-x->devices);
        for(unsigned k=0;k<a733_xhci_endpoint_count(d);++k){
            struct a733_xhci_endpoint *e=&d->endpoints[k];
            if(e->dma_active&&e->dma_shared){
                unsigned i=e->dma_active-1;
                if(!x->isoch.references[i])return 0;
                --x->isoch.references[i];
            }
            e->dma_active=e->dma_shared=e->dma_offset=0;
        }
        for(unsigned i=0;i<A733_XHCI_ISOCH_BUFFERS;++i){
            unsigned id=x->isoch.owner[i];
            if(id&&(id-1)/A733_XHCI_ENDPOINTS==j&&
               (x->isoch.held[i]==DMA_QUEUED||x->isoch.held[i]==DMA_ISO_QUEUED))buffer_give(&x->isoch,i);
        }
        d->detach=3;
        return x->stop_phase||borrowed(x,j)?1:reclaim(x,j);
    }
    if(d->detach)return 1; /* Teardown owns the slot; a completed request has no further effect. */
    unsigned slot_state=get32(d->device+12)>>27;
    if(d->recovering&&kind==C_STOP&&(d->endpoints[d->recovering-1].pending==11||
       (d->endpoints[d->recovering-1].cancel&&!d->endpoints[d->recovering-1].pending))){
        /* A cancel's stop (xHCI 1.2 section 4.6.9): a Stopped endpoint moves its dequeue past the TD; a Halted one is
         * reset first; a TD that completed before the stop needs nothing more. */
        struct a733_xhci_endpoint *e=&d->endpoints[d->recovering-1];
        unsigned state=get32(d->device+e->number*x->context_bytes)&7;
        if(!e->pending){if(e->quiet&&e->number==1)d->control_stage=CONTROL_IDLE;e->cancel=e->quiet=0;d->recovering=0;return 1;}
        if(state==2){e->pending=3;return 1;}
        if(code!=1||state!=3)return 0;
        e->pending=4;return 1;
    }
    if(d->recovering&&(kind==C_STOP||kind==C_CONFIGURE)){
        struct a733_xhci_endpoint *e=&d->endpoints[d->recovering-1];
        const uint8_t *context=d->device+e->number*x->context_bytes;
        const uint64_t dequeue=ring_position(e,context);
        if(slot_state!=3||e->caller||e->pending_trb||e->aborted||code!=1||
           dequeue!=((e->ring_pa+16*e->index)|e->cycle))return 0;
        if(kind==C_STOP){
            if(e->pending!=8||(get32(context)&7)!=3)return 0;
            e->pending=9;return 1;
        }
        if(e->pending!=9||(get32(context)&7)!=1)return 0;
        e->pending=0;d->recovering=0;return 1;
    }
    if(kind==C_RESET_ENDPOINT||kind==C_SET_DEQUEUE){
        if(!d->recovering)return 0;
        struct a733_xhci_endpoint *e=&d->endpoints[d->recovering-1];
        const uint8_t *context=d->device+e->number*x->context_bytes;
        if((slot_state!=2&&slot_state!=3)||!e->pending_trb||e->aborted||
           (get32(context)&7)!=3)return 0;
        if(kind==C_RESET_ENDPOINT){
            if(e->pending!=3)return 0;
            if(e->number==1||e->cancel||e->error)e->pending=4;
            else {e->pending=7;d->recovering=0;notify(x,A733_XHCI_TRANSFER,d->address,e->address,0,1);}
            return 1;
        }
        const uint64_t dequeue=ring_position(e,context);
        if(e->pending!=4||dequeue!=((e->ring_pa+16*e->index)|e->cycle))return 0;
        unsigned ep=e->address;
        const unsigned result=e->error?e->error:e->cancel?3:e->number==1?1:0,bytes=e->cancel||e->error?e->cancel_bytes:0;
        if((e->cancel||e->error)&&e->dma_active){
            /* The TD's page returns to its owner as after a completion. An IN page the device wrote nothing to stays
             * reserved for the same transfer, which the class layer arms again once it has cleared the halt. */
            unsigned i=e->dma_active-1;
            if(e->dma_shared){if(!x->isoch.references[i])return 0;--x->isoch.references[i];}
            else x->isoch.held[i]=e->error&&e->direction&&!bytes?DMA_RESERVED:DMA_COMPLETE;
            e->dma_active=e->dma_shared=e->dma_offset=0;
        }
        e->caller=NULL;e->pending=0;e->pending_trb=0;d->recovering=0;e->cancel=e->error=e->cancel_bytes=0;
        if(e->number==1)d->control_stage=CONTROL_IDLE;
        if(e->quiet){e->quiet=0;return 1;}
        if(result)notify(x,A733_XHCI_TRANSFER,d->address,ep,bytes,result);
        return 1;
    }
    if(kind==C_ADDRESS) {
        if(!d->pending_address){if(slot_state!=1)return 0;d->port_ready=3;d->endpoints[0].configured=1;return 1;}
        if(code==4){
            /* The slot stays in the Default state (xHCI 1.2 section 4.6.5): the request failed, for its caller to decide. */
            d->pending_address=0;d->endpoints[0].pending=0;d->control_stage=CONTROL_IDLE;
            notify(x,A733_XHCI_TRANSFER,0,0,0,2);return 1;
        }
        unsigned assigned=get32(d->device+12)&255;
        if(slot_state!=2||!assigned||assigned>127)return 0;
        d->hardware_address=assigned;d->address_status=1;d->control_stage=CONTROL_STATUS;
        d->endpoints[0].pending=0;notify(x,A733_XHCI_TRANSFER,0,0,8,0);return 1;
    }
    if(kind==C_EVALUATE){
        if(!d->evaluate_pending||slot_state!=2||
           (get32(d->device+x->context_bytes+4)>>16)!=d->endpoints[0].packet)return 0;
        d->evaluate_pending=0;return 1;
    }
    if(kind==C_CONFIGURE) {
        if(slot_state!=3)return 0;
        if(d->hub){
            if(!(get32(d->device)&BIT(26))||!!(get32(d->device)&BIT(25))!=d->hub_mtt||
               (get32(d->device+4)>>24)!=d->hub_ports||((get32(d->device+8)>>16)&3)!=d->hub_ttt)return 0;
            d->hub_configured=1;
        }
        for(unsigned i=1;i<a733_xhci_endpoint_count(d);++i)if(d->command_mask&BIT(d->endpoints[i].number))d->endpoints[i].configured=1;
        d->configure_pending=0;d->command_mask=0;return 1;
    }
    return 0;
}
static int port(struct a733_xhci *x,int change_event);
static int port_state(struct a733_xhci *x,uint32_t v,int change_event,int csc_during_ack);
static int event_step(struct a733_xhci *x)
{
    if(!barrier(x))return -1;
    volatile struct a733_xhci_trb *p=&x->events[x->event_index];uint32_t control=p->control;
    if((control&1)!=x->event_cycle)return 0;
    if(!barrier(x))return -1;
    const struct a733_xhci_trb event={p->parameter_lo,p->parameter_hi,p->status,control};
    unsigned type=(control>>10)&63;
    /* Release the consumed event before callbacks. No callback may reenter. */
    if(++x->event_index==x->event_trbs){x->event_index=0;x->event_cycle^=1;}
    if(x->irq_mode)++x->irq_events;
    else if(!wr64(x,x->runtime+0x38,event_dequeue(x,8)))return -1;
    if(type==32)return transfer_event(x,&event)?1:-1;
    if(type==33)return command_event(x,&event)?1:-1;
    if(type==34){
        const unsigned id=event.parameter_lo>>24;
        if((event.status>>24)!=1||!id||id>x->cap_ports||
           (id!=x->usb2_port&&(!(x->require_ss||x->companion_root)||id!=x->usb2_companion_port)))return -1;
        uint32_t v,off=x->operational+0x400+(id-1)*16;
        if(id==x->usb2_port&&!x->stop_phase){
            if(!port(x,1))return -1;
            v=x->last_portsc;
        }else if(!rd(x,off,&v)||(v&BIT(3)))return -1;
        if(v&PORT_CHANGES){
            /* xHCI 1.2 section 4.19.2: PORTSC can change before its event
             * arrives. Publish the dequeued event before rearming this port. */
            if(x->irq_mode){
                if(!wr64(x,x->runtime+0x38,event_dequeue(x,0)))return -1;
                x->irq_events=0;x->irq_asserted=1;
            }
            /* A different change bit can assert before this write while
             * PSCEG is still high. Clear the complete W1C field to rearm. */
            uint32_t after;
            if(!wr(x,off,(v&PRESERVE)|PORT_CHANGES)||!rd(x,off,&after)||(after&BIT(3)))return -1;
            if(id==x->usb2_port&&!x->stop_phase&&
               !port_state(x,after,0,(v&1)&&!(after&1)))return -1;
        }
        return 1;
    }
    return -1;
}
static int port(struct a733_xhci *x,int change_event)
{
    uint32_t v,offset=x->operational+0x400+(x->usb2_port-1)*16;
    return rd(x,offset,&v)&&!(v&BIT(3))&&port_state(x,v,change_event,0);
}
static int port_state(struct a733_xhci *x,uint32_t v,int change_event,int csc_during_ack)
{
    struct a733_xhci_device *d=&x->devices[0];
    const uint32_t offset=x->operational+0x400+(x->usb2_port-1)*16;
    x->last_portsc=v;
    if(x->detaching){x->connected=0;return 1;} /* A new connection waits for the old teardown. */
    /* A connect-status change on an announced port is a detach even when CCS is set again: a device that resets
     * itself can leave and return before the port is read (xHCI 1.2 section 4.19.2; the ESP32-S3 after a watchdog
     * reset, entry 1796805794526489918-e7737e15). The port is then disabled, so the old device's state is gone; the
     * new connection is announced after the teardown. */
    if(!(v&1)||(x->announced&&(v&BIT(17)))){
        if(!x->announced){x->connected=0;return 1;}
        /* An orderly detach requires CSC or a CCS drop observed across this
         * port's W1C, which can clear a concurrently latched CSC. */
        if(!(v&BIT(17))&&!csc_during_ack)return 0;
        x->connected=0;x->detaching=1;x->removed=1;
        for(unsigned j=0;j<a733_xhci_device_count(x);++j)if(x->devices[j].port_ready&&!x->devices[j].detach)detach(x,&x->devices[j]);
        notify(x,A733_XHCI_REMOVE,d->address,0,0,0);return 1;
    }
    x->connected=1;
    /* Wait for the event to retire the initial CSC before announcing it,
     * so a later poll cannot mistake that same CSC for a disconnect. */
    if(!x->announced&&(v&BIT(17))&&!change_event)return 1;
    if(x->require_ss){
        unsigned speed=(v>>10)&15;uint32_t pmsc;
        if(!rd(x,offset+4,&pmsc)||(pmsc&0xffff))return 0;
        if(!(v&BIT(1))||(v&BIT(4))||(v&0x1e0u)||speed!=4)return 0;
        if(x->speed&&x->speed!=speed)return 0;
        x->speed=d->speed=4;x->port_reset=3;if(!d->port_ready)d->port_ready=1;
        if(!x->announced){x->announced=1;notify(x,A733_XHCI_ATTACH,0,0,0,0);}
        return 1;
    }
    if(!x->announced){x->announced=1;notify(x,A733_XHCI_ATTACH,0,0,0,0);return 1;}
    if(x->port_reset==1) {
        if(d->detach)return 1; /* The device's old slot is disabled first. */
        if(!(v&BIT(9))||!wr(x,offset,(v&PRESERVE)|BIT(4)))return 0;x->port_reset=2;return 1;
    }
    if(x->port_reset==2) {
        if(v&BIT(4))return 1;
        unsigned speed=(v>>10)&15;
        if(!(v&BIT(1))||speed<1||speed>3||(v&UINT32_C(0x1e0)))return 0;
        if(x->speed&&x->speed!=speed)return 0;x->speed=d->speed=speed;
        x->port_reset=3;d->port_ready=1;
    }else if(x->port_reset==3&&((v>>10)&15)!=x->speed)return 0;
    return 1;
}
/* xHCI 1.2 sections 4.4, 4.6.4 and 4.6.9: before Disable Slot, every endpoint
 * must be Stopped or idle and every Transfer Event received. Stop each Running
 * endpoint and reset each Halted one, then disable the slot. Each step needs
 * its matched completion; anything else fails and retains the controller. */
static int teardown(struct a733_xhci *x,unsigned j)
{
    struct a733_xhci_device *d=&x->devices[j];
    if(d->detach==3)return borrowed(x,j)?1:reclaim(x,j);
    if(!d->slot){if(x->stop_phase){d->detach=3;return 1;}return borrowed(x,j)?1:reclaim(x,j);}
    if(!barrier(x))return 0;
    if(d->detach==1){
        for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i){
            struct a733_xhci_endpoint *e=&d->endpoints[i];
            if(!e->number)continue;
            unsigned state=get32(d->device+e->number*x->context_bytes)&7;
            if(state==1||state==2){
                d->stopping=i+1;return command(x,d,state==1?C_STOP:C_RESET_ENDPOINT,(d->slot<<24)|(e->number<<16));
            }
            if(state==4||(e->pending==2&&!finished(x,d,e))||(e->pending==6&&!isoch_finished(x,d,e)))return 0;
        }
        d->detach=2;
    }
    return command(x,d,C_DISABLE,d->slot<<24);
}
static int capabilities(struct a733_xhci *x)
{
    uint32_t first,hcs,hcs2,hcc,db,rt;
    if(!rd(x,0,&first)||!rd(x,4,&hcs)||!rd(x,8,&hcs2)||!rd(x,16,&hcc)||!rd(x,20,&db)||!rd(x,24,&rt))return 0;
    unsigned version=first>>16,cap=first&255,ports=hcs>>24;
    unsigned port_register_end=cap+0x400+16*ports;
    if(version<0x100||version>0x120||cap<0x20||(cap&3)||cap>0x100||!(hcs&255)||!((hcs>>8)&0x7ff)||
       !ports||db&3||rt&31||db<0x1000||db<port_register_end||db>=MAX_OFFSET-1024||
       rt<0x1000||rt<port_register_end||rt>=MAX_OFFSET-64||
       !(db+4*((hcs&255)+1)<=rt||rt+64<=db))return 0;
    x->cap_slots=hcs&255;x->cap_ports=ports;x->erst_max=1u<<((hcs2>>4)&15);x->scratchpads=((hcs2>>16)&0x3e0)|((hcs2>>27)&31);
    if(x->scratchpads>8||(!(hcc&1)&&x->extent.physical+x->extent.bytes>DMA_ADDRESS_32BIT_LIMIT))return 0;
    x->context_bytes=hcc&4?64:32;x->operational=cap;x->doorbell=db;x->runtime=rt;x->port_power_control=!!(hcc&8);
    if(!rd(x,12,&hcs2))return 0;x->root_u1=hcs2&255;x->root_u2=hcs2>>16;
    x->ext_cursor=(hcc>>16)*4;
    if(!x->ext_cursor||x->ext_cursor<0x20||x->ext_cursor>=0x1000)return 0;
    return 1;
}
static int extension(struct a733_xhci *x)
{
    uint32_t h,name,ports,slots;unsigned cursor=x->ext_cursor;
    if(++x->ext_steps>64||cursor>0xff0||!rd(x,cursor,&h))return 0;
    if((h&255)==1) {if(h&BIT(16))return 0;}
    if((h&255)==2&&(h>>24)==2) {
        if(x->usb2_port||!rd(x,cursor+4,&name)||!rd(x,cursor+8,&ports)||!rd(x,cursor+12,&slots)||
           name!=UINT32_C(0x20425355)||((ports>>8)&255)!=1||!(ports&255)||(ports&255)>x->cap_ports||
           (ports>>28))return 0; /* This first profile uses the standard USB2 speed IDs. */
        x->usb2_port=ports&255;x->slot_type=slots&31;
    }
    if((h&255)==2&&(h>>24)==3&&(x->require_ss||x->companion_root)){
        if(x->usb3_seen||!rd(x,cursor+4,&name)||!rd(x,cursor+8,&ports)||!rd(x,cursor+12,&slots)||
           name!=UINT32_C(0x20425355)||((ports>>8)&255)!=1||!(ports&255)||(ports&255)>x->cap_ports||ports>>28)return 0;
        x->usb3_seen=1;x->usb3_port=ports&255;x->usb3_slot_type=slots&31;
    }
    unsigned next=(h>>8)&255;
    if(next){x->ext_cursor=cursor+next*4;if(x->ext_cursor>=0x1000)return 0;}
    else {
        if(!x->usb2_port)return 0;
        if(x->require_ss||x->companion_root){
            if(!x->usb3_port||x->usb3_port==x->usb2_port)return 0;
            if(x->require_ss){x->usb2_companion_port=x->usb2_port;x->usb2_port=x->usb3_port;x->slot_type=x->usb3_slot_type;}
            else x->usb2_companion_port=x->usb3_port;
        }
        x->phase=P_HALTED;
    }
    return 1;
}
int a733_xhci_init(struct a733_xhci *x,const struct a733_xhci_ops *ops,void *context,
    struct device_memory_pool *pool,struct device_memory_lease lease,uint64_t generation,uint64_t deadline)
{
    if(!x||x->self||!ops||!pool||!context||!generation||!deadline||
       !ops->now||!ops->current||!ops->live||!ops->read32||!ops->write32||!ops->write64||!ops->barrier||!ops->outside||!ops->notice||
       !a733_ranges_disjoint(x,sizeof(*x),ops,sizeof(*ops))||!a733_ranges_disjoint(x,sizeof(*x),pool,sizeof(*pool)))return 0;
    const struct a733_xhci_ops copied=*ops;struct device_memory_extent e;enum device_memory_state state;
    if(SS_STACK_CALL(a733_xhci.current, copied.current)(context)!=1||!device_memory_describe(pool,lease,&e,&state)||state!=DEVICE_MEMORY_CPU||
       e.bytes!=A733_XHCI_MEMORY_BYTES||(e.cpu&4095)||(e.physical&4095)||
       e.physical>UINT64_MAX-e.bytes||!a733_ranges_disjoint(x,sizeof(*x),(void *)e.cpu,e.bytes)||
       !a733_ranges_disjoint(pool,sizeof(*pool),(void *)e.cpu,e.bytes)||SS_STACK_CALL(a733_xhci.outside, copied.outside)(context,x,sizeof(*x))!=1||
       SS_STACK_CALL(a733_xhci.outside, copied.outside)(context,(void *)e.cpu,e.bytes)!=1)return 0;
    uint64_t now;if(SS_STACK_CALL(a733_xhci.now, copied.now)(context,&now)!=1||now>=deadline||SS_STACK_CALL(a733_xhci.live, copied.live)(context,generation,deadline)!=1)return 0;
    struct device_memory_allocation *allocation=device_memory_lookup(pool,lease);
    if(!allocation||allocation->state!=DEVICE_MEMORY_CPU)return 0;
    *x=(struct a733_xhci){.self=x,.ops=copied,.context=context,.pool=pool,.memory=lease,.extent=e,
        .generation=generation,.deadline=deadline,.last_now=now};
#if SUNSTONE_USB_HOST_GENERIC
    x->devices=&x->root_device;
    x->device_count=1;
#endif
    allocation->state=DEVICE_MEMORY_DEVICE;
    if(!checked(x))return 0;return 1;
}
int a733_xhci_work_pending(const struct a733_xhci *x)
{
    if(!owner(x)||x->failed||x->stop_phase)return 0;
    switch(x->phase){
    case P_CAP:case P_EXT:case P_RESET:case P_MEMORY:case P_DCBAA:
    case P_COMMAND:case P_ERST_SIZE:case P_ERST_BASE:case P_ERDP:
    case P_IMAN:case P_CONFIG:case P_RUN:case P_POWER:return 1;
    case P_ACTIVE:
        if(x->command_kind)return 0;
        for(unsigned j=0;j<a733_xhci_device_count(x);++j){
            const struct a733_xhci_device *d=&x->devices[j];
            if(d->detach&&childless(x,j)&&
               (d->detach!=3||!borrowed(x,j)))return 1;
        }
        /* A ring with room is not work by itself: the pass that takes a batch refills it (a733_xhci_isoch_top_up after
         * the class's take), and the next batch's interrupt comes while seven eighths of the cover are still queued. A
         * refill needs its own pass only once the ring has lost half its cover, as when the class returned buffers
         * between interrupts. Pending on any room made the owner pass once per completion (entry
         * 1797288933461058735-5c205c85: 4682 passes/s, 72% of core 0). */
        if(x->isoch.requested&&2*(x->isoch.count-x->isoch.done)<x->isoch.depth){
            const struct a733_xhci_device *d=&x->devices[x->isoch.device-1];
            const struct a733_xhci_endpoint *e=&d->endpoints[x->isoch.endpoint];
            if(!d->detach&&d->port_ready==3&&e->configured&&!e->aborted)
                if(!SUNSTONE_USB_HOST_GENERIC||buffer_available(&x->isoch))return 1;
        }
        /* Once every device record is reclaimed the teardown's last step, and then the announcement of a connection
         * the port already shows, need no hardware event: without these the owner slept until its old lifetime
         * deadline with the port torn down (entry 1796806319758883979-5cd2eb7e). */
        if(x->detaching){for(unsigned j=0;j<a733_xhci_device_count(x);++j)if(x->devices[j].detach)return 0;return 1;}
        if(!x->announced&&(x->last_portsc&(1|BIT(17)))==1)return 1;
        for(unsigned j=0;j<a733_xhci_device_count(x);++j){
            const struct a733_xhci_device *d=&x->devices[j];
            if(d->detach)continue;
            if(d->port_ready==1||d->port_ready==2)return 1;
            if(d->port_ready!=3)continue;
            if(d->recovering){unsigned p=d->endpoints[d->recovering-1].pending;
                if(p==3||p==4||p==8||p==9||p==10)return 1;}
            else for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i)
                if(d->endpoints[i].pending==10||(d->endpoints[i].pending==5&&(d->endpoints[i].cancel||d->endpoints[i].error)))return 1;
            if(d->evaluate_pending)return 1;
            for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i){
                const struct a733_xhci_endpoint *e=&d->endpoints[i];
                if(i&&e->opened&&!e->configured&&(!d->hub||d->hub_ports))return 1;
                if(e->pending==1&&e->configured)return 1;
            }
        }
        return 0;
    default:return 0;
    }
}
uint64_t a733_xhci_next_deadline(const struct a733_xhci *x)
{
    if(!owner(x)||x->failed)return 0;
    if(x->stop_phase==S_DONE)return 0;
    if(x->phase!=P_ACTIVE&&!x->stop_phase)
        return x->phase>=P_HALTED&&x->phase<=P_RESET_WAIT&&x->hcrst_deadline&&x->hcrst_deadline<x->deadline?x->hcrst_deadline:x->deadline;
    uint64_t next=x->stop_phase?x->stop_deadline:A733_XHCI_NO_DEADLINE;
    if(x->stop_phase&&x->phase<P_RUNNING&&x->deadline<next)next=x->deadline;
    if(x->stop_phase==S_HALT_WAIT&&x->halt_deadline<next)next=x->halt_deadline;
    if(!x->require_ss&&(x->stop_phase?x->port_reset==2:
       x->port_reset&&!x->detaching&&x->devices[0].port_ready<3)&&x->reset_deadline<next)next=x->reset_deadline;
    if(x->command_kind&&x->command_deadline<next)next=x->command_deadline;
    /* Queued isochronous TDs complete one per service interval, each with an event, so the owner may sleep on
     * interrupts; a controller that stops posting them is found only by waking at the bound (isoch_expired). */
    if(!x->stop_phase&&x->isoch.requested){
        const struct a733_xhci_endpoint *e=&x->devices[x->isoch.device-1].endpoints[x->isoch.endpoint];
        if(e->pending==6&&e->deadline<next)next=e->deadline;
    }
    for(unsigned j=0;j<a733_xhci_device_count(x);++j){
        const struct a733_xhci_device *d=&x->devices[j];
        if(x->stop_phase&&d->detach==3)continue;
        if(((d->detach&&d->detach!=3)||(d->port_ready&&d->port_ready!=3))&&d->deadline&&d->deadline<next)next=d->deadline;
        if(d->detach&&(!x->stop_phase||d->detach==3))continue;
        for(unsigned i=1;i<a733_xhci_endpoint_count(d);++i){
            const struct a733_xhci_endpoint *e=&d->endpoints[i];
            if(e->opened&&!e->configured&&e->deadline<next)next=e->deadline;
        }
    }
    return next;
}
enum a733_xhci_result a733_xhci_poll(struct a733_xhci *x)
{
    if(!owner(x))return A733_XHCI_INVALID;if(x->failed)return A733_XHCI_RETAINED;
    if(x->stop_phase)return A733_XHCI_INVALID;
    if(x->phase==P_ACTIVE) {
        x->deadline=A733_XHCI_NO_DEADLINE;uint32_t source=1;
        /* The reset bounds the port until its device is addressed. A teardown clears port_ready while port_reset
         * stays set until it ends, and the reset's deadline no longer applies then (entry
         * 1796806003991980965-ac979bdd: a device attached past that deadline failed the host when it left). */
        if(!x->require_ss&&x->port_reset&&!x->detaching&&x->devices[0].port_ready<3&&x->reset_deadline<x->deadline){
            x->deadline=x->reset_deadline;const uint64_t ms=(x->reset_deadline-x->reset_started)/1000u;
            source=2|(x->port_reset&15u)<<8|(uint32_t)(ms<0xffffu?ms:0xffffu)<<12;}
        if(x->command_kind&&x->command_deadline<x->deadline){x->deadline=x->command_deadline;source=3|(x->command_kind&31u)<<3;}
        for(unsigned j=0;j<a733_xhci_device_count(x);++j){
            struct a733_xhci_device *d=&x->devices[j];
            const uint32_t device=(j&15u)<<8|(d->detach&15u)<<20|(d->port_ready&15u)<<24;
            if(((d->detach&&d->detach!=3)||(d->port_ready&&d->port_ready!=3))&&d->deadline&&d->deadline<x->deadline){
                x->deadline=d->deadline;source=4|device;}
            if(d->detach)continue;
            /* Transfers carry no host deadline: a device may NAK indefinitely, and the caller's timeout cancels its own
             * transfer (a733_xhci_cancel). An endpoint still to be configured is bounded; the isochronous bound is
             * checked against the event ring below. */
            for(unsigned i=1;i<a733_xhci_endpoint_count(d);++i)if(d->endpoints[i].opened&&!d->endpoints[i].configured&&
                d->endpoints[i].deadline<x->deadline){x->deadline=d->endpoints[i].deadline;
                source=5|device|(i&15u)<<12|(d->endpoints[i].pending&15u)<<16;}
        }
        x->deadline_source=source;
    }
    if(x->phase>=P_HALTED&&x->phase<=P_RESET_WAIT){
        if(!x->hcrst_deadline)x->hcrst_deadline=x->last_now<UINT64_MAX-HCRST_US?x->last_now+HCRST_US:UINT64_MAX;
        /* Source 6, the controller's reset: the phase in 7:3, the last USBCMD.HCRST (8), USBSTS.CNR (9) and HCH (10). */
        x->deadline_source=6u|(x->phase&31u)<<3|((x->last_usbcmd>>1)&1u)<<8|((x->last_usbsts>>11)&1u)<<9|(x->last_usbsts&1u)<<10;
    }
    int live=guard(x,x->phase>=P_HALTED&&x->phase<=P_RESET_WAIT&&x->hcrst_deadline<x->deadline?x->hcrst_deadline:x->deadline);
    if(!live)return A733_XHCI_BUSY;if(live<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    uint32_t v;
    switch(x->phase) {
    case P_CAP:if(!capabilities(x)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_EXT;break;
    case P_EXT:if(!extension(x)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}break;
    case P_HALTED:
        if(!rd(x,x->operational,&x->last_usbcmd)||(x->last_usbcmd&3)||!rd(x,x->operational+4,&x->last_usbsts)||
           !((v=x->last_usbsts)&1)||(v&(BIT(2)|BIT(12)))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if(v&BIT(11))break;
        if(!rd(x,x->operational+8,&v)||!(v&1)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_RESET;break;
    case P_RESET:if(!wr(x,x->operational,2)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_RESET_WAIT;break;
    case P_RESET_WAIT:
        if(!rd(x,x->operational,&x->last_usbcmd)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}if(x->last_usbcmd&2)break;
        if(!rd(x,x->operational+4,&x->last_usbsts)||!((v=x->last_usbsts)&1)||(v&(BIT(2)|BIT(12)))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}if(v&BIT(11))break;
        x->phase=P_MEMORY;break;
    case P_MEMORY:if(!layout(x)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_DCBAA;break;
    case P_DCBAA:if(!wr64(x,x->operational+0x30,x->dcbaa_pa)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->publication=1;x->phase=P_COMMAND;break;
    case P_COMMAND:if(!wr64(x,x->operational+0x18,x->command_pa|1)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_ERST_SIZE;break;
    case P_ERST_SIZE:if(!wr(x,x->runtime+0x28,x->event_segments)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_ERST_BASE;break;
    case P_ERST_BASE:if(!wr64(x,x->runtime+0x30,x->erst_pa)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_ERDP;break;
    case P_ERDP:if(!wr64(x,x->runtime+0x38,x->event_pa)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_IMAN;break;
    case P_IMAN:if(!wr(x,x->runtime+0x20,1)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_CONFIG;break;
    case P_CONFIG:if(!wr(x,x->operational+0x38,x->cap_slots<a733_xhci_device_count(x)?x->cap_slots:a733_xhci_device_count(x))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_RUN;break;
    case P_RUN:if(!wr(x,x->operational,1)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}x->phase=P_RUNNING;break;
    case P_RUNNING:
        if(!rd(x,x->operational+4,&v)||(v&(BIT(2)|BIT(12)))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}if(v&1)break;x->phase=P_POWER;break;
    case P_POWER:
        if(!rd(x,x->operational+0x400+(x->usb2_port-1)*16,&v)||(v&BIT(3))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if(!(v&BIT(9))) {
            uint32_t preserve=v&(UINT32_C(0xe000000)|UINT32_C(0xc000)|UINT32_C(0x1e0));
            if(!x->port_power_control||!wr(x,x->operational+0x400+(x->usb2_port-1)*16,preserve|BIT(9))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        }
        x->phase=P_ACTIVE;break;
    case P_ACTIVE:
        if(!rd(x,x->operational+4,&v)||(v&(1|BIT(2)|BIT(11)|BIT(12)))||!port(x,0)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if(x->failed){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if(!x->irq_mode||x->irq_service){
            int e=event_step(x);if(e<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
            if(e>0){
                /* The controller completes one isochronous TD per service interval and retires it from the ring only
                 * when the class takes it; the ring of depth TDs covers depth intervals (31.75 ms at 254 x 125 us).
                 * One event per poll, with the refill waiting for an empty event ring, returned TDs at the owner's
                 * pass rate, about half the controller's at 1920x1080 MJPEG: the ring ran empty every 63.5 ms (Ring
                 * Overrun, xHCI 1.2 section 4.10.3.1) and half the stream was lost. A run of isochronous completions
                 * is consumed together and the ring topped up from what the class has taken, so each pass returns
                 * every TD finished since the last one. */
                for(unsigned n=1;n<x->isoch.depth&&isoch_next(x);++n)
                    if(event_step(x)<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
                if(!x->command_kind&&isoch_top_up(x)<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
                break;
            }
        }
        if(isoch_expired(x)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if(x->command_kind)break;
        {
            /* Children before their hub; a detaching hub with a bound child
             * that is not detaching is inconsistent. */
            unsigned waiting=0,borrowers=0;
            for(unsigned j=a733_xhci_device_count(x);j-->0;)if(x->devices[j].detach){
                if(x->devices[j].detach==3&&borrowed(x,j)){borrowers=1;continue;}
                if(!childless(x,j)){waiting=1;continue;}
                if(!teardown(x,j)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}goto done;
            }
            if(waiting&&!borrowers){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        }
        {int r=isoch_top_up(x);if(r<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}if(r>0)goto done;}
        if(x->detaching){unsigned held=0;for(unsigned j=0;j<a733_xhci_device_count(x);++j)held|=x->devices[j].detach;if(held)goto done;x->detaching=x->announced=x->removed=x->port_reset=x->speed=0;goto done;}
        for(unsigned j=0;j<a733_xhci_device_count(x);++j){
            struct a733_xhci_device *d=&x->devices[j];
            if(d->port_ready==1){if(!command(x,d,C_ENABLE,x->slot_type<<16)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}d->port_ready=4;goto done;}
            if(d->port_ready==2){address_context(x,d);if(!command(x,d,C_ADDRESS,(d->slot<<24)|BIT(9))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}d->port_ready=4;goto done;}
            if(d->port_ready!=3||d->detach)continue;
            if(!d->recovering)for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i){
                /* Cancels and halts, one endpoint at a time per device: a TD on the ring is stopped first; a halted
                 * endpoint needs only the reset. */
                struct a733_xhci_endpoint *c=&d->endpoints[i];
                if(c->pending==10||(c->pending==5&&(c->cancel||c->error))){d->recovering=i+1;if(c->pending==5)c->pending=3;break;}
            }
            if(d->recovering){
                struct a733_xhci_endpoint *e=&d->endpoints[d->recovering-1];
                if((e->ring[e->index].control&1)==e->cycle){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
                unsigned kind=e->pending==3?C_RESET_ENDPOINT:e->pending==4?C_SET_DEQUEUE:
                    e->pending==8||e->pending==10?C_STOP:e->pending==9?C_CONFIGURE:0;
                if(kind){
                    if(kind==C_CONFIGURE){
                        memset(d->input,0,33*x->context_bytes);
                        memcpy(d->input+x->context_bytes,d->device,x->context_bytes);
                        put32(d->input,BIT(e->number));put32(d->input+4,BIT(e->number)|1);
                        ep_context(x,d,e);
                    }
                    if(!command(x,d,kind,(d->slot<<24)|(kind==C_CONFIGURE?0:e->number<<16))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
                    if(e->pending==10)e->pending=11;
                    goto done;
                }
                if(e->pending!=7){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
                /* EP0 continues the device reset/clear sequence while bulk
                 * rings remain blocked awaiting the successful device clear. */
            }
            if(d->endpoints[0].pending==1&&d->pending_address&&!d->address_status){
                address_context(x,d);if(!command(x,d,C_ADDRESS,d->slot<<24)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}d->endpoints[0].pending=2;goto done;
            }
            if(d->evaluate_pending){
                memset(d->input,0,33*x->context_bytes);put32(d->input+4,BIT(1));ep_context(x,d,&d->endpoints[0]);
                if(!command(x,d,C_EVALUATE,d->slot<<24)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}goto done;
            }
            if(!d->hub||d->hub_ports){
                for(unsigned i=1;i<a733_xhci_endpoint_count(d);++i)if(d->endpoints[i].opened&&!d->endpoints[i].configured){
                    if(!d->address||!configure(x,d)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}goto done;
                }
            }
            for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i)if(d->endpoints[i].pending==1&&d->endpoints[i].configured){
                if(!submit_endpoint(x,d,&d->endpoints[i])){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}goto done;
            }
        }
        break;
    default:{if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    }
done:return x->phase==P_ACTIVE&&x->devices[0].port_ready==3&&!x->devices[0].detach?A733_XHCI_READY:A733_XHCI_PENDING;
failed:fault(x);return A733_XHCI_RETAINED;
}
/* The owner retains every DMA allocation. xHCI 1.2 sections 5.4.1.1 and
 * 5.4.2 require endpoint/command completion and completed USB2 port resets
 * before Run/Stop is cleared; an error-induced HCHalted is not that proof. */
int a733_xhci_stop_draining(const struct a733_xhci *x)
{
    return owner(x)&&!x->failed&&x->irq_mode&&x->phase==P_ACTIVE&&
        (x->stop_phase==S_NONE||x->stop_phase==S_DRAIN);
}
int a733_xhci_stop(struct a733_xhci *x,uint64_t absolute_deadline)
{
    if(!owner(x)||x->failed)return -1;
    if(x->stop_phase==S_DONE)return 1;
    if(!absolute_deadline){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    if(!x->stop_phase){
        x->stop_deadline=absolute_deadline;
        /* Startup phase records which writes this session has issued. No
         * unknown phase or inconsistent publication can claim an untouched HC. */
        if(x->phase>P_ACTIVE||x->publication!=(unsigned)(x->phase>=P_COMMAND)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        x->stop_phase=x->phase>=P_RUNNING?S_DRAIN:
            x->phase==P_RESET_WAIT?S_RESET_WAIT:S_CHECK_HALTED;
        x->connected=0;x->isoch.requested=0;
        if(x->port_reset==1)x->port_reset=0; /* Software request never issued. */
        /* The teardown bounds below (detach: DETACH_US) count from now. The last observation can be older than the bound:
         * an owner with an idle device makes none, and a stop then found its device's teardown deadline already passed
         * and refused the halt (all-services stops on 3-3: guard refusal 3 at the stop's first step). */
        {uint64_t now;
         if(SS_STACK_CALL(a733_xhci.now, x->ops.now)(x->context,&now)!=1||!a733_deadline_admit(now,&x->last_now,x->stop_deadline)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}}
        for(unsigned j=0;j<a733_xhci_device_count(x);++j){
            struct a733_xhci_device *d=&x->devices[j];
            for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i)d->endpoints[i].caller=NULL;
            if((d->port_ready||d->slot||x->command_device==j+1)&&!d->detach)detach(x,d);
        }
        if(x->phase==P_CAP){
            if(x->operational||x->publication||x->command_kind){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
            /* init owns memory, but has performed no controller access. */
            x->stop_phase=S_DONE;return 1;
        }
    }else if(absolute_deadline<x->stop_deadline)x->stop_deadline=absolute_deadline;
    x->deadline=a733_xhci_next_deadline(x);
    int live=guard(x,x->deadline);if(!live)return 0;if(live<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    uint32_t v,status;unsigned reset_pending=0;
    switch(x->stop_phase){
    case S_RESET_WAIT:
        if(!rd(x,x->operational,&v)||(v&1)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        /* A reset still pending needs no wait. Startup stopped at its HCRST write (the entry check above refuses a
         * publication before P_COMMAND), so the controller holds no address of ours and Run/Stop is clear: it cannot
         * master memory. The platform stop asserts the block's bus reset next (a733_usb2_platform.c RESET_OFF) and
         * writes no controller register before it. After the owner's power cycle HCRST stayed set (entries
         * 1797233135553331201-8f299a5a onward), and waiting here only ran the stop into its deadline
         * (1797234358936387288-7268f5a9: usb_return_wait, step 2, stop phase S_RESET_WAIT). */
        if(v&2){x->stop_phase=S_DONE;return 1;}
        if(!rd(x,x->operational+4,&status)||(status&(BIT(2)|BIT(12)))||!(status&1)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if(status&BIT(11))return 0;
        x->stop_phase=S_CHECK_HALTED;return 0;
    case S_CHECK_HALTED:
        /* No Run/Stop write has occurred in these recorded startup phases. */
        if(!rd(x,x->operational,&v)||(v&3)||
           !rd(x,x->operational+4,&status)||(status&STATUS_FAULT)||!(status&1)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        x->stop_phase=S_DONE;return 1;
    case S_DRAIN:
        if(!rd(x,x->operational+4,&status)||(status&STATUS_FAULT)||
           (x->phase==P_ACTIVE&&(status&1))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        {
            unsigned usb2=x->require_ss?x->usb2_companion_port:x->usb2_port;
            if(!usb2||!rd(x,x->operational+0x400+(usb2-1)*16,&v)||(v&BIT(3))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
            if(v&BIT(4)){if(x->port_reset!=2){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}reset_pending=1;}
            else if(x->port_reset==2)x->port_reset=3;
        }
        if(!barrier(x)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if((x->events[x->event_index].control&1)==x->event_cycle){
            if(x->irq_mode&&!x->irq_service)return 0;
            if(event_step(x)<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
            return 0;
        }
        if(x->command_kind)return 0;
        {
            unsigned waiting=0;
            for(unsigned j=a733_xhci_device_count(x);j-->0;){
                struct a733_xhci_device *d=&x->devices[j];
                if(!d->detach||d->detach==3)continue;
                if(!childless(x,j)){waiting=1;continue;}
                if(!teardown(x,j)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
                return 0;
            }
            if(waiting){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        }
        if(reset_pending)return 0;
        /* From this transition onward the caller must not finish/rearm IRQs.
         * Its current service remains masked until the final GIC stop. */
        x->stop_phase=S_DISABLE_IRQ;return 0;
    case S_DISABLE_IRQ:
        if(!rd(x,x->operational+4,&status)||(status&STATUS_FAULT)||
           !rd(x,x->operational,&v)||!(v&1)||(v&2)||
           !wr(x,x->runtime+0x20,0)||!rd(x,x->runtime+0x20,&status)||(status&2)||
           !wr(x,x->operational,v&~(BIT(2)|BIT(3)))||
           !rd(x,x->operational,&status)||status!=(v&~(BIT(2)|BIT(3)))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if((x->irq_events||x->irq_asserted)&&!wr64(x,x->runtime+0x38,event_dequeue(x,8))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        x->irq_events=x->irq_service=x->irq_asserted=0;
        x->stop_phase=S_HALT;return 0;
    case S_HALT:
        if(!rd(x,x->operational+4,&status)||(status&STATUS_FAULT)||
           !rd(x,x->operational,&v)||!(v&1)||(v&(2|BIT(2)|BIT(3)))||
           !wr(x,x->operational,v&~1u)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        x->halt_deadline=x->stop_deadline-x->last_now>HALT_US?x->last_now+HALT_US:x->stop_deadline;
        if(!rd(x,x->operational,&status)||status!=(v&~1u)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        x->stop_phase=S_HALT_WAIT;return 0;
    case S_HALT_WAIT:
        if(!rd(x,x->operational+4,&status)||(status&STATUS_FAULT)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        if(!(status&1))return 0;
        x->stop_phase=S_DONE;return 1;
    default:{if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    }
failed:fault(x);return -1;
}
int a733_xhci_bind_child(struct a733_xhci *x,unsigned parent,unsigned port_number,unsigned speed,uint64_t deadline)
{
    if(!owner(x)||x->failed||x->stop_phase||x->cap_slots<2||!port_number||speed<1||speed>4||
       settled(x,deadline)!=1)return 0;
    struct a733_xhci_device *hub=parent?device_address(x,parent):NULL;
    if(!hub||(hub->speed==4?speed!=4:speed>3)||hub->address!=parent||!hub->hub||!hub->hub_configured||port_number>hub->hub_ports||
       (hub->speed!=3&&hub->speed!=4)||!hub->zero_retired||hub->tier>=A733_XHCI_HUB_TIERS)return 0;
    for(unsigned j=1;j<a733_xhci_device_count(x)&&j<x->cap_slots;++j){
        struct a733_xhci_device *d=&x->devices[j];
        if(d->detach||d==hub)continue;
        if(d->port_ready){
            if(d->parent!=hub->slot||d->parent_port!=port_number)continue;
            return x->default_device==j&&!d->zero_retired&&d->speed==speed;
        }
        /* TinyUSB serializes default-address enumeration. A live predecessor
         * must retire address0 before another child can claim that identity. */
        if(!x->devices[x->default_device].zero_retired)return 0;
        d->parent=hub->slot;d->parent_port=port_number;/* xHCI 1.2 section 6.2.2: a USB2 hub with over 14 ports uses
         * 15 in the route nibble. The TT still gets the actual port number. */
        unsigned route_port=port_number<15?port_number:15u;
        d->route=hub->route|(route_port<<(4*hub->tier));d->tier=hub->tier+1;
        d->speed=speed;d->deadline=deadline;d->port_ready=1;x->default_device=j;return 1;
    }
    return 0;
}
int a733_xhci_mark_hub(struct a733_xhci *x,unsigned address)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||x->failed||!d||(d->speed!=3&&d->speed!=4)||d->hub_ports||d->tier>=A733_XHCI_HUB_TIERS)return 0;
    if(d!=&x->devices[0]){
        /* A nested hub is a USB2 high-speed hub below a high-speed hub. */
        const struct a733_xhci_device *parent=slot_record(x,d->parent);
        if(d->speed!=3||d->tier<1||!parent||parent->speed!=3)return 0;
    }
    d->hub=1;return 1;
}
int a733_xhci_hub_configure(struct a733_xhci *x,unsigned address,unsigned ports,unsigned ttt,unsigned mtt)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||x->failed||!d||!d->hub||!address||!ports||ports>(d->speed==4?15u:UINT8_MAX)||ttt>3||mtt>1||(d->speed==4&&(ttt||mtt))||d->hub_ports||settled(x,x->deadline)!=1)return 0;
    d->hub_ports=ports;d->hub_ttt=ttt;d->hub_mtt=mtt;return 1;
}
int a733_xhci_retire_zero(struct a733_xhci *x)
{
    struct a733_xhci_device *d=device_address(x,0);
    if(!owner(x)||x->failed||!d||!d->address||!d->hardware_address||d->pending_address||d->address_status||d->control_stage||d->endpoints[0].pending)return 0;
    d->zero_retired=1;return 1;
}
unsigned a733_xhci_device_speed(const struct a733_xhci *x,unsigned address)
{
    if(!x||x->self!=x||x->failed)return 0;
    if(!address)return x->default_device<a733_xhci_device_count(x)&&!x->devices[x->default_device].detach?x->devices[x->default_device].speed:0;
    for(unsigned i=0;i<a733_xhci_device_count(x);++i)if(x->devices[i].address==address&&!x->devices[i].detach)return x->devices[i].speed;
    return 0;
}
int a733_xhci_reset_port(struct a733_xhci *x,uint64_t deadline)
{
    struct a733_xhci_device *d=x?&x->devices[0]:NULL;
    if(x&&x->require_ss)return owner(x)&&!x->failed&&!x->stop_phase&&x->connected&&x->speed==4&&settled(x,deadline)==1;
    if(!owner(x)||x->failed||x->stop_phase||x->phase!=P_ACTIVE||!x->connected||x->port_reset||(d->slot&&!d->detach)||
       settled(x,deadline)!=1)return 0;
    uint64_t now=0;(void)SS_STACK_CALL(a733_xhci.now, x->ops.now)(x->context,&now);
    x->port_reset=1;x->reset_deadline=deadline;x->reset_started=now;return 1;
}
int a733_xhci_port_connected(const struct a733_xhci *x)
{return x&&x->self==x&&!x->failed&&x->connected;}
int a733_xhci_open(struct a733_xhci *x,unsigned address,unsigned ep,unsigned type,unsigned packet,uint64_t deadline)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||!d||x->failed||!x->connected||address!=d->address||ep&~0x8fu||settled(x,deadline)!=1)return 0;
    if(!(ep&15)) {
        if(type||ep||d->endpoints[0].pending||d->evaluate_pending||
           (d->speed==4&&packet!=512)||(d->speed==2&&packet!=8)||(d->speed==3&&packet!=8&&packet!=64)||
           (d->speed==1&&packet!=8&&packet!=16&&packet!=32&&packet!=64))return 0;
        unsigned actual=d->speed==4?512:d->speed==3?64:packet;
        if(address&&actual!=d->endpoints[0].packet)d->evaluate_pending=1;
        d->endpoints[0].opened=1;d->endpoints[0].packet=actual;d->endpoints[0].number=1;return 1;
    }
    if(!address||type!=2||(d->speed!=1&&d->speed!=3&&d->speed!=4)||
       (d->speed==4?packet!=1024:d->speed==3?packet!=512:
        packet!=8&&packet!=16&&packet!=32&&packet!=64))return 0;
    struct a733_xhci_endpoint *e=endpoint(d,ep);
    if(e)return e->packet==packet&&e->transfer_type==type&&!e->aborted;
#if SUNSTONE_USB_HOST_GENERIC
    e=endpoint_dma_acquire(x,d);
#else
    for(unsigned i=1;i<A733_XHCI_ENDPOINTS&&!e;++i)if(!d->endpoints[i].opened){
        e=&d->endpoints[i];
        if(i==2){
            if(x->extra_endpoint_owner)return 0;
            x->extra_endpoint_owner=(unsigned)(d-x->devices)+1;
            uint8_t *p=(void *)x->extent.cpu;uint64_t base=x->extent.physical;
            e->ring=(void *)(p+RING_BASE+6*4096);e->ring_pa=base+RING_BASE+6*4096;
            e->bounce=p+BOUNCE_BASE+6*4096;e->bounce_pa=base+BOUNCE_BASE+6*4096;e->cycle=1;
            e->ring_trbs=A733_XHCI_SERIAL_RING_TRBS;
        }
    }
#endif
    if(!e)return 0;
    e->opened=1;e->transfer_type=type;e->number=dci(ep);e->address=ep;
    e->packet=packet;e->direction=!!(ep&128);e->deadline=deadline;return 1;
}
int a733_xhci_set_burst(struct a733_xhci *x,unsigned address,unsigned ep,unsigned burst)
{
    struct a733_xhci_device *d=device_address(x,address);struct a733_xhci_endpoint *e=d?endpoint(d,ep):NULL;
    if(!owner(x)||x->failed||!d||d->speed!=4||!e||e->configured||e->pending||e->transfer_type!=2||burst>15)return 0;
    e->burst=burst;return 1;
}
int a733_xhci_open_interrupt(struct a733_xhci *x,unsigned address,unsigned ep,
    unsigned packet,unsigned interval,uint64_t deadline)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||!d||x->failed||!x->connected||!address||address!=d->address||
       ep&~0x8fu||!(ep&15)||!packet||packet>(d->speed==2?8u:d->speed>=3?1024u:64u)||
       (d->speed<1||d->speed>4)||!interval||interval>(d->speed>=3?16u:255u)||settled(x,deadline)!=1)return 0;
    unsigned encoded;
    if(d->speed>=3)encoded=interval-1;
    else{encoded=3;for(unsigned v=interval;v>1;v>>=1)++encoded;}
    struct a733_xhci_endpoint *e=endpoint(d,ep);
    if(e)return e->packet==packet&&e->transfer_type==3&&e->interval==encoded&&!e->aborted;
#if SUNSTONE_USB_HOST_GENERIC
    e=endpoint_dma_acquire(x,d);
#else
    if(!d->endpoints[1].opened)e=&d->endpoints[1];
#endif
    if(!e)return 0;
    e->opened=1;e->transfer_type=3;e->interval=encoded;
    e->number=dci(ep);e->address=ep;e->packet=packet;e->direction=!!(ep&128);e->deadline=deadline;return 1;
}
int a733_xhci_open_isoch(struct a733_xhci *x,unsigned address,unsigned ep,
    unsigned packet,unsigned interval,uint64_t deadline)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||!d||x->failed||!x->connected||!address||address!=d->address||
       ep&~0x8fu||!(ep&128)||!(ep&15)||!packet||(packet&~0x1fffu)||!(packet&2047)||
       (packet&2047)>(d->speed==3?1024u:1023u)||((packet>>11)&3)>2||
       (d->speed==1&&(packet>>11))||(d->speed!=1&&d->speed!=3)||
       !interval||interval>(d->speed==3?4u:1u)||settled(x,deadline)!=1)return 0;
    unsigned encoded=d->speed==3?interval-1:3,burst=packet>>11;
    packet&=2047;
    if(packet*(burst+1)>A733_XHCI_ISOCH_PACKET)return 0;
    struct a733_xhci_endpoint *e=endpoint(d,ep);
    if(e)return e->packet==packet&&e->burst==burst&&e->transfer_type==1&&e->interval==encoded&&!e->aborted;
    if(x->isoch.device)return 0;
#if SUNSTONE_USB_HOST_GENERIC
    e=endpoint_dma_acquire(x,d);
    if(!e)return 0;
#else
    if(d->endpoints[1].opened)return 0;
    e=&d->endpoints[1];
#endif
    e->opened=1;e->transfer_type=1;e->interval=encoded;e->burst=burst;
    e->number=dci(ep);e->address=ep;e->packet=packet;e->direction=1;e->deadline=deadline;
    x->isoch.device=(unsigned)(d-x->devices)+1;
    x->isoch.endpoint=(unsigned)(e-d->endpoints);return 1;
}
static struct a733_xhci_endpoint *isoch_endpoint(struct a733_xhci *x,unsigned address,unsigned ep)
{
    struct a733_xhci_device *d=device_address(x,address);struct a733_xhci_endpoint *e=d?endpoint(d,ep):NULL;
    if(!owner(x)||x->failed||!address||!e||address!=d->address||e->transfer_type!=1||e->aborted||
       x->isoch.device!=(unsigned)(d-x->devices)+1)return NULL;
    return e;
}
int a733_xhci_isoch_start_depth(struct a733_xhci *x,unsigned address,unsigned ep,unsigned depth)
{
    struct a733_xhci_endpoint *e=isoch_endpoint(x,address,ep);
    if(!e||!depth||depth>A733_XHCI_ISOCH_MAX_TDS)return 0;
    struct a733_xhci_isoch *s=&x->isoch;
    if(s->requested)return s->depth==depth;
#if SUNSTONE_USB_HOST_GENERIC
    s->td=usb_host_zalloc(depth*sizeof(*s->td));
    if(!s->td)return 0;
#endif
    s->depth=depth;
    e->ring_trbs=depth+2; /* One unused dequeue position plus the Link TRB. */
    s->requested=1;
    return 1;
}
int a733_xhci_isoch_start(struct a733_xhci *x,unsigned address,unsigned ep)
{
    struct a733_xhci_endpoint *e=isoch_endpoint(x,address,ep);
    if(!e)return 0;
    unsigned depth=A733_XHCI_TRANSFER_BYTES/(e->packet*(e->burst+1));
    if(depth>A733_XHCI_ISOCH_MAX_TDS)depth=A733_XHCI_ISOCH_MAX_TDS;
    return a733_xhci_isoch_start_depth(x,address,ep,depth);
}
/* Taking and returning a completed TD touch only the DMA memory, never a controller register, so they need that memory
 * still the controller's and the deadline not passed (memory_held), not the platform observation a register access
 * needs (guard). With that observation on each, they cost 16,000 guards a second at 1920x1080 MJPEG, 7% of core 0
 * (entry 1797292334152152022-7f530c8d, 4.6 us a guard). A platform lost meanwhile is found by the next register
 * access, which every pass makes.
 * Neither needs a barrier of its own. A TD is complete only once event_step has read its event, and event_step's
 * barrier between the event's cycle bit and its fields (a DSB) orders every later load, the payload's included, after
 * that read, and the controller writes the payload before it posts the event. A returned buffer goes
 * back to the controller only through ring(), whose barrier before the cycle bit orders the class's earlier reads of
 * it before the controller can see the TD. */
int a733_xhci_isoch_acquire(struct a733_xhci *x,unsigned address,unsigned ep,
    const uint8_t **data,unsigned *bytes,uint64_t *token)
{
    if(!SUNSTONE_USB_HOST_GENERIC)return -1;
    struct a733_xhci_endpoint *e=isoch_endpoint(x,address,ep);
    if(!e||!outside(x,data,sizeof(*data))||!outside(x,bytes,sizeof(*bytes))||
       !outside(x,token,sizeof(*token)))return -1;
    if(memory_held(x,x->deadline)!=1){fault(x);return -1;}
    struct a733_xhci_isoch *s=&x->isoch;
    while(s->done){
        unsigned i=s->head,state=s->td[i].state,n=s->td[i].bytes,buffer=s->td[i].buffer;
        if(buffer>=A733_XHCI_ISOCH_BUFFERS||s->held[buffer]!=DMA_ISO_QUEUED){fault(x);return -1;}
        s->td[i].state=0;s->head=(i+1)%s->depth;--s->count;--s->done;
        if(state==3){buffer_give(s,buffer);continue;}
        if(state!=2||n>e->packet*(e->burst+1)){fault(x);return -1;}
        uint64_t id=lease_token(buffer);if(!id){fault(x);return -1;}
        s->held[buffer]=DMA_ISO_BORROWED;s->token[buffer]=id;
        *data=(const uint8_t *)x->extent.cpu+ISOCH_BASE+buffer*A733_XHCI_ISOCH_PACKET;
        *bytes=n;*token=s->token[buffer];return 1;
    }
    return 0;
}
int a733_xhci_isoch_release(struct a733_xhci *x,unsigned address,unsigned ep,uint64_t token)
{
    if(!SUNSTONE_USB_HOST_GENERIC)return 0;
    if(!owner(x)||x->failed||!token)return 0;
    if(x->stop_phase!=S_DONE&&memory_held(x,x->deadline)!=1)return fault(x);
    struct a733_xhci_isoch *s=&x->isoch;const unsigned i=token_buffer(token);
    if(i>=A733_XHCI_ISOCH_BUFFERS||s->held[i]!=DMA_ISO_BORROWED||s->token[i]!=token)return 0;
    unsigned id=s->owner[i];if(!id||id>a733_xhci_device_count(x)*A733_XHCI_ENDPOINTS)return fault(x);
    struct a733_xhci_device *d=&x->devices[(id-1)/A733_XHCI_ENDPOINTS];
    struct a733_xhci_endpoint *e=&d->endpoints[(id-1)%A733_XHCI_ENDPOINTS];
    if(d->address!=address||e->address!=ep||e->transfer_type!=1)return 0;
    buffer_give(s,i);return 1;
}
int a733_xhci_isoch_top_up(struct a733_xhci *x)
{
    if(!SUNSTONE_USB_HOST_GENERIC||!owner(x)||x->failed||x->stop_phase||x->phase!=P_ACTIVE||x->command_kind)return 0;
    return isoch_top_up(x);
}
int a733_xhci_isoch_take(struct a733_xhci *x,unsigned address,unsigned ep,uint8_t *out,unsigned capacity,unsigned *bytes)
{
    struct a733_xhci_endpoint *e=isoch_endpoint(x,address,ep);
    if(!e||!outside(x,bytes,sizeof(*bytes))||capacity<e->packet*(e->burst+1)||
       !outside(x,out,e->packet*(e->burst+1)))return -1;
    if(!SUNSTONE_USB_HOST_GENERIC){
        struct a733_xhci_isoch *s=&x->isoch;
        while(s->done){
            unsigned i=s->head,state=s->td[i].state,n=s->td[i].bytes,buffer=s->td[i].buffer;
            s->td[i].state=0;s->head=(i+1)%s->depth;--s->count;--s->done;
            s->held[buffer]=0;s->owner[buffer]=0;
            if(state==3)continue;
            if(state!=2||n>e->packet*(e->burst+1)||!barrier(x)){fault(x);return -1;}
            memcpy(out,e->bounce+buffer*A733_XHCI_ISOCH_PACKET,n);*bytes=n;return 1;
        }
        return 0;
    }
    const uint8_t *data;unsigned n;uint64_t token;
    int result=a733_xhci_isoch_acquire(x,address,ep,&data,&n,&token);
    if(result!=1)return result;
    memcpy(out,data,n);*bytes=n;
    return a733_xhci_isoch_release(x,address,ep,token)?1:-1;
}
int a733_xhci_dma_acquire(struct a733_xhci *x,unsigned address,unsigned ep,
    uint8_t **data,unsigned *capacity,uint64_t *token)
{
    if(!SUNSTONE_USB_HOST_GENERIC)return -1;
    struct a733_xhci_device *d=device_address(x,address);
    struct a733_xhci_endpoint *e=d?endpoint(d,ep):NULL;
    if(!owner(x)||x->failed||!d||d->detach||!e||!(ep&15)||!e->opened||e->aborted||
       e->transfer_type==1||!outside(x,data,sizeof(*data))||!outside(x,capacity,sizeof(*capacity))||
       !outside(x,token,sizeof(*token))||!checked(x))return -1;
    struct a733_xhci_isoch *s=&x->isoch;
    const unsigned i=buffer_take(s);if(i==A733_XHCI_ISOCH_BUFFERS)return 0;
    uint64_t id=lease_token(i);if(!id){s->free_list[s->free_count++]=(uint16_t)i;fault(x);return -1;}
    s->held[i]=DMA_RESERVED;s->token[i]=id;
    s->owner[i]=(unsigned)(d-x->devices)*A733_XHCI_ENDPOINTS+(unsigned)(e-d->endpoints)+1;
    *data=(uint8_t *)x->extent.cpu+ISOCH_BASE+i*A733_XHCI_ISOCH_PACKET;
    *capacity=A733_XHCI_TRANSFER_BYTES;*token=id;return 1;
}
int a733_xhci_dma_release(struct a733_xhci *x,unsigned address,unsigned ep,uint64_t token)
{
    if(!SUNSTONE_USB_HOST_GENERIC)return 0;
    if(!owner(x)||x->failed||!(ep&15)||!token||(x->stop_phase!=S_DONE&&!checked(x)))return 0;
    struct a733_xhci_isoch *s=&x->isoch;const unsigned i=token_buffer(token);
    if(i>=A733_XHCI_ISOCH_BUFFERS||s->token[i]!=token||
       (s->held[i]!=DMA_RESERVED&&s->held[i]!=DMA_COMPLETE)||s->references[i])return 0;
    unsigned id=s->owner[i];if(!id||id>a733_xhci_device_count(x)*A733_XHCI_ENDPOINTS)return fault(x);
    struct a733_xhci_device *d=&x->devices[(id-1)/A733_XHCI_ENDPOINTS];
    struct a733_xhci_endpoint *e=&d->endpoints[(id-1)%A733_XHCI_ENDPOINTS];
    if(d->address!=address||e->address!=ep)return 0;
    if(x->stop_phase!=S_DONE&&!barrier(x))return fault(x);
    buffer_give(s,i);return 1;
}
int a733_xhci_setup(struct a733_xhci *x,unsigned address,const uint8_t setup[8],uint64_t deadline)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||!d||x->failed||!outside(x,setup,8)||address!=d->address||!d->endpoints[0].opened||
       d->control_stage!=CONTROL_IDLE||d->endpoints[0].pending)return 0;
    uint8_t copied[8];memcpy(copied,setup,8);unsigned length=copied[6]|(unsigned)copied[7]<<8;
    if(length>A733_XHCI_TRANSFER_BYTES||settled(x,deadline)!=1)return 0;
    unsigned set_address=copied[0]==0&&copied[1]==5;
    if(set_address&&(address||length||copied[3]||copied[4]||copied[5]||!copied[2]||copied[2]>127||d->pending_address))return 0;
    /* No other form of SET_ADDRESS may reach the physical setup ring. */
    if(copied[1]==5&&(copied[0]&0x60)==0&&!set_address)return 0;
    memcpy(d->setup,copied,8);d->control_length=length;d->control_in=!!(copied[0]&128);d->control_stage=CONTROL_SETUP;
    if(set_address)d->pending_address=copied[2];
    struct a733_xhci_endpoint *e=&d->endpoints[0];e->address=0;e->length=8;e->kind=T_SETUP;e->direction=0;e->pending=1;e->deadline=deadline;
    return 1;
}
int a733_xhci_transfer(struct a733_xhci *x,unsigned address,unsigned ep,uint8_t *buffer,unsigned bytes,uint64_t deadline)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||!d||x->failed||address!=d->address||ep&~0x8fu||bytes>A733_XHCI_TRANSFER_BYTES)return 0;
    struct a733_xhci_endpoint *e=endpoint(d,ep);
    unsigned direct=0,offset=0,shared=0;
    if(e&&(ep&15)){
        struct a733_xhci_isoch *s=&x->isoch;
        unsigned id=(unsigned)(d-x->devices)*A733_XHCI_ENDPOINTS+(unsigned)(e-d->endpoints)+1;
        for(unsigned k=0;k<A733_XHCI_ISOCH_BUFFERS;++k){
            uintptr_t start=x->extent.cpu+ISOCH_BASE+k*A733_XHCI_ISOCH_PACKET;
            uintptr_t pointer=(uintptr_t)buffer;
            if(s->held[k]==DMA_RESERVED&&s->owner[k]==id&&pointer==start){direct=k+1;break;}
            /* OUT may reference a completed IN lease on the same device, for
             * example after skipping a USB serial status header. */
            if(!(ep&128)&&s->held[k]==DMA_COMPLETE&&s->owner[k]&&
               (s->owner[k]-1)/A733_XHCI_ENDPOINTS==(unsigned)(d-x->devices)&&
               pointer>=start&&pointer-start<A733_XHCI_TRANSFER_BYTES&&
               bytes<=A733_XHCI_TRANSFER_BYTES-(pointer-start)){
                direct=k+1;offset=(unsigned)(pointer-start);shared=1;break;
            }
        }
    }
    if(bytes&&!direct&&!outside(x,buffer,bytes))return 0;
    if(!e||!e->opened||e->pending||e->aborted||e->transfer_type==1||
       ((ep&15)&&d->recovering)||settled(x,deadline)!=1)return 0;
    if(ep&15)for(unsigned i=1;i<a733_xhci_endpoint_count(d);++i)if(d->endpoints[i].pending==7)return 0;
    unsigned direction=!!(ep&128),kind=T_NORMAL;
    if(!(ep&15)) {
        if(d->control_stage==CONTROL_DATA) {
            if(bytes!=d->control_length||direction!=d->control_in)return 0;kind=T_DATA;
        } else if(d->control_stage==CONTROL_STATUS) {
            unsigned status_in=d->control_length?!d->control_in:1;
            if(bytes||direction!=status_in)return 0;kind=d->address_status?T_ADDRESS_STATUS:T_STATUS;
        } else return 0;
    }
    if(bytes&&!direction&&!direct)memcpy(e->bounce,buffer,bytes);
    if(direct){
        e->dma_active=direct;e->dma_offset=offset;e->dma_shared=shared;
        if(shared){if(x->isoch.references[direct-1]==UINT_MAX)return fault(x);++x->isoch.references[direct-1];}
        else x->isoch.held[direct-1]=DMA_QUEUED;
    }
    e->caller=bytes&&direction&&!direct?buffer:NULL;e->length=bytes;e->direction=direction;e->kind=kind;
    e->address=ep;e->deadline=deadline;e->pending=1;return 1;
}
int a733_xhci_transfer_now(struct a733_xhci *x,unsigned address,unsigned ep,uint8_t *buffer,unsigned bytes,uint64_t deadline)
{
    if(!owner(x)||x->failed||!(ep&15))return 0;
    struct a733_xhci_device *d=device_address(x,address);
    struct a733_xhci_endpoint *e=d?endpoint(d,ep):NULL;
    if(!e||!e->configured||d->port_ready!=3||d->recovering)return 0;
    if(!a733_xhci_transfer(x,address,ep,buffer,bytes,deadline))return 0;
    /* The direct sequence has its own admitted deadline. Other endpoints keep
     * their deadlines; poll recomputes their minimum before owner progress. */
    uint64_t previous=x->deadline;x->deadline=deadline;
    int submitted=submit_endpoint(x,d,e);x->deadline=previous;
    if(!submitted)return fault(x);
    return 1;
}
int a733_xhci_read_recovery(struct a733_xhci *x,unsigned address)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||!d||x->failed||d->recovering||d->speed<3||d->speed>4)return 0;
    unsigned directions=0;
    for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i){
        struct a733_xhci_endpoint *e=&d->endpoints[i];
        if(e->pending||e->caller||e->pending_trb||e->aborted)return 0;
        if(i&&e->configured&&e->transfer_type==2)directions|=e->direction?1:2;
    }
    if(directions!=3)return 0;d->read_recovery=1;return 1;
}
int a733_xhci_clear_bulk(struct a733_xhci *x,unsigned address,unsigned ep,uint64_t deadline)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||!d||x->failed||d->speed<3||d->speed>4||settled(x,deadline)!=1)return 0;
    struct a733_xhci_endpoint *e=endpoint(d,ep);
    if(!e||!e->configured||e->transfer_type!=2||e->caller||e->aborted||
       (e->ring[e->index].control&1)==e->cycle)return 0;
    unsigned index=(unsigned)(e-d->endpoints)+1;
    if(e->pending==7){
        if(d->recovering||!e->pending_trb)return 0;
        d->recovering=index;e->pending=4;return 1;
    }
    if(d->recovering||e->pending||e->pending_trb||!barrier(x))return 0;
    unsigned state=get32(d->device+e->number*x->context_bytes)&7;
    if(state!=1)return 0;
    e->pending=8;e->deadline=deadline;d->recovering=index;return 1;
}
int a733_xhci_abort(struct a733_xhci *x,unsigned address,unsigned ep)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||ep&~0x8fu)return 0;
    if(!d)return detaching(x,address); /* Detach already revoked its destinations. */
    if(address!=d->address)return 0;
    struct a733_xhci_endpoint *e=endpoint(d,ep);
    if(!e)return 1;
    /* TinyUSB aborts a request it has already completed for its caller: its control watchdog, an endpoint close, or
     * an application's cancel of a control request. The transfer is cancelled as for a733_xhci_cancel, without a
     * notice. An EP0 request between stages has nothing on the ring; its stage state ends here. */
    if(!e->pending){if(e->number==1)d->control_stage=CONTROL_IDLE;return 1;}
    if(e->quiet||e->cancel){e->caller=NULL;e->quiet=1;return 1;}
    e->quiet=1;e->caller=NULL;
    if(a733_xhci_cancel(x,address,ep)==1)return 1;
    e->quiet=0;e->aborted=1;fault(x);return 1;
}
/* Cancel the transfer on an endpoint for its caller's timeout (xHCI 1.2 section 4.6.9). A TD on the ring is stopped and
 * the dequeue pointer moved past it; an endpoint held after a transaction error is reset first. The transfer then
 * completes with result 3 and, for OUT, the bytes the device took, or with its own result if it finished or failed
 * first. A TD not yet on the ring completes with result 3 at once. 1 when the cancel is under way or done, -1 when no
 * transfer is pending. Only the caller's endpoint is touched. */
int a733_xhci_cancel(struct a733_xhci *x,unsigned address,unsigned ep)
{
    struct a733_xhci_device *d=device_address(x,address);
    if(!owner(x)||x->failed||!d||address!=d->address||d->detach||d->port_ready!=3||ep&~0x8fu)return -1;
    struct a733_xhci_endpoint *e=endpoint(d,ep);
    if(!e||e->transfer_type==1||e->pending==6)return -1;
    if(e->cancel)return 1;
    unsigned index=(unsigned)(e-d->endpoints)+1;
    if(e->pending==2&&e->pending_trb){e->cancel=1;e->pending=10;return 1;}
    /* Its TD ended and its endpoint waits for the reset, or is in it (3, 4). */
    if(e->pending>=3&&e->pending<=5){e->cancel=1;return 1;}
    if(e->pending!=1||d->recovering==index||(e->number==1&&d->pending_address&&!d->address_status))return -1;
    /* Not on the ring: no controller access, so no DMA to wait for. */
    if(e->dma_active){
        unsigned i=e->dma_active-1;
        if(e->dma_shared){if(!x->isoch.references[i])return fault(x);--x->isoch.references[i];}
        else x->isoch.held[i]=DMA_COMPLETE;
        e->dma_active=e->dma_shared=e->dma_offset=0;
    }
    e->caller=NULL;e->pending=0;
    if(e->number==1)d->control_stage=CONTROL_IDLE;
    if(e->quiet){e->quiet=0;return 1;}
    notify(x,A733_XHCI_TRANSFER,d->address,e->number==1?0:e->address,0,3);return 1;
}
int a733_xhci_detach(struct a733_xhci *x,unsigned address)
{
    if(!owner(x)||x->failed||address>127)return 0;
    if(x->stop_phase)return 1;
    if(settled(x,A733_XHCI_NO_DEADLINE)!=1)return 0;
    struct a733_xhci_device *d=device_address(x,address);
    if(!d||!d->port_ready)return 1; /* Already detaching, or no slot or context exists. */
    /* The root device closed while still plugged in: the port is reset before it is enumerated again. */
    if(d==&x->devices[0]&&!x->require_ss)x->port_reset=x->speed=0;
    detach_tree(x,d);return 1;
}
void a733_xhci_lost(struct a733_xhci *x)
{if(owner(x))fault(x);}
/* Intel xHCI1.2 4.17,5.4.2,5.5.2; pinned Linux xhci_irq uses the same
 * EINT/IP ordering. GIC masking/EOI belong to the application dispatcher. */
int a733_xhci_interrupt_begin(struct a733_xhci *x)
{
    uint32_t status,iman;
    if(!a733_xhci_stop_draining(x)||x->irq_service)return -1;
    /* An interrupt's service opens the owner's pass: observe the platform before its first register access. */
    if(!checked(x)||!rd(x,x->operational+4,&status)||(status&(1|BIT(2)|BIT(11)|BIT(12)))||
       !rd(x,x->runtime+0x20,&iman)||!(iman&2)||
       !wr(x,x->operational+4,BIT(3))||!wr(x,x->runtime+0x20,iman|1)||
       !rd(x,x->runtime+0x20,&iman)||!(iman&2)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    x->irq_service=1;x->irq_events=0;x->irq_asserted=!!(status&BIT(3));return 1;
failed:fault(x);return -1;
}
int a733_xhci_interrupt_start(struct a733_xhci *x)
{
    uint32_t command,iman,imod;
    if(!owner(x)||x->failed)return -1;
    /* The board wrapper rechecks its existing binding on every drain pass.
     * Shutdown may use that binding until source disable, but never creates one. */
    if(x->irq_mode)return !x->stop_phase||x->stop_phase==S_DRAIN?1:-1;
    if(x->stop_phase)return -1;
    if(x->phase!=P_ACTIVE)return 0;
    if(!rd(x,x->operational,&command)||command!=1||
       !rd(x,x->runtime+0x20,&iman)||(iman&2)||
       !wr(x,x->runtime+0x24,IMOD_INTERVAL)||
       !rd(x,x->runtime+0x24,&imod)||(imod&65535u)!=IMOD_INTERVAL||
       !wr(x,x->operational+4,BIT(3))||!wr(x,x->runtime+0x20,iman|3)||
       !rd(x,x->runtime+0x20,&iman)||!(iman&2)||
       !wr(x,x->operational,command|BIT(2))||
       !rd(x,x->operational,&command)||command!=5){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    /* Own the startup backlog even when no CPU interrupt was delivered. */
    x->irq_mode=1;x->irq_service=1;x->irq_events=0;x->irq_asserted=!!(iman&1);return 1;
failed:fault(x);return -1;
}
int a733_xhci_interrupt_finish(struct a733_xhci *x)
{
    uint32_t iman,status;
    if(!a733_xhci_stop_draining(x)||!x->irq_service)return -1;
    if(!rd(x,x->operational+4,&status)||(status&(1|BIT(2)|BIT(11)|BIT(12)))||!barrier(x)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    /* The service ends with the event ring empty by the ERDP it publishes. The controller asserts IP again when EHB is
     * released with events behind that ERDP, BEI or not (sections 4.17.2, 5.5.2.3.3): a service that left the stream
     * completions written during its pass was interrupted again 40 us later, about 960 times a second (entries
     * 1797291050331314216-d3850435; 1797291407403551407-08809a15 without ISP, the same). So the stream completions
     * already written are consumed here, as Linux's xhci_irq consumes every event before it writes ERDP; the class
     * takes them in the next batch's pass. Draining once until the ring was empty, at a full pass per completion, never
     * ended during a stream (entry 1797288933461058735-5c205c85). Other events still drain at once: a pass handles one
     * of them, and they come from requests the owner made, so they end. */
    for(unsigned k=0;k<x->isoch.depth&&isoch_next(x);++k)
        if(event_step(x)<0){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    int ready=(x->events[x->event_index].control&1)==x->event_cycle&&!isoch_next(x);
    if(ready){
        /* Publish progress before the event ring can fill. The final
         * advancement is combined with EHB release, never duplicated. */
        if(x->irq_events>=x->event_trbs/2){
            if(!wr64(x,x->runtime+0x38,event_dequeue(x,0))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
            x->irq_events=0;
        }
        return 0;
    }
    /* Publish the dequeue pointer and release EHB whenever this service consumed events or saw an assertion. An
     * assertion with nothing left to handle is not a fault (xHCI 1.2 sections 4.17.2, 5.5.2.2 and 5.5.2.3.3):
     * - The controller judges the ring by the published ERDP. A service re-begun below runs with EHB clear and
     *   publishes only here, so the moderation interval can expire on events it has already consumed, and IP and EINT
     *   assert for them (irq-moderation in checks/a733-usb2-host.c).
     * - An event TRB written by the controller may not yet be visible when its interrupt is. With EHB released and
     *   ERDP behind that event, the controller asserts again and the next service reads it.
     * Without this write an assertion's EHB would stay set and the controller would never interrupt again. */
    if(x->irq_events||x->irq_asserted){
        if(!wr64(x,x->runtime+0x38,event_dequeue(x,8))){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
        x->irq_events=0;
    }
    if(!barrier(x)||!rd(x,x->runtime+0x20,&iman)||!(iman&2)){if(!x->fault_line)x->fault_line=__LINE__;goto failed;}
    ready=(x->events[x->event_index].control&1)==x->event_cycle&&!isoch_next(x);
    x->irq_service=0;x->irq_asserted=0;
    if(ready||(iman&1))return a733_xhci_interrupt_begin(x)==1?0:-1;
    return 1;
failed:fault(x);return -1;
}
