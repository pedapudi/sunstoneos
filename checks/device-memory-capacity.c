/* Host check of the device-memory pool (runtime/device_memory_pool.c): placement against a page oracle, class alignment,
 * and replayed admission orders. checks/device-memory-capacity.py compiles and runs it. */
#include "device_memory_pool.h"
#include <assert.h>
#include <stdio.h>
#define CHECK(x) assert(x)
/* The pool is compiled with DEVICE_MEMORY_POOL_TRACE: count placement
 * attempts (each visits one occupied extent or the end of the list), bytes cleaned and the
 * critical-section nesting. Event numbers are those of the pool source. */
enum{TRACE_ENTER,TRACE_EXIT,TRACE_ATTEMPT,TRACE_CLEAN};
static unsigned attempts,depth,max_depth;
static size_t cleaned;
void device_memory_trace(unsigned event,size_t value);
void device_memory_trace(unsigned event,size_t value)
{
    if(event==TRACE_ENTER){++depth;if(depth>max_depth)max_depth=depth;}
    else if(event==TRACE_EXIT){CHECK(depth);--depth;}
    else if(event==TRACE_ATTEMPT)++attempts;
    else if(event==TRACE_CLEAN)cleaned+=value;
}
/* Largest run of free pages. */
static unsigned largest_free(const struct device_memory_pool *p)
{
    unsigned total=(unsigned)(p->backing.bytes/4096),best=0,run=0;
    for(unsigned page=0;page<total;) {
        unsigned next=page+1,busy=0;
        for(unsigned i=0;i<p->issued;++i){const struct device_memory_allocation *a=&p->allocations[i];
            if(a->state && page>=a->first && page<a->first+a->pages){busy=1;next=a->first+a->pages;}}
        if(busy)run=0;else{run+=1;if(run>best)best=run;}
        page=busy?next:page+1;
    }
    return best;
}
/* Device-MMU entries that map an extent with the largest page each part's
 * alignment allows; pages lists the MMU's page sizes, largest first. */
static unsigned mmu_entries(uint64_t address,uint64_t bytes,const uint64_t *pages,unsigned count)
{
    unsigned n=0;
    while(bytes){unsigned i=0;
        while(i+1<count && ((address&(pages[i]-1)) || bytes<pages[i]))++i;
        address+=pages[i];bytes-=pages[i];++n;}
    return n;
}
/* Write-back (`dma32`) admission orders of device owners. Sizes are bytes before
 * page rounding. The `uncached` class minimum is 4 KiB and never raises a
 * caller's alignment, so only the `dma32` orders can change placement. */
struct order{const char *name;unsigned count;size_t bytes[8];unsigned session;};
static const struct order orders[]={
    /* NPU convolution parent (arena offset 0x104000 + 20 KiB tables), GPU
     * firmware parent (34 pages), compute payload (88 pages). */
    {"NPU session, GPU firmware and compute",3,{0x109000,34*4096,88*4096},3},
    {"largest NPU session, GPU firmware and compute",3,{0x316000,34*4096,88*4096},3},
    /* GPU firmware and compute parents, then the 1080p graphics session:
     * free-list backing of (1024 + 28) pages and the render payload. */
    {"GPU firmware, compute and 1080p graphics",4,{34*4096,88*4096,1052*4096,77824},2},
    /* Full-HD H.264 input and two output copies; the high profile keeps five
     * copies and 1 MiB of metadata. */
    {"h264 full HD",3,{4194304,3110400,3110400},3},
    {"h264 high",7,{2097152,3110400,3110400,3110400,3110400,3110400,1048576},7},
    {"hevc",3,{524288,462848,462848},3},
    {"h264-encode",3,{925696,1048576,1048576},3},
    /* Motion mode with three repeats: five input frames, four output frames. */
    {"deinterlace",2,{460800*5,460800*4},2},
    {"g2d 640x480 XRGB",2,{1228800,1228800},2},
};
static void replay(const struct order *o)
{
    static const uint64_t gpu_pages[]={2u<<20,64u<<10,4096};
    struct device_memory_pool cls={0},plain={0};
    struct device_memory_allocation class_records[8], plain_records[8];
    CHECK(device_memory_pool_init_typed(&cls,0x48000000,0x48000000,768u<<20,DEVICE_MEMORY_CLASS_DMA32,
        DEVICE_MEMORY_WRITE_BACK,class_records,sizeof(class_records)/sizeof(class_records[0])));
    CHECK(device_memory_pool_init(&plain,0x48000000,0x48000000,768u<<20,
        plain_records,sizeof(plain_records)/sizeof(plain_records[0])));
    struct device_memory_lease leases[8],l;struct device_memory_extent e,f;
    unsigned worst=0,entries=0,entries_4k=0;size_t first_use=0;
    long long smallest_delta=0;
    for(unsigned i=0;i<o->count;++i) {
        /* The largest free extent before each allocation, against the same
         * order with 4 KiB alignment. */
        long long delta=(long long)largest_free(&cls)-(long long)largest_free(&plain);
        if(delta<smallest_delta)smallest_delta=delta;
        attempts=0;cleaned=0;
        size_t watermark=(size_t)cls.clean_end*4096;
        CHECK(device_memory_acquire(&cls,1,o->bytes[i],&leases[i],&e)); /* No newly refused request. */
        /* Only the part below the watermark is cleaned. A page there that was
         * never handed out, such as one in an alignment gap, is cleaned too. */
        size_t offset=(size_t)(e.physical-0x48000000);
        CHECK(attempts<=i+1 && cleaned==(offset>=watermark?0:watermark-offset<e.bytes?watermark-offset:e.bytes));
        first_use+=cleaned;
        if(attempts>worst)worst=attempts;
        CHECK(!(e.physical&(device_memory_class_alignment(DEVICE_MEMORY_CLASS_DMA32,o->bytes[i])-1)));
        entries+=mmu_entries(e.physical,e.bytes,gpu_pages,3);entries_4k+=(unsigned)(e.bytes/4096);
        CHECK(device_memory_acquire(&plain,1,o->bytes[i],&l,&f));
    }
    /* The last session closes and reopens: the free extents return
     * to their state before it opened, and a reopen cleans the recycled pages
     * once. */
    unsigned before_close=largest_free(&cls),first=o->count-o->session;
    struct device_memory_extent opened[8];
    for(unsigned i=first;i<o->count;++i)CHECK(device_memory_describe(&cls,leases[i],&opened[i],NULL));
    for(unsigned i=o->count;i-->first;)CHECK(device_memory_release(&cls,leases[i]));
    size_t recycled=0;cleaned=0;
    for(unsigned i=first;i<o->count;++i){
        CHECK(device_memory_acquire(&cls,1,o->bytes[i],&leases[i],&e));
        CHECK(e.physical==opened[i].physical && e.bytes==opened[i].bytes);recycled+=e.bytes;}
    CHECK(cleaned==recycled && largest_free(&cls)==before_close);
    CHECK(!depth);
    printf("replay %s: %u extents, worst %u slot comparisons, largest free extent change %lld pages, "
        "GPU MMU entries %u (4 KiB pages %u), first use cleaned %zu bytes, reopen cleaned %zu bytes\n",
        o->name,o->count,worst,smallest_delta,entries,entries_4k,first_use,recycled);
}
/* Deliberately simple page oracle, independent of extent-jumping placement. */
static unsigned oracle(const struct device_memory_pool *p,unsigned pages,unsigned alignment)
{
    unsigned total=(unsigned)(p->backing.bytes/4096);
    for(unsigned first=0;first+pages<=total;++first) {
        if((p->backing.physical+(uint64_t)first*4096)&(alignment-1))continue;
        unsigned i;
        for(i=0;i<p->issued;++i) {
            const struct device_memory_allocation *a=&p->allocations[i];
            if(a->state && first<a->first+a->pages && a->first<first+pages)break;
        }
        if(i==p->issued)return first;
    }
    return UINT32_MAX;
}
int main(void)
{
    enum { LIVE_LEASES = 48 };
    struct device_memory_pool p={0};struct device_memory_lease leases[LIVE_LEASES],l;
    struct device_memory_allocation records[LIVE_LEASES], lone_record;
    struct device_memory_extent e;
    CHECK(device_memory_pool_init(&p,0x48000000,0x48000000,768u<<20,records,LIVE_LEASES));
    for(unsigned i=0;i<LIVE_LEASES;++i) {
        unsigned bytes=(i%7+1)*1024*1024+17,align=4096u<<(i%5);
        unsigned expected=oracle(&p,(bytes+4095)/4096,align);
        CHECK(expected!=UINT32_MAX);
        CHECK(device_memory_acquire_aligned(&p,i+1,bytes,align,&leases[i],&e));
        CHECK(e.physical==0x48000000+(uint64_t)expected*4096 && !(e.physical&(align-1)));
    }
    CHECK(!device_memory_acquire(&p,99,4096,&l,&e));
    for(unsigned i=0;i<LIVE_LEASES;i+=2)CHECK(device_memory_release(&p,leases[i]));
    for(unsigned i=0;i<LIVE_LEASES/2;++i) {
        unsigned bytes=(i%4+1)*1024*1024,align=16384;
        unsigned expected=oracle(&p,(bytes+4095)/4096,align);
        CHECK(device_memory_acquire_aligned(&p,100+i,bytes,align,&l,&e));
        CHECK(e.physical==0x48000000+(uint64_t)expected*4096);
        CHECK(device_memory_retain(&p,l) && !device_memory_release(&p,l));
    }
    CHECK(device_memory_release(&p,leases[1]));
    CHECK(!device_memory_acquire_aligned(&p,1,4096,12288,&l,&e));
    CHECK(!device_memory_acquire(&p,1,(768u<<20)+1,&l,&e));
    p.next_generation=UINT64_MAX;
    CHECK(device_memory_acquire(&p,1,4096,&l,&e) && l.generation==UINT64_MAX);
    CHECK(device_memory_release(&p,l) && !device_memory_acquire(&p,1,4096,&l,&e));
    struct device_memory_pool q={0};
    CHECK(device_memory_pool_init(&q,0x48001000,0x48001000,(768u<<20)-4096,&lone_record,1));
    CHECK(device_memory_acquire_aligned(&q,1,4096,16384,&l,&e) && e.physical==0x48004000);
    CHECK(device_memory_release(&q,l));
    CHECK(device_memory_acquire(&q,1,q.backing.bytes,&l,&e));
    device_memory_lookup(&q,l)->state=DEVICE_MEMORY_DEVICE; /* As a holder does. */
    CHECK(!device_memory_release(&q,l) && !device_memory_acquire(&q,1,4096,&l,&e));
    /* Class minimums: dma32 raises a smaller caller alignment; NONE keeps it. */
    CHECK(device_memory_class_alignment(DEVICE_MEMORY_CLASS_DMA32,2u<<20)==(2u<<20));
    CHECK(device_memory_class_alignment(DEVICE_MEMORY_CLASS_DMA32,(2u<<20)-1)==(64u<<10));
    CHECK(device_memory_class_alignment(DEVICE_MEMORY_CLASS_DMA32,(64u<<10)-1)==4096);
    CHECK(device_memory_class_alignment(DEVICE_MEMORY_CLASS_NONE,64u<<20)==4096);
    for(unsigned i=0;i<sizeof(orders)/sizeof(*orders);++i)replay(&orders[i]);
    CHECK(max_depth==1 && !depth);
    puts("PASS device memory pool placement and class alignment");return 0;
}
