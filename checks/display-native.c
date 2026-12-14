#define DISPLAY_NATIVE_REUSE
#include "display-clock-handoff.c"
#include "a733_display_native.h"
static struct a733_display_native native;
static struct device_memory_pool pool;
static struct device_memory_allocation pool_records[2];
static struct a733_iommu iommu;
static unsigned allowed=1, map_ok=1, owner_ok=1, walks, accesses, frame_pages, table_pages;
static void *pool_storage;
static unsigned replay_fixture, submit_checks;
int a733_display_native_owner(void *task){return task==&m&&owner_ok;}
int a733_display_native_mapping(uintptr_t cpu,uint64_t physical,unsigned attr)
{
    (void)physical;assert(attr==0||attr==0x44);
    walks+=attr==0x44&&cpu==native.frame_extent.cpu;accesses+=!attr;
    if(attr==0x44){
        if(cpu>=native.frame_extent.cpu&&cpu-native.frame_extent.cpu<native.frame_extent.bytes)++frame_pages;
        else {assert(cpu>=native.table_extent.cpu&&cpu-native.table_extent.cpu<native.table_extent.bytes);++table_pages;}
    }
    return map_ok;
}
int a733_display_native_enter(struct a733_platform_locks *l,uint64_t d)
{assert(l==(void *)&n&&!n.held&&m.now<d);n.held=1;return 1;}
void a733_display_native_leave(struct a733_platform_locks *l)
{assert(l==(void *)&n&&n.held);n.held=0;}
void a733_display_native_retain(struct a733_platform_locks *l)
{assert(l==(void *)&n&&n.held);n.held=0;++n.retained;}
int a733_display_native_read(uintptr_t a,uint32_t *out)
{return read32(&m,&native.binding.resources,a,out);}
int a733_display_native_write(uintptr_t a,uint32_t value)
{
    if(a==A733_DE_BASE+0x8144 && native.binding.scanout.de.action==A733_DE_REPLAY)
        value=*reg(a)&~(value&13u); /* Write-one-to-clear status. */
    return write32(&m,&native.binding.resources,a,value);
}
int a733_display_native_barrier(void){return 1;}
int a733_display_native_rcq_submit(void){assert(replay_fixture);++submit_checks;return 0;}
static int native_auth(void *v,const struct a733_display_native_config *c,uint64_t d)
{assert(v==&m&&c==&native.config&&m.now<d);return allowed;}
static struct a733_display_native_config fixture(void)
{
    restore_sources();memset(&native,0,sizeof(native));memset(&pool,0,sizeof(pool));memset(&iommu,0,sizeof(iommu));
    if(replay_fixture>2){
        request_image.timing.dsi.height=600;
        request_image.frame.mapped_bytes=(uint64_t)request_image.frame.pitch*600;
    }
    unsigned pool_bytes=replay_fixture?16*1024*1024:4*1024*1024;
    free(pool_storage);pool_storage=aligned_alloc(16384,pool_bytes);assert(pool_storage);
    assert(device_memory_pool_init(&pool,(uintptr_t)pool_storage,0x60000000,pool_bytes, pool_records, sizeof(pool_records) / sizeof(pool_records[0])));
    uint64_t replay_bytes=replay_fixture?request_image.frame.mapped_bytes:0;
    if(replay_bytes)request_image.frame.mapped_bytes=replay_fixture*(replay_bytes+4096);
    struct device_memory_lease frame_lease,table_lease;struct device_memory_extent f,t;
    assert(device_memory_acquire(&pool,4,request_image.frame.mapped_bytes,&frame_lease,&f));
    static struct a733_iommu_span span;
    span=(struct a733_iommu_span){request_image.frame.device_address,f.physical,f.bytes,A733_IOMMU_READ};
    size_t bytes=a733_iommu_table_bytes(&span,1);
    assert(device_memory_acquire_aligned(&pool,4,bytes,A733_IOMMU_DIRECTORY_BYTES,&table_lease,&t));
    if(replay_bytes)assert(a733_de_ring_build((void *)(f.cpu+replay_fixture*replay_bytes),request_image.frame.device_address,replay_bytes,replay_fixture));
    assert(a733_iommu_build(&iommu.tables,(void *)t.cpu,t.bytes,t.physical,&span,1)==1);
    request_image.frame.cpu_address=f.cpu;
    device_memory_lookup(&pool,frame_lease)->state=DEVICE_MEMORY_DEVICE;
    device_memory_lookup(&pool,table_lease)->state=DEVICE_MEMORY_DEVICE;
    iommu.state=A733_IOMMU_ACTIVE;iommu.translated_masters=iommu.accessible_masters=0x100;
    bound_scanout=&native.binding.scanout;allowed=map_ok=owner_ok=1;
    return (struct a733_display_native_config){.media=&n.media,.pll=&n.pll,.iommu=&iommu,.pool=&pool,
        .frame=frame_lease,.tables=table_lease,.request=request_image,.locks=(void *)&n,.task=&m,.context=&m,
        .recovery_generation=3,.now_us=now,.authorize=native_auth,.panel=panel,.replay_frame_bytes=replay_bytes};
}
static enum display_scanout_state run_native(void)
{
    enum display_scanout_state s=DISPLAY_SCANOUT_PENDING;
    for(unsigned i=0;i<5000&&s==DISPLAY_SCANOUT_PENDING;++i)s=a733_display_native_poll(&native);
    return s;
}
int main(void)
{
    prepare_sources();struct a733_display_native_config c=fixture();
    assert(a733_display_native_init(&native,&c));
    unsigned start_walks=walks,start_frames=frame_pages,start_tables=table_pages;
    const struct a733_clock_token original=n.media.token;
    assert(a733_display_native_prepare(&native,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_READY);
    assert(walks==start_walks+1);
    assert(frame_pages-start_frames==native.frame_extent.bytes/DEVICE_MEMORY_PAGE);
    assert(table_pages-start_tables==native.table_extent.bytes/DEVICE_MEMORY_PAGE);
    assert(native.binding.transferred&&native.binding.original.id==original.id&&
        native.binding.clock.id!=original.id&&native.binding.clock.id==n.media.token.id&&
        native.binding.resources.id==native.binding.clock.id&&
        native.binding.resources.generation==native.binding.clock.id);
    assert(a733_clock_token_status(&n.registry,&original)==A733_CLOCK_INVALID);
    assert(a733_clock_token_status(&n.registry,&native.binding.clock)==A733_CLOCK_OK);
    assert(native.binding.scanout.ownership.frame.mapping_generation==c.tables.generation);
    assert(a733_display_native_request(&native,DISPLAY_SCANOUT_START,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_ACTIVE);
    assert(walks==start_walks+2);
    assert(a733_display_native_request(&native,DISPLAY_SCANOUT_STOP,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_FAULT_RETAINED);
    assert(native.binding.scanout.failed_phase==DISPLAY_DRAIN_DE);
    assert(native.binding.scanout.lcd.state==A733_TCON_ACTIVE);
    assert(device_memory_lookup(&pool,c.frame)->state==DEVICE_MEMORY_RETAINED);
    assert(device_memory_lookup(&pool,c.tables)->state==DEVICE_MEMORY_RETAINED);
    /* A new request revalidates every page and table word. Changing scanout
     * phases inside that request does not repeat the immutable mapping walk. */
    printf("full mapping walks %u for %u register accesses\n",walks,accesses);
    assert(walks==start_walks+3 && accesses>10*walks);
    puts("native provider: actual media/PLL publication, allocator and IOMMU mapping, prepare/start; unsupported drain retains LCD and allocations");
    c=fixture();assert(a733_display_native_init(&native,&c));map_ok=0;
    assert(a733_display_native_prepare(&native,m.now+100000));assert(run_native()==DISPLAY_SCANOUT_FAULT_RETAINED);
    assert(!native.binding.transferred);assert(!native.binding.scanout.phy.initialized);
    c=fixture();assert(a733_display_native_init(&native,&c));
    assert(a733_display_native_prepare(&native,m.now+100000));assert(run_native()==DISPLAY_SCANOUT_READY);
    struct a733_iommu_span wrong=iommu.tables.spans[0];
    ++wrong.physical;
    iommu.tables.spans=&wrong;
    assert(a733_display_native_request(&native,DISPLAY_SCANOUT_START,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_FAULT_RETAINED&&native.binding.scanout.de.state!=A733_DE_ARMED);
    c=fixture();assert(a733_display_native_init(&native,&c));
    assert(a733_display_native_prepare(&native,m.now+100000));assert(run_native()==DISPLAY_SCANOUT_READY);
    map_ok=0;assert(a733_display_native_request(&native,DISPLAY_SCANOUT_START,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_FAULT_RETAINED&&native.binding.scanout.de.state!=A733_DE_ARMED);
    /* In-place table corruption is found by the full walk of the next request. */
    c=fixture();assert(a733_display_native_init(&native,&c));
    assert(a733_display_native_prepare(&native,m.now+100000));assert(run_native()==DISPLAY_SCANOUT_READY);
    ((uint32_t *)native.table_extent.cpu)[native.table_extent.bytes/8]^=1;
    assert(a733_display_native_request(&native,DISPLAY_SCANOUT_START,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_FAULT_RETAINED&&native.binding.scanout.de.state!=A733_DE_ARMED);
    puts("mapping denial before publication or a later request, changed live IOMMU mapping and corrupted table words before DE start refuse access");
    c=fixture();assert(a733_display_native_init(&native,&c));
    owner_ok=0;unsigned before=m.calls;
    assert(!a733_display_native_prepare(&native,m.now+100000));
    assert(a733_display_native_poll(&native)==DISPLAY_SCANOUT_FAULT_RETAINED&&before==m.calls);
    owner_ok=1;assert(a733_display_native_prepare(&native,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_READY);m.fail_write=1;
    assert(a733_display_native_request(&native,DISPLAY_SCANOUT_START,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_FAULT_RETAINED&&n.retained&&!n.held);
    before=m.calls;assert(a733_display_native_poll(&native)==DISPLAY_SCANOUT_FAULT_RETAINED&&before==m.calls);
    puts("wrong-task admission has no effects; uncertain native write gives the common mutex back and terminal polling makes no MMIO");
    /* Replay authenticates before changing phase and again inside DE admit.
     * Its immutable ring needs one full walk across both checks. */
    replay_fixture=5;c=fixture();assert(a733_display_native_init(&native,&c));
    assert(a733_display_native_prepare(&native,m.now+100000));assert(run_native()==DISPLAY_SCANOUT_READY);
    assert(a733_display_native_request(&native,DISPLAY_SCANOUT_START,m.now+100000));
    assert(run_native()==DISPLAY_SCANOUT_ACTIVE);
    before=walks;start_frames=frame_pages;start_tables=table_pages;
    assert(a733_display_native_replay(&native,replay_fixture-1,m.now+100000));
    assert(walks==before+1);
    assert(a733_display_native_poll(&native)==DISPLAY_SCANOUT_PENDING);
    assert(a733_display_native_poll(&native)==DISPLAY_SCANOUT_PENDING);
    assert(native.binding.scanout.de.action==A733_DE_REPLAY&&submit_checks==2);
    assert(walks==before+1);
    assert(frame_pages-start_frames==native.frame_extent.bytes/DEVICE_MEMORY_PAGE);
    assert(table_pages-start_tables==native.table_extent.bytes/DEVICE_MEMORY_PAGE);
    puts("five-frame replay admission validates each mapping once across the scanout phase change; hardware completion is outside this case");
    free(pool_storage);free(register_checkpoint);return 0;
}
