/* SPDX-License-Identifier: Apache-2.0 */
/* xHCI core detach, slot disable and reattach against a modeled controller.
 * The model reads the core's command and transfer rings, as the composed USB2
 * check does. No TinyUSB, board or USB device is involved.
 *
 * Controller behaviors of the model and their sources (xHCI 1.2, ~/.cache/sunstoneos/sources/usb-host/xhci-1.2.txt;
 * line numbers refer to that text). Anything else the model does is the harness: it is stimulus, not a claim.
 *  - A port is powered after a hardware reset: PP default 1, PLS RxDetect, CCS clear (lines 20405 and 4005).
 *  - PP is writable; software cannot change the state of the port unless PP is 1; the port is stable within 20 ms
 *    of a 0 to 1 transition of PP and, with PPC 1, software waits 20 ms before changing the port state; a port
 *    with PP 0 reports no attach (lines 20254-20256 and 20405-20412). The model refuses a reset request earlier.
 *  - After an attach to a USB2 port PED and PR are 0 and PLS is Polling (7); writing PR starts the bus reset; PR
 *    remains set until reset signaling completes; completion sets PRC and PED, clears PR, sets PLS to U0 (0), gives the
 *    port speed and generates a Port Status Change Event (lines 4069-4081, 20328-20334). The duration of reset
 *    signaling is not stated by the xHCI specification; the harness picks it (RESET_US) as a stimulus.
 *  - PED and PR written together are undefined (note 82, line 20337); the model refuses the write.
 *  - PED is never written to 1; change bits are RW1C (lines 20290-20300 and 20262).
 *  - After a disconnect the port is Disconnected: CCS and PED clear, PLS RxDetect (lines 4060-4066).
 *  - The TR Dequeue Pointer of the output endpoint context holds the dequeue pointer only while the endpoint is
 *    Halted or Stopped and is undefined otherwise (line 22745). The model stores a poison value while the endpoint
 *    runs and the real pointer when it halts or stops, so a core that reads it while running fails.
 *  - A doorbell ring moves a Stopped endpoint to Running (xHCI 1.2 section 4.6.9). */
#include "a733_xhci.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define BIT(n) (UINT32_C(1)<<(n))
#define PHYS UINT64_C(0x79000000)
#define HOLD 1000000u /* The bound the core once put on a held transfer; a NAKed transfer now outlives it. */
static _Alignas(4096) uint8_t dma[A733_XHCI_MEMORY_BYTES];
static struct device_memory_pool pool;
static struct device_memory_allocation pool_record;
static struct device_memory_lease lease;
#ifndef SUNSTONE_XHCI_FIXTURE_CORE
static struct a733_xhci x;
#else
#define x SUNSTONE_XHCI_FIXTURE_CORE
#endif
static uint32_t reg[0x8000/4],portsc=BIT(9)|(5u<<5); /* Disconnected and powered. */
static uint64_t now=1000,last_command,last_transfer[A733_XHCI_DEVICES][A733_XHCI_ENDPOINTS];
static unsigned lost,events,event_cycle=1,slots,addresses,doorbells,hold,pattern,model_speed=3,irq_model;
static struct {unsigned kind,slot,dci;} commands[64];static unsigned command_count;
static struct a733_xhci_notice notices[64];static unsigned notice_count;
static uint64_t power_stable_at,reset_done;static unsigned portsc_reads;
#define RESET_US 10000u /* Stimulus: the xHCI specification gives no duration. */
#define UNDEFINED_DEQUEUE UINT64_C(0xbad0bad0bad0bad0)
static const char *mode;
static int is(const char *m){return !strcmp(mode,m);}
static uint32_t get32(const void *v){const uint8_t *p=v;return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static void put32(void *v,uint32_t n){uint8_t *p=v;for(unsigned i=0;i<4;++i)p[i]=(uint8_t)(n>>(8*i));}
static uint64_t get64(const void *v){return get32(v)|(uint64_t)get32((const uint8_t *)v+4)<<32;}
static void put64(void *v,uint64_t n){put32(v,(uint32_t)n);put32((uint8_t *)v+4,(uint32_t)(n>>32));}
static uint8_t *cpu(uint64_t pa)
{
    const uint64_t base=x.extent.physical;
    assert(pa>=base&&pa-base<sizeof(dma));return dma+(pa-base);
}
static int zero(const void *p,size_t n){const uint8_t *b=p;for(size_t i=0;i<n;++i)if(b[i])return 0;return 1;}
static int cn(void *c,uint64_t *v){(void)c;*v=now;return 1;}
static int current(void *c){(void)c;return 1;}
static int live(void *c,uint64_t g,uint64_t d){(void)c;(void)d;return g==7&&!lost?1:-1;}
static void set_state(uint8_t *ep,unsigned state);
static int rd(void *c,uint32_t off,uint32_t *v){(void)c;assert(off<0x8000&&!(off&3));if(off==0x440)++portsc_reads;*v=off==0x440?portsc:reg[off/4];return 1;}
static unsigned port_change_during_ack;
static int wr(void *c,uint32_t off,uint32_t v)
{
    (void)c;assert(off<0x8000&&!(off&3));
    if(irq_model&&off==0x44){reg[off/4]&=~v;return 1;}
    if(irq_model&&off==0x1020){reg[off/4]=(v&2)|((reg[off/4]&1)&~(v&1));return 1;}
    if(off==0x440){
        /* PORTSC (xHCI 1.2 5.4.8): change bits are RW1C, PED is never written, PP is writable, PR starts a reset. */
        assert(!(v&2));
        if(port_change_during_ack&&(v&UINT32_C(0xfe0000))){
            if(port_change_during_ack&BIT(17))portsc&=~(1u|2u|(15u<<10));
            portsc|=port_change_during_ack;port_change_during_ack=0;
        }
        portsc&=~(v&UINT32_C(0xfe0000));
        if((v&BIT(9))&&!(portsc&BIT(9)))power_stable_at=now+20000;
        portsc=(portsc&~BIT(9))|(v&BIT(9));
        if(!(portsc&BIT(9)))portsc&=~BIT(4);
        if(v&BIT(4)){
            /* The state of the port changes only while it is powered and stable. */
            assert((portsc&BIT(9))&&now>=power_stable_at&&(portsc&1)&&!(portsc&2)&&!(portsc&BIT(4)));
            portsc|=BIT(4);reset_done=now+RESET_US;
        }
        return 1;
    }
    if(off==0x2000)return 1;
    if(off>0x2000&&off<=0x2000+4*A733_XHCI_DEVICES){
        ++doorbells;
        unsigned slot=(off-0x2000)/4,target=v&255;
        if(slot&&(slots&BIT(slot))&&target>=1&&target<32){
            uint8_t *ep=cpu(get64(x.dcbaa+8*slot))+64*target;
            if((get32(ep)&7)==3){set_state(ep,1);put64(ep+8,UNDEFINED_DEQUEUE);} /* Stopped to Running. */
        }
        return 1;
    }
    reg[off/4]=v;
    if(off==0x40){if(v&2){reg[0x40/4]=0;reg[0x44/4]=1;}else if(v&1)reg[0x44/4]=0;}
    return 1;
}
static int wr64(void *c,uint32_t off,uint64_t v){return wr(c,off,(uint32_t)v)&&wr(c,off+4,(uint32_t)(v>>32));}
static int barrier(void *c){(void)c;return 1;}
static int outside(void *c,const void *p,size_t z){(void)c;(void)p;(void)z;return 1;}
static void notice(void *c,const struct a733_xhci_notice *n){(void)c;assert(notice_count<64);notices[notice_count++]=*n;}
static void event(unsigned type,uint64_t pointer,unsigned code,unsigned remaining,unsigned endpoint,unsigned slot)
{
    struct a733_xhci_trb *t=&x.events[events];assert((t->control&1)!=event_cycle);
    *t=(struct a733_xhci_trb){(uint32_t)pointer,(uint32_t)(pointer>>32),(code<<24)|remaining,
        (slot<<24)|(endpoint<<16)|(type<<10)|event_cycle};
    if(irq_model&&x.irq_mode){reg[0x44/4]|=BIT(3);reg[0x1020/4]|=1;}
    if(++events==x.event_trbs){events=0;event_cycle^=1;}
}
static uint8_t *context(unsigned slot){assert(slot&&slot<=A733_XHCI_DEVICES&&(slots&BIT(slot)));return cpu(get64(x.dcbaa+8*slot));}
static struct a733_xhci_endpoint *endpoint_number(struct a733_xhci_device *d,unsigned number)
{for(unsigned i=0;i<a733_xhci_endpoint_count(d);++i)if(d->endpoints[i].number==number)return &d->endpoints[i];assert(0);return NULL;}
static void set_state(uint8_t *ep,unsigned state){put32(ep,(get32(ep)&~7u)|state);}
static unsigned links; /* Endpoints stopped on their ring's Link TRB. */
static void command_step(void)
{
    if(!x.command_kind||x.command_pointer==last_command)return;
    const struct a733_xhci_trb *t=&x.commands[(x.command_pointer-x.command_pa)/16];
    unsigned kind=(t->control>>10)&63,slot=t->control>>24,dci=(t->control>>16)&31,code=1;
    assert(kind==x.command_kind&&!t->parameter_hi&&!t->status);
    if(kind==15&&is("stop-timeout"))return;
    last_command=x.command_pointer;
    struct a733_xhci_device *d=&x.devices[x.command_device-1];
    if(kind==9){slot=1;while(slots&BIT(slot))++slot;assert(slot<=A733_XHCI_DEVICES);slots|=BIT(slot);}
    else if(kind==11&&!(t->control&BIT(9))&&x.devices[1].detach&&is("address-error"))code=4; /* SET_ADDRESS reached no device. */
    else if(kind==11){
        uint8_t *out=context(slot);assert(get32(d->input+4)==3);
        memcpy(out,d->input+64,64);memcpy(out+64,d->input+128,64);
        unsigned bsr=!!(t->control&BIT(9));put32(out+12,((bsr?1u:2u)<<27)|(bsr?0:++addresses));set_state(out+64,1);put64(out+64+8,UNDEFINED_DEQUEUE);
    }else if(kind==12){
        uint8_t *out=context(slot);uint32_t add=get32(d->input+4),address=get32(out+12)&255;
        memcpy(out,d->input+64,64);put32(out+12,(3u<<27)|address);
        for(unsigned i=2;i<32;++i)if(add&BIT(i)){memcpy(out+64*i,d->input+64*(i+1),64);set_state(out+64*i,1);put64(out+64*i+8,UNDEFINED_DEQUEUE);}
    }else if(kind==14){
        uint8_t *ep=context(slot)+64*dci;if((get32(ep)&7)!=2)code=19;else set_state(ep,3);
    }else if(kind==16){
        uint8_t *ep=context(slot)+64*dci;assert((get32(ep)&7)==3);
        put64(ep+8,(uint64_t)t->parameter_lo|((uint64_t)t->parameter_hi<<32));
    }else if(kind==15){
        uint8_t *ep=context(slot)+64*dci;struct a733_xhci_endpoint *e=endpoint_number(d,dci);
        if((get32(ep)&7)!=1)code=19;
        else if(e->pending==2&&is("stop-race")){
            /* The TD halts on a transaction error just before the stop. */
            event(32,e->pending_trb,4,e->length,dci,slot);set_state(ep,2);put64(ep+8,e->pending_trb|(e->ring[(e->pending_trb-e->ring_pa)/16].control&1));code=19;
        }else{
            /* Force Stopped Event: the interrupted TD, or the empty ring's dequeue TRB. */
            /* A TD on the ring: an ordinary one (2) or one whose cancel issued this stop (11). */
            unsigned busy=(e->pending==2||e->pending==11)&&e->pending_trb;
            /* The controller follows a Link TRB when it next needs a TRB, so an endpoint whose last TD was the one before
             * the link may stop on the link itself (xHCI 1.2 section 4.11.5.1), with the cycle state not yet toggled. */
            const unsigned linked=is("iso-link")&&e->transfer_type==1;links+=linked;
            if(linked)assert(x.isoch.td[(x.isoch.head+x.isoch.done)%x.isoch.depth].trb==e->ring_pa);
            uint64_t dequeue=linked?(e->ring_pa+16*(e->ring_trbs-1))|(e->ring[e->ring_trbs-1].control&1):busy?e->pending_trb|(e->ring[(e->pending_trb-e->ring_pa)/16].control&1):(e->ring_pa+16*e->index)|e->cycle;
            event(32,dequeue&~UINT64_C(15),busy?26:27,busy?e->length:0,dci,slot);
            set_state(ep,3);put64(ep+8,dequeue);
        }
    }else if(kind==10){
        /* Contexts and rings keep their contents until this completion is consumed. */
        assert(get64(x.dcbaa+8*slot)==d->device_pa);
        /* Enable Slot can be canceled before EP0 or its first TD exists. */
        if(d->endpoints[0].number)assert(!zero(d->device,2048));
        if(is("disable-fail"))code=11;
        else{slots&=~BIT(slot);memset(last_transfer[x.command_device-1],0,sizeof(last_transfer[0]));}
    }else assert(0);
    assert(command_count<64);commands[command_count++]=(typeof(commands[0])){kind,slot,dci};
    event(33,x.command_pointer,code,0,0,slot);
}
static uint64_t transfer_key(const struct a733_xhci_endpoint *e)
{
    if(!e->pending_trb)return 0;
    return e->pending_trb|(e->ring[(e->pending_trb-e->ring_pa)/16].control&1);
}
static void transfer_step(void)
{
    for(unsigned j=0;j<a733_xhci_device_count(&x);++j)for(unsigned i=0;i<a733_xhci_endpoint_count(&x.devices[j]);++i){
        struct a733_xhci_device *d=&x.devices[j];struct a733_xhci_endpoint *e=&d->endpoints[i];
        if(e->pending!=2||!e->pending_trb||transfer_key(e)==last_transfer[j][i]||(hold&BIT(j*4+i)))continue;
        last_transfer[j][i]=transfer_key(e);
        if(e->direction&&e->kind!=2&&e->kind!=4){
            const struct a733_xhci_trb *trb=&e->ring[(e->pending_trb-e->ring_pa)/16];
            uint8_t *destination=cpu((uint64_t)trb->parameter_lo|((uint64_t)trb->parameter_hi<<32));
            for(unsigned k=0;k<e->length;++k)destination[k]=(uint8_t)(pattern+k);
        }
        event(32,e->pending_trb,1,0,e->number,d->slot);return;
    }
}
static void reset_step(void)
{
    if(!(portsc&BIT(4))||now<reset_done)return;
    portsc&=~(BIT(4)|UINT32_C(0x1e0)); /* PR clear, PLS U0 */
    portsc|=2|BIT(21)|(model_speed<<10);
    event(34,UINT64_C(1)<<24,1,0,0,0);
}
static enum a733_xhci_result step(void){now+=100;reset_step();command_step();transfer_step();return a733_xhci_poll(&x);}
#define UNTIL(c) do{for(unsigned n_=0;!(c);++n_){enum a733_xhci_result r_=step();\
    if(r_==A733_XHCI_RETAINED||r_==A733_XHCI_INVALID||n_>4000){fprintf(stderr,"line %d: result %d\n",__LINE__,r_);abort();}}}while(0)
static struct a733_xhci_device *device(unsigned address)
{for(unsigned j=0;j<a733_xhci_device_count(&x);++j)if(x.devices[j].address==address&&x.devices[j].port_ready&&!x.devices[j].detach)return &x.devices[j];assert(0);return NULL;}
static void expect(unsigned base,unsigned address,unsigned endpoint,unsigned bytes)
{
    UNTIL(notice_count>base);const struct a733_xhci_notice *n=&notices[base];
    assert(notice_count==base+1&&n->kind==A733_XHCI_TRANSFER&&n->generation==7&&n->address==address&&
        n->endpoint==endpoint&&n->bytes==bytes&&!n->result);
}
static void control(unsigned address,const uint8_t setup[8],uint8_t *data,unsigned bytes)
{
    assert(a733_xhci_setup(&x,address,setup,now+1000000));expect(notice_count,address,0,8);
    if(bytes){unsigned base=notice_count;assert(a733_xhci_transfer(&x,address,0x80,data,bytes,now+1000000));expect(base,address,0x80,bytes);}
    unsigned base=notice_count,status=bytes?0:0x80;
    assert(a733_xhci_transfer(&x,address,status,NULL,0,now+1000000));expect(base,address,status,0);
}
/* Default-address enumeration of the record bound to address 0. */
static void enumerate(unsigned address)
{
    assert(a733_xhci_open(&x,0,0,0,64,now+1000000));
    uint8_t descriptor[18];const uint8_t get[8]={0x80,6,0,1,0,0,18,0},set[8]={0,5,(uint8_t)address,0,0,0,0,0};
    pattern=0x40;control(0,get,descriptor,18);for(unsigned k=0;k<18;++k)assert(descriptor[k]==(uint8_t)(0x40+k));
    unsigned base=notice_count;assert(a733_xhci_setup(&x,0,set,now+1000000));
    UNTIL(notice_count>base);assert(notices[base].address==0&&notices[base].endpoint==0&&notices[base].bytes==8);
    assert(a733_xhci_transfer(&x,0,0x80,NULL,0,now+1000000));expect(base+1,0,0x80,0);
    assert(a733_xhci_retire_zero(&x)&&device(address)->hardware_address);
}
static void attach(unsigned count)
{
    assert((portsc&BIT(9))&&now>=power_stable_at); /* An unpowered port reports no attach. */
    portsc=(portsc&~UINT32_C(0x1e0))|1|BIT(17)|(7u<<5);event(34,UINT64_C(1)<<24,1,0,0,0);
    unsigned base=notice_count;UNTIL(notice_count>base);
    assert(notice_count==base+1&&notices[base].kind==A733_XHCI_ATTACH);
    unsigned attaches=0;for(unsigned i=0;i<notice_count;++i)attaches+=notices[i].kind==A733_XHCI_ATTACH;assert(attaches==count);
    assert(a733_xhci_reset_port(&x,now+1000000));UNTIL(x.devices[0].port_ready==3);
}
static void open_bulk(unsigned address)
{
    assert(a733_xhci_open(&x,address,0x81,2,512,now+1000000)&&a733_xhci_open(&x,address,0x02,2,512,now+1000000));
    struct a733_xhci_device *d=device(address);UNTIL(d->endpoints[1].configured&&d->endpoints[2].configured);
}
static void bulk_read(unsigned address,unsigned value)
{
    uint8_t buffer[512];memset(buffer,0x5a,sizeof(buffer));pattern=value;
    unsigned base=notice_count;assert(a733_xhci_transfer(&x,address,0x81,buffer,512,now+1000000));expect(base,address,0x81,512);
    for(unsigned k=0;k<512;++k)assert(buffer[k]==(uint8_t)(value+k));
}
static void unplug(unsigned csc){portsc=(portsc&~(1u|2u|BIT(4)|(15u<<10)|UINT32_C(0x1e0)))|(5u<<5);if(csc)portsc|=BIT(17);event(34,UINT64_C(1)<<24,1,0,0,0);}
static enum device_memory_state memory(void)
{struct device_memory_extent e;enum device_memory_state s;assert(device_memory_describe(&pool,lease,&e,&s));return s;}
static unsigned count(unsigned kind,unsigned dci,unsigned from)
{unsigned n=0;for(unsigned i=from;i<command_count;++i)n+=commands[i].kind==kind&&(!dci||commands[i].dci==dci);return n;}
static void retained(void)
{
    for(unsigned i=0;i<200000;++i){enum a733_xhci_result r=step();if(r==A733_XHCI_RETAINED)break;assert(r!=A733_XHCI_INVALID);}
    assert(x.failed&&memory()==DEVICE_MEMORY_RETAINED);
}
/* Record pages hold no state after Disable Slot completion. */
static void cleared(unsigned j,unsigned slot)
{
    const uint8_t *p=(void *)x.extent.cpu;
    assert(!get64(x.dcbaa+8*slot)&&zero(p+A733_XHCI_DEVICE_BASE+(size_t)A733_XHCI_DEVICE_BYTES*j,8192)&&!x.devices[j].slot&&!x.devices[j].port_ready);
    for(unsigned i=0;i<1u;++i){
        const struct a733_xhci_endpoint *e=&x.devices[j].endpoints[i];
        assert(zero(e->ring,4096)&&zero(e->bounce,4096));
    }
}
int main(int argc,char **argv)
{
    mode=argc>1?argv[1]:"direct";struct device_memory_extent extent;
    if(is("power-off"))portsc=5u<<5; /* Software had powered the port off; the core must power it. */
    assert(device_memory_pool_init(&pool,(uintptr_t)dma,PHYS,sizeof(dma), &pool_record, 1)&&device_memory_acquire(&pool,99,sizeof(dma),&lease,&extent));
    reg[0]=0x01100040;reg[1]=(1u<<24)|(1u<<8)|3;reg[4]=(0x20u<<16)|1|4|8;reg[5]=0x2000;reg[6]=0x1000;
    reg[0x80/4]=0x02000002;reg[0x84/4]=0x20425355;reg[0x88/4]=0x101;reg[0x44/4]=1;reg[0x48/4]=1;
    const struct a733_xhci_ops ops={cn,current,live,rd,wr,wr64,barrier,outside,notice};
    assert(a733_xhci_init(&x,&ops,&pool,&pool,lease,7,now+10000000));
    UNTIL(portsc_reads&&(portsc&BIT(9))); /* The core reads the port, and powers it when it is off, as its last startup phase. */
    step();
    while(now<power_stable_at)step(); /* Power is stable within 20 ms of the write. */
    if(!strncmp(mode,"hub",3)||!strncmp(mode,"address-",8)||is("tier-order")){
        attach(1);enumerate(3);
        assert(a733_xhci_mark_hub(&x,3)&&a733_xhci_hub_configure(&x,3,4,0,0)&&a733_xhci_open_interrupt(&x,3,0x81,1,12,now+1000000));
        UNTIL(x.devices[0].hub_configured&&x.devices[0].endpoints[1].configured);
        /* The hub status TD stays outstanding while its child is replaced. Like
         * the TinyUSB adapter's, it may carry the session lifetime. */
        uint8_t status=0x5a;hold=BIT(1);
        assert(a733_xhci_transfer(&x,3,0x81,&status,1,is("hub-error")?A733_XHCI_NO_DEADLINE:now+50000000));
        if(is("hub-error")){
            /* The hub stays attached after the error; no port change follows. The core resets the endpoint at once,
             * moves its dequeue pointer past the TD and reports the error to the endpoint's caller, which clears the
             * hub's halt and asks again. The host stays live. */
            struct a733_xhci_endpoint *e=&x.devices[0].endpoints[1];unsigned slot=x.devices[0].slot,base=notice_count,from=command_count;
            UNTIL(e->pending==2);uint8_t *ep=context(slot)+64*e->number;
            set_state(ep,2);put64(ep+8,e->pending_trb|(e->ring[(e->pending_trb-e->ring_pa)/16].control&1));
            event(32,e->pending_trb,4,1,e->number,slot);UNTIL(notice_count>base);
            assert(!x.failed&&status==0x5a&&notices[base].kind==A733_XHCI_TRANSFER&&notices[base].result==2&&
                   !notices[base].bytes&&count(14,e->number,from)==1&&count(16,e->number,from)==1&&!count(15,0,from)&&!e->pending);
            assert(x.devices[0].halts==1&&x.devices[0].halt_code==4&&x.devices[0].halt_state==2&&x.devices[0].halt_endpoint==0x81);
            puts("PASS a hub status transaction error is reset and reported at once; the host stays live");return 0;
        }
        if(is("tier-order")){
            /* A second-tier hub can own a lower record than its child: a leaf
             * on port 1 leaves record 1 free after the hub took record 2. */
            assert(a733_xhci_bind_child(&x,3,1,3,now+1000000));UNTIL(x.devices[1].port_ready==3);enumerate(1);
            assert(a733_xhci_bind_child(&x,3,2,3,now+1000000));UNTIL(x.devices[2].port_ready==3);enumerate(2);
            assert(a733_xhci_mark_hub(&x,2)&&a733_xhci_hub_configure(&x,2,4,0,0)&&a733_xhci_open_interrupt(&x,2,0x81,1,12,now+1000000));
            UNTIL(x.devices[2].hub_configured&&x.devices[2].endpoints[1].configured);
            assert(!a733_xhci_bind_child(&x,1,1,3,now+1000000)); /* A leaf is not a hub. */
            assert(a733_xhci_detach(&x,1)==1);UNTIL(!x.devices[1].port_ready);
            assert(a733_xhci_bind_child(&x,2,3,3,now+1000000)&&x.devices[1].route==0x32&&x.devices[1].tier==2);
            UNTIL(x.devices[1].port_ready==3);enumerate(4);
            assert(a733_xhci_mark_hub(&x,4)); /* The core admits hubs to tier A733_XHCI_HUB_TIERS-1; the session bounds it. */
            assert((get32(context(x.devices[1].slot))&0xfffff)==0x32);
            unsigned leaf=x.devices[1].slot,hub=x.devices[2].slot,from=command_count;
            assert(a733_xhci_detach(&x,2)==1&&x.devices[1].detach&&a733_xhci_detach(&x,4)==1);
            UNTIL(!x.devices[1].port_ready&&!x.devices[2].port_ready);
            unsigned order[2],k=0;for(unsigned i=from;i<command_count;++i)if(commands[i].kind==10)order[k++]=commands[i].slot;
            assert(k==2&&order[0]==leaf&&order[1]==hub&&x.devices[0].hub_configured&&memory()==DEVICE_MEMORY_DEVICE);
            puts("PASS a second-tier hub detach disables its child first even when the child holds a lower record");return 0;
        }
        if(!strncmp(mode,"address-",8)){
            /* The child detaches while its Address Device command is in flight. */
            assert(a733_xhci_bind_child(&x,3,2,3,now+1000000));UNTIL(x.devices[1].port_ready==3);
            assert(a733_xhci_open(&x,0,0,0,64,now+1000000));
            uint8_t descriptor[18];const uint8_t get[8]={0x80,6,0,1,0,0,18,0},set[8]={0,5,1,0,0,0,0,0};
            control(0,get,descriptor,18);
            unsigned slot=x.devices[1].slot,base=notice_count,from=command_count;
            assert(a733_xhci_setup(&x,0,set,now+1000000));
            for(unsigned i=0;!(x.command_kind==11&&x.devices[1].endpoints[0].pending==2);++i)assert(i<100&&step()!=A733_XHCI_RETAINED);
            assert(a733_xhci_detach(&x,0)==1&&!a733_xhci_device_speed(&x,0));
            UNTIL(!x.devices[1].detach);
            assert(count(11,0,from)==1&&count(15,1,from)==1&&count(10,0,from)==1&&notice_count==base);
            cleared(1,slot);assert(x.devices[0].endpoints[1].pending==2&&status==0x5a&&memory()==DEVICE_MEMORY_DEVICE);
            assert(a733_xhci_bind_child(&x,3,2,3,now+1000000));UNTIL(x.devices[1].port_ready==3);
            enumerate(1);open_bulk(1);bulk_read(1,0x30);
            printf("PASS %s: a detach during Address Device stops EP0, disables the slot, and a new child enumerates\n",mode);return 0;
        }
        for(unsigned round=0;round<2;++round){
            assert(a733_xhci_bind_child(&x,3,2,3,now+1000000));UNTIL(x.devices[1].port_ready==3);
            enumerate(1);open_bulk(1);assert(x.devices[1].endpoints[1].ring!=x.devices[1].endpoints[2].ring);bulk_read(1,0x10+round);
            if(round)break;
            uint8_t held[512];memset(held,0x5a,sizeof(held));hold|=BIT(5);
            assert(a733_xhci_transfer(&x,1,0x81,held,512,now+1000000));for(unsigned i=0;i<4;++i)assert(step()!=A733_XHCI_RETAINED);
            unsigned slot=x.devices[1].slot,hub_slot=x.devices[0].slot,base=notice_count,from=command_count,bells=doorbells;
            assert(a733_xhci_detach(&x,1)==1&&a733_xhci_detach(&x,1)==1&&a733_xhci_abort(&x,1,0x81)==1&&!x.devices[1].endpoints[1].caller);
            /* The old bulk IN completes after removal, before Stop Endpoint.
             * Its caller remains untouched and the hub status IN stays live. */
            const struct a733_xhci_endpoint *old=&x.devices[1].endpoints[1];
            assert(old->pending_trb);
            event(32,old->pending_trb,1,0,old->number,slot);
            UNTIL(!x.devices[1].detach);hold&=~BIT(5);
            assert(count(15,0,from)==3&&count(15,1,from)==1&&count(15,3,from)==1&&count(15,4,from)==1&&count(10,0,from)==1);
            assert(commands[command_count-1].kind==10&&commands[command_count-1].slot==slot);
            cleared(1,slot);assert(notice_count==base&&doorbells==bells);
            assert(x.devices[0].slot==hub_slot&&x.devices[0].hub_configured&&x.devices[0].endpoints[1].pending==2&&status==0x5a);
            for(unsigned k=0;k<512;++k)assert(held[k]==0x5a);
            assert(a733_xhci_detach(&x,1)==1&&memory()==DEVICE_MEMORY_DEVICE);
        }
        unsigned child=x.devices[1].slot,hub_slot=x.devices[0].slot,from=command_count;
        unplug(1);unsigned base=notice_count;UNTIL(notice_count>base);
        assert(notices[base].kind==A733_XHCI_REMOVE&&notices[base].address==3&&!notices[base].result);
        UNTIL(!x.detaching);
        unsigned order[2],n=0;for(unsigned i=from;i<command_count;++i)if(commands[i].kind==10)order[n++]=commands[i].slot;
        assert(n==2&&order[0]==child&&order[1]==hub_slot&&count(15,0,from)==5);
        cleared(1,child);cleared(0,hub_slot);assert(notice_count==base+1&&memory()==DEVICE_MEMORY_DEVICE);
        puts("PASS hub child detach stops its endpoints and disables only its slot; a new child reuses the cleared record; root detach disables child then hub");
        return 0;
    }
    attach(1);enumerate(1);open_bulk(1);bulk_read(1,0x10);
    struct a733_xhci_device *d=&x.devices[0];
    uint64_t rings[3]={d->endpoints[0].ring_pa,d->endpoints[1].ring_pa,d->endpoints[2].ring_pa};
    unsigned slot=d->slot;assert(d->endpoints[1].ring!=d->endpoints[2].ring);
    uint8_t held[512];memset(held,0x5a,sizeof(held));hold=BIT(1);
    assert(a733_xhci_transfer(&x,1,0x81,held,512,now+3000000));
    for(unsigned i=0;i<4;++i)assert(step()!=A733_XHCI_RETAINED);assert(d->endpoints[1].pending==2);
    if(is("halt-abort")||is("halt-cancel")){
        /* The caller gives up while the core resets the endpoint its transfer halted: the reset goes on to its end, an
         * abort has no notice, a cancel reports the transfer's own error, and the host stays live. */
        for(unsigned at=3;at<=4;++at){
            struct a733_xhci_endpoint *e=&d->endpoints[1];uint8_t *ep=context(slot)+64*e->number;
            if(at==4){assert(a733_xhci_transfer(&x,1,0x81,held,512,now+3000000));UNTIL(e->pending==2);}
            set_state(ep,2);put64(ep+8,e->pending_trb|(e->ring[(e->pending_trb-e->ring_pa)/16].control&1));
            unsigned base=notice_count;event(32,e->pending_trb,4,512,e->number,slot);
            UNTIL(e->pending==at);
            assert((is("halt-abort")?a733_xhci_abort(&x,1,0x81):a733_xhci_cancel(&x,1,0x81))==1&&!x.failed);
            UNTIL(!e->pending);assert(!d->recovering&&!e->quiet&&!e->cancel);
            if(is("halt-abort"))assert(notice_count==base);
            else assert(notice_count==base+1&&notices[base].result==2&&!notices[base].bytes);
        }
        puts("PASS a transfer given up during its endpoint's reset ends alone; the host stays live");return 0;
    }
    if(is("transaction-error")||is("error-recover")){
        /* The TD ends with a transaction error and its endpoint halts. The core resets the endpoint, moves its dequeue
         * pointer past the TD and reports the error to that caller only, without a cancel, a deadline or a host
         * failure; the device's other endpoint keeps its ring. */
        struct a733_xhci_endpoint *e=&d->endpoints[1];uint8_t *ep=context(slot)+64*e->number;
        set_state(ep,2);put64(ep+8,e->pending_trb|(e->ring[(e->pending_trb-e->ring_pa)/16].control&1));
        unsigned base=notice_count,from=command_count;event(32,e->pending_trb,4,512,e->number,slot);
        UNTIL(notice_count>base);
        assert(!x.failed&&!e->caller&&notices[base].kind==A733_XHCI_TRANSFER&&notices[base].endpoint==0x81&&
               notices[base].result==2&&!notices[base].bytes&&count(14,e->number,from)==1&&count(16,e->number,from)==1&&
               !count(15,0,from)&&!e->pending);
        if(is("error-recover")){
            uint8_t *ctx=context(slot)+64*e->number;
            assert((get32(ctx)&7)==3&&(get64(ctx+8)&~UINT64_C(15))==e->ring_pa+16*e->index);
            for(unsigned k=0;k<512;++k)assert(held[k]==0x5a);
            /* A transfer that NAKs, then a cancel: Stop Endpoint and Set TR Dequeue, result 3. */
            uint8_t again[512];memset(again,0x5a,sizeof(again));base=notice_count;from=command_count;
            assert(a733_xhci_transfer(&x,1,0x81,again,512,A733_XHCI_NO_DEADLINE));
            UNTIL(e->pending==2);const uint64_t submitted=now;
            while(now<submitted+2*HOLD)assert(step()!=A733_XHCI_RETAINED);
            assert(!x.failed&&e->pending==2&&notice_count==base);
            assert(a733_xhci_cancel(&x,1,0x81)==1);UNTIL(notice_count>base);
            assert(!x.failed&&notices[base].result==3&&!notices[base].bytes&&count(15,e->number,from)==1&&
                   count(16,e->number,from)==1&&!e->pending&&a733_xhci_cancel(&x,1,0x81)==-1);
            for(unsigned k=0;k<512;++k)assert(again[k]==0x5a);
            puts("PASS a transaction error is reset and reported at once; a NAKed transfer ends by its caller's cancel");return 0;
        }
    }
    unsigned base=notice_count,from=command_count,bells=doorbells;uint64_t unplugged=now;
    unplug(!is("no-csc"));
    if(is("no-csc")){
        retained();assert(!count(15,0,from)&&notices[base].kind==A733_XHCI_REMOVE&&notices[base].result==2);
        puts("PASS CCS loss without a connect-status change retains without teardown");return 0;
    }
    UNTIL(notice_count>base);
    assert(notice_count==base+1&&notices[base].kind==A733_XHCI_REMOVE&&notices[base].address==1&&!notices[base].result);
    assert(!a733_xhci_port_connected(&x)&&a733_xhci_detach(&x,1)==1&&a733_xhci_abort(&x,1,0x81)==1);
    assert(!a733_xhci_transfer(&x,1,0x81,held,512,now+1000000)&&!a733_xhci_open(&x,1,0x83,2,512,now+1000000));
    if(is("generation")){
        lost=1;retained();assert(get64(x.dcbaa+8*slot));
        puts("PASS Type-C generation loss during teardown retains the session");return 0;
    }
    if(is("stop-timeout")||is("disable-fail")){
        retained();assert(get64(x.dcbaa+8*slot)==d->device_pa&&!zero(d->endpoints[0].ring,4096));
        if(is("stop-timeout"))assert(now-unplugged>=5000000&&now-unplugged<5100000);
        for(unsigned k=0;k<512;++k)assert(held[k]==0x5a);
        printf("PASS %s retains contexts, rings and the DMA parent\n",mode);return 0;
    }
    UNTIL(!x.detaching);
    assert(count(10,0,from)==1&&commands[command_count-1].kind==10&&commands[command_count-1].slot==slot);
    if(is("stop-race"))assert(count(14,3,from)==1&&count(15,3,from)==1);
    else if(is("transaction-error"))assert(!count(14,3,from)&&!count(15,3,from)); /* Already Stopped by its recovery. */
    else assert(count(15,0,from)==3&&count(15,1,from)==1&&count(15,3,from)==1&&count(15,4,from)==1);
    cleared(0,slot);assert(!x.announced&&notice_count==base+1&&doorbells==bells&&memory()==DEVICE_MEMORY_DEVICE);
    for(unsigned k=0;k<512;++k)assert(held[k]==0x5a);
    if(is("stale-event")){
        event(32,rings[1],1,0,3,slot);retained();
        puts("PASS a transfer event for a disabled slot retains the session");return 0;
    }
    hold=0;attach(2);enumerate(1);open_bulk(1);
    assert(d->slot==slot&&d->endpoints[0].ring_pa==rings[0]&&d->endpoints[1].ring_pa==rings[1]&&d->endpoints[2].ring_pa==rings[2]);
    bulk_read(1,0x20);
    printf("PASS %s: REMOVE, stopped endpoints, Disable Slot, cleared record, second ATTACH and enumeration on the same pages\n",mode);
    return 0;
}
