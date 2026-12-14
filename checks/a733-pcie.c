#include "a733_pcie_native.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "register_latency.h"
static int pcie_gpu_init(struct a733_gpu_resource_manager *,const struct a733_gpu_resource_ops *,void *);
static int pcie_pins_init(struct a733_pins *,const struct a733_pins_operations *,void *,const struct a733_pin_handoff *);
#define PMIC_MODEL_PCK_CLIENT 2
#define PMIC_MODEL_NO_MAIN
#define a733_gpu_resources_init pcie_gpu_init
#define a733_pins_init_banks pcie_pins_init
#include "a733-pmic.c"
#undef a733_gpu_resources_init
#undef a733_pins_init_banks
static struct pmic_model model;
static struct a733_pcie port;
static struct { uintptr_t address; unsigned width; uint32_t value; } trace[2048];
static unsigned trace_count,reg_retained,stall_phy,stall_atu,bad_caps,late_fault,raise_before_adopt,not_ready,phy_polls;
static uint64_t phy_done,reset_rise,perst_fall;
/* Configured target speed and the speed a modeled directed change reaches. */
static unsigned link_speed=1,negotiated=1,speed_pending,speed_stuck;
static uint64_t speed_since;
static struct register_latency atu_effects[2],phy_effect,link_effect;
#define atu_effect atu_effects[0]
static uint64_t atu_on_us,atu_off_us;
static unsigned atu_reads,atu_stall_off,atu1_stall_off,atu1_off_acks;
static uint64_t gpio_cost_ns,gpio_returned_ns;
static void deferred(struct pmic_model *m)
{
    uint32_t *w;
    for(unsigned i=0;i<2;++i) {
        w=pmic_model_word(m,0x06300004+i*0x200);
        unsigned off=i&&atu_effects[i].pending&&!atu_effects[i].value;
        *w=reg_latency_apply(&atu_effects[i],m->now,*w);
        if(off&&!atu_effects[i].pending)++atu1_off_acks;
    }
    w=pmic_model_word(m,0x06c02900);*w=reg_latency_apply(&phy_effect,m->now,*w);
    w=pmic_model_word(m,0x06400e0c);*w=reg_latency_apply(&link_effect,m->now,*w);
}
/* Shared with the function/EPF wrappers, whose region-one access policy is
 * deliberately separate from the root-only native aperture. */
static int atu_model_write(struct pmic_model *m,uintptr_t a,uint32_t value)
{
    if(a<0x06300000||a>0x06300218)return 0;
    unsigned region=(unsigned)(a-0x06300000)/0x200,off=(unsigned)(a&0x1ff);
    if(off>24)return 0;
    deferred(m);
    uint32_t *word=pmic_model_word(m,0x06300004+region*0x200);
    struct register_latency *effect=&atu_effects[region];
    if(off==4) {
        assert(!effect->pending);
        if((*word&(1u<<31))==value)return 1;
        reg_latency_schedule(effect,m->now,value?atu_on_us:atu_off_us,1u<<31,value);
        effect->stuck=value?stall_atu:region?atu1_stall_off:atu_stall_off;
        return 1;
    }
    assert(!effect->pending&&!(*word&(1u<<31)));
    *pmic_model_word(m,a)=value;return 1;
}
static int pcie_gpu_read(void *v,uintptr_t a,uint32_t *out)
{struct pmic_model *m=v;*out=*pmic_model_word(m,a);return 1;}
static int pcie_gpu_update(void *v,uintptr_t a,uint32_t required,uint32_t set,uint64_t deadline)
{
    struct pmic_model *m=v;assert(a==0x070101ac&&set==1);
    assert(!m->register_held&&!m->i2c_held&&m->now<deadline);
    uint32_t *word=pmic_model_word(m,a);assert((*word&required)==required);*word|=set;return 1;
}
static int pcie_gpu_init(struct a733_gpu_resource_manager *g,const struct a733_gpu_resource_ops *ignored,void *v)
{
    (void)ignored;const struct a733_gpu_resource_ops o={pmic_model_now,pcie_gpu_read,pcie_gpu_update,pmic_model_gpu_rail};
    struct pmic_model *model=v;
    model->pck_client.id=PMIC_MODEL_PCK_CLIENT;
    return a733_gpu_resources_init_clients(g,&o,v,&model->pck_client,1);
}
static int pcie_pin_write(void *v,uintptr_t a,uint32_t value)
{
    struct pmic_model *m=v;
    /* When PD22 is driven low over a found high level (the acquire asserting PERST#). */
    if(a==0x02000218&&(value&(1u<<22))&&(*pmic_model_word(m,0x02000210)&(1u<<22)))perst_fall=m->now;
    if(a==0x02000214||a==0x02000218) {
        uint32_t *data=pmic_model_word(m,0x02000210);
        if(a==0x02000214)*data|=value;else *data&=~value;
        if(a==0x02000214&&(value&(1u<<22))) {
            reset_rise=m->now;
            assert(phy_done&&reset_rise-phy_done>=100000);
        }
    }
    int r=pmic_model_pin_write(v,a,value);
    if(gpio_cost_ns&&a==0x02000214&&(value&(1u<<22))) {
        pmic_model_cost(m,gpio_cost_ns);gpio_returned_ns=m->now*1000+m->frac_ns;
    }
    return r;
}
static int pcie_pin_enter(void *v,uint64_t deadline)
{
    if(raise_before_adopt&&port.supply_index==2&&!port.pin.id) {
        *pmic_model_word(v,0x02000210)|=1u<<22;raise_before_adopt=0;
    }
    return pmic_model_pin_enter(v,deadline);
}
static int pcie_pins_init(struct a733_pins *p,const struct a733_pins_operations *source,void *v,const struct a733_pin_handoff *h)
{struct a733_pins_operations o=*source;o.write=pcie_pin_write;o.enter=pcie_pin_enter;return a733_pins_init_banks(p,&o,v,h);}
/* The deadline the checks' callers give each operation after bring-up. */
#define CALLER_DEADLINE UINT64_C(10000000)
static int pcie_current(void *v){return !((struct pmic_model *)v)->worker;}
static int pcie_enter(void *v,uint64_t deadline)
{
    struct pmic_model *m=v;assert(!m->worker);
    if(reg_retained||m->register_held||m->now>=deadline)return 0;
    m->register_held=1;return 1;
}
static void pcie_leave(void *v)
{struct pmic_model *m=v;assert(m->register_held&&!reg_retained);m->register_held=0;}
static void pcie_retain(void *v)
{assert(((struct pmic_model *)v)->register_held);reg_retained=1;}
static int pcie_read(void *v,uintptr_t a,unsigned width,uint32_t *out)
{
    struct pmic_model *m=v;assert(m->register_held&&!reg_retained);
    assert(a733_pcie_native_address(a,width,0));
    deferred(m);
    if(a==0x06300004)++atu_reads;
    if(a>=0x20000000&&a<0x20001000)
        assert(!atu_effect.pending&&(*pmic_model_word(m,0x06300004)&(1u<<31)));
    /* The controller clears the directed-change bit when the new speed is up. */
    if(a==0x0600080c&&speed_pending&&!speed_stuck&&m->now-speed_since>=200) {
        uint32_t *root=pmic_model_word(m,0x06000080),cap=*pmic_model_word(m,0x20000034)&255;
        uint32_t *endpoint=pmic_model_word(m,0x20000010+cap);
        *pmic_model_word(m,a)&=~(1u<<17);speed_pending=0;
        *root=(*root&65535)|((0x10u|negotiated)<<16);*endpoint=(*endpoint&65535)|((0x10u|negotiated)<<16);
    }
    uint32_t word=*pmic_model_word(m,a&~(uintptr_t)3);
    *out=word>>((a&3)*8);
    if(width==1)*out&=255;if(width==2)*out&=65535;
    if(a==0x20000070&&bad_caps)*out=0x00707010;
    /* PCIe Base 6.6.1: configuration requests wait 100 ms after PERST release. */
    if(a==0x20000000) {
        assert(reset_rise&&m->now-reset_rise>=100000);
        if(not_ready){*out=UINT32_MAX;if(not_ready!=UINT32_MAX)--not_ready;}
    }
    if(late_fault&&a==0x02003b28&&port.endpoint.vendor) {
        atomic_store_explicit(&m->clocks.failed,1,memory_order_release);late_fault=0;
    }
    return 1;
}
static int pcie_write(void *v,uintptr_t a,unsigned width,uint32_t value)
{
    struct pmic_model *m=v;assert(m->register_held&&!reg_retained);
    assert(a733_pcie_native_address(a,width,1)&&trace_count<2048);
    trace[trace_count++]=(typeof(trace[0])){a,width,value};
    if(atu_model_write(m,a,value))return 1;
    deferred(m);
    uint32_t *word=pmic_model_word(m,a&~(uintptr_t)3);
    if(a==0x0600080c&&(value&(1u<<17))) {
        /* A directed change needs a 0-to-1 bit transition on a trained link. */
        assert(port.config.link_speed>1&&!(*word&(1u<<17))&&*pmic_model_word(m,0x06400e0c)==3&&!speed_pending);
        speed_pending=1;speed_since=m->now;
    }
    uint32_t mask=width==4?UINT32_MAX:(width==2?65535u:255u)<<((a&3)*8);
    *word=(*word&~mask)|(value<<((a&3)*8));
    if(a==0x03400194)*pmic_model_word(m,0x03400114)&=~value;
    if(a==0x06c02100&&(value&1)) {
        reg_latency_schedule(&phy_effect,m->now,200,1,1);phy_effect.stuck=stall_phy;
    }
    if(a==0x06c02004&&(value&(1u<<28)))phy_done=m->now;
    if(a==0x06400c00&&(value&1)) {
        assert(reset_rise&&m->now>=reset_rise);
        reg_latency_schedule(&link_effect,m->now,200,3,3);
        *pmic_model_word(m,0x06000080)=0x00110000;
    }
    return 1;
}
static void setup(void)
{
    memset(&port,0,sizeof(port));trace_count=reg_retained=stall_phy=stall_atu=bad_caps=late_fault=raise_before_adopt=not_ready=phy_polls=speed_pending=speed_stuck=0;
    phy_done=reset_rise=0;pmic_model_setup(&model);
    model.now_step=1;
    atu_effects[0]=atu_effects[1]=phy_effect=link_effect=(struct register_latency){0};
    atu_on_us=atu_off_us=250;atu_reads=atu_stall_off=atu1_stall_off=atu1_off_acks=0;
    gpio_cost_ns=gpio_returned_ns=0;
    model.pmic[0x20]=0x40;model.pmic[0x2a]=13;
    *pmic_model_word(&model,0x02002000)=0xf8636300;
    *pmic_model_word(&model,0x020020a0)=0xfe106300;
    *pmic_model_word(&model,0x02003908)=0x0a060a06;
    *pmic_model_word(&model,0x02003988)=0x0a060000;
    *pmic_model_word(&model,0x02002580)=0x83000002;
    *pmic_model_word(&model,0x02002588)=0x84000001;
    *pmic_model_word(&model,0x020025c0)=1u<<8;
    *pmic_model_word(&model,0x020025e0)=1u<<28;
    *pmic_model_word(&model,0x020033c0)=0x81000005;
    *pmic_model_word(&model,0x020033c4)=1u<<16;
    *pmic_model_word(&model,0x02003b28)=0x20000;
    *pmic_model_word(&model,0x07067000)=8;*pmic_model_word(&model,0x07067008)=8;
    *pmic_model_word(&model,0x02000208)=0x01000000;
    *pmic_model_word(&model,0x06000004)=1u<<20;
    *pmic_model_word(&model,0x06000034)=0x70;
    *pmic_model_word(&model,0x06000070)=0x00420010;
    *pmic_model_word(&model,0x20000000)=0x56781234;
    *pmic_model_word(&model,0x20000004)=1u<<20;
    *pmic_model_word(&model,0x20000008)=0xff000001;
    *pmic_model_word(&model,0x20000034)=0x70;
    *pmic_model_word(&model,0x20000070)=0x00029010;
    *pmic_model_word(&model,0x20000090)=5;
    struct a733_pcie_config c={.owner=99,.identity=88,.topology=12,.deadline=900000,
        .pck_client=2,.inherited={{0,0,0},{0,0,0},{1,0,0},{0,0,0}},
        .fabric={0,0x83000002,0x84000001},.fabric_hz={24000000,200000000,200000000},.link_speed=link_speed};
    const struct a733_pcie_ops ops={pmic_model_now,pcie_current,pcie_enter,pcie_leave,
        pcie_retain,pcie_read,pcie_write,pmic_model_outside};
    assert(a733_pcie_init(&port,&c,&ops,&model,&model.clocks,&model.pins,&model.rails,&model.provider,&model.gpu));
}
static enum a733_pcie_result step(void)
{
    if(port.phase==9)++phy_polls; /* PHY */
    enum a733_pcie_result r=a733_pcie_poll(&port);
    if(r!=A733_PCIE_RETAINED)assert(pmic_model_step(&model)!=A733_PMIC_RETAINED);
    model.now+=100;return r;
}
static enum a733_pcie_result complete(void)
{
    for(unsigned i=0;i<40000;++i) {
        enum a733_pcie_result r=step();
        if(r==A733_PCIE_RETAINED)fprintf(stderr,"retained phase=%u value=%08x now=%llu writes=%u pins=%llu\n",
            port.phase,port.last_value,(unsigned long long)model.now,trace_count,(unsigned long long)port.pin.id);
        if(r==A733_PCIE_READY||r==A733_PCIE_RETAINED)return r;
    }
    assert(0);return A733_PCIE_INVALID;
}
static void retained(void)
{
    assert(complete()==A733_PCIE_RETAINED&&port.failed&&port.clock.id&&port.rail.id);
    unsigned writes=trace_count;assert(a733_pcie_poll(&port)==A733_PCIE_RETAINED&&trace_count==writes);
}
static void decode(void)
{
    const unsigned codes[]={0,13,29,30,31};
    for(unsigned i=0;i<5;++i)for(unsigned enable=0;enable<3;++enable) {
        uint8_t raw=enable==0?0:enable==1?0x40:0xbf;
        struct a733_pmic_snapshot s;
        assert(a733_pmic_decode(A733_RAIL_BLDO1,raw,codes[i],&s));
        assert(s.enable==raw&&s.selector==codes[i]&&s.enabled==(enable==1));
        assert(s.decoded==(codes[i]<=29)&&s.programmed_uv==(codes[i]<=29?(500+100*codes[i])*1000:0));
    }
}
static void scopes(void)
{
    struct a733_clock_leases m={0};struct a733_clock_token a={0},b={0},out={0};
    static struct a733_clock_holder clock_holders[2];
    assert(a733_clock_leases_init(&m,pmic_model_now,&model,A733_CLOCK_HOLDERS(clock_holders)));
    assert(a733_clock_acquire(&m,1,A733_CLOCK_PCIE0,0,10000000,&a)==A733_CLOCK_INVALID);
    assert(a733_clock_acquire(&m,1,A733_CLOCK_COMB1,0,10000000,&a)==A733_CLOCK_INVALID);
    assert(a733_clock_acquire(&m,1,0,A733_CLOCK_ALL+1,10000000,&a)==A733_CLOCK_INVALID);
    assert(a733_clock_acquire(&m,1,A733_CLOCK_SERDES_COMMON|A733_CLOCK_USB_PCIE_DOMAIN,
        A733_CLOCK_PCIE0|A733_CLOCK_COMB1|A733_CLOCK_SDC3,10000000,&a)==A733_CLOCK_OK);
    assert(a733_clock_acquire(&m,2,A733_CLOCK_SERDES_COMMON|A733_CLOCK_USB_PCIE_DOMAIN,0,10000000,&b)==A733_CLOCK_OK);
    const a733_clock_mask_t conflict[]={A733_CLOCK_SERDES_COMMON,A733_CLOCK_USB_PCIE_DOMAIN,A733_CLOCK_PCIE0,A733_CLOCK_COMB1};
    for(unsigned i=0;i<4;++i)assert(a733_clock_acquire(&m,3,0,conflict[i],10000000,&out)==A733_CLOCK_BUSY&&!out.id);
    /* A fault of the PCIe token releases exactly its claims; the other holder and the registry keep working. */
    assert(a733_clock_retain(&m,&a)==A733_CLOCK_OK&&!atomic_load_explicit(&m.failed,memory_order_acquire));
    assert(a733_clock_token_status(&m,&b)==A733_CLOCK_OK);
    assert(a733_clock_publish_stable(&m,&a,A733_CLOCK_PLL_NPU,10000000,&out)==A733_CLOCK_INVALID&&!out.id);
    assert(a733_clock_acquire(&m,3,0,A733_CLOCK_PCIE0,10000000,&out)==A733_CLOCK_OK);
}
static void pin_conditions(void)
{
    setup();
    struct a733_pin_request_banked q={.bank=A733_PIN_D,.pin=22,.expected={1,0,0},.desired={1,0,0}};
    struct a733_pin_lease_banked token={0};
    struct a733_pin_output_condition c={.levels={[A733_PIN_D]=1u<<22}};
    assert(a733_pins_acquire_banked_checked(&model.pins,55,&q,1,&c,&token,900000)==A733_PINS_INVALID&&!token.id);
    c=(struct a733_pin_output_condition){.masks={[A733_PIN_D]=1u<<21}};
    assert(a733_pins_acquire_banked_checked(&model.pins,55,&q,1,&c,&token,900000)==A733_PINS_INVALID&&!token.id);
    assert(a733_pins_acquire_banked_checked(&model.pins,55,&q,1,
        (const struct a733_pin_output_condition *)&model.pins,&token,900000)==A733_PINS_INVALID&&!token.id);
    c=(struct a733_pin_output_condition){.masks={[A733_PIN_D]=1u<<22}};
    *pmic_model_word(&model,0x02000210)=1u<<22;
    assert(a733_pins_acquire_banked_checked(&model.pins,55,&q,1,&c,&token,900000)==A733_PINS_CONFLICT&&!token.id);
    assert(*pmic_model_word(&model,0x02000210)==(1u<<22)&&!model.pins.pins[A733_PIN_D][22].id);
}
/* One plus the index of the first matching write after write number from. */
static unsigned written(unsigned from,uintptr_t address,unsigned width,uint32_t mask,uint32_t value)
{
    for(unsigned i=from;i<trace_count;++i)
        if(trace[i].address==address&&trace[i].width==width&&(trace[i].value&mask)==value)return i+1;
    return 0;
}
/* The fault's containment (a733_fault_block.h) is the last five writes from write number from: the port's own resets
 * asserted, then its own gates off, each word's other bits kept. The SERDES and fabric words are read-only to the port
 * and the COMB1 words (0x0709016c, 0x06c00004) are not among them. */
static void contained(unsigned from)
{
    static const uintptr_t at[]={0x0200338c,0x02002574,0x02003380,0x02003384,0x02002574};
    static const uint32_t own[]={0x30000,1u<<16,1u<<31,1u<<31,2};
    assert(port.failed&&port.block==A733_FAULT_BLOCK_OFF&&port.fault_order&&trace_count==from+5);
    for(unsigned i=0;i<5;++i)assert(trace[from+i].address==at[i]&&trace[from+i].width==4&&!(trace[from+i].value&own[i]));
    assert(!(*pmic_model_word(&model,0x0200338c)&0x30000)&&!(*pmic_model_word(&model,0x02002574)&0x10002));
    assert(!(*pmic_model_word(&model,0x02003380)>>31)&&!(*pmic_model_word(&model,0x02003384)>>31));
    assert(*pmic_model_word(&model,0x020033c0)==0x81000005&&*pmic_model_word(&model,0x020033c4)==1u<<16);
}
static void windows(void)
{
    /* Native iATU writes must repeat the owned region's recorded window. */
    assert(a733_pcie_atu_write_allowed(&port,0x06300008,0x20000000)&&a733_pcie_atu_write_allowed(&port,0x06300010,0x20000fff));
    assert(a733_pcie_atu_write_allowed(&port,0x06300014,0x01000000)&&!a733_pcie_atu_write_allowed(&port,0x06300014,0x01010000));
    assert(!a733_pcie_atu_write_allowed(&port,0x06300000,0)&&!a733_pcie_atu_write_allowed(&port,0x06300008,0x22000000));
    assert(!a733_pcie_atu_write_allowed(&port,0x06300004,1)&&!a733_pcie_atu_write_allowed(&port,0x0630001c,0));
    /* Region 1 is unused until a claimed client maps it; region 2 is never owned. */
    assert(!a733_pcie_atu_write_allowed(&port,0x06300204,0)&&!a733_pcie_atu_write_allowed(&port,0x06300404,0));
    unsigned writes=trace_count;
    assert(!a733_pcie_atu_program(&port,1,0,0x22000000,0x22000000,0x100000)&&!a733_pcie_atu_program(&port,0,0,0x20000000,0x01000000,4096));
    assert(!a733_pcie_atu_program(&port,0,4,0x20000000,0x01080000,4096)&&!a733_pcie_atu_program(&port,2,0,0x22000000,0x22000000,4096));
    assert(trace_count==writes&&!port.windows[1].bytes);
}
static void speeds(void)
{
    /* Gen2 trains at Gen1, then directs one change before the first CFG0 window. */
    link_speed=negotiated=2;setup();assert(complete()==A733_PCIE_READY&&port.endpoint.link_status==0x12&&port.speed_change);
    unsigned train=written(0,0x06400c00,4,1,1),clear=written(train,0x0600080c,4,1u<<17,0);
    unsigned direct=written(clear,0x0600080c,4,1u<<17,1u<<17),window=written(0,0x06300004,4,UINT32_MAX,0);
    assert(written(0,0x0600007c,4,15,2)&&written(0,0x060000a0,2,15,2)&&train&&clear&&direct&&direct<window);
    uint32_t value=0;assert(a733_pcie_config_read(&port,0,0,model.now+10000,&value)==A733_PCIE_READY&&value==0x56781234);
    /* A Gen1-only endpoint stays at 2.5 GT/s and that status becomes exact. */
    negotiated=1;setup();assert(complete()==A733_PCIE_READY&&port.endpoint.link_status==0x11);
    /* Faster than the target, or a change that never finishes, retains the port. */
    negotiated=3;setup();retained();assert(written(0,0x06300004,4,UINT32_MAX,1u<<31));
    negotiated=2;setup();speed_stuck=1;retained();assert(port.speed_change&&!written(0,0x06300004,4,UINT32_MAX,0));
    /* A later retrain to another speed fails the exact identity check. */
    setup();assert(complete()==A733_PCIE_READY);*pmic_model_word(&model,0x06000080)=0x00110000;
    assert(a733_pcie_test_claim(&port,(struct a733_pcie_epf_test *)&model,CALLER_DEADLINE)==A733_PCIE_RETAINED&&port.failed&&!port.test);
    /* Vendor Gen3 target, including slower endpoints, binds the negotiated
     * status only after the directed change completes. */
    link_speed=3;
    for(negotiated=1;negotiated<=3;++negotiated) {
        setup();assert(complete()==A733_PCIE_READY&&port.endpoint.link_status==(0x10|negotiated)&&port.speed_change);
        train=written(0,0x06400c00,4,1,1);clear=written(train,0x0600080c,4,1u<<17,0);
        direct=written(clear,0x0600080c,4,1u<<17,1u<<17);window=written(0,0x06300004,4,UINT32_MAX,0);
        assert(written(0,0x0600007c,4,15,3)&&written(0,0x060000a0,2,15,3)&&train&&clear&&direct&&direct<window);
    }
    negotiated=3;setup();speed_stuck=1;retained();
    assert(port.speed_change&&!written(0,0x06300004,4,UINT32_MAX,0));
    setup();assert(complete()==A733_PCIE_READY);*pmic_model_word(&model,0x06000080)=0x00120000;
    assert(a733_pcie_test_claim(&port,(struct a733_pcie_epf_test *)&model,CALLER_DEADLINE)==A733_PCIE_RETAINED&&port.failed&&!port.test);
    /* Only speeds 1..3 are admitted; the Gen1 profile issues no directed change. */
    static struct a733_pcie other;struct a733_pcie_config c=port.config;
    for(unsigned i=0;i<2;++i){c.link_speed=i?4:0;assert(!a733_pcie_init(&other,&c,&port.ops,&model,&model.clocks,&model.pins,
        &model.rails,&model.provider,&model.gpu)&&!other.self);}
    link_speed=negotiated=1;setup();assert(complete()==A733_PCIE_READY&&!port.speed_change&&!written(0,0x0600080c,4,1u<<17,1u<<17));
}
static void atu_latency(void)
{
    uint32_t value;uint64_t start,elapsed;unsigned before,reads;
    /* Reprogramming an enabled window waits separately for both edges. */
    setup();assert(complete()==A733_PCIE_READY);atu_off_us=4000;atu_on_us=15000;
    start=model.now;reads=atu_reads;
    assert(a733_pcie_config_read(&port,0,0,start+500000,&value)==A733_PCIE_READY);
    elapsed=model.now-start;
    assert(elapsed>=19000&&elapsed<20000&&value==0x56781234&&!atu_effect.pending);
    printf("ATU delayed success: %llu us, %u acknowledgment reads\n",(unsigned long long)elapsed,atu_reads-reads);
    /* Disable plus enable has one 20 ms budget, not two separate budgets. */
    setup();assert(complete()==A733_PCIE_READY);atu_off_us=atu_on_us=12000;
    start=model.now;reads=atu_reads;
    assert(a733_pcie_config_read(&port,0,0,start+500000,&value)==A733_PCIE_RETAINED);
    assert(model.now-start>=20000&&model.now-start<20100&&port.failed&&reg_retained&&atu_effect.pending);
    assert(port.atu_failure==2&&port.atu_address==0x06300004&&port.atu_expected==(1u<<31)&&
        port.atu_started>=start&&port.atu_started-start<100&&!(port.last_value&(1u<<31)));
    printf("ATU combined timeout: %llu us, %u acknowledgment reads\n",(unsigned long long)(model.now-start),atu_reads-reads);
    /* An acknowledgment beyond the local bound never permits CFG access. */
    setup();assert(complete()==A733_PCIE_READY);atu_on_us=20001;
    start=model.now;
    assert(a733_pcie_config_read(&port,0,0,start+500000,&value)==A733_PCIE_RETAINED);
    assert(atu_effect.pending&&model.now-start<20100);
    /* Session deadline is shorter than the hardware-program budget. */
    setup();assert(complete()==A733_PCIE_READY);atu_off_us=4000;
    start=model.now;before=trace_count;
    assert(a733_pcie_config_read(&port,0,0,start+1000,&value)==A733_PCIE_RETAINED);
    assert(model.now-start>=1000&&model.now-start<1100);contained(before+1);
    assert(port.atu_failure==2&&port.atu_address==0x06300004&&!port.atu_expected&&(port.last_value&(1u<<31)));
    /* A stuck disable cannot be followed by address programming. */
    setup();assert(complete()==A733_PCIE_READY);atu_stall_off=1;
    start=model.now;before=trace_count;
    assert(a733_pcie_config_read(&port,0,0,start+500000,&value)==A733_PCIE_RETAINED);
    assert(atu_effect.pending&&model.now-start<20100);contained(before+1);
    /* Frozen fixture time leaves readback stale; the finite read cap ends it. */
    setup();assert(complete()==A733_PCIE_READY);model.now_step=0;
    start=model.now;reads=atu_reads;before=trace_count;
    assert(a733_pcie_config_read(&port,0,0,start+500000,&value)==A733_PCIE_RETAINED);
    assert(model.now==start&&atu_reads-reads==(1u<<20)&&reg_retained);contained(before+1);
    assert(port.atu_failure==3&&port.atu_address==0x06300004&&!port.atu_expected&&port.atu_started==start);
    printf("ATU frozen clock: %u acknowledgment reads, retained without address writes\n",atu_reads-reads);
}
static void hold_boundaries(void)
{
    setup();while(port.phase!=11)assert(step()!=A733_PCIE_RETAINED); /* RESET_WAIT */
    model.now_step=0;model.frac_ns=23;model.now=port.perst_since+100000;
    assert(a733_pcie_poll(&port)==A733_PCIE_PENDING&&port.phase==11&&!reset_rise);
    ++model.now;assert(a733_pcie_poll(&port)==A733_PCIE_PENDING&&port.phase==12);
    gpio_cost_ns=250023;
    assert(a733_pcie_poll(&port)==A733_PCIE_PENDING&&port.phase==13);
    assert(gpio_returned_ns&&port.perst_since==gpio_returned_ns/1000);
    const uint64_t origin=port.perst_since;
    model.now_step=1;
    while(port.phase!=15)assert(step()!=A733_PCIE_RETAINED); /* IDENTIFY */
    model.now_step=0;model.now=origin+100000;
    assert(a733_pcie_poll(&port)==A733_PCIE_PENDING&&port.phase==15);
    assert(model.now*1000-gpio_returned_ns<UINT64_C(100000000));
    ++model.now;assert(a733_pcie_poll(&port)==A733_PCIE_READY&&port.phase==16);
    assert(model.now*1000-gpio_returned_ns>=UINT64_C(100000000));
    setup();while(port.phase!=11)assert(step()!=A733_PCIE_RETAINED);
    port.config.deadline=port.perst_since+100000;model.now=port.config.deadline;model.now_step=0;
    unsigned before=trace_count;
    assert(a733_pcie_poll(&port)==A733_PCIE_RETAINED&&!reset_rise);contained(before);
    puts("PCIe minimum holds: fractional origin, costly GPIO completion, exact100ms pending and original deadline retained");
}
static void references(void)
{
    static typeof(trace) reference;
    setup();assert(complete()==A733_PCIE_READY);
    unsigned count=trace_count;memcpy(reference,trace,sizeof(trace));
    /* Raw 26 MHz, PLL_REF N=96/M=104, APBS1 from normalized SYS24M. */
    setup();*pmic_model_word(&model,0x07090160)=0x983fb0f7;*pmic_model_word(&model,0x02002000)=0xf8675f00;
    *pmic_model_word(&model,0x07010010)=0x04000000;
    assert(complete()==A733_PCIE_READY&&phy_done&&trace_count==count);
    for(unsigned i=0;i<count;++i)assert(trace[i].address==reference[i].address&&
        trace[i].width==reference[i].width&&trace[i].value==reference[i].value);
    /* Wrong REF ratio or missing DCXO/REF stability refuses before PHY writes. */
    for(unsigned bad=0;bad<4;++bad) {
        setup();*pmic_model_word(&model,0x07090160)=0x983fb0f7;*pmic_model_word(&model,0x02002000)=0xf8675f00;
        *pmic_model_word(&model,0x07010010)=0x04000000;
        /* Reach PCIe parent admission with valid provider state first. */
        for(unsigned i=0;port.phase!=7&&i<40000;++i)assert(step()==A733_PCIE_PENDING);
        assert(port.phase==7&&!trace_count);
        if(bad==0)*pmic_model_word(&model,0x02002000)^=1u<<16;
        if(bad==1)*pmic_model_word(&model,0x07090160)&=~(1u<<28);
        if(bad==2)*pmic_model_word(&model,0x07090160)&=~2u;
        if(bad==3)*pmic_model_word(&model,0x02002000)&=~(1u<<28);
        retained();assert(!phy_done&&!trace_count&&port.block==A733_FAULT_BLOCK_UNOPENED&&port.fault_order);
    }
}
int main(int argc,char **argv)
{
    setup();assert(complete()==A733_PCIE_READY);
    assert(port.supplies[1].rail==A733_RAIL_BLDO1&&port.supplies[1].programmed_uv==1800000);
    assert(port.supplies[0].programmed_uv==800000&&reset_rise-phy_done>=100000);
    assert(phy_polls<=3);
    if(argc==2&&!strcmp(argv[1],"--trace")) {
        for(unsigned i=0;i<trace_count;++i)if(a733_pcie_phy_address(trace[i].address,trace[i].width,1)||
            (trace[i].address>=0x06300000&&trace[i].address<=0x06300018))
            printf("%08lx %u %08x\n",(unsigned long)trace[i].address,trace[i].width,trace[i].value);
    }
    assert(argc==1||(argc==2&&!strcmp(argv[1],"--trace")));
    struct a733_pcie_endpoint id;assert(a733_pcie_identity(&port,&id)==A733_PCIE_READY&&id.vendor==0x1234&&id.device==0x5678);
    uint32_t value=0;assert(a733_pcie_config_read(&port,0,0,model.now+10000,&value)==A733_PCIE_READY&&value==0x56781234);
    assert(a733_pcie_config_read(&port,1,0,model.now+10000,&value)==A733_PCIE_INVALID);
    assert(a733_pcie_config_read(&port,0,4096,model.now+10000,&value)==A733_PCIE_INVALID);
    assert(a733_pcie_config_read(&port,0,0,model.now+10000,(uint32_t *)&model.clocks)==A733_PCIE_INVALID);
    assert(!a733_pcie_native_address(0x20000000,4,1)&&!a733_pcie_native_address(0x020033c4,4,1)&&
        !a733_pcie_native_address(0x07067000,4,1)&&!a733_pcie_native_address(0x06300104,4,1));
    windows();decode();scopes();pin_conditions();
    /* Not-ready endpoints inside the 1 s window after PERST release. */
    setup();not_ready=50;assert(complete()==A733_PCIE_READY&&!not_ready&&port.endpoint.vendor==0x1234);
    setup();port.config.deadline=3000000;not_ready=UINT32_MAX;retained();
    assert(port.last_now-port.perst_since>=1000000&&port.last_now<3000000);
    setup();*pmic_model_word(&model,0x20000000)=0x56780001;retained();
    references();
    setup();model.pmic[0x20]=0;retained();assert(!phy_done&&!port.pin.id);
    /* PD22 found high (PERST# released by an earlier stage): the acquire drives it low, the endpoint is held in reset
     * from there, and the PHY and release follow as from a low pin; the release is at least 100 ms after the PHY. */
    setup();perst_fall=0;*pmic_model_word(&model,0x02000210)=1u<<22;
    assert(complete()==A733_PCIE_READY&&perst_fall&&phy_done>perst_fall&&reset_rise-phy_done>=100000);
    setup();perst_fall=0;raise_before_adopt=1;
    assert(complete()==A733_PCIE_READY&&!raise_before_adopt&&perst_fall&&phy_done>perst_fall);
    setup();*pmic_model_word(&model,0x02003908)&=~2u;retained();assert(!phy_done);
    setup();*pmic_model_word(&model,0x02003988)&=~(1u<<25);retained();assert(!phy_done);
    setup();stall_phy=1;retained();assert(!reset_rise);
    setup();bad_caps=1;retained();
    setup();stall_atu=1;retained();
    setup();late_fault=1;retained();assert(!late_fault);
    speeds();
    atu_latency();
    hold_boundaries();
    /* Model case: a fault after READY ends with the port's own resets asserted and gates off, the shared parents as
     * they were, and the next fault number taken once. */
    setup();assert(complete()==A733_PCIE_READY);
    uint32_t order=atomic_load(&a733_fault_order_counter),serdes=*pmic_model_word(&model,0x020033c0);
    uint32_t comb=*pmic_model_word(&model,0x0709016c),phy=*pmic_model_word(&model,0x06c00004);
    unsigned from=trace_count;late_fault=0;
    atomic_store_explicit(&model.clocks.failed,1,memory_order_release);
    assert(a733_pcie_config_read(&port,0,0,model.now+10000,&value)==A733_PCIE_RETAINED);
    contained(from);assert(port.fault_order==order+1&&serdes==0x81000005);
    assert(*pmic_model_word(&model,0x0709016c)==comb&&*pmic_model_word(&model,0x06c00004)==phy);
    from=trace_count;assert(a733_pcie_poll(&port)==A733_PCIE_RETAINED&&trace_count==from&&port.fault_order==order+1);
    puts("PASS: PCIe references, Gen2/Gen3 change/fallback, delayed ATU and minimum holds, retained failures, contained faults");
    return 0;
}
