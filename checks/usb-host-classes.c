/* SPDX-License-Identifier: Apache-2.0 */
/* USB2 host topology and hub power against a ring-level model.
 * The actual USB2 platform, xHCI core, TinyUSB adapter and pinned TinyUSB hub,
 * CDC ACM, MSC, HID and gs_usb classes run unchanged. The controller model reads the
 * core's command and transfer rings and contexts from the DMA parent, resolves
 * each slot through its route string to a modeled USB device tree, and posts
 * events to the event ring the core programmed. No board or USB device is used. */
#include "sunstone_slcan.h"
#include "sunstone_usb_hid.h"
#include "sunstone_usb_service.h"
#include "sunstone_usb_serial.h"
#include "../apps/os/os-services.h"
#include "a733_usb2_native.h"
#include "tusb.h"
#include "ecm.h"
#undef tud_int_handler /* Use the device descriptor template with the host stack. */
#include "device/usbd.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int usb_gpu_init(struct a733_gpu_resource_manager *,const struct a733_gpu_resource_ops *,void *);
#define PMIC_MODEL_PCK_CLIENT 2
#define PMIC_MODEL_NO_MAIN
#define a733_gpu_resources_init usb_gpu_init
#include "a733-pmic.c"
#undef a733_gpu_resources_init
#define PHYS UINT64_C(0x79000000)
#define BIT(n) (UINT32_C(1)<<(n))
#define FAIL(...) do{fprintf(stderr,"line %d: ",__LINE__);fprintf(stderr,__VA_ARGS__);fputc('\n',stderr);abort();}while(0)
static struct pmic_model m;
uint64_t ss_counter_ticks(void){return 24*m.now;}
static struct a733_usb2_native n;
static struct a733_typec role;
static struct a733_twi bus;
static _Alignas(4096) uint8_t dma[A733_XHCI_MEMORY_BYTES];
/* The host's HID class is the generic one: a mounted keyboard's reports are decoded and emitted. */
static unsigned generic_inputs,hid_attached,hid_detached,hid_address_seen;
static void generic_input(void *context,const struct sunstone_hid_event *e)
{(void)context;if(e->type==SUNSTONE_HID_KEY)++generic_inputs;else if(e->type==SUNSTONE_HID_ATTACH){++hid_attached;hid_address_seen=e->address;}else if(e->type==SUNSTONE_HID_DETACH)++hid_detached;}
static uint32_t reg[0x8000/4];
static const char *mode;
static int has(const char *word){return strstr(mode,word)!=NULL;}
/* The fault of storage the host cannot use, until working storage replaces it. */
static unsigned replaced;
static int unfit(const char *fault){return !replaced&&has("unfit-")&&has(fault);}

/* ---- Shared platform composition, as in the USB2 host check ---- */
static int gpu_read(void *v,uintptr_t a,uint32_t *out){*out=*pmic_model_word(v,a);return 1;}
static int gpu_update(void *v,uintptr_t a,uint32_t required,uint32_t set,uint64_t d)
{struct pmic_model *p=v;assert(a==0x070101ac&&set==1&&p->now<d);uint32_t *w=pmic_model_word(p,a);assert((*w&required)==required);*w|=set;return 1;}
static int usb_gpu_init(struct a733_gpu_resource_manager *g,const struct a733_gpu_resource_ops *unused,void *v)
{(void)unused;const struct a733_gpu_resource_ops o={pmic_model_now,gpu_read,gpu_update,pmic_model_gpu_rail};struct pmic_model *model=v;model->pck_client.id=PMIC_MODEL_PCK_CLIENT;
    return a733_gpu_resources_init_clients(g,&o,v,&model->pck_client,1);}
static int current(void *v){(void)v;return !m.worker;}
static int lock(void *v,uint64_t d){struct pmic_model *p=v;if(p->register_held||p->now>=d)return 0;p->register_held=1;return 1;}
static void unlock(void *v){struct pmic_model *p=v;assert(p->register_held);p->register_held=0;}
static void retain(void *v){assert(((struct pmic_model *)v)->register_held);}
static int read_reg(void *v,uintptr_t a,uint32_t *out){assert(m.register_held&&a733_usb2_platform_address(a,0));*out=*pmic_model_word(v,a);return 1;}
static int write_reg(void *v,uintptr_t a,uint32_t value)
{assert(m.register_held&&a733_usb2_platform_address(a,1));uint32_t *p=pmic_model_word(v,a);assert(!((*p^value)&~a733_usb2_platform_mask(a)));
    /* DCTL.CSFTRST clears once the core's clocks have synchronised; the PHY's start is modeled in a733-usb2-host.c. */
    if(a==0x06a0c704)value&=~BIT(30);
    *p=value;return 1;}
static int unused_half(void *v,uintptr_t a,uint16_t *out){(void)v;(void)a;(void)out;assert(0);return 0;}
static int unused_half_write(void *v,uintptr_t a,uint16_t value){(void)v;(void)a;(void)value;assert(0);return 0;}
static int unused_prepare(void *v,uint64_t d){(void)v;(void)d;assert(0);return -1;}
static int unused_vbus(void *v,unsigned on,uint64_t d){(void)v;(void)on;(void)d;assert(0);return -1;}
static int unused_irq(void *v,unsigned *out,uint64_t d){(void)v;(void)out;(void)d;assert(0);return -1;}
static unsigned contract_ma;
static void observe_role(void)
{
    if(!atomic_load(&role.revoked)){
        role.published=(struct a733_typec_token){(uintptr_t)&role,70,71,m.now,1,contract_ma};
        atomic_store(&role.usb2_ma,contract_ma?contract_ma:500u);
        atomic_store(&role.power_until,m.now+A733_TYPEC_FRESH_US);
    }
}
static void setup(void)
{
    pmic_model_setup(&m);
    m.pmic[0x11]=0x11;m.pmic[0x1a]=0xc8;m.pmic[0x23]=8;m.pmic[0x3f]=12;m.pmic[0x33]=13;
    *pmic_model_word(&m,0x02002000)=0xf8636300;*pmic_model_word(&m,0x020020a0)=0xfe106310;
    *pmic_model_word(&m,0x02003908)=0x0b860b86;*pmic_model_word(&m,0x02003988)=0x0b860000;
    *pmic_model_word(&m,0x02002580)=0x83000002;*pmic_model_word(&m,0x02002588)=0x84000001;
    *pmic_model_word(&m,0x020025c0)=1u<<8;*pmic_model_word(&m,0x020025e0)=1u<<28;
    *pmic_model_word(&m,0x020033c0)=0x81000005;*pmic_model_word(&m,0x020033c4)=1u<<16;
    *pmic_model_word(&m,0x02003b28)=0x20000;
    *pmic_model_word(&m,0x07067000)=*pmic_model_word(&m,0x07067008)=8;
    *pmic_model_word(&m,0x07068000)=*pmic_model_word(&m,0x07068008)=8;
    *pmic_model_word(&m,0x06b00010)=0x22418;
    *pmic_model_word(&m,0x06a0c120)=0x3331190a;*pmic_model_word(&m,0x06a0c1a0)=0x3139302a;
    *pmic_model_word(&m,0x06a0c140)=2;*pmic_model_word(&m,0x06a0c144)=1u<<24;*pmic_model_word(&m,0x06a0c14c)=4;
    const struct a733_typec_config tc={.ops={pmic_model_outside,pmic_model_now,current,unused_prepare,current,unused_vbus,unused_irq,0},
        .context=&m,.bus=&bus,.owner=70,.generation=71,
        .source_min_mv=5000,.source_max_mv=5100,.usb2_only=1,.source_ma=has("pd-")?1200:500,.zero_threshold_max_mv=800,.device_id=0x80};
    assert(a733_typec_init(&role,&tc));observe_role();
    struct a733_usb2_platform_config c={.owner=99,.identity=88,
        .pck_client=2,.fabric={0,0x83000002,0x84000001},.fabric_hz={24000000,200000000,200000000},.revision=0x3139302a};
    const struct a733_usb2_platform_ops o={pmic_model_now,current,lock,unlock,retain,read_reg,write_reg,pmic_model_outside,unused_half,unused_half_write};
    n.self=&n;n.initialized=1;
    assert(a733_usb2_platform_init(&n.platform,&c,&o,&m,&m.clocks,&m.rails,&m.provider,&m.gpu,&role));
    for(unsigned i=0;i<10000;++i){
        observe_role();enum a733_usb2_result r=a733_usb2_platform_poll(&n.platform);
        if(r==A733_USB2_READY)return;
        assert(r!=A733_USB2_RETAINED);assert(pmic_model_step(&m)!=A733_PMIC_RETAINED);m.now+=20;
    }
    assert(0);
}

/* ---- DMA and register helpers ---- */
static uint32_t get32(const void *v){const uint8_t *p=v;return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static void put32(void *v,uint32_t x){uint8_t *p=v;for(unsigned i=0;i<4;++i)p[i]=(uint8_t)(x>>(8*i));}
static uint64_t get64(const void *v){return get32(v)|(uint64_t)get32((const uint8_t *)v+4)<<32;}
static void put64(void *v,uint64_t x){put32(v,(uint32_t)x);put32((uint8_t *)v+4,(uint32_t)(x>>32));}
static unsigned le16(const uint8_t *p){return p[0]|(unsigned)p[1]<<8;}
/* Every DMA address the core publishes must lie in its own parent. */
static uint8_t *cpu(uint64_t pa,size_t bytes)
{
    if(pa<PHYS||pa+bytes>PHYS+sizeof(dma))FAIL("DMA address %llx+%zu outside the parent",(unsigned long long)pa,bytes);
    return dma+(pa-PHYS);
}

/* ---- Modeled USB devices ---- */
enum { HUB=1,MSC,HID,ACM,CANDLELIGHT,ECM };
struct dev {
    unsigned kind,speed,present,port,bus_powered,self_reported,max_power,protocol,ports;
    uint8_t fixed[32];
    struct dev *parent,*child[UINT8_MAX+1];
    unsigned status[UINT8_MAX+1],change[UINT8_MAX+1],configured,alternate[4],slot;
    uint8_t setup[8],data[512];unsigned data_len;
    unsigned block_bytes,can_step,can_writes,can_fd,sibling_step,sibling_echo;
    uint8_t can_tx[76],sibling_tx[76];
    uint8_t cbw[31];unsigned echo,status_read,msc_phase,hid_reports,hid_sent;
    uint8_t descriptor[18],config[256];unsigned config_len;
};
enum { MAX_SLOTS=8 };
static struct dev devices[MAX_SLOTS];static unsigned device_count;
static struct dev *root,*can_device;
static const uint8_t hid_report[]={5,1,9,6,0xa1,1,5,7,0x19,0xe0,0x29,0xe7,0x15,0,0x25,1,
 0x75,1,0x95,8,0x81,2,0x95,1,0x75,8,0x81,1,0x95,6,0x75,8,0x15,0,0x25,0x65,
 5,7,0x19,0,0x29,0x65,0x81,0,0xc0};
static void describe(struct dev *d)
{
    uint8_t *c=d->config;unsigned at=0;
#define B(...) do{const uint8_t v_[]={__VA_ARGS__};memcpy(c+at,v_,sizeof(v_));at+=sizeof(v_);}while(0)
    const uint8_t packet0=d->speed==3?64:d->speed==2?8:64;
    const uint8_t base[18]={18,1,0,2,(uint8_t)(d->kind==HUB?9:0),0,(uint8_t)(d->kind==HUB?d->protocol:0),packet0,0x34,0x12,
        (uint8_t)(0x10+d->kind),0x56,0,1,0,0,0,1};
    memcpy(d->descriptor,base,18);
    if(d->kind==HUB&&has("lenovo"))put32(d->descriptor+8,0x103a17ef);
    const uint8_t attributes=d->bus_powered?0x80:0xc0,power=(uint8_t)(d->max_power/2);
    if(d->kind==HUB){
        B(9,2,0,0,1,1,0,attributes,power,9,4,0,0,1,9,0,1,0,7,5,0x81,3,(uint8_t)(d->ports/8+1),0,12);
        if(d->protocol==2)B(9,4,0,1,1,9,0,2,0,7,5,0x81,3,(uint8_t)(d->ports/8+1),0,12);
    }else if(d->kind==ACM){
        B(9,2,0,0,2,1,0,attributes,power,
          8,11,0,2,2,2,0,0, 9,4,0,0,1,2,2,0,0,
          5,0x24,0,0x20,1, 5,0x24,1,0,1, 4,0x24,2,2, 5,0x24,6,0,1,
          7,5,0x81,3,8,0,16, 9,4,1,0,2,10,0,0,0,
          7,5,2,2,64,0,0, 7,5,0x82,2,64,0,0);
    }else if(d->kind==ECM){
        B(9,2,0,0,2,1,0,attributes,power,TUD_CDC_ECM_DESCRIPTOR(0,0,5,0x81,16,2,0x82,32,1514));
    }else if(d->kind==CANDLELIGHT){
        put32(d->descriptor+8,0x23231209);
        unsigned interface=d->port==2;d->can_fd=interface;
        B(9,2,0,0,1+interface,1,0,attributes,power);
        if(interface)B(9,4,0,0,0,0xff,0,0,0);
        B(9,4,interface,0,2,0xff,0xff,0xff,0,7,5,0x81,2,64,0,0,7,5,2,2,64,0,0);
    }else if(d->kind==MSC){
        unsigned packet=d->speed==1?64:512;
        B(9,2,0,0,1,1,0,attributes,power,9,4,0,0,2,8,6,0x50,0,
          7,5,0x81,2,packet&255,packet>>8,0,7,5,2,2,packet&255,packet>>8,0);
    }else if(d->kind==HID){
        unsigned interfaces=has("deep-hid")&&d->parent!=root?9:1;
        B(9,2,0,0,interfaces,1,0,attributes,power);
        if(has("odd-video")&&d->speed==3){
            /* Port 1 omits the Y16 frame or truncates its interval list. */
            unsigned empty=d->port==1&&has("empty");
            d->descriptor[17]=2;
            c[4]=3;
            B(8,11,0,2,14,3,0,0,9,4,0,0,0,14,1,0,0,13,0x24,1,0x10,1,13,0,0,0,0,0,1,1,
              9,4,1,0,1,14,2,0,0,14,0x24,1,1,empty?41:71,0,0x81,0,1,0,0,0,1,0,
              27,0x24,4,1,1,'Y','1','6',' ',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71,16,1,0,0,0,0);
            if(!empty)B(30,0x24,5,1,0,64,0,48,0,0,0x80,7,0,0,0x80,7,0,0,24,0,0,0x40,0x42,15,0,d->port==1?2:1,0x40,0x42,15,0);
            B(7,5,0x81,2,0,2,0);
        }
        for(unsigned i=c[4]-interfaces;i<c[4];++i)
            B(9,4,i,0,1,3,1,1,0,9,0x21,0x11,1,0,1,0x22,sizeof(hid_report),0,7,5,0x81+i,3,8,0,10);
    }
#undef B
    put32(c+2,(get32(c+2)&~0xffffu)|at);d->config_len=at;
}
static struct dev *make(unsigned kind,unsigned speed,struct dev *parent,unsigned port)
{
    assert(device_count<MAX_SLOTS);struct dev *d=&devices[device_count++];
    *d=(struct dev){.kind=kind,.speed=speed,.parent=parent,.port=port,.present=1,.max_power=100,.protocol=1,.ports=4};
    if(parent){assert(!parent->child[port]);parent->child[port]=d;}
    return d;
}
static void finish_devices(void){for(unsigned i=0;i<device_count;++i)describe(&devices[i]);}

/* ---- Controller model state ---- */
struct ep { uint64_t deq;unsigned cycle,state,type,packet,kick; };
static struct dev *slots[MAX_SLOTS+1];static struct ep eps[MAX_SLOTS+1][32];static unsigned slot_used;
static uint64_t command_deq;static unsigned command_cycle,command_kick;
static unsigned event_index,event_cycle=1,events_made;
static unsigned disables[8],disable_count,root_enabled;
static uint8_t *event_ring(void){return cpu(get64(cpu(get64(&reg[0x1030/4]),16)),16*n.core.event_trbs);}
static void event(unsigned type,uint64_t pointer,unsigned code,unsigned remaining,unsigned dci,unsigned slot)
{
    uint64_t erdp=get64(&reg[0x1038/4])&~UINT64_C(15),base=get64(cpu(get64(&reg[0x1030/4]),16));
    unsigned consumed=(unsigned)((erdp-base)/16);
    if((event_index+1)%n.core.event_trbs==consumed)FAIL("event ring full");
    uint8_t *t=event_ring()+16*event_index;
    put64(t,pointer);put32(t+8,(code<<24)|remaining);put32(t+12,(slot<<24)|(dci<<16)|(type<<10)|event_cycle);
    if(++event_index==n.core.event_trbs){event_index=0;event_cycle^=1;}
    ++events_made;
}
/* xHCI 1.2 section 4.19.2: PSCEG is the OR of PORTSC change bits while
 * running. A latched pre-start change generates an event when HCH clears. */
static void port_event(void)
{
    static unsigned previous;
    const unsigned level=!(reg[0x44/4]&1)&&!!(reg[0x440/4]&0xfe0000u);
    if(level&&!previous)event(34,UINT64_C(1)<<24,1,0,0,0);
    previous=level;
}
static uint8_t *output(unsigned slot){return cpu(get64(cpu(get64(&reg[0x70/4])+8*slot,8)),2048);}
static struct dev *resolve(unsigned route,unsigned root_port,unsigned tt_port)
{
    struct dev *d=root;if(root_port!=1||!d||!d->present||!root_enabled)return NULL;
    for(unsigned tier=0;route>>(4*tier);++tier){
        unsigned port=(route>>(4*tier))&15;
        if(port==15&&tt_port>15&&!(route>>(4*(tier+1))))port=tt_port;
        if(!d||d->kind!=HUB||!port||port>d->ports||!(d->status[port]&2))return NULL;
        d=d->child[port];if(!d||!d->present)return NULL;
    }
    return d;
}
/* Some endpoint descriptor of any alternate setting has this DCI, type,
 * packet size and xHCI interval encoding. Configure Endpoint precedes
 * SET_INTERFACE, so the model cannot know the alternate yet. */
static int described(struct dev *d,unsigned dci,unsigned type,unsigned packet,unsigned interval)
{
    for(unsigned at=9;at<d->config_len;at+=d->config[at]){
        const uint8_t *e=d->config+at;if(e[1]!=5)continue;
        unsigned address=e[2],number=(address&15)*2+!!(address&128),kind=e[3]&3,want;
        if(number!=dci||(le16(e+4)&0x7ff)!=packet)continue;
        if(type!=(kind==1?(address&128?5u:1u):kind==3?(address&128?7u:3u):(address&128?6u:2u)))continue;
        if(kind==1)want=d->speed==3?e[6]-1u:e[6]+2u;
        else if(kind==3&&d->speed==3)want=e[6]-1u;
        else if(kind==3){want=3;for(unsigned b=e[6];b>1;b>>=1)++want;}
        else return 1;
        if(want==interval)return 1;
    }
    return 0;
}
static int reachable(const struct dev *d)
{
    for(;d;d=d->parent)if(!d->present||(d->parent&&!(d->parent->status[d->port]&2)))return 0;
    return 1;
}
static unsigned halt_during_stop,ecm_drained;
static void command(const uint8_t *t,uint64_t pointer)
{
    unsigned kind=(get32(t+12)>>10)&63,slot=get32(t+12)>>24,dci=(get32(t+12)>>16)&31,code=1;
    uint64_t parameter=get64(t);
    if(kind==9){
        slot=1;while(slot<=MAX_SLOTS&&(slot_used&BIT(slot)))++slot;
        if(slot>MAX_SLOTS)code=9;else{slot_used|=BIT(slot);memset(eps[slot],0,sizeof(eps[slot]));}
    }else if(!(slot_used&BIT(slot)))FAIL("command %u for disabled slot %u",kind,slot);
    else if(kind==11||kind==12||kind==13){
        const uint8_t *in=cpu(parameter,33*64),*sc=in+64;uint8_t *out=output(slot);
        uint32_t add=get32(in+4);
        if(kind==11){
            unsigned route=get32(sc)&0xfffff,speed=(get32(sc)>>20)&15,mtt=!!(get32(sc)&BIT(25));
            unsigned tt_slot=get32(sc+8)&255,tt_port=(get32(sc+8)>>8)&255;
            struct dev *d=resolve(route,(get32(sc+4)>>16)&255,(get32(sc+8)>>8)&255);
            if(add!=3||!d)FAIL("Address Device route %x reaches no enabled device",route);
            if(speed!=d->speed)FAIL("Address Device speed %u for a speed-%u device",speed,d->speed);
            /* Low/full speed below a high-speed hub uses that hub's TT. */
            unsigned want_slot=0,want_port=0,want_mtt=0;
            if(d->speed<3&&d->parent){want_slot=d->parent->slot;want_port=d->port;want_mtt=d->parent->protocol==2&&d->parent->alternate[0]==1;}
            if(tt_slot!=want_slot||tt_port!=want_port||mtt!=want_mtt)FAIL("TT %u/%u/%u, expected %u/%u/%u",tt_slot,tt_port,mtt,want_slot,want_port,want_mtt);
            memcpy(out,sc,64);memcpy(out+64,in+128,64);
            unsigned bsr=!!(get32(t+12)&BIT(9));
            put32(out+12,((bsr?1u:2u)<<27)|(bsr?0:slot));put32(out+64,(get32(out+64)&~7u)|1);
            slots[slot]=d;d->slot=slot;
            uint64_t ring=get64(in+128+8);eps[slot][1]=(struct ep){.deq=ring&~UINT64_C(15),.cycle=ring&1,.state=1,.type=4};
        }else if(kind==13){
            if(add!=2)FAIL("Evaluate Context add flags %x",add);
            put32(out+64+4,(get32(out+64+4)&0xffff)|(get32(in+128+4)&0xffff0000u));
        }else{
            struct dev *d=slots[slot];
            put32(out,get32(sc));put32(out+4,get32(sc+4));put32(out+8,get32(sc+8));
            put32(out+12,(3u<<27)|(get32(out+12)&255));
            for(unsigned i=2;i<32;++i)if(add&BIT(i)){
                const uint8_t *e=in+64*(i+1);unsigned type=(get32(e+4)>>3)&7,packet=get32(e+4)>>16,cerr=(get32(e+4)>>1)&3;
                unsigned interval=(get32(e)>>16)&255,esit=get32(e+16)>>16;
                if(!described(d,i,type,packet,interval)||(type==5&&(cerr||esit!=packet))||(type!=5&&cerr!=3))
                    FAIL("Configure Endpoint dci %u type %u packet %u interval %u cerr %u esit %u",i,type,packet,interval,cerr,esit);
                memcpy(out+64*i,e,64);put32(out+64*i,(get32(out+64*i)&~7u)|1);
                uint64_t ring=get64(e+8);
                eps[slot][i]=(struct ep){.deq=ring&~UINT64_C(15),.cycle=ring&1,.state=1,.type=type,.packet=packet};
            }
        }
    }else if(kind==14||kind==15){
        struct ep *e=&eps[slot][dci];uint8_t *c=output(slot)+64*dci;
        if(kind==14){if(e->state!=2)code=19;else e->state=3;}
        else if(e->state!=1)code=19;
        else{
            /* Stop on a TD posts Stopped; with no TD, Stopped - Length Invalid. */
            const uint8_t *trb=cpu(e->deq,16);unsigned ready=(get32(trb+12)&1)==e->cycle;
            if(ready&&((e->type==6&&has("gs-usb-halt"))||(e->type==2&&slots[slot]->kind==ACM))){
                /* The transfer fails just ahead of Stop Endpoint. The
                 * serial peer already accepted the first full packet. */
                const unsigned moved=e->type==2?e->packet:0;
                event(32,e->deq,4,(get32(trb+8)&0x1ffff)-moved,dci,slot);
                e->state=2;code=19;++halt_during_stop;
            }else{
                event(32,e->deq,ready?26:27,ready?get32(trb+8)&0x1ffff:0,dci,slot);
                e->state=3;
            }
            e->kick=0;
        }
        put32(c,(get32(c)&~7u)|e->state);put64(c+8,e->deq|e->cycle);
    }else if(kind==10){
        if(disable_count<8)disables[disable_count++]=slot;
        if(slots[slot]&&slots[slot]->slot==slot)slots[slot]->slot=0;
        slots[slot]=NULL;slot_used&=~BIT(slot);memset(eps[slot],0,sizeof(eps[slot]));
    }else if(kind==16){
        uint8_t *c=output(slot)+64*dci;
        assert((get32(c)&7)==3);
        put64(c+8,parameter);
        eps[slot][dci].deq=parameter&~UINT64_C(15);eps[slot][dci].cycle=parameter&1;
    }
    else FAIL("unexpected command %u",kind);
    event(33,pointer,code,0,0,slot);
}
static void commands(void)
{
    if(!command_kick)return;command_kick=0;
    for(unsigned guard=0;guard<64;++guard){
        const uint8_t *t=cpu(command_deq,16);uint32_t control=get32(t+12);
        if((control&1)!=command_cycle)return;
        if(((control>>10)&63)==6){if(control&2)command_cycle^=1;command_deq=get64(t);continue;}
        uint64_t pointer=command_deq;command_deq+=16;command(t,pointer);
    }
}

/* ---- Device behavior ---- */
static void hub_port_power(struct dev *h,unsigned port)
{
    h->status[port]|=256;
    if(h->child[port]&&h->child[port]->present&&!(h->status[port]&1)){h->status[port]|=1;h->change[port]|=1;}
}
static unsigned speed_bits(const struct dev *d){return d->speed==3?1024:d->speed==2?512:0;}
/* Classic candleLight and a three-channel FD adapter. Only FD requests extended limits and sets
 * the data bit timing. Both modes finish with a channel reset. */
enum { CAN_RX_READY=1, CAN_ECHO_HELD, CAN_ECHO_READY };
static unsigned can_fd;
static uint32_t second_echo;
static const uint8_t can_setup[][8]={
    {0x41,0,1,0,0,0,4}, {0xc1,5,1,0,0,0,12}, {0x41,2,0,0,0,0,8},
    {0xc1,4,0,0,0,0,40}, {0xc1,11,0,0,0,0,72}, {0x41,1,0,0,0,0,20},
    {0x41,10,0,0,0,0,20}, {0x41,2,0,0,0,0,8}, {0x41,2,0,0,0,0,8}
};
static unsigned *can_step(struct dev *d)
{
    return d->can_fd && d->can_step>=2 && d->setup[2]==1 ? &d->sibling_step : &d->can_step;
}
static void can_control(struct dev *d)
{
    const uint8_t *p=d->data;
    unsigned *step=can_step(d);
    unsigned request=d->setup[1];
    assert(d->data_len==le16(d->setup+6));
    if(request==0)assert(get32(p)==0xbeef);
    if(request==2)assert(get32(p)==(*step==7)&&get32(p+4)==(*step==7&&d->can_fd?256u:0u));
    if(request==1||request==10){
        uint64_t t1=(uint64_t)get32(p)+get32(p+4),t2=get32(p+8),sjw=get32(p+12),brp=get32(p+16);
        assert(t1&&t1<=16&&t2&&t2<=8&&sjw&&sjw<=4&&sjw<=t2&&brp&&brp<=1024);
        if(request==10)assert(t1<=6&&t2<=2&&brp<=4);
        assert((1+t1+t2)*brp==48000000/(request==10?2000000:500000));
    }
    ++*step;
    if(!d->can_fd&&(*step==4||*step==6))++*step;
}
/* Returns 0 for a STALL handshake. */
static int request(struct dev *d)
{
    const uint8_t *s=d->setup;unsigned value=le16(s+2),index=le16(s+4),length=le16(s+6);
    d->data_len=0;
    if(d->kind==ECM&&s[0]==0x80&&s[1]==6&&value==0x305){
        assert(index==0x409&&length==26);
        d->data_len=26;d->data[0]=26;d->data[1]=3;
        for(unsigned i=0;i<12;++i){d->data[2+2*i]="02aBbC000123"[i];d->data[3+2*i]=0;}
    }else if(s[0]==0x80&&s[1]==6){
        const uint8_t string[]={4,3,9,4};
        const uint8_t *src=(value>>8)==1?d->descriptor:(value>>8)==2?d->config:(value>>8)==3?string:NULL;
        unsigned size=(value>>8)==1?18:(value>>8)==2?d->config_len:4;
        if(!src)return 0;
        d->data_len=length<size?length:size;memcpy(d->data,src,d->data_len);
    }else if(s[0]==0x81&&s[1]==6&&value==0x2200){d->data_len=sizeof(hid_report);memcpy(d->data,hid_report,sizeof(hid_report));}
    else if(s[0]==0x80&&s[1]==0){d->status_read=1;d->data_len=2;d->data[0]=(uint8_t)d->self_reported;d->data[1]=0;}
    else if(d->kind==HUB&&s[0]==0xa0&&s[1]==6){
        unsigned map=d->ports/8+1,total=7+2*map;
        const uint8_t prefix[]={ (uint8_t)total,0x29,(uint8_t)d->ports,0x49,0,10,has("controller-budget")?150:0 };
        d->data_len=length<total?length:total;
        memcpy(d->data,prefix,sizeof(prefix));
        memcpy(d->data+7,d->fixed,map);memset(d->data+7+map,UINT8_MAX,map);
    }else if(d->kind==HUB&&s[0]==0xa0&&s[1]==0){d->data_len=4;memset(d->data,0,4);}
    else if(d->kind==HUB&&s[0]==0xa3&&s[1]==0){
        d->data_len=4;put32(d->data,d->status[index]|(uint32_t)d->change[index]<<16);
    }else if(d->kind==MSC&&s[0]==0xa1&&s[1]==0xfe){d->data_len=1;d->data[0]=unfit("invalid-lun")?16:has("many-luns")?15:0;}
    else if(d->kind==CANDLELIGHT&&(s[0]&0x40)){
        unsigned *step=can_step(d);
        assert(d->configured&&*step<=8);
        uint8_t expected[8];memcpy(expected,can_setup[*step],8);
        if(d->can_fd){expected[4]=1;if(*step>=2)expected[2]=step==&d->sibling_step?1:2;}
        assert(!memcmp(s,expected,8));
        if(s[0]&0x80){
            const uint32_t config[]={d->can_fd?2u<<24:0,2,1},limits[]={d->can_fd?0x500u:0,48000000,1,16,1,8,4,1,1024,1};
            /* Linux gs_usb consumes only the last eight words of BT_CONST_EXT. */
            const uint32_t extended[]={[10]=1,6,1,2,4,1,4,1};
            const uint32_t *reply=s[1]==5?config:s[1]==11?extended:limits;
            for(unsigned i=0;i<length;i+=4)put32(d->data+i,reply[i/4]);
            d->data_len=length;
        }
    }else if(s[0]&0x80)return 0;
    return 1;
}
static void status_stage(struct dev *d)
{
    const uint8_t *s=d->setup;unsigned value=le16(s+2),index=le16(s+4);
    if(d->kind==ECM&&s[0]==0x21){
        assert(d->configured&&d->alternate[1]==1&&s[1]==0x43&&value==14&&!index&&!le16(s+6));
        d->echo=1;
    }else if(d->kind==CANDLELIGHT&&(s[0]&0x40))can_control(d);
    else if(s[0]==0&&s[1]==9)d->configured=value;
    else if(s[0]==1&&s[1]==11){assert(index<4);d->alternate[index]=value;}
    else if(d->kind==HUB&&s[0]==0x23&&s[1]==3&&value==8)hub_port_power(d,index);
    else if(d->kind==HUB&&s[0]==0x23&&s[1]==3&&value==4){
        struct dev *c=d->child[index];
        if(c&&c->present&&(d->status[index]&1)){d->status[index]|=2|speed_bits(c);d->change[index]|=16;}
    }else if(d->kind==HUB&&s[0]==0x23&&s[1]==1&&value>=16&&value<=20)d->change[index]&=~(1u<<(value-16));
}
/* Move past the TD at the dequeue pointer and return its TRB address. */
static uint64_t advance(struct ep *e)
{
    uint64_t pointer=e->deq;
    e->deq+=16;
    const uint8_t *next=cpu(e->deq,16);
    if(((get32(next+12)>>10)&63)==6&&(get32(next+12)&1)==e->cycle){if(get32(next+12)&2)e->cycle^=1;e->deq=get64(next);}
    return pointer;
}
static void complete(unsigned slot,unsigned dci,struct ep *e,const uint8_t *t,unsigned code,unsigned residual)
{
    uint64_t pointer=advance(e);
    if(get32(t+12)&BIT(5)||code!=1)event(32,pointer,code,residual,dci,slot);
}
/* Process available TDs: control and bulk at once, interrupt when data
 * exists, isochronous one per service interval. Returns after the first TD
 * that waits for data. */
static void service(unsigned slot,unsigned dci,uint64_t now)
{
    (void)now;
    struct ep *e=&eps[slot][dci];struct dev *d=slots[slot];
    if(!d||(e->state!=1&&e->state!=3))return;
    if(e->kick&&e->state==3)e->state=1;
    if(e->state!=1)return;
    for(unsigned guard=0;guard<32;++guard){
        const uint8_t *t=cpu(e->deq,16);uint32_t control=get32(t+12);
        if((control&1)!=e->cycle){
            break;
        }
        unsigned type=(control>>10)&63,length=get32(t+8)&0x1ffff;uint8_t *buffer=NULL;
        if(type==6){if(control&2)e->cycle^=1;e->deq=get64(t);continue;}
        if(type!=2&&type!=4&&length)buffer=cpu(get64(t),length);
        if(!reachable(d)){
            /* Transaction error: the ring halts. */
            complete(slot,dci,e,t,4,length);
            e->state=2;uint8_t *c=output(slot)+64*dci;put32(c,(get32(c)&~7u)|2);put64(c+8,e->deq|e->cycle);break;
        }
        if(dci==1){
            if(type==2){memcpy(d->setup,t,8);if(!request(d))FAIL("stalled request %02x %02x",d->setup[0],d->setup[1]);complete(slot,dci,e,t,1,0);}
            else if(type==3&&(control&BIT(16))){unsigned k=d->data_len<length?d->data_len:length;memcpy(buffer,d->data,k);complete(slot,dci,e,t,k<length?13:1,length-k);}
            else if(type==3){memcpy(d->data,buffer,length);d->data_len=length;complete(slot,dci,e,t,1,0);}
            else if(type==4){status_stage(d);complete(slot,dci,e,t,1,0);}
            else FAIL("TRB type %u on EP0",type);
        }else if(d->kind==ECM){
            if(e->type==7&&(d->echo==1||d->echo==6||d->echo==7)){
                assert(length>=8);
                /* Post carrier loss immediately before completing OUT. */
                if(d->echo==6&&!eps[slot][4].kick)break;
                if(d->echo==7)assert(ecm_drained);
                memcpy(buffer,(uint8_t[]){0xa1,0,d->echo!=6,0,0,0,0,0},8);
                ++d->echo;complete(slot,dci,e,t,13,length-8);
            }else if(e->type==2){
                if(d->echo==7){
                    if(length)assert(length==64);
                    else ++ecm_drained;
                }else if(d->echo==2){
                    assert(length==64);memcpy(d->data,buffer,64);d->echo=3;
                }else{assert(d->echo==3&&!length);d->echo=4;eps[slot][5].kick=1;}
                complete(slot,dci,e,t,1,0);
            }else if(e->type==6&&d->echo==4){
                assert(length>64);memcpy(buffer,d->data,64);d->echo=5;
                complete(slot,dci,e,t,13,length-64);
            }else break;
        }else if(d->kind==CANDLELIGHT){
            unsigned bytes=d->can_fd?76:20;
            if(e->type==2){
                const uint8_t tx[16]={0x23,1,0,0,2,0,0,0,0xab,0xcd};
                assert(d->can_step==8&&length==bytes&&get32(buffer)!=UINT32_MAX);
                if(d->can_fd && buffer[9]==1){
                    assert(d->sibling_step==8 && get32(buffer+8)==0x0006010f);
                    memcpy(d->sibling_tx,buffer,bytes);
                    d->sibling_echo=1;
                    complete(slot,dci,e,t,1,0);
                    continue;
                }
                if(d->can_fd){
                    assert(get32(buffer+4)==0x123&&get32(buffer+8)==0x0006020f);
                    for(unsigned i=0;i<64;++i)assert(buffer[12+i]==i);
                }else assert(!memcmp(buffer+4,tx,sizeof(tx)));
                if(++d->can_writes==1){memcpy(d->can_tx,buffer,bytes);d->echo=CAN_RX_READY;}
                else{
                    assert(d->can_writes==2&&get32(buffer)!=get32(d->can_tx));
                    second_echo=get32(buffer);
                }
                complete(slot,dci,e,t,1,0);
            }else{
                const uint8_t rx[76]={255,255,255,255,0x67,0x45,0x23,0x81,
                                      d->can_fd?15:1,d->can_fd?2:0,d->can_fd?14:0,0,0xef,[75]=0x42};
                assert(e->type==6&&length>=bytes);
                /* Channel 1 receives a frame after the START data stage,
                 * before the host gets the status acknowledgement. */
                if(d->sibling_step==7&&d->setup[2]==1&&d->data_len==8&&get32(d->data)==1){
                    memcpy(buffer,rx,bytes);
                    buffer[9]=1;
                    complete(slot,dci,e,t,1,0);
                    continue;
                }
                if(d->sibling_echo){
                    memcpy(buffer,d->sibling_tx,bytes);
                    buffer[10]|=1;
                    d->sibling_echo=0;
                    complete(slot,dci,e,t,1,0);
                    continue;
                }
                if(!d->echo||d->echo==CAN_ECHO_HELD)return;
                memcpy(buffer,d->echo==CAN_RX_READY?rx:d->can_tx,bytes);
                if(d->echo==CAN_ECHO_READY)buffer[10]|=1; /* RX overflow reported with the echo. */
                d->echo=d->echo==CAN_RX_READY?CAN_ECHO_HELD:0;
                complete(slot,dci,e,t,length>bytes?13:1,length-bytes);
            }
        }else if(d->kind==ACM){
            if(e->type==7)break;
            if(e->type==2){
                if(length==128)return; /* The second packet waits for cancellation. */
                assert(!d->echo);
                if(length==7){
                    assert(!memcmp(buffer,"C\rS6\rO\r",7));
                    memset(d->data,'\r',3);d->echo=3;
                }else{
                    unsigned port=d->parent==root?d->port:4;
                    assert(length==8&&!memcmp(buffer,"t00",3)&&buffer[3]=='0'+port&&buffer[7]=='\r');
                    memcpy(d->data,buffer,length);d->echo=length;
                }
                complete(slot,dci,e,t,1,0);
            }else{
                assert(e->type==6&&length>d->echo);
                if(!d->echo)return; /* Keep the IN transfer pending until OUT arrives. */
                memcpy(buffer,d->data,d->echo);
                complete(slot,dci,e,t,13,length-d->echo);d->echo=0;
            }
        }else if(e->type==2||e->type==6){
            if(e->type==2){assert(length==31);memcpy(d->cbw,buffer,31);d->msc_phase=get32(d->cbw+8)?1:2;complete(slot,dci,e,t,1,0);continue;}
            if(d->msc_phase==1){
                unsigned op=d->cbw[15];memset(buffer,0,length);
                unsigned bytes=d->block_bytes?d->block_bytes:512;
                if(op==0x25){buffer[3]=127+d->cbw[13];buffer[6]=bytes>>8;buffer[7]=bytes;}
                else if(op==3){assert((unfit("no-medium")||(has("many-luns")&&d->cbw[13]==1))&&length==18);buffer[0]=0x70;buffer[2]=2;buffer[12]=0x3a;}
                else if(op==0x28){
                    assert(length==bytes*(d->cbw[22]*256u+d->cbw[23]));
                    for(unsigned k=0;k<length;++k)buffer[k]=(uint8_t)(k*17+3+d->cbw[13]+k/bytes);
                }
                d->msc_phase=2;complete(slot,dci,e,t,1,0);
            }else{
                assert(length==13);memset(buffer,0,13);put32(buffer,0x53425355);put32(buffer+4,get32(d->cbw+4));
                if(!d->cbw[15]&&(unfit("no-medium")||(has("many-luns")&&d->cbw[13]==1)))buffer[12]=1;
                d->msc_phase=0;complete(slot,dci,e,t,1,0);
            }
        }else if(e->type==7){
            if(d->kind==HUB){
                unsigned changed=0;
                assert(length==d->ports/8+1);memset(buffer,0,length);
                for(unsigned p=1;p<=d->ports;++p)if(d->change[p]){
                    buffer[p/8]|=(uint8_t)(1u<<(p%8));changed=1;
                }
                if(!changed)break;
                complete(slot,dci,e,t,1,0);
            }else{
                if(d->hid_sent>=d->hid_reports||dci!=2u*d->config[4]+1)break;
                for(unsigned k=0;k<8;++k)buffer[k]=(uint8_t)(d->hid_sent*17+k+1);
                ++d->hid_sent;complete(slot,dci,e,t,length>8?13:1,length-8);
            }
        }else FAIL("endpoint type %u",e->type);
    }
    e->kick=0;
}
static void tick(void)
{
    commands();
    for(unsigned s=1;s<=MAX_SLOTS;++s)if(slot_used&BIT(s))for(unsigned i=1;i<32;++i)
        if(eps[s][i].type&&(eps[s][i].kick||eps[s][i].type==7))service(s,i,m.now);
}

/* ---- Registers ---- */
static int cn(void *v,uint64_t *out){(void)v;*out=m.now;return 1;}
static int live(void *v,uint64_t g,uint64_t d){(void)v;return a733_usb2_platform_live(&n.platform,g,d);}
static uint32_t portsc(void)
{
    uint32_t v=reg[0x440/4]&(BIT(9)|0xfe0000u);
    if(root&&root->present)v|=1;
    if(root_enabled&&root&&root->present)v|=2|((uint32_t)root->speed<<10);
    return v;
}
static int rr(void *v,uint32_t off,uint32_t *out){(void)v;assert(off<0x8000&&!(off&3));*out=off==0x440?portsc():reg[off/4];return 1;}
static int ww(void *v,uint32_t off,uint32_t value)
{
    (void)v;assert(off<0x8000&&!(off&3));
    if(off==0x440){
        assert(!(value&2));
        reg[off/4]=(reg[off/4]&~(value&0xfe0000u)&~BIT(9))|(value&BIT(9));
        port_event();
        if((value&BIT(4))&&root&&root->present){
            root_enabled=1;reg[off/4]|=BIT(21);port_event();
        }
        return 1;
    }
    if(off==0x2000){command_kick=1;return 1;}
    if(off>0x2000&&off<=0x2000+4*MAX_SLOTS){
        unsigned slot=(off-0x2000)/4;assert(slot_used&BIT(slot)&&value&&value<32);struct ep *e=&eps[slot][value];
        e->kick=1;
        return 1;
    }
    reg[off/4]=value;
    if(off==0x40){
        if(value&2)reg[0x40/4]=0;
        reg[0x44/4]=!(reg[0x40/4]&1);
        port_event();
    }
    if(off==0x5c){command_deq=get64(&reg[0x58/4])&~UINT64_C(63);command_cycle=reg[0x58/4]&1;}
    return 1;
}
static int w64(void *v,uint32_t off,uint64_t value){return ww(v,off,(uint32_t)value)&&ww(v,off+4,(uint32_t)(value>>32));}
static int barrier(void *v){(void)v;return 1;}
static int out(void *v,const void *p,size_t z){(void)v;return pmic_model_outside(&m,p,z);}
static unsigned removals,remove_result;
static void notice(void *v,const struct a733_xhci_notice *e){if(e->kind==A733_XHCI_REMOVE){++removals;remove_result=e->result;}a733_usb2_host_notice(v,e);}
static void start_core(void)
{
    struct device_memory_extent e;
    assert(device_memory_pool_init(&n.private_pool,(uintptr_t)dma,PHYS,sizeof(dma),&n.private_record,1));
    assert(device_memory_acquire(&n.private_pool,99,sizeof(dma),&n.memory,&e));
    const struct a733_xhci_ops ops={cn,current,live,rr,ww,w64,barrier,out,notice};
    reg[0]=0x01100040;reg[1]=(1u<<24)|(1u<<8)|MAX_SLOTS;reg[4]=(0x20u<<16)|1|4|8;reg[5]=0x2000;reg[6]=0x1000;
    reg[0x80/4]=0x02000002;reg[0x84/4]=0x20425355;reg[0x88/4]=0x101;reg[0x44/4]=1;reg[0x48/4]=1;
    n.core_started=1;assert(a733_xhci_init(&n.core,&ops,&n,&n.private_pool,n.memory,71,4000000));
    assert(a733_usb2_host_bind(&n));n.stack_started=1;a733_usb2_set_input(&n,generic_input,NULL);
}
static int poll(void){m.now+=100;observe_role();tick();return a733_usb2_host_poll(&n);}
static enum device_memory_state parent_state(void)
{enum device_memory_state s;struct device_memory_extent e;assert(device_memory_describe(&n.private_pool,n.memory,&e,&s));return s;}
static void until_mounted(void)
{
    for(unsigned i=0;i<60000&&!n.mounted&&!n.failed;++i)poll();
    if(!n.mounted||n.failed)FAIL("not mounted: failed %u kind %u now %llu",n.failed,a733_usb2_device_kind(&n),(unsigned long long)m.now);
}
static void retained(void)
{
    for(unsigned i=0;i<60000&&!n.failed;++i)poll();
    if(!n.failed||!n.core.failed||parent_state()!=DEVICE_MEMORY_RETAINED)FAIL("session not retained");
}
/* A device the host cannot use ends only its own enumeration: the host stays up and the other devices go on (enumerating in
 * a733_xhci_tinyusb.c). Poll long enough for any refusal the case holds to have happened. */
static void given_up(void)
{
    for(unsigned i=0;i<60000;++i){if(n.failed)FAIL("the host failed");poll();}
}
static void attach_root(void){root->present=1;reg[0x440/4]|=BIT(17);port_event();}
static void unplug_root(void){root->present=0;root_enabled=0;reg[0x440/4]|=BIT(17);port_event();}
static void read_lun(unsigned lun)
{
    uint8_t sector[512];memset(sector,0x5a,sizeof(sector));
    struct a733_usb2_unit u;
    assert(a733_usb2_unit(&n,lun?lun-1:0,&u)&&u.lun==lun&&u.blocks==128+lun&&u.block_bytes==512);
    assert(a733_usb2_read_blocks(&n,u.id,7,1,sizeof(sector),m.now+2000000));
    for(unsigned i=0;i<20000&&!n.read_complete&&!n.failed;++i)poll();
    if(n.failed||a733_usb2_read_result(&n,sector,sizeof(sector))!=1)FAIL("sector read failed");
    for(unsigned k=0;k<512;++k)assert(sector[k]==(uint8_t)(k*17+3+lun));
}
static void read_sector(void){read_lun(0);}
/* The class re-arms the interrupt endpoint itself, so the model grants a report, the endpoint carries it, and the host takes it
 * and arms the next request without a failure. (What the decoder makes of a report is checked in usb-hid-ledger.) */
static void hid_reports(struct dev *d,unsigned speed)
{
    assert(hid_attached==1&&a733_xhci_device_speed(&n.core,hid_address_seen)==speed);
    for(unsigned k=0;k<4;++k){
        ++d->hid_reports;
        for(unsigned i=0;i<20000&&d->hid_sent<=k&&!n.failed;++i)poll();
        for(unsigned i=0;i<100&&!n.failed;++i)poll();
        if(n.failed||d->hid_sent!=k+1)FAIL("report %u not carried",k);
    }
}
/* The route string and TT fields the core published for each slot. */
static void slot_fields(const struct dev *d,unsigned route,unsigned tt_slot,unsigned tt_port)
{
    assert(d->slot);const uint8_t *o=output(d->slot);
    if((get32(o)&0xfffff)!=route||(get32(o+8)&255)!=tt_slot||((get32(o+8)>>8)&255)!=tt_port)
        FAIL("slot %u route %x TT %u/%u",d->slot,get32(o)&0xfffff,get32(o+8)&255,(get32(o+8)>>8)&255);
}
static void unplug_child(struct dev *h,unsigned port)
{
    struct dev *c=h->child[port];c->present=0;
    h->status[port]&=~(1u|2u|512u|1024u);h->change[port]|=1;
}
static void replug_child(struct dev *h,unsigned port)
{
    struct dev *c=h->child[port];c->present=1;c->configured=0;
    if(h->status[port]&256){h->status[port]|=1;h->change[port]|=1;}
}

/* The application uses the open USB service without camera or input queues. */
int os_application_live(void){return 1;}
int os_stop_requested(void){return 0;}
int os_service_open(enum os_service s){assert(s==OS_SERVICE_USB_HOST);return 1;}
int os_service_started(enum os_service s){return s==OS_SERVICE_USB_HOST;}
int os_service_failed(enum os_service s){(void)s;return 0;}
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{assert(has("gs-usb")&&access==(SS_MEMORY_READ|SS_MEMORY_WRITE));*base=calloc(1,bytes);return *base?SS_MEMORY_OK:-1;}
int os_memory_held_release(void *base){free(base);return SS_MEMORY_OK;}
static void released(void *context,unsigned device,uint64_t token)
{(void)context;assert(device==OS_USB_SERIAL);os_usb_serial_native_release(token);}
static void serial_step(void)
{
    assert(poll()>=0&&!n.failed);os_usb_service_dispatch();os_usb_serial_native_poll();
}
static void serial_tree(uint64_t attached[4])
{
    struct ss_usb_serial_identity id;
    uint64_t after=0;
    for(unsigned i=0;i<60000;++i){
        serial_step();
        if(ss_usb_serial_next(after,&id)!=1)continue;
        unsigned port=id.hub_ports[0];
        assert(port>=1&&port<=4&&id.hub_ports[1]==(port==4)&&!id.hub_ports[2]);
        struct dev *hub=port==4?root->child[4]:root;
        struct dev *leaf=hub->child[port==4?1:port];
        slot_fields(leaf,port==4?0x14:port,hub->slot,leaf->port);
        assert(hub->configured&&hub->status_read&&leaf->configured);
        assert(!attached[port-1]||attached[port-1]==id.attachment);
        attached[port-1]=after=id.attachment;
        if(attached[0]&&attached[1]&&attached[2]&&attached[3])return;
    }
    FAIL("four serial devices did not attach");
}
static struct ss_slcan ports[4];
static unsigned sequence;
static void slcan_open(const uint64_t attached[4],unsigned first)
{
    const struct ss_can_config config={.bitrate=500000};
    for(unsigned i=first;i<4;++i)assert(ss_slcan_open(&ports[i],attached[i],&config,++sequence)==1);
    os_usb_service_dispatch();
    unsigned pending=BIT(4)-BIT(first);
    for(unsigned i=0;i<60000&&pending;++i){
        serial_step();
        struct ss_usb_serial_buffer b;
        if(ss_usb_serial_acquire(&b)!=1)continue;
        unsigned p=first;
        while(p<4&&attached[p]!=b.attachment)++p;
        assert(p<4&&(pending&BIT(p))&&ss_slcan_result(&ports[p])==1);
        struct ss_can_frame frame;
        size_t offset=0;
        for(unsigned j=0;j<3;++j)assert(ss_slcan_read(ports,4,&b,&offset,&frame)==2);
        assert(offset==b.bytes&&ss_usb_serial_release(b.token)==1);
        pending&=~BIT(p);
    }
    assert(!pending);
}
static void echoes(const uint64_t attached[4],int remove_hub)
{
    const unsigned count=remove_hub?3:4,base=sequence;
    for(unsigned i=0;i<count;++i){
        struct ss_can_frame frame={.id=i+1,.length=1,.data={base+i}};
        assert(ss_slcan_write(&ports[i],&frame,++sequence)==1);
    }
    os_usb_service_dispatch();
    if(remove_hub)unplug_child(root,4);
    unsigned seen=0;
    for(unsigned i=0;i<60000&&seen!=BIT(count)-1;++i){
        serial_step();
        struct ss_usb_serial_buffer b;
        if(ss_usb_serial_acquire(&b)!=1)continue;
        struct ss_can_frame frame;
        size_t offset=0;
        assert(ss_slcan_read(ports,4,&b,&offset,&frame)==1&&offset==b.bytes);
        unsigned port=frame.id;
        assert(!frame.flags&&frame.length==1&&frame.data[0]==base+port-1);
        assert(port>=1&&port<=count&&attached[port-1]==b.attachment);
        assert(!(seen&BIT(port-1)));seen|=BIT(port-1);
        struct dev *leaf=port==4?root->child[4]->child[1]:root->child[port];
        assert(eps[leaf->slot][3].type==7&&eps[leaf->slot][4].type==2&&eps[leaf->slot][5].type==6);
        assert(ss_usb_serial_release(b.token)==1);
    }
    assert(seen==BIT(count)-1);
    /* Completion won the race with cancellation. Collect the write once. */
    assert(ss_usb_serial_write_cancel(ports[0].sequence)==1);
    for(unsigned i=0;i<count;++i)assert(ss_slcan_result(&ports[i])==1);
    assert(ss_slcan_result(ports)==-1);
}
static void serial_cancel(struct dev *leaf,uint64_t attachment)
{
    uint8_t packet[128]={0};
    assert(ss_usb_serial_write_to(attachment,++sequence,packet,sizeof packet)==1);
    os_usb_service_dispatch();
    assert(ss_usb_serial_write_cancel(sequence)==1);
    os_usb_service_dispatch();
    for(unsigned i=0;i<1000&&n.core.command_kind!=15;++i)serial_step();
    assert(n.core.command_kind==15);
    /* Complete IN while Stop Endpoint is outstanding for OUT. The class
     * immediately asks to receive again on this same device. */
    leaf->data[0]=42;leaf->echo=1;
    service(leaf->slot,5,m.now);
    assert(!leaf->echo);
    struct ss_usb_serial_buffer b;
    int received=0,result=0;
    size_t actual=0;
    for(unsigned i=0;i<1000&&(!received||!result);++i){
        serial_step();
        if(!received)received=ss_usb_serial_acquire(&b);
        if(!result)result=ss_usb_serial_write_result(sequence,&actual);
    }
    assert(received==1&&b.attachment==attachment&&b.bytes==1&&b.data[0]==42);
    assert(halt_during_stop==1&&result==2&&actual==64&&ss_usb_serial_release(b.token)==1);
}
static void can_poll(void)
{
    assert(poll()>=0&&!n.failed);os_usb_service_dispatch();
}
static void can_session(void)
{
    can_fd=has("gs-usb-fd");
    if(can_fd){
        root=make(HUB,3,NULL,0);root->self_reported=1;
        make(CANDLELIGHT,1,root,1);
        can_device=make(CANDLELIGHT,1,root,2);
    }else{can_device=root=make(CANDLELIGHT,1,NULL,0);root->bus_powered=1;}
    os_usb_service_init(NULL,NULL);assert(a733_usb2_transport_init(&n));
    finish_devices();start_core();attach_root();
    struct ss_usb_can_adapter adapter={0};
    unsigned found=0;
    for(unsigned i=0;i<60000;++i){
        can_poll();
        if(ss_usb_can_next(adapter.attachment,&adapter)==1&&++found==1+can_fd)break;
    }
    assert(found==1+can_fd&&adapter.interface_number==can_fd);
    struct ss_usb_can_adapter peer={0};
    if(can_fd){
        assert(ss_usb_can_next(0,&peer)==1&&peer.attachment!=adapter.attachment);
        /* A borrowed page keeps the old record alive across reuse of
         * both the TinyUSB address and the controller's slot ID. */
        uint8_t *page;unsigned capacity;uint64_t token;
        struct ss_usb_can_adapter old=adapter;
        assert(a733_xhci_dma_acquire(&n.core,old.address,0x81,&page,&capacity,&token)==1);
        unsigned slot=can_device->slot;
        uint8_t *previous=output(slot);
        unplug_child(root,2);
        for(unsigned i=0;i<30000&&can_device->slot;++i)can_poll();
        assert(!can_device->slot);
        replug_child(root,2);
        for(unsigned i=0;i<60000&&ss_usb_can_next(old.attachment,&adapter)!=1;++i)can_poll();
        assert(adapter.attachment>old.attachment&&adapter.address==old.address);
        assert(can_device->slot==slot&&output(slot)!=previous);
        uint8_t *current=output(slot);
        assert(a733_xhci_dma_release(&n.core,old.address,0x81,token)==1);
        for(unsigned i=0;i<30000&&get32(previous+12);++i)can_poll();
        assert(!get32(previous+12)&&output(slot)==current);
    }
    uint64_t id=adapter.attachment;
    struct ss_usb_can_config config={.attachment=adapter.attachment,
        .bus={.bitrate=500000,.data_bitrate=can_fd?2000000:0},.rx_frames=32,.tx_frames=4};
    int result=0;
    if(can_fd){
        config.channel=3;
        for(unsigned i=0;i<20000&&!result;++i){can_poll();result=ss_usb_can_open(&config);}
        assert(result==-1&&can_device->can_step==2&&ss_usb_can_channels(id)==3);
        for(unsigned i=0;i<20000&&!(result=ss_usb_can_close(id,config.channel));++i)can_poll();
        assert(result==1);
        config.channel=2;can_device->sibling_step=2;result=0;
    }
    struct ss_usb_can_config classic={.attachment=peer.attachment,.bus={.bitrate=500000},
                                      .rx_frames=2,.tx_frames=1};
    struct ss_usb_can_config sibling=config;
    sibling.channel=1;
    int sibling_ready=!can_fd,ready=!can_fd;
    for(unsigned i=0;i<60000&&(!result||!ready||!sibling_ready);++i){
        can_poll();
        result=ss_usb_can_open(&config);
        if(can_fd){
            ready=ss_usb_can_open(&classic);
            /* Open channel 1 once channel 2 has armed bulk IN (0x81). */
            if(eps[can_device->slot][3].kick||can_device->sibling_step>2)
                sibling_ready=ss_usb_can_open(&sibling);
        }
    }
    assert(ready==1&&sibling_ready==1);
    assert(result==1&&can_device->can_step==8);

    struct ss_can_frame rx,tx={.id=0x123,.length=2,.data={0xab,0xcd}};
    if(can_fd){
        assert(ss_usb_can_read(id,1,&rx)==1&&rx.sequence==0&&rx.id==0x1234567&&rx.length==64&&rx.data[63]==0x42);
        assert(!ss_usb_can_read(id,2,&rx));
        assert(ss_usb_can_write(peer.attachment,0,&tx,UINT64_MAX)==1);
        tx.flags=SS_CAN_FD|SS_CAN_BRS;tx.length=64;
        for(unsigned i=0;i<64;++i)tx.data[i]=i;
    }
    assert(ss_usb_can_write(id,config.channel,&tx,m.now)==SS_CAN_EXPIRED&&ss_usb_can_write_result(id,config.channel)==-1);
    assert(ss_usb_can_write(id,config.channel,&tx,m.now+1000000)==1);
    if(can_fd)assert(ss_usb_can_write(id,1,&tx,UINT64_MAX)==1);
    /* Both commands expire in the queue behind the first write. */
    struct ss_can_frame stale={.id=0x777};
    assert(ss_usb_can_write(id,config.channel,&stale,m.now+1)==1);
    assert(ss_usb_can_write(id,config.channel,&stale,m.now+1)==1);
    /* The adapter sends a received frame after accepting OUT. Withhold the
     * matching echo until the application has consumed that frame. */
    result=0;
    for(unsigned i=0;i<20000&&!result;++i){can_poll();result=ss_usb_can_read(id,config.channel,&rx);}
    assert(result==1&&rx.id==0x1234567&&rx.data[0]==0xef);
    assert(rx.source==SS_CAN_USB_RX && rx.ticks==ss_counter_ticks() && !rx.sequence && !rx.dropped);
    if(can_fd)assert(rx.flags==(SS_CAN_EXTENDED|SS_CAN_FD|SS_CAN_BRS|SS_CAN_ESI)&&rx.length==64&&rx.data[63]==0x42);
    else assert(rx.flags==SS_CAN_EXTENDED&&rx.length==1);
    assert(can_device->echo==CAN_ECHO_HELD&&ss_usb_can_write_result(id,config.channel)==0);
    if(can_fd){
        /* The channels share an echo number. Only channel 1 received its
         * echo and overflow indication. Stop it with channel 2 still busy. */
        result=0;
        for(unsigned i=0;i<20000&&!result;++i){can_poll();result=ss_usb_can_write_result(id,1);}
        assert(result==1&&get32(can_device->can_tx)==get32(can_device->sibling_tx));
        assert(ss_usb_can_read(id,1,&rx)==1&&rx.flags==(SS_CAN_ERROR|SS_CAN_OVERFLOW));
        assert(!ss_usb_can_read(id,2,&rx)&&!ss_usb_can_write_result(id,2));
        for(unsigned i=0;i<20000&&!(result=ss_usb_can_close(id,1));++i)can_poll();
        assert(result==1&&can_device->sibling_step==9&&ss_usb_can_read(id,1,&rx)==-1);
        for(unsigned i=0;i<20000&&!ss_usb_can_read(peer.attachment,0,&rx);++i)can_poll();
        assert(rx.length==1&&root->child[1]->echo==CAN_ECHO_HELD);
        root->child[1]->echo=CAN_ECHO_READY;
        result=0;
        for(unsigned i=0;i<20000&&!result;++i){can_poll();result=ss_usb_can_write_result(peer.attachment,0);}
        assert(result==1&&ss_usb_can_write_result(id,config.channel)==0);
        unplug_child(root,1);
        for(unsigned i=0;i<30000&&root->child[1]->slot;++i)can_poll();
        assert(!root->child[1]->slot&&ss_usb_can_close(peer.attachment,0)==1);
        assert(ss_usb_can_next(0,&adapter)==1&&adapter.attachment==id);
    }
    /* The second write reaches USB before the first echo. Return echoes
     * in reverse order and verify that results still follow submission. */
    assert(ss_usb_can_write(id,config.channel,&tx,UINT64_MAX)==1&&ss_usb_can_write(id,config.channel,&tx,UINT64_MAX)==0);
    for(unsigned i=0;i<20000&&can_device->can_writes<2;++i)can_poll();
    assert(can_device->can_writes==2);
    uint32_t first=get32(can_device->can_tx);
    put32(can_device->can_tx,second_echo);can_device->echo=CAN_ECHO_READY;
    for(unsigned i=0;i<20000&&!ss_usb_can_read(id,config.channel,&rx);++i)can_poll();
    assert(rx.flags==(SS_CAN_ERROR|SS_CAN_OVERFLOW)&&ss_usb_can_write_result(id,config.channel)==0);
    assert(rx.sequence==1 && rx.controller_overflow && !rx.dropped);
    put32(can_device->can_tx,first);
    /* Fill the FD receive queue before the echo reports overflow.
     * No later bus traffic can carry the warning. */
    unsigned burst=can_fd?config.rx_frames:0;
    for(unsigned j=0;j<burst+(can_fd?2:0);++j){
        can_device->echo=CAN_RX_READY;
        for(unsigned i=0;i<20000&&can_device->echo==CAN_RX_READY;++i)can_poll();
        assert(can_device->echo==CAN_ECHO_HELD);
    }
    can_device->echo=CAN_ECHO_READY;result=0;
    for(unsigned i=0;i<20000&&!result;++i){can_poll();result=ss_usb_can_write_result(id,config.channel);}
    assert(result==1&&!can_device->echo);
    assert(ss_usb_can_write_result(id,config.channel)==SS_CAN_EXPIRED);
    assert(ss_usb_can_write_result(id,config.channel)==SS_CAN_EXPIRED);
    assert(ss_usb_can_write_result(id,config.channel)==1&&ss_usb_can_write_result(id,config.channel)==-1);
    for(unsigned j=0;j<burst;++j){
        assert(ss_usb_can_read(id,config.channel,&rx)==1&&rx.length==64&&!(rx.flags&SS_CAN_OVERFLOW));
        assert(rx.sequence==2+j && rx.ticks<ss_counter_ticks() && !rx.dropped && !rx.controller_overflow);
    }
    assert(ss_usb_can_read(id,config.channel,&rx)==1);
    assert(rx.flags==(SS_CAN_ERROR|SS_CAN_OVERFLOW)&&!rx.length&&ss_usb_can_read(id,config.channel,&rx)==0);
    assert(rx.sequence==2+burst && rx.controller_overflow);
    assert(rx.source==(can_fd?SS_CAN_USB_GAP:SS_CAN_USB_RX) && rx.dropped==(can_fd?3u:0u));
    if (!has("unplug")) {
        /* Finish just after posting another frame. Do not submit it, and wait
         * for the pending IN to drain and the adapter to acknowledge RESET. */
        assert(ss_usb_can_write(id,config.channel,&tx,UINT64_MAX)==1);
        os_usb_service_retire();os_usb_service_dispatch();
        assert(!os_usb_service_idle());
        for(unsigned i=0;i<20000&&!os_usb_service_idle();++i)can_poll();
        assert(os_usb_service_idle()&&can_device->can_step==9&&!can_device->echo);
        assert(halt_during_stop==(unsigned)has("gs-usb-halt"));
    }
    unplug_root();
    for(unsigned i=0;i<30000&&root->slot;++i)can_poll();
    assert(!root->slot&&ss_usb_can_read(id,config.channel,&rx)==-1&&ss_usb_can_close(id,config.channel)==1);
    if(has("unplug"))assert(!ss_usb_can_next(0,&adapter)&&ss_usb_can_open(&config)==-1);
}
int main(int argc,char **argv)
{
    mode=argc>1?argv[1]:"nested-msc";
    setup();
    n.hub_tiers=(has("nested")&&!has("refused"))||has("third-tier")?2:1;
    n.bus_powered_hubs=has("bus-")&&!has("bus-refused");
    if(has("cdc-ecm")){
        root=make(ECM,1,NULL,0);root->bus_powered=1;
        os_usb_service_init(NULL,NULL);assert(a733_usb2_transport_init(&n));
        finish_devices();start_core();attach_root();
        until_mounted();
        struct a733_usb2_device_report report;
        assert(a733_usb2_device_report(&n,0,&report));
        uint8_t address=report.address;
        uint64_t attachment=usb_ecm_attachment(address);
        struct sunstone_usb_transport *usb=a733_usb2_transport(&n);
        assert(attachment&&!root->alternate[1]&&usb_ecm_start(usb,attachment));
        struct net_dev *dev=NULL;
        const uint8_t *frame=NULL;
        size_t bytes=0;
        uint8_t packet[64]={0xff,0xff,0xff,0xff,0xff,0xff,2,0xab,0xbc,0,1,0x23,8,6,[63]=42};
        for(unsigned i=0;i<60000&&!dev;++i){
            assert(poll()>=0&&!n.failed&&usb_ecm_poll(&dev,&frame,&bytes)>=0);
        }
        assert(dev&&dev->mtu==1500&&!memcmp(dev->mac,packet+6,6));
        /* The link-down interrupt beats a successful bulk OUT completion.
         * The adapter must also consume the terminating zero-length packet. */
        memcpy(dev->ops->tx_reserve(dev->ctx,64),packet,64);
        dev->ops->tx_commit(dev->ctx,64,0);dev->ops->tx_flush(dev->ctx);
        assert(!dev->ops->tx_room(dev->ctx));
        root->echo=6;
        int lost=0,up=0;
        for(unsigned i=0;i<30000&&!(lost&&up);++i){
            assert(poll()>=0);
            up=usb_ecm_poll(&dev,&frame,&bytes);
            assert(up>=0&&!bytes);
            if(!up)lost=1;
        }
        assert(lost&&up&&root->echo==8&&ecm_drained==1);
        root->echo=2;packet[63]++;
        memcpy(dev->ops->tx_reserve(dev->ctx,64),packet,64);
        dev->ops->tx_commit(dev->ctx,64,0);dev->ops->tx_flush(dev->ctx);
        for(unsigned i=0;i<30000&&!bytes;++i)
            assert(poll()>=0&&usb_ecm_poll(&dev,&frame,&bytes)==1);
        assert(bytes==64&&!memcmp(frame,packet,64)&&root->echo==5&&dev->ops->tx_room(dev->ctx));
        assert(usb_ecm_poll(&dev,&frame,&bytes)==1&&!bytes);
        assert(!usb_ecm_stop());
        for(unsigned i=0;i<30000&&!usb_ecm_stop();++i)assert(poll()>=0);
        assert(usb_ecm_stop()&&!usb_ecm_attachment(address)&&!usb_ecm_start(usb,attachment));
        unplug_root();
        for(unsigned i=0;i<30000&&root->slot;++i)assert(poll()>=0);
        assert(!root->slot);
        root->alternate[1]=root->echo=root->configured=0;
        attach_root();until_mounted();
        assert(a733_usb2_device_report(&n,0,&report)&&report.address==address);
        uint64_t next=usb_ecm_attachment(address);
        assert(next&&next!=attachment&&!usb_ecm_start(usb,attachment)&&!root->alternate[1]);
        assert(usb_ecm_start(usb,next));
        for(unsigned i=0;i<30000&&!root->echo;++i){
            assert(poll()>=0&&usb_ecm_poll(&dev,&frame,&bytes)>=0);
        }
        assert(root->echo);
        unplug_root();
        for(unsigned i=0;i<30000&&root->slot;++i)assert(poll()>=0);
        assert(!root->slot&&usb_ecm_poll(&dev,&frame,&bytes)<0&&usb_ecm_stop());
        puts("PASS CDC ECM MAC, carrier, full packet with ZLP, echo, link loss, stop, restart refusal and same-address replacement");
        return 0;
    }
    if(has("gs-usb")){
        can_session();
        printf("PASS candleLight %s, extended receive, transmit completion on device echo and detach\n",
               can_fd?"CAN FD at 500 kbit/s and 2 Mbit/s with BRS":"classic CAN at 500 kbit/s");
        return 0;
    }
    if(has("odd-")){
        /* The OS's host: a hub with a device the host cannot use on port 1 and a keyboard on port 3. Whatever is wrong
         * with the first, the host gives it up and the keyboard works, also when another device replaces the first. */
        root=make(HUB,3,NULL,0);root->self_reported=1;
        unsigned speed=has("odd-video")?3:2;
        struct dev *odd=make(HID,speed,root,1),*keyboard=make(HID,speed,root,3);
        finish_devices();
        if(has("odd-value"))odd->config[5]=2;
        else if(has("odd-class"))odd->config[14]=0x11;
        else if(has("odd-stall"))odd->config_len=0;
        else if(!has("odd-video"))FAIL("unknown case");
        start_core();attach_root();
        keyboard->hid_reports=3; /* The first holds usage 3, an error code, and no key. */
        for(unsigned i=0;i<200000&&!generic_inputs&&!n.failed;++i)poll();
        if(n.failed||!generic_inputs||!keyboard->configured||odd->configured)
            FAIL("failed %u line %u core %u inputs %u keyboard %u odd %u",n.failed,n.lost_line,n.core.fault_line,generic_inputs,keyboard->configured,odd->configured);
        unplug_child(root,1);
        for(unsigned i=0;i<20000&&!n.failed;++i)poll();
        odd->speed=2;describe(odd);replug_child(root,1);
        for(unsigned i=0;i<60000&&!odd->configured&&!n.failed;++i)poll();
        if(n.failed||!odd->configured)FAIL("the replacement did not enumerate");
        puts("PASS a device the host cannot use leaves the keyboard beside it working, and its port too");
        return 0;
    }
    if(has("two-disks")){
        root=make(HUB,3,NULL,0);root->self_reported=1;
        struct dev *small=make(MSC,3,root,1),*large=make(MSC,3,root,2);
        large->block_bytes=4096;
        finish_devices();start_core();attach_root();
        struct a733_usb2_unit a,b;
        for(unsigned i=0;i<60000&&!n.failed&&!a733_usb2_unit(&n,1,&b);++i)poll();
        assert(a733_usb2_unit(&n,0,&a)&&a733_usb2_unit(&n,1,&b));
        assert(n.msc_mounted==2&&a.block_bytes==512&&b.block_bytes==4096&&a.id!=b.id);
        uint8_t data[4096];
        assert(!a733_usb2_read_blocks(&n,a.id,121,8,sizeof(data),m.now+2000000));
        assert(!a733_usb2_read_blocks(&n,b.id,0,2,8192,m.now+2000000));
        assert(a733_usb2_read_blocks(&n,a.id,120,8,sizeof(data),m.now+2000000));
        for(unsigned i=0;i<20000&&!n.read_complete&&!n.failed;++i)poll();
        assert(a733_usb2_read_result(&n,data,sizeof(data))==1&&small->cbw[20]==120);
        for(unsigned k=0;k<sizeof(data);++k)assert(data[k]==(uint8_t)(k*17+3+k/512));
        unplug_child(root,1);
        for(unsigned i=0;i<30000&&small->slot&&!n.failed;++i)poll();
        assert(!small->slot&&n.msc_mounted==1&&a733_usb2_read_blocks(&n,b.id,127,1,sizeof(data),m.now+2000000));
        for(unsigned i=0;i<20000&&!n.read_complete&&!n.failed;++i)poll();
        assert(a733_usb2_read_result(&n,data,sizeof(data))==1&&large->cbw[20]==127);
        for(unsigned k=0;k<sizeof(data);++k)assert(data[k]==(uint8_t)(k*17+3));
        replug_child(root,1);
        for(unsigned i=0;i<60000&&!n.failed&&!a733_usb2_unit(&n,1,&b);++i)poll();
        assert(a733_usb2_unit(&n,1,&b)&&!a733_usb2_read_blocks(&n,a.id,0,1,512,m.now+2000000));
        puts("PASS two disks, eight-block READ10, 4 KiB sibling after unplug and stale ID rejection");return 0;
    }
    if(has("unfit-")){
        /* Storage with more units than BOT 1.0 section 3.2 allows, or a card reader with no card: the host does not mount it.
         * The keyboard beside it works, and so does storage that replaces it on the port. */
        root=make(HUB,3,NULL,0);root->self_reported=1;
        struct dev *storage=make(MSC,3,root,1),*keyboard=make(HID,2,root,3);
        finish_devices();start_core();attach_root();
        keyboard->hid_reports=3;
        for(unsigned i=0;i<200000&&!generic_inputs&&!n.failed;++i)poll();
        if(n.failed||!generic_inputs||n.msc_mounted||(has("invalid-lun")&&storage->cbw[0]))
            FAIL("failed %u line %u inputs %u storage %u cbw %u",n.failed,n.lost_line,generic_inputs,n.msc_mounted,storage->cbw[0]);
        unplug_child(root,1);
        for(unsigned i=0;i<20000&&!n.failed;++i)poll();
        replaced=1;replug_child(root,1);
        for(unsigned i=0;i<60000&&!n.msc_mounted&&!n.failed;++i)poll();
        if(n.failed||!n.msc_mounted)FAIL("the replacement did not mount: failed %u line %u",n.failed,n.lost_line);
        read_sector();
        puts("PASS storage the host cannot use leaves the keyboard beside it working, and its port too");
        return 0;
    }
    if(has("deep-hid")){
        /* One keyboard stays connected while a composite device leaves with four hubs. */
        n.hub_tiers=A733_XHCI_HUB_TIERS;n.bus_powered_hubs=1;
        root=make(HUB,3,NULL,0);root->self_reported=1;root->ports=9;
        make(HID,2,root,1);
        struct dev *h=make(HUB,3,root,9);h->self_reported=1;
        for(unsigned p=1;p<=3;++p){
            h=make(HUB,3,h,p);
            h->self_reported=p!=3;h->bus_powered=p==3;
        }
        struct dev *leaf=make(HID,1,h,4);leaf->bus_powered=1;
        finish_devices();start_core();attach_root();
        for(unsigned i=0;i<100000&&hid_attached<10&&!n.failed;++i)poll();
        assert(!n.failed&&hid_attached==10);
        slot_fields(leaf,0x43219,h->slot,4);
        unsigned expected[5],count=0;
        for(struct dev *d=leaf;d!=root;d=d->parent)expected[count++]=d->slot;
        unplug_child(root,9);
        for(unsigned i=0;i<30000&&disable_count<count&&!n.failed;++i)poll();
        assert(!n.failed&&hid_detached==9&&disable_count==count&&!memcmp(expected,disables,sizeof expected));
        for(struct dev *d=h;d!=root;d=d->parent){
            memset(d->status,0,sizeof d->status);memset(d->change,0,sizeof d->change);
            d->configured=d->status_read=0;
        }
        leaf->configured=0;replug_child(root,9);leaf->hid_reports=3;
        for(unsigned i=0;i<60000&&!generic_inputs&&!n.failed;++i)poll();
        assert(!n.failed&&hid_attached==19&&generic_inputs);
        slot_fields(leaf,0x43219,h->slot,4);
        puts("PASS five hub tiers, nine HID interfaces on one device, child-first removal and input after reconnect");return 0;
    }
    if(has("wide-hub")){
        root=make(HUB,3,NULL,0);root->self_reported=1;root->ports=16;
        struct dev *leaf=make(HID,2,root,16);
        finish_devices();start_core();attach_root();until_mounted();
        assert(root->status[16]&256);
        slot_fields(leaf,15,root->slot,16);
        hid_reports(leaf,2);
        puts("PASS USB2 hub descriptor extends its status map and the child keeps TT port 16");
        return 0;
    }
    if(has("nested-acm")){
        root=make(HUB,3,NULL,0);root->self_reported=1;
        for(unsigned p=1;p<=3;++p)make(ACM,1,root,p)->bus_powered=1;
        struct dev *tier=make(HUB,3,root,4);tier->self_reported=1;
        make(ACM,1,tier,1)->bus_powered=1;
        const struct os_usb_service_ops ops={.release=released,.write=os_usb_serial_native_write,.cancel=os_usb_serial_native_cancel};
        os_usb_service_init(&ops,NULL);assert(a733_usb2_transport_init(&n));
        finish_devices();start_core();assert(os_usb_serial_native_start(a733_usb2_transport(&n))==1);
        attach_root();
        uint64_t attached[4]={0};
        serial_tree(attached);slot_fields(tier,4,0,0);slcan_open(attached,0);
        serial_cancel(tier->child[1],attached[3]);
        echoes(attached,0);
        /* The caller's wait expires before dispatch. Cancellation does
         * not release the borrowed command until the owner responds. */
        assert(ss_slcan_close(&ports[3],++sequence)==1);
        assert(ss_usb_serial_write_cancel(sequence)==1&&ss_slcan_result(&ports[3])==0);
        assert(ss_slcan_close(&ports[3],sequence+1)==0);
        os_usb_service_dispatch();
        assert(ss_slcan_result(&ports[3])==2&&ss_slcan_result(&ports[3])==-1);
        uint64_t old=attached[3];attached[3]=0;
        echoes(attached,1);
        for(unsigned i=0;i<30000&&tier->slot;++i)serial_step();
        assert(!tier->slot&&!tier->child[1]->slot&&disable_count==2);
        tier->status_read=tier->status[1]=tier->change[1]=tier->child[1]->configured=0;
        replug_child(root,4);serial_tree(attached);
        assert(attached[3]>old);
        assert(ss_slcan_close(&ports[3],++sequence)==-1);
        ports[3]=(struct ss_slcan){0};
        slcan_open(attached,3);echoes(attached,0);
        puts("PASS four SLCAN echoes over CDC ACM across two hubs, sibling traffic during removal and fresh attachment");
        return 0;
    }
    if(has("nested")||has("third-tier")){
        /* Root-port hub, a hub on its port 2 and the leaf on port 3 of that hub. */
        root=make(HUB,3,NULL,0);root->self_reported=1;
        struct dev *tier=make(HUB,3,root,2);tier->self_reported=1;tier->protocol=has("mtt")?2:1;
        if(has("third-tier")){struct dev *h=make(HUB,3,tier,3);h->self_reported=1;}
        else if(has("hid-ls"))make(HID,2,tier,3);
        else make(MSC,has("msc-fs")?1:3,tier,3);
        finish_devices();start_core();attach_root();
        if(has("third-tier")||has("nested-refused")){
            given_up();
            /* The refused hub never receives SET_CONFIGURATION, and nothing below it receives a slot. */
            if(has("refused")?tier->configured:!tier->configured||tier->child[3]->configured)FAIL("refused at the wrong stage");
            if(has("third-tier")&&(!n.core.devices[1].slot||!n.core.devices[1].hub_configured))FAIL("the admitted tier is not in service");
            if(tier->child[3]->slot&&!has("third-tier"))FAIL("a device below the refused hub has a slot");
            puts("PASS a hub below the admitted tiers is given up before its child receives a slot; the host keeps running");return 0;
        }
        struct dev *leaf=tier->child[3];
        until_mounted();
        slot_fields(tier,2,0,0);slot_fields(leaf,0x32,leaf->speed<3?tier->slot:0,leaf->speed<3?3:0);
        if(has("hid-ls")){
            assert(get32(output(leaf->slot))&BIT(25)?tier->protocol==2:tier->protocol==1);
            hid_reports(leaf,2);puts("PASS low-speed keyboard below two hub tiers uses the second hub's TT and returns four reports");return 0;
        }
        read_sector();
        if(has("many-luns")){
            struct a733_usb2_unit u;
            assert(!a733_usb2_unit(&n,15,&u)&&a733_usb2_unit(&n,0,&u));
            assert(!a733_usb2_read_blocks(&n,u.id+1,0,1,512,m.now+2000000));
            read_lun(15);
        }
        if(has("leaf-unplug")){
            unsigned leaf_slot=leaf->slot;unplug_child(tier,3);
            for(unsigned i=0;i<30000&&(n.mounted||n.core.devices[2].port_ready);++i)assert(poll()>=0);
            if(disable_count!=1||disables[0]!=leaf_slot||!n.core.devices[1].hub_configured)FAIL("leaf removal disabled %u slots",disable_count);
            replug_child(tier,3);until_mounted();read_sector();
            puts("PASS a leaf removed from the second hub tier disables only its slot; its replacement reads");return 0;
        }
        if(has("unplug")){
            unsigned hub_slot=tier->slot,leaf_slot=leaf->slot;
            unplug_child(root,2);
            for(unsigned i=0;i<30000&&(n.core.devices[1].port_ready||n.core.devices[2].port_ready);++i)assert(poll()>=0);
            if(disable_count!=2||disables[0]!=leaf_slot||disables[1]!=hub_slot)FAIL("disable order %u: %u %u",disable_count,disables[0],disables[1]);
            assert(!n.mounted&&n.core.devices[0].hub_configured&&parent_state()==DEVICE_MEMORY_DEVICE&&!removals&&!n.hubs[1].present);
            replug_child(root,2);tier->status[3]=0;tier->change[3]=0;
            for(unsigned p=1;p<8;++p){tier->status[p]=0;tier->change[p]=0;}
            until_mounted();read_sector();
            puts("PASS removing the second hub tier disables the leaf slot before the hub slot; both re-enumerate and read");return 0;
        }
        puts("PASS storage below two hub tiers: route strings, actual hub classes and a copied sector");return 0;
    }
    if(has("bus-")){
        /* Bus-powered root-port hub; USB 2.0 section 7.2.1 budgets. */
        root=make(HUB,3,NULL,0);root->bus_powered=1;root->self_reported=0;root->max_power=100;
        if(has("lenovo")){
            root->bus_powered=0;root->self_reported=1;root->ports=5;
            if(!has("budget"))root->fixed[0]=BIT(2);
            if(has("heavy"))root->max_power=102;
        }
        if(has("dual"))root->bus_powered=0; /* Local supply absent. */
        if(has("compound")){
            /* Populate two of five internal ports on different bitmap bytes. Four sockets remain external. */
            root->ports=9;root->fixed[0]=BIT(1)|BIT(3)|BIT(4)|BIT(7);root->fixed[1]=BIT(1);
            root->max_power=40;
            struct dev *first=make(HID,1,root,1),*last=make(HID,1,root,9);
            first->max_power=20;last->max_power=has("excess")?42:40;
            finish_devices();start_core();attach_root();
            if(has("excess"))given_up();
            else for(unsigned i=0;i<60000&&hid_attached<2&&!n.failed;++i)poll();
            assert(!n.failed&&first->configured&&last->configured==!has("excess")&&hid_attached==(has("excess")?1u:2u));
            if(has("excess")){
                unplug_child(root,1);
                for(unsigned i=0;i<30000&&first->slot;++i)assert(poll()>=0);
                assert(!first->slot);
                unplug_child(root,9);given_up();replug_child(root,9);until_mounted();assert(last->configured);
            }else{
                /* The hub disabled port 1 without a disconnect. Port 9 must still
                 * deliver input during the debounce delay for port 1. */
                unsigned slot=first->slot;
                root->status[1]&=~2u;root->change[1]=2;
                for(unsigned i=0;i<30000&&!disable_count&&!n.failed;++i)poll();
                assert(!n.failed&&disable_count==1&&disables[0]==slot&&hid_detached==1);
                last->hid_reports=3;
                for(unsigned i=0;i<20000&&last->hid_sent<3&&!n.failed;++i)poll();
                assert(!n.failed&&generic_inputs&&hid_attached==2);
                for(unsigned i=0;i<30000&&hid_attached<3&&!n.failed;++i)poll();
                assert(!n.failed&&hid_attached==3&&hid_detached==1&&!root->change[1]);
                unsigned inputs=generic_inputs;
                first->hid_reports=3;
                for(unsigned i=0;i<20000&&generic_inputs==inputs&&!n.failed;++i)poll();
                assert(!n.failed&&generic_inputs>inputs&&disable_count==1);
            }
            puts(has("excess")?"PASS a 2 mA excess is refused until a sibling leaves":
                "PASS two built-in keyboards share 60 mA and one delivers input while the other recovers from a port error");return 0;
        }
        if(has("pd-")){
            /* Contract follows host startup. Standard bMaxPower cannot describe the whole tree. */
            root->ports=5;root->fixed[0]=BIT(3);
            struct dev *built_in=make(HID,1,root,3);built_in->max_power=200;
            finish_devices();start_core();contract_ma=has("offer")?0:700;attach_root();
            if(!contract_ma){given_up();assert(!built_in->configured&&root->status_read&&(root->status[3]&256));}
            else{
                until_mounted();assert(built_in->configured);
                contract_ma=690;retained();assert(atomic_load(&role.revoked));
            }
            puts(has("offer")?"PASS the offer alone grants no extra current":
                "PASS the 700 mA agreement covers the hub until the contract drops to 690 mA");return 0;
        }
        if(has("bus-budget"))root->ports=7;
        if(has("status-mismatch")){root->bus_powered=0;root->max_power=0;}
        if(has("invalid-zero"))root->max_power=0;
        struct dev *leaf;
        if(has("nested")){/* not reached: nested cases above */}
        if(has("bus-self-tier")){
            n.hub_tiers=2;struct dev *h=make(HUB,3,root,1);h->self_reported=1;h->max_power=has("heavy")?200:100;
            leaf=make(MSC,3,h,2);leaf->max_power=500;
        }else if(has("bus-bus-tier")){
            n.hub_tiers=2;struct dev *h=make(HUB,3,root,1);h->bus_powered=1;h->ports=1;leaf=make(HID,1,h,1);
        }else{leaf=make(HID,1,root,1);leaf->max_power=has("leaf-power")?200:100;}
        finish_devices();start_core();attach_root();
        if(has("leaf-power")){
            /* The leaf alone draws more than the hub's port supplies: it is a device the host cannot use. */
            given_up();
            struct dev *h=root;unsigned powered=0;for(unsigned p=1;p<8;++p)powered|=h->status[p]&256;
            if(!powered||leaf->configured)FAIL("refused at the wrong stage");
            puts("PASS a leaf drawing more than its port supplies is given up before its configuration; the host keeps running");return 0;
        }
        if(has("refused")||has("invalid-zero")||has("budget")||has("status-mismatch")||has("bus-bus-tier")||has("heavy")){
            retained();
            /* Where each rule applies: hub configuration descriptor, device
             * status, hub descriptor (no port powered) or leaf configuration. */
            struct dev *h=root->child[1]&&root->child[1]->kind==HUB?root->child[1]:root;
            unsigned at_config=has("refused")||has("invalid-zero")||has("bus-self-tier-heavy"),at_status=has("status-mismatch");
            unsigned at_ports=has("budget")||has("bus-bus-tier")||has("lenovo-heavy");
            unsigned powered=0;for(unsigned p=1;p<8;++p)powered|=h->status[p]&256;
            if((at_config&&h->configured)||((at_status||at_ports)&&(!h->configured||powered))||
               (h!=root&&!root->configured))FAIL("refused at the wrong stage");
            printf("PASS %s is refused before the leaf receives a configuration; the session is retained\n",mode);return 0;
        }
        until_mounted();
        if(has("bus-self-tier")){read_sector();puts("PASS a self-powered hub below a bus-powered hub supplies a 500 mA storage leaf");return 0;}
        hid_reports(leaf,1);
        /* Both edges precede GET_STATUS. Only C_PORT_CONNECTION survives the bounce. */
        unplug_child(root,1);replug_child(root,1);
        for(unsigned i=0;i<60000&&hid_attached<2&&!n.failed;++i)poll();
        assert(!n.failed&&hid_detached==1&&hid_attached==2&&disable_count==1&&leaf->configured);
        unsigned inputs=generic_inputs;
        ++leaf->hid_reports;
        for(unsigned i=0;i<20000&&generic_inputs==inputs&&!n.failed;++i)poll();
        assert(!n.failed&&generic_inputs>inputs);
        puts("PASS bus-powered hub serves a 100 mA keyboard after a quick unplug and reconnect");return 0;
    }
    FAIL("unknown case %s",mode);
}
