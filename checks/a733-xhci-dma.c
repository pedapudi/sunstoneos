/* SPDX-License-Identifier: Apache-2.0 */
/* Actual core rings and model DMA, without TinyUSB or physical hardware. */
#define main detach_fixture_main
#include "a733-xhci-detach.c"
#undef main
static void init_dma(const char *which)
{
    mode="dma";struct device_memory_extent extent;
    unsigned segments=!strncmp(which,"event-segments",14);
    uint64_t physical=PHYS;
    if(segments)physical+=0xf000u-A733_USB_EVENT_OFFSET;
    assert(device_memory_pool_init(&pool,(uintptr_t)dma,physical,sizeof(dma),&pool_record,1)&&device_memory_acquire(&pool,99,sizeof(dma),&lease,&extent));
    reg[0]=0x01100040;reg[1]=(1u<<24)|(1u<<8)|3;reg[4]=(0x20u<<16)|1|4|8;reg[5]=0x2000;reg[6]=0x1000;
    if(segments){
        reg[1]=(112u<<24)|(1u<<8)|3;
        if(strcmp(which,"event-segments-align"))reg[2]=1u<<4;
    }
    if(!strcmp(which,"six-records"))reg[1]=(1u<<24)|(1u<<8)|A733_XHCI_DEVICES;
    reg[0x80/4]=0x02000002;reg[0x84/4]=0x20425355;reg[0x88/4]=0x101;reg[0x44/4]=1;reg[0x48/4]=1;
    const struct a733_xhci_ops ops={cn,current,live,rd,wr,wr64,barrier,outside,notice};
    assert(a733_xhci_init(&x,&ops,&pool,&pool,lease,7,now+10000000));
    if(!strcmp(which,"full-speed"))model_speed=1;
    UNTIL(portsc_reads&&(portsc&BIT(9)));step();attach(1);enumerate(1);
}
static void bulk_dma(const char *which)
{
    if(!strcmp(which,"full-speed")){
        assert(a733_xhci_device_speed(&x,1)==1);
        assert(!a733_xhci_open(&x,1,0x81,2,512,now+1000000));
        assert(a733_xhci_open(&x,1,0x81,2,64,now+1000000)&&a733_xhci_open(&x,1,2,2,64,now+1000000));
        UNTIL(x.devices[0].endpoints[1].configured&&x.devices[0].endpoints[2].configured);
    }else open_bulk(1);
    assert(a733_xhci_open_interrupt(&x,1,0x83,16,4,now+1000000));
    UNTIL(x.devices[0].endpoints[3].configured);
    assert(a733_xhci_open_interrupt(&x,1,0x84,16,4,now+1000000));
    UNTIL(x.devices[0].endpoints[4].configured);
    assert(x.devices[0].endpoints[4].bounce!=x.devices[0].endpoints[3].bounce);
    uint8_t *pages[A733_XHCI_ISOCH_BUFFERS];uint64_t tokens[A733_XHCI_ISOCH_BUFFERS];unsigned cap;
    for(unsigned i=0;i<A733_XHCI_ISOCH_BUFFERS;++i){
        assert(a733_xhci_dma_acquire(&x,1,0x81,&pages[i],&cap,&tokens[i])==1&&cap==4096);
        if(i)assert(pages[i]!=pages[i-1]&&tokens[i]!=tokens[i-1]);
    }
    uint8_t *none;uint64_t token;assert(!a733_xhci_dma_acquire(&x,1,0x81,&none,&cap,&token));
    unsigned base=notice_count;pattern=0x48;
    assert(a733_xhci_transfer(&x,1,0x81,pages[0],512,now+1000000));
    assert(!a733_xhci_dma_release(&x,1,0x81,tokens[0]));
    expect(base,1,0x81,512);
    for(unsigned i=0;i<512;++i)assert(pages[0][i]==(uint8_t)(pattern+i));
    assert(!a733_xhci_dma_release(&x,1,2,tokens[0]));
    if(!strcmp(which,"echo")){
        base=notice_count;
        assert(a733_xhci_transfer(&x,1,2,pages[0]+2,510,now+1000000));
        UNTIL(x.devices[0].endpoints[2].pending==2);
        const struct a733_xhci_endpoint *e=&x.devices[0].endpoints[2];
        const struct a733_xhci_trb *t=&e->ring[(e->pending_trb-e->ring_pa)/16];
        assert(cpu(t->parameter_lo|((uint64_t)t->parameter_hi<<32))==pages[0]+2);
        assert(!a733_xhci_dma_release(&x,1,0x81,tokens[0]));
        expect(base,1,2,510);
        uint8_t *last=pages[A733_XHCI_ISOCH_BUFFERS-1];
        base=notice_count;
        assert(a733_xhci_transfer(&x,1,0x81,last,cap,now+1000000));
        expect(base,1,0x81,cap);
        assert(!a733_xhci_transfer(&x,1,2,last+cap-1,2,now+1000000));
        assert(a733_xhci_transfer(&x,1,2,last+cap-1,1,now+1000000));
        expect(base+1,1,2,1);
    }
    if(!strcmp(which,"generation")){
        uint8_t snapshot[512];memcpy(snapshot,pages[0],512);lost=1;
        assert(a733_xhci_poll(&x)==A733_XHCI_RETAINED);
        assert(!a733_xhci_dma_release(&x,1,0x81,tokens[0])&&!memcmp(snapshot,pages[0],512));
        puts("PASS generation loss retains direct DMA pages");return;
    }
    if(!strcmp(which,"detach")){
        unsigned slot=x.devices[0].slot;unplug(1);
        UNTIL(x.devices[0].detach==3);
        assert(!(slots&BIT(slot))&&!x.devices[0].slot&&!get64(x.dcbaa+8*slot)&&memory()==DEVICE_MEMORY_DEVICE);
        uint8_t value=pages[0][0];
        now+=6000000;assert(step()!=A733_XHCI_RETAINED&&pages[0][0]==value);
        for(unsigned i=0;i<A733_XHCI_ISOCH_BUFFERS;++i)assert(a733_xhci_dma_release(&x,1,0x81,tokens[i]));
        UNTIL(!x.devices[0].detach);assert(memory()==DEVICE_MEMORY_DEVICE);
        puts("PASS disabled slot defers page reuse until completed/reserved leases release");return;
    }
    for(unsigned i=0;i<A733_XHCI_ISOCH_BUFFERS;++i)assert(a733_xhci_dma_release(&x,1,0x81,tokens[i]));
    /* Every buffer is free again, each exactly once: on the free list or never taken (a733_xhci.c buffer_take). */
    assert(x.isoch.fresh==A733_XHCI_ISOCH_BUFFERS&&x.isoch.free_count==A733_XHCI_ISOCH_BUFFERS);
    for(unsigned i=0;i<A733_XHCI_ISOCH_BUFFERS;++i)for(unsigned k=i+1;k<A733_XHCI_ISOCH_BUFFERS;++k)
        assert(x.isoch.free_list[i]!=x.isoch.free_list[k]);
    assert(!a733_xhci_dma_release(&x,1,0x81,tokens[0]));
    /* The token's index field alone does not return a buffer: the sequence must match too. */
    assert(!a733_xhci_dma_release(&x,1,0x81,tokens[0]+(UINT64_C(1)<<12)));
    assert(a733_xhci_dma_acquire(&x,1,0x81,&none,&cap,&token)==1&&token!=tokens[0]);
    assert(!a733_xhci_dma_release(&x,1,0x81,tokens[0]));
    assert(a733_xhci_dma_release(&x,1,0x81,token));
    puts("PASS direct DMA pool exhaustion, matched completion, cross-endpoint echo and stale-token rejection");
}
static void iso_dma(const char *which)
{
    assert(a733_xhci_open_interrupt(&x,1,0x83,16,4,now+1000000));
    assert(a733_xhci_open_isoch(&x,1,0x81,1024|(2u<<11),1,now+1000000));
    assert(x.isoch.endpoint==2);
    struct a733_xhci_endpoint *e=&x.devices[0].endpoints[x.isoch.endpoint];
    UNTIL(e->configured);
    assert(e->packet==1024&&e->burst==2);
    const uint8_t *context=x.devices[0].device+e->number*x.context_bytes;
    assert((get32(context+4)>>16)==1024&&((get32(context+4)>>8)&255)==2);
    assert((get32(context+16)>>16)==3072);
    assert(!a733_xhci_isoch_start_depth(&x,1,0x81,A733_XHCI_ISOCH_MAX_TDS+1));
    assert(a733_xhci_isoch_start_depth(&x,1,0x81,16));
    UNTIL(x.isoch.count==16);
    assert(e->ring_trbs==18);
    const uint8_t *pages[700];uint64_t tokens[700];unsigned bytes;
    for(unsigned k=0;k<700;++k){
        UNTIL(x.isoch.count>x.isoch.done);
        unsigned i=(x.isoch.head+x.isoch.done)%x.isoch.depth;
        const struct a733_xhci_trb *t=&e->ring[(x.isoch.td[i].trb-e->ring_pa)/16];
        assert(t->status==3072&&((t->control>>16)&15)==2&&!(t->control&(3u<<7)));
        uint8_t *destination=cpu((uint64_t)t->parameter_lo|((uint64_t)t->parameter_hi<<32));
        memset(destination,(uint8_t)k,3072);
        event(32,x.isoch.td[i].trb,13,2048,e->number,x.devices[0].slot);
        UNTIL(x.isoch.done);
        assert(a733_xhci_isoch_acquire(&x,1,0x81,&pages[k],&bytes,&tokens[k])==1&&bytes==1024&&pages[k]==destination);
        assert(!a733_xhci_isoch_release(&x,1,0x82,tokens[k]));
    }
    for(unsigned k=0;k<700;++k)for(unsigned n=0;n<1024;++n)assert(pages[k][n]==(uint8_t)k);
    if(!strcmp(which,"iso-lost")||!strcmp(which,"iso-memory")){
        /* Taking and returning a TD touch only the DMA memory: they need it still held (memory_held), not the platform
         * observation (guard). A platform lost between them is found by the next register access. */
        UNTIL(x.isoch.count>x.isoch.done);
        unsigned i=(x.isoch.head+x.isoch.done)%x.isoch.depth;
        event(32,x.isoch.td[i].trb,13,2048,e->number,x.devices[0].slot);UNTIL(x.isoch.done);
        const uint8_t *view;uint64_t token;
        if(!strcmp(which,"iso-memory")){
            assert(device_memory_retain(&pool,lease));
            assert(a733_xhci_isoch_acquire(&x,1,0x81,&view,&bytes,&token)==-1&&x.failed);
            assert(!a733_xhci_isoch_release(&x,1,0x81,tokens[0]));
            puts("PASS isochronous take refused once the DMA memory is no longer the controller's");return;
        }
        lost=1;
        assert(a733_xhci_isoch_acquire(&x,1,0x81,&view,&bytes,&token)==1&&bytes==1024);
        assert(a733_xhci_isoch_release(&x,1,0x81,tokens[0])&&a733_xhci_isoch_release(&x,1,0x81,token)&&!x.failed);
        for(unsigned k=0;k<1000&&!x.failed;++k)(void)step();
        assert(x.failed&&!a733_xhci_isoch_release(&x,1,0x81,tokens[1]));
        puts("PASS isochronous take and return without the platform observation; the next register access finds it lost");return;
    }
    if(!strcmp(which,"iso-detach")){
        unplug(1);UNTIL(x.devices[0].detach==3);
        assert(memory()==DEVICE_MEMORY_DEVICE);
    }
    for(unsigned k=0;k<700;++k)assert(a733_xhci_isoch_release(&x,1,0x81,tokens[k]));
    assert(!a733_xhci_isoch_release(&x,1,0x81,tokens[0]));
    if(!strcmp(which,"iso-detach"))UNTIL(!x.devices[0].detach);
    puts("PASS HS three-transaction contexts/TRBs, 716800 retained bytes, ring wrapping and release after Disable Slot");
}
static void control_stall(void)
{
    const uint8_t setup[8]={0x21,10,0,0,0,0,0,0};
    struct a733_xhci_device *d=&x.devices[0];struct a733_xhci_endpoint *e=&d->endpoints[0];
    unsigned base=notice_count;hold=1;
    assert(a733_xhci_setup(&x,1,setup,now+1000000));UNTIL(e->pending==2);
    uint8_t *context=d->device+e->number*x.context_bytes;
    set_state(context,2);
    put64(context+8,e->pending_trb|(e->ring[(e->pending_trb-e->ring_pa)/16].control&1));
    event(32,e->pending_trb,6,8,e->number,d->slot);
    UNTIL(notice_count>base);
    assert(notice_count==base+1&&notices[base].result==1&&!notices[base].bytes&&
           !d->recovering&&!e->pending&&!d->control_stage);
    hold=0;uint8_t output[8];const uint8_t get[8]={0x80,6,0,1,0,0,8,0};
    control(1,get,output,8);
    puts("PASS class-control STALL retires through Reset/Dequeue before the next control request");
}
static void interrupt_out(void)
{
    assert(a733_xhci_open_interrupt(&x,1,3,16,4,now+1000000));
    struct a733_xhci_endpoint *e=&x.devices[0].endpoints[1];UNTIL(e->configured);
    const uint8_t *context=x.devices[0].device+e->number*x.context_bytes;
    assert(((get32(context+4)>>3)&7)==3&&!e->direction);
    uint8_t data[16]={1,2,3};unsigned base=notice_count;
    assert(a733_xhci_transfer(&x,1,3,data,16,now+1000000));expect(base,1,3,16);
    assert(!memcmp(e->bounce,data,16));
    puts("PASS interrupt OUT context and transfer completion");
}
static void six_records(void)
{
    assert(x.cap_slots==A733_XHCI_DEVICES&&reg[(x.operational+0x38)/4]==A733_XHCI_DEVICES);
    assert(a733_xhci_mark_hub(&x,1)&&a733_xhci_hub_configure(&x,1,7,0,0)&&
           a733_xhci_open_interrupt(&x,1,0x81,1,12,now+1000000));
    UNTIL(x.devices[0].hub_configured);
    /* This hub declares seven ports and can bind seven children. */
    for(unsigned j=1;j<A733_XHCI_DEVICES&&j<8;++j){
        assert(a733_xhci_bind_child(&x,1,j,3,now+1000000));
        UNTIL(x.devices[j].port_ready==3);enumerate(j+1);open_bulk(j+1);bulk_read(j+1,0x20+j);
        for(unsigned k=0;k<j;++k)
            for(unsigned e=0;e<a733_xhci_endpoint_count(&x.devices[j]);++e)
                for(unsigned f=0;f<a733_xhci_endpoint_count(&x.devices[k]);++f){
                    assert(x.devices[j].endpoints[e].ring!=x.devices[k].endpoints[f].ring);
                    assert(x.devices[j].endpoints[e].bounce!=x.devices[k].endpoints[f].bounce);
                }
    }
    assert(!a733_xhci_bind_child(&x,1,8,3,now+1000000));
    /* Every record's pages are distinct, aligned and inside the parent lease. */
    for(unsigned j=0;j<A733_XHCI_DEVICES;++j){
        const struct a733_xhci_device *d=&x.devices[j];
        assert(d->input>=(uint8_t *)x.extent.cpu&&d->device+4096<=(uint8_t *)x.extent.cpu+A733_XHCI_MEMORY_BYTES&&d->device==d->input+4096);
        for(unsigned e=0;e<a733_xhci_endpoint_count(d);++e){
            const struct a733_xhci_endpoint *p=&d->endpoints[e];
            assert(!((uintptr_t)p->ring&4095)&&p->bounce+4096<=(uint8_t *)x.extent.cpu+A733_XHCI_MEMORY_BYTES);
            assert((uint8_t *)p->ring+4096<=(uint8_t *)x.extent.cpu+A733_XHCI_MEMORY_BYTES);
        }
        for(unsigned k=0;k<j;++k)assert(x.devices[k].input!=d->input&&x.devices[k].endpoints[0].ring!=d->endpoints[0].ring);
        assert(d->input+8192<=(uint8_t *)x.extent.cpu+A733_XHCI_DATA_OFFSET||
            d->input>=(uint8_t *)x.extent.cpu+A733_XHCI_DATA_OFFSET+A733_XHCI_DATA_BYTES);
    }
    puts("PASS every enabled slot record has distinct pages; one hub binds seven children with distinct concurrent bulk endpoint pages");
}
/* What the controller posts for an isochronous stream that misses service or runs dry (xHCI 1.2 section 4.10.3), and what the
 * core accepts of it. These cases hold the behaviour that the USB audio capture cases once showed through the class: the core's
 * handling is the same for every isochronous consumer (the camera, here). */
static uint64_t iso_td(unsigned k){return x.isoch.td[(x.isoch.head+k)%x.isoch.depth].trb;}
static void iso_event(unsigned k,unsigned code,unsigned residual){event(32,k==~0u?0:iso_td(k),code,residual,x.devices[0].endpoints[x.isoch.endpoint].number,x.devices[0].slot);}
static void iso_open(unsigned depth)
{
    assert(a733_xhci_open_isoch(&x,1,0x81,512,1,now+1000000));
    struct a733_xhci_endpoint *e=&x.devices[0].endpoints[x.isoch.endpoint];UNTIL(e->configured);
    assert(a733_xhci_isoch_start_depth(&x,1,0x81,depth));UNTIL(x.isoch.count==depth);
}
/* The next TD that carries data: its size, with every TD before it dropped. */
static unsigned iso_take(void)
{
    const uint8_t *view;unsigned bytes;uint64_t token;
    assert(a733_xhci_isoch_acquire(&x,1,0x81,&view,&bytes,&token)==1&&a733_xhci_isoch_release(&x,1,0x81,token));
    return bytes;
}
static void iso_faults(const char *which)
{
    struct a733_xhci_endpoint *e;
    if(!strcmp(which,"iso-missed")){
        iso_open(16);
        /* A Missed Service Error names the last missed TD: every TD up to it ends without data, and the next one has data. */
        iso_event(2,23,0);UNTIL(x.isoch.done==3);
        assert(x.isoch.dropped==3&&x.isoch.skip);
        iso_event(3,1,0);UNTIL(x.isoch.done==4);
        assert(!x.isoch.skip&&iso_take()==512&&x.isoch.dropped==3&&x.isoch.count==12);
        /* One naming no TD says only that service was missed; the next event may then name a later TD, and the TDs before it end
         * without data (the controller may skip TDs without any event). */
        iso_event(~0u,23,0);UNTIL(x.isoch.skip);
        assert(x.isoch.dropped==3&&x.isoch.done==0);
        iso_event(2,1,0);UNTIL(x.isoch.done==3);
        assert(!x.isoch.skip&&x.isoch.dropped==5&&iso_take()==512&&!x.failed);
        puts("PASS isochronous Missed Service Errors, with and without a TD pointer, end the missed TDs without data and the stream continues");return;
    }
    if(!strcmp(which,"iso-skip-unexplained")){
        iso_open(16);
        /* An event naming a later TD with no missed service before it is not an explanation the core accepts. */
        iso_event(3,1,0);for(unsigned k=0;k<1000&&!x.failed;++k)(void)step();
        assert(x.failed&&memory()==DEVICE_MEMORY_RETAINED);
        puts("PASS an isochronous completion that skips TDs without a missed service retains the session");return;
    }
    if(!strcmp(which,"iso-overrun")){
        iso_open(16);
        /* Every queued TD has completed and the controller found the ring empty: Ring Overrun names the enqueue position (or
         * no TD), one overrun is counted, and the stream resumes with the next refill. */
        for(unsigned k=0;k<16;++k){iso_event(k,1,0);}
        UNTIL(x.isoch.done==16);
        e=&x.devices[0].endpoints[x.isoch.endpoint];
        event(32,e->ring_pa+16*e->index,15,0,e->number,x.devices[0].slot);UNTIL(x.isoch.overruns==1);
        event(32,0,15,0,e->number,x.devices[0].slot);UNTIL(x.isoch.overruns==2);
        for(unsigned k=0;k<16;++k)assert(iso_take()==512);
        assert(!x.failed&&x.isoch.dropped==0);
        for(unsigned k=0;k<200&&!x.isoch.count;++k){(void)step();(void)a733_xhci_isoch_top_up(&x);}
        assert(x.isoch.count&&!x.failed);
        puts("PASS an empty isochronous ring reports Ring Overrun at the enqueue position or with no pointer; the stream restarts at the next refill");return;
    }
    if(!strcmp(which,"iso-overrun-late")){
        iso_open(16);
        /* A refill that came late: the controller names the oldest queued TD, and the core rings the doorbell again. */
        for(unsigned k=0;k<8;++k)iso_event(k,1,0);
        UNTIL(x.isoch.done==8);
        const unsigned bells=doorbells;
        iso_event(8,15,0);UNTIL(x.isoch.overruns==1);
        assert(doorbells==bells+1&&x.isoch.done==8&&!x.failed);
        for(unsigned k=0;k<8;++k)assert(iso_take()==512);
        puts("PASS a Ring Overrun naming the oldest queued TD counts one overrun and rings the endpoint again");return;
    }
    if(!strcmp(which,"iso-ring-full")){
        iso_open(16);
        /* Event Ring Full Error (completion code 21) on the endpoint is not a Ring Overrun. */
        iso_event(0,21,0);for(unsigned k=0;k<1000&&!x.failed;++k)(void)step();
        assert(x.failed&&!x.isoch.overruns&&memory()==DEVICE_MEMORY_RETAINED);
        puts("PASS an Event Ring Full code on the isochronous endpoint is not taken for a Ring Overrun; the session is retained");return;
    }
    if(!strcmp(which,"iso-silent")){
        iso_open(16);
        /* No event for the stream: the bound runs from the last ring activity, and expiry retains the session. */
        const uint64_t from=now;
        for(unsigned k=0;k<5000&&!x.failed;++k)(void)step();
        assert(x.failed&&now-from>=100000&&now-from<110000&&memory()==DEVICE_MEMORY_RETAINED);
        puts("PASS an isochronous ring without events is retained 100 ms after its last activity");return;
    }
    if(!strcmp(which,"iso-late-poll")){
        iso_open(16);
        /* The owner is away for longer than the bound while the controller keeps posting: the poll takes the waiting events
         * first, and the stream is not mistaken for a silent one. */
        for(unsigned k=0;k<8;++k)iso_event(k,1,0);
        now+=150000;
        UNTIL(x.isoch.done==8);
        assert(!x.failed);
        for(unsigned k=0;k<8;++k)assert(iso_take()==512);
        puts("PASS events waiting through an owner gap longer than the isochronous bound are taken before the bound is judged");return;
    }
}
static void irq_dma(void)
{
    open_bulk(1);irq_model=1;
    assert(a733_xhci_interrupt_start(&x)==1&&a733_xhci_interrupt_finish(&x)==1);
    uint8_t *page;unsigned capacity;uint64_t token;
    assert(a733_xhci_dma_acquire(&x,1,0x81,&page,&capacity,&token)==1);
    unsigned base=notice_count;pattern=0x37;
    assert(a733_xhci_transfer(&x,1,0x81,page,512,now+1000000));
    assert(a733_xhci_poll(&x)==A733_XHCI_READY&&x.devices[0].endpoints[1].pending==2);
    transfer_step();assert(reg[0x1020/4]&1);
    assert(a733_xhci_poll(&x)==A733_XHCI_READY&&notice_count==base);
    assert(a733_xhci_interrupt_begin(&x)==1);
    assert(a733_xhci_poll(&x)==A733_XHCI_READY&&notice_count==base+1);
    assert(a733_xhci_interrupt_finish(&x)==1);
    for(unsigned i=0;i<512;++i)assert(page[i]==(uint8_t)(pattern+i));
    assert(a733_xhci_dma_release(&x,1,0x81,token));
    puts("PASS direct DMA completion remains queued until owner IRQ begin/drain/finish");
}
static void address_reuse(void)
{
    assert(a733_xhci_mark_hub(&x,1)&&a733_xhci_hub_configure(&x,1,4,0,0)&&
           a733_xhci_open_interrupt(&x,1,0x81,1,12,now+1000000));
    UNTIL(x.devices[0].hub_configured);
    for(unsigned j=1;j<3;++j){
        assert(a733_xhci_bind_child(&x,1,j,3,now+1000000));
        UNTIL(x.devices[j].port_ready==3);enumerate(j+1);open_bulk(j+1);
    }
    uint8_t *old_page,*new_page;unsigned capacity;uint64_t old_token,new_token;
    assert(a733_xhci_dma_acquire(&x,3,0x81,&old_page,&capacity,&old_token)==1);
    unsigned base=notice_count;pattern=0x61;
    assert(a733_xhci_transfer(&x,3,0x81,old_page,512,now+1000000));expect(base,3,0x81,512);
    assert(!a733_xhci_transfer(&x,2,2,old_page,512,now+1000000));
    assert(a733_xhci_detach(&x,2));UNTIL(!x.devices[1].slot);
    assert(a733_xhci_detach(&x,3));UNTIL(x.devices[2].detach==3);
    assert(!x.devices[2].slot&&!x.devices[2].parent);
    assert(a733_xhci_bind_child(&x,1,3,3,now+1000000));
    UNTIL(x.devices[1].port_ready==3);enumerate(3);open_bulk(3);
    assert(x.devices[1].address==3&&x.devices[2].address==3&&x.devices[2].detach==3);
    assert(a733_xhci_dma_acquire(&x,3,0x81,&new_page,&capacity,&new_token)==1&&new_page!=old_page);
    assert(!a733_xhci_dma_release(&x,2,0x81,old_token));
    assert(a733_xhci_dma_release(&x,3,0x81,old_token));UNTIL(!x.devices[2].detach);
    assert(x.devices[1].address==3&&x.devices[1].port_ready==3);
    assert(a733_xhci_dma_release(&x,3,0x81,new_token));
    puts("PASS old lease token remains releasable after logical USB address reuse in another record");
}
static void event_segments(void)
{
    assert(x.event_segments==2&&reg[0x1028/4]==2);
    uint64_t second=get64(x.erst+16);
    unsigned first_count=get32(x.erst+8),second_count=get32(x.erst+24);
    assert((x.event_pa&65535)==0xf000&&first_count==256);
    assert(!(second&65535)&&second==x.event_pa+first_count*16);
    assert(x.event_trbs==first_count+second_count&&second_count>=16);
    unsigned saw_second=0;
    for(unsigned i=0;i<x.event_trbs+1;++i){
        unsigned old=x.event_index;
        event(34,UINT64_C(1)<<24,1,0,0,0);
        UNTIL(x.event_index!=old);
        uint64_t erdp=get64(&reg[0x1038/4]);
        assert((erdp&~UINT64_C(15))==x.event_pa+16*x.event_index);
        assert((erdp&7)==(x.event_index>=first_count));
        saw_second|=(unsigned)(erdp&7);
    }
    assert(saw_second);
    puts("PASS xHCI event segments across 64 KiB with the matching dequeue segment index");
}
static void port_event_lag(void)
{
    const unsigned before=notice_count,old_index=x.event_index;
    /* Hardware exposes CSC before the matching ring entry is visible. */
    portsc=(portsc&~(1u|2u|(15u<<10)))|BIT(17);
    UNTIL(notice_count>before);
    assert((portsc&BIT(17))&&x.event_index==old_index);
    assert(notice_count==before+1&&notices[before].kind==A733_XHCI_REMOVE);
    event(34,UINT64_C(1)<<24,1,0,0,0);
    UNTIL(!(portsc&BIT(17)));
    assert(x.event_index!=old_index&&notice_count==before+1);
    assert((get64(&reg[0x1038/4])&~UINT64_C(15))==x.event_pa+16*x.event_index);
    puts("PASS early disconnect removal preserves the port latch until event retirement");
}
static void port_event_race(void)
{
    const unsigned before=notice_count,old_index=x.event_index;
    /* A reset change already holds PSCEG high. A disconnect and a link
     * change then become visible just before the W1C without a new event. */
    portsc|=BIT(21);
    port_change_during_ack=BIT(17)|BIT(22);
    event(34,UINT64_C(1)<<24,1,0,0,0);
    UNTIL(x.event_index!=old_index);
    assert(!port_change_during_ack&&!(portsc&UINT32_C(0xfe0000)));
    assert(notice_count==before+1&&notices[before].kind==A733_XHCI_REMOVE);
    puts("PASS a matched port acknowledgment rearms all change bits and observes a concurrent disconnect");
}
int main(int argc,char **argv)
{
    assert(argc==2);init_dma(argv[1]);
    if(!strcmp(argv[1],"event-segments"))event_segments();
    else if(!strcmp(argv[1],"event-segments-align")){
        assert(x.event_segments==1&&reg[0x1028/4]==1&&!(x.event_pa&65535));
        assert(x.event_trbs>256&&get32(x.erst+8)==x.event_trbs);
        puts("PASS xHCI event ring relocates a sole segment to a 64 KiB boundary");
    }
    else if(!strcmp(argv[1],"port-event-lag"))port_event_lag();
    else if(!strcmp(argv[1],"port-event-race"))port_event_race();
    else if(!strcmp(argv[1],"address-reuse"))address_reuse();
    else if(!strcmp(argv[1],"irq-dma"))irq_dma();
    else if(!strcmp(argv[1],"six-records"))six_records();
    else if(!strcmp(argv[1],"control-stall"))control_stall();
    else if(!strcmp(argv[1],"interrupt-out"))interrupt_out();
    else if(!strcmp(argv[1],"iso")||!strcmp(argv[1],"iso-detach")||!strcmp(argv[1],"iso-lost")||!strcmp(argv[1],"iso-memory"))iso_dma(argv[1]);
    else if(!strncmp(argv[1],"iso-",4))iso_faults(argv[1]);
    else bulk_dma(argv[1]);
    return 0;
}
