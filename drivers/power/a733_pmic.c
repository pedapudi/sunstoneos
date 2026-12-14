/* SPDX-License-Identifier: Apache-2.0 */
#ifdef SUNSTONE_SYSINFO
struct a733_pmic_snapshot;
extern void os_obs_pmic(const struct a733_pmic_snapshot *) __attribute__((weak));
#endif
#include "a733_pmic.h"
#include "sunstone_stack_callbacks.h"
#include "a733_clock_reference.h"
#include "a733_gpu_opp.h"
#include "a733_range.h"
#include "a733_fault_order.h"
#define TWI UINT32_C(0x07083000)
#define BIT(n) (UINT32_C(1)<<(n))
#define POLL_PHASES 8u /* Bus phases one poll may advance. */
enum { S_CLOCK,S_BASELINE,S_PINS,S_VERIFY,S_READY };
enum { FREE,QUEUED,ACTIVE,DONE,EXPIRED };
enum { P_START,P_WAIT_START,P_ADDRESS,P_WAIT_ADDRESS,P_REGISTER,P_WAIT_REGISTER,
    P_RESTART,P_WAIT_RESTART,P_READ_ADDRESS,P_WAIT_READ_ADDRESS,P_RECEIVE,
    P_WAIT_RECEIVE,P_DATA,P_STOP,P_WAIT_STOP,P_PUBLISH,P_WRITE,P_WAIT_WRITE };
#define WRITE_INDEX 6u /* Byte index of the selector write; 7 reads it back. */
#define ENABLE_INDEX 8u /* Power-on requests then write the enable byte; 9 reads it back. */
/* Request kinds held in the slot's write field. */
enum { REQUEST_READ,REQUEST_SELECTOR,REQUEST_POWER_ON,REQUEST_POWER_OFF };
#define RADIO_IO_SELECTOR 13u /* BLDO5 code for 1.8 V: 500 mV + 100 mV * 13. */
static unsigned request_bytes(unsigned kind){return kind==REQUEST_POWER_ON||kind==REQUEST_POWER_OFF ? 10u : kind==REQUEST_SELECTOR ? 8u : 6u;}
/* Byte indices that write: the selector (selector and power-on requests) and the enable byte. */
static unsigned writes_at(unsigned kind,unsigned index)
{
    return (index==WRITE_INDEX&&(kind==REQUEST_SELECTOR||kind==REQUEST_POWER_ON))||
        (index==ENABLE_INDEX&&(kind==REQUEST_POWER_ON||kind==REQUEST_POWER_OFF));
}
struct profile { uint8_t enable,bit,selector,mask; };
static int profile(enum a733_rail rail,struct profile *p)
{
    switch(rail) {
    case A733_RAIL_DCDC1:*p=(struct profile){0x10,0,0x12,31};break;
    case A733_RAIL_DCDC2:*p=(struct profile){0x10,1,0x13,127};break;
    case A733_RAIL_DCDC3:*p=(struct profile){0x10,2,0x14,127};break;
    case A733_RAIL_DCDC4:*p=(struct profile){0x10,3,0x15,127};break;
    case A733_RAIL_DCDC5:*p=(struct profile){0x10,4,0x16,127};break;
    case A733_RAIL_DCDC8:*p=(struct profile){0x10,7,0x19,127};break;
    case A733_RAIL_DCDC9:*p=(struct profile){0x11,0,0x1a,127};break;
    case A733_RAIL_BLDO1:*p=(struct profile){0x20,6,0x2a,31};break;
    case A733_RAIL_BLDO2:*p=(struct profile){0x20,7,0x2b,31};break;
    case A733_RAIL_BLDO5:*p=(struct profile){0x21,2,0x2e,31};break;
    case A733_RAIL_CLDO1:*p=(struct profile){0x21,3,0x2f,31};break;
    case A733_RAIL_CLDO3:*p=(struct profile){0x21,5,0x31,31};break;
    case A733_RAIL_CLDO2:*p=(struct profile){0x21,4,0x30,31};break;
    case A733_RAIL_DC1SW2:*p=(struct profile){0x11,4,0x12,31};break;
    case A733_RAIL_CLDO5:*p=(struct profile){0x21,7,0x33,31};break;
    case A733_RAIL_ELDO6:*p=(struct profile){0x23,3,0x3f,63};break;
    default:return 0;
    }
    return 1;
}
int a733_pmic_decode(enum a733_rail rail,uint8_t enable,uint8_t selector,struct a733_pmic_snapshot *out)
{
    struct profile p;if(!out || !profile(rail,&p))return 0;
    unsigned code=selector&p.mask,mv=0;
    if(rail==A733_RAIL_DCDC1 || rail==A733_RAIL_DC1SW2) {if(code<=28)mv=1000+100*code;}
    else if(rail==A733_RAIL_BLDO1 || rail==A733_RAIL_BLDO2 || rail==A733_RAIL_BLDO5 || rail==A733_RAIL_CLDO1 || rail==A733_RAIL_CLDO2 || rail==A733_RAIL_CLDO3 || rail==A733_RAIL_CLDO5) {if(code<=29)mv=500+100*code;}
    else if(rail==A733_RAIL_ELDO6) {if(code<=40)mv=500+25*code;}
    /* The pinned Linux and bootloader DCDC8/9 tables disagree above 87.
     * Preserve their raw bytes without authorizing either voltage mapping. */
    else if(code<=87u)
        mv=code<=70 ? 500+10*code : 1200+20*(code-70);
    *out=(struct a733_pmic_snapshot){.rail=rail,.enable=enable,.selector=selector,
        .enabled=!!(enable&BIT(p.bit)),.decoded=!!mv,.programmed_uv=mv*1000};return 1;
}
static int outside(struct a733_pmic *p,const void *v,size_t n)
{
    return a733_ranges_disjoint(v,n,p,sizeof(*p)) && a733_clock_storage_disjoint(p->clocks,v,n) &&
        a733_rail_storage_disjoint(p->rails,v,n) && a733_ranges_disjoint(v,n,p->pins,sizeof(*p->pins)) &&
        a733_gpu_resources_storage_disjoint(p->rails->binding.gpu,v,n) && SS_STACK_CALL(a733_pmic_ops.outside, p->pmic_bus_ops.outside)(p->cookie,v,n)==1;
}
static int enter(struct a733_pmic *p)
{
    unsigned expected=0;
    return p && p->self==p && atomic_compare_exchange_strong_explicit(&p->busy,&expected,1,
        memory_order_acquire,memory_order_relaxed);
}
static enum a733_pmic_status leave(struct a733_pmic *p,enum a733_pmic_status r)
{atomic_store_explicit(&p->busy,0,memory_order_release);return r;}
static int rd(struct a733_pmic *p,uintptr_t a,uint32_t *v)
{return SS_STACK_CALL(a733_pmic_ops.read, p->pmic_bus_ops.read)(p->cookie,a,v)==1;}
static int wr(struct a733_pmic *p,uintptr_t a,uint32_t v)
{return SS_STACK_CALL(a733_pmic_ops.write, p->pmic_bus_ops.write)(p->cookie,a,v)==1;}
/* R_CCU's TWI bus gate/reset word: S_TWI0 gate bit 0 and reset bit 16 (A733_CLOCK_S_TWI0 in a733_clock_leases.h);
 * S_TWI1 has bits 1 and 17 and S_TWI2 bits 2 and 18. */
#define TWI_BGR UINT32_C(0x0701019c)
#define TWI0_GATE BIT(0)
#define TWI0_RESET BIT(16)
/* Provider task only, once. The I2C mutex goes back first: platform locks do not nest, and the bus is not used again.
 * Then, under the register lock with a bounded wait, the gate and then the reset are cleared, each a read-modify-write
 * of S_TWI0's bit alone, read back: the order the Type-C provider takes S_TWI1 down in the same word
 * (platform/a733/typec_native.c, its stop). No PMIC register is written. */
static unsigned contain(struct a733_pmic *p)
{
    void *c=p->cookie;
    if(p->held) {
        SS_STACK_CALL(a733_pmic_ops.retain, p->pmic_bus_ops.retain)(c);p->retained=1;p->held=0;
    }
    if(!p->pmic_bus_ops.registers_enter || !p->pmic_bus_ops.registers_leave)return A733_PMIC_CONTAIN_NO_PATH;
    uint64_t now;
    if(SS_STACK_CALL(a733_pmic_ops.now, p->pmic_bus_ops.now)(c,&now)!=1 || now>UINT64_MAX-A733_PMIC_CONTAIN_US ||
       SS_STACK_CALL(a733_pmic_ops.registers_enter, p->pmic_bus_ops.registers_enter)(c,now+A733_PMIC_CONTAIN_US)!=1)
        return A733_PMIC_CONTAIN_NO_LOCK;
    uint32_t v;unsigned result=A733_PMIC_CONTAINED;
    if(!rd(p,TWI_BGR,&v) ||
       ((v&TWI0_GATE) && (!wr(p,TWI_BGR,v&~TWI0_GATE) || !rd(p,TWI_BGR,&v) || (v&TWI0_GATE))) ||
       ((v&TWI0_RESET) && (!wr(p,TWI_BGR,v&~TWI0_RESET) || !rd(p,TWI_BGR,&v) || (v&TWI0_RESET))))
        result=A733_PMIC_CONTAIN_WRITE;
    SS_STACK_CALL(a733_pmic_ops.registers_leave, p->pmic_bus_ops.registers_leave)(c);
    return result;
}
/* Startup from reset, before the baseline: when S_TWI0's reset or gate bit is clear (a fault's containment, or a boot
 * that left it off), the provider opens S_TWI0 itself, in the order the Type-C provider opens S_TWI1 in the same word
 * (platform/a733/typec_native.c prepare, stage 8): the reset released (bit 16), then the gate opened (bit 0), each a
 * read-modify-write of that bit alone, read back; the reverse of contain. A word with both set is only read. Under the
 * register lock, with the S_TWI0 clock token held and the I2C mutex not. 1 open, 0 the register lock not had (the
 * poll returns BUSY and the next one tries again), -1 a write or readback failed. Without the register-lock
 * operations the baseline alone decides, as before. */
static int open_twi0(struct a733_pmic *p)
{
    void *c=p->cookie;
    if(!p->pmic_bus_ops.registers_enter || !p->pmic_bus_ops.registers_leave)return 1;
    if(p->last_now>UINT64_MAX-A733_PMIC_CONTAIN_US ||
       SS_STACK_CALL(a733_pmic_ops.registers_enter, p->pmic_bus_ops.registers_enter)(c,p->last_now+A733_PMIC_CONTAIN_US)!=1)
        return 0;
    uint32_t v;int result=1;
    if(!rd(p,TWI_BGR,&v) ||
       (!(v&TWI0_RESET) && (!wr(p,TWI_BGR,v|TWI0_RESET) || !rd(p,TWI_BGR,&v) || !(v&TWI0_RESET))) ||
       (!(v&TWI0_GATE) && (!wr(p,TWI_BGR,v|TWI0_GATE) || !rd(p,TWI_BGR,&v) || !(v&TWI0_GATE))))
        result=-1;
    SS_STACK_CALL(a733_pmic_ops.registers_leave, p->pmic_bus_ops.registers_leave)(c);
    return result;
}
/* A provider fault: every client sees it through the state word. Its number is taken at the first fault, on whichever
 * task found it; two clients that find it at once may both draw a number, and the first stored is kept. The
 * containment runs on the provider task, now or at its next poll (a733_pmic_work's RETAIN). */
static enum a733_pmic_status fault(struct a733_pmic *p)
{
    if(!__atomic_load_n(&p->fault_order,__ATOMIC_RELAXED)) {
        uint32_t none=0;
        (void)__atomic_compare_exchange_n(&p->fault_order,&none,a733_fault_order_next(),0,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
    }
    p->failed=1;a733_power_authority_set(&p->rails->authority,A733_POWER_PROVIDER_FAULT);
    if(!p->contained && SS_STACK_CALL(a733_pmic_ops.current, p->pmic_bus_ops.current)(p->cookie)==1)
        p->contained=contain(p);
    return A733_PMIC_RETAINED;
}
/* Revocation check at poll entry and before each further bus phase: one
 * acquire load of the state word, which carries provider, clock registry and
 * rail ledger faults, plus the provider's own latch that a client can set.
 * The provider holds its S_TWI0 lease and the request's borrow until reap, so
 * only a fault can invalidate them. */
static int authorized(const struct a733_pmic *p)
{return !p->failed && a733_power_authority_admits(&p->rails->authority,A733_POWER_PMIC_TRANSFER);}
static int time_now(struct a733_pmic *p)
{
    uint64_t now;
    if(SS_STACK_CALL(a733_pmic_ops.now, p->pmic_bus_ops.now)(p->cookie,&now)!=1 || !a733_monotonic_advance(now,&p->last_now)){fault(p);return 0;}
    return 1;
}
static int timely(struct a733_pmic *p)
{return time_now(p) && p->last_now<p->deadline;}
/* Register accesses make no time read: transfer() checks the deadline once
 * per bus phase, and admission and startup once after their reads. */
static int match(struct a733_pmic *p,uintptr_t a,uint32_t mask,uint32_t expected)
{uint32_t v;return rd(p,a,&v) && (v&mask)==expected;}
static struct a733_pmic_lifetime identity(struct a733_pmic *p)
{return (struct a733_pmic_lifetime){p,p->config.owner,p->config.identity};}
static int same(struct a733_pmic *p,const struct a733_pmic_lifetime *v)
{return v->provider==p && v->owner==p->config.owner && v->identity==p->config.identity;}
static int clock_live(struct a733_pmic *p)
{
    enum a733_clock_result r=a733_clock_token_status(p->clocks,&p->clock);
    if(r==A733_CLOCK_BUSY)return 0;
    return r==A733_CLOCK_OK && p->clock.owner==p->config.owner &&
        p->clock.exclusive==A733_CLOCK_S_TWI0 &&
        p->clock.shared==(A733_CLOCK_APBS0|A733_CLOCK_APBS1|A733_CLOCK_REF|A733_CLOCK_OSC) ? 1 : -1;
}
static int bus_idle(struct a733_pmic *p)
{
    return match(p,TWI+0xc,0xff,0x40) && match(p,TWI+0x10,0xff,0xf8) &&
        match(p,TWI+0x20,0x35,0x30);
}
/* The S_TWI0 clock route and divisor: DCXO detection, APBS0/APBS1 sources,
 * PLL_REF when selected, and a 10–400 kHz bus rate. Startup records them; each
 * request admission requires them unchanged. */
static int route(struct a733_pmic *p)
{
    uint32_t osc,apbs,apbs0,ref,divider;
    if(!rd(p,0x07090160,&osc) || (osc&(BIT(28)|BIT(1)))!=(BIT(28)|BIT(1)) ||
       !rd(p,0x0701000c,&apbs0))return 0;
    apbs0&=UINT32_C(0x0700001f);
    unsigned source=apbs0>>24;
    if((source!=0 && source!=4) ||
       (p->stage!=S_BASELINE && apbs0!=p->apbs0) ||
       !rd(p,0x07010010,&apbs))return 0;
    apbs&=UINT32_C(0x0700001f);
    if((apbs!=0 && apbs!=UINT32_C(0x04000000)) ||
       (p->stage!=S_BASELINE && apbs!=p->apbs1))return 0;
    uint32_t dcxo=a733_clock_dcxo_hz(osc);
    if((!source||!apbs) && p->stage!=S_BASELINE && dcxo!=p->dcxo_hz)return 0;
    if(apbs || source==4) {
        if(!rd(p,0x02002000,&ref) || !a733_clock_ref24_valid(osc,ref))return 0;
    }
    if(!rd(p,TWI+0x14,&divider) || (divider&~0x1ffu))return 0;
    unsigned m=(divider>>3)&15,n=divider&7;
    unsigned denominator=(1u<<n)*(m+1)*((m==0 && (divider&0x180)==0x80) ? 11u : 10u);
    /* 10–400kHz supported read profile; no inherited divisor mutation. */
    uint32_t parent=apbs?24000000:a733_clock_dcxo_hz(osc);
    if((uint64_t)parent<UINT64_C(10000)*denominator ||
       (uint64_t)parent>UINT64_C(400000)*denominator)return 0;
    if(p->stage==S_BASELINE){
        p->apbs1=apbs;p->apbs0=apbs0;p->divider=divider;p->dcxo_hz=dcxo;
        /* One SCL period, rounded up: the service spins nine of them per byte. */
        p->bit_ns=(uint32_t)((UINT64_C(1000000000)*denominator+parent-1)/parent);
    }
    else if(divider!=p->divider)return 0;
    return 1;
}
/* Startup only: the route, the S_TWI0 gate and reset, idle bus, and every
 * autonomous engine, DMA request and interrupt source disabled. Only the
 * provider can change these while it holds S_TWI0, and the native adapter
 * writes no register among them. */
static int baseline(struct a733_pmic *p)
{
    return route(p) &&
       match(p,0x0701019c,0x10001,0x10001) &&
       match(p,0x07025000,0xff,0x22) && match(p,0x03400000,BIT(31),0) &&
       match(p,0x0340011c,BIT(11),0) && match(p,0x0340021c,BIT(11),0) &&
       match(p,0x0340031c,BIT(11),0) && bus_idle(p) &&
       match(p,TWI+0x18,1,0) && match(p,TWI+0x1c,UINT32_MAX,0) &&
       match(p,TWI+0x200,0x8f000003,0) && match(p,TWI+0x210,0xc3,0xc0) &&
       match(p,TWI+0x214,0x000f0003,0) && match(p,TWI+0x218,0x01000100,0) &&
       match(p,TWI+0x21c,0x007f007f,0) && match(p,TWI+0x314,0xffff,0) &&
       match(p,TWI+0x318,0xffffff,0) && match(p,TWI+0x31c,0xffffff,0);
}
int a733_pmic_init(struct a733_pmic *p,const struct a733_pmic_config *c,
    const struct a733_pmic_ops *o,void *cookie,struct a733_clock_leases *clocks,
    struct a733_rail_leases *rails,struct a733_pins *pins)
{
    if(!p || p->self || !c || !o || !clocks || !rails || !pins || !clocks->initialized ||
       rails->self!=rails || rails->binding.clocks!=clocks || !rails->binding.gpu || !pins->initialized ||
       !c->owner || !c->identity || !o->now || !o->current || !o->enter ||
       !o->leave || !o->retain || !o->read || !o->write || !o->outside ||
       !a733_ranges_disjoint(p,sizeof(*p),c,sizeof(*c)) || !a733_ranges_disjoint(p,sizeof(*p),o,sizeof(*o)) ||
       !a733_clock_storage_disjoint(clocks,p,sizeof(*p)) || !a733_rail_storage_disjoint(rails,p,sizeof(*p)) ||
       !a733_ranges_disjoint(p,sizeof(*p),pins,sizeof(*pins)) ||
       !a733_gpu_resources_storage_disjoint(rails->binding.gpu,p,sizeof(*p)) ||
       SS_STACK_CALL(a733_pmic_ops.outside, o->outside)(cookie,p,sizeof(*p))!=1)return 0;
    for(unsigned i=0;i<2;++i)if(c->pins[i].function!=2 ||
        !a733_pin_config_valid_banked(A733_PIN_L,i,c->pins[i]))return 0;
    *p=(struct a733_pmic){.self=p,.config=*c,.pmic_bus_ops=*o,.cookie=cookie,.clocks=clocks,.rails=rails,
        .pins=pins,.next_id=1,.deadline=A733_PMIC_NO_DEADLINE,.active=A733_PMIC_REQUESTS};
    atomic_init(&p->busy,0);atomic_init(&p->queued,0);return 1;
}
int a733_pmic_bind_service(struct a733_pmic *p,void (*kick)(void *),void *context,
    struct a733_power_domains *domains)
{
    if(!p || p->self!=p || !kick || !domains || p->kick || p->stage!=S_CLOCK)return 0;
    p->kick=kick;p->kick_context=context;p->domains=domains;return 1;
}
unsigned a733_pmic_work(const struct a733_pmic *p,uint64_t now,uint64_t *spin_until)
{
    if(spin_until) {
        /* A START, repeated START or STOP condition takes about two bit
         * times, a byte with its acknowledgement nine, from the time read
         * after the write that started it; after a poll that found it
         * unfinished, at least a quarter bit time more. */
        const int edge=p->phase==P_WAIT_START || p->phase==P_WAIT_RESTART || p->phase==P_WAIT_STOP;
        const uint64_t phase_end=p->phase_at+((edge ? 2u : 9u)*(uint64_t)p->bit_ns+999u)/1000u,
            respin=now+(p->bit_ns/4u+999u)/1000u;
        *spin_until=phase_end>respin ? phase_end : respin;
    }
    /* fault() sets the state word after the plain failed flag; contained
     * changes only on this task. */
    if(a733_power_authority_load(&p->rails->authority)&A733_POWER_PMIC_TRANSFER)
        return A733_PMIC_WORK_FAILED|(!p->contained ? A733_PMIC_WORK_RETAIN : 0);
    unsigned work=p->stage!=S_READY ? A733_PMIC_WORK_STARTUP : 0;
    if(atomic_load_explicit(&p->queued,memory_order_acquire))work|=A733_PMIC_WORK_QUEUED;
    if(p->active<A733_PMIC_REQUESTS)work|=A733_PMIC_WORK_ACTIVE|(p->waiting ? A733_PMIC_WORK_WAITING : 0);
    return work;
}
enum a733_pmic_status a733_pmic_identity(struct a733_pmic *p,struct a733_pmic_lifetime *out)
{
    if(!p || p->self!=p || !outside(p,out,sizeof(*out)))return A733_PMIC_INVALID;
    const unsigned word=a733_power_authority_load(&p->rails->authority);
    *out=identity(p);
    return word&A733_POWER_PROVIDER_FAULT ? A733_PMIC_RETAINED : A733_PMIC_READY;
}
/* No lock: the lifetime and bindings are immutable after init, and the state
 * word carries readiness and every fault that fault() records. */
enum a733_pmic_status a733_pmic_live(struct a733_pmic *p,const struct a733_pmic_lifetime *v)
{
    if(!p || p->self!=p || !v || !outside(p,v,sizeof(*v)) || !same(p,v))return A733_PMIC_INVALID;
    const unsigned word=a733_power_authority_load(&p->rails->authority);
    if(word&A733_POWER_PMIC_TRANSFER)return A733_PMIC_RETAINED;
    return word&A733_POWER_PROVIDER_READY ? A733_PMIC_READY : A733_PMIC_PENDING;
}
/* The CPU rails accept writes within the pinned CPU operating points'
 * 800-1050 mV, and DCDC4, the GPU supply, only to a voltage of the GPU
 * high operating point's speed-bin row (860-960 mV) or its explicit 600 MHz
 * low point (800 mV, a733_gpu_opp.h), so a wrong
 * caller value cannot leave those ranges. */
static int writable(enum a733_rail which,uint8_t target)
{
    struct a733_pmic_snapshot s;
    if(target>127 || !a733_pmic_decode(which,0,target,&s) || !s.decoded)return 0;
    if(which==A733_RAIL_DCDC4)return a733_gpu_opp_voltage(s.programmed_uv) || s.programmed_uv==A733_GPU_LOW_UV;
    return (which==A733_RAIL_DCDC3 || which==A733_RAIL_DCDC5) &&
        s.programmed_uv>=800000 && s.programmed_uv<=1050000;
}
static enum a733_pmic_status submit(struct a733_pmic *p,uint64_t owner,
    const struct a733_rail_token *rail,enum a733_rail which,unsigned write,uint8_t expected,
    uint8_t target,uint64_t deadline,struct a733_pmic_request *out)
{
    struct profile f;
    if(!p || p->self!=p || !rail)return A733_PMIC_INVALID;
    const struct a733_rail_token parent=*rail;
    if(!owner || parent.owner!=owner || !profile(which,&f) ||
       !((write ? parent.exclusive : parent.shared|parent.exclusive)&A733_RAIL_BIT(which)) ||
       (write==REQUEST_SELECTOR && (!writable(which,target) || expected>f.mask)) ||
       ((write==REQUEST_POWER_ON||write==REQUEST_POWER_OFF) && (which!=A733_RAIL_BLDO5 || target!=RADIO_IO_SELECTOR || expected)) ||
       !outside(p,rail,sizeof(*rail)) ||
       !outside(p,out,sizeof(*out)) || !a733_ranges_disjoint(rail,sizeof(*rail),out,sizeof(*out)))return A733_PMIC_INVALID;
    if(!enter(p))return A733_PMIC_BUSY;
    if(p->failed)return leave(p,A733_PMIC_RETAINED);
    if(p->stage!=S_READY)return leave(p,A733_PMIC_PENDING);
    if(!time_now(p))return leave(p,fault(p));
    if(p->last_now>=deadline)return leave(p,A733_PMIC_EXPIRED);
    int live=clock_live(p);if(live!=1)return leave(p,live==0 ? A733_PMIC_BUSY : fault(p));
    unsigned slot=0;while(slot<A733_PMIC_REQUESTS && p->slots[slot].state!=FREE)++slot;
    if(slot==A733_PMIC_REQUESTS)return leave(p,A733_PMIC_BUSY);
    if(!p->next_id)return leave(p,A733_PMIC_RETAINED);
    struct a733_pmic_slot *s=&p->slots[slot];
    enum a733_rail_result r=a733_rail_borrow(p->rails,&parent,A733_RAIL_BIT(which),&s->borrow);
    if(r!=A733_RAIL_READY)return leave(p,r==A733_RAIL_BUSY ? A733_PMIC_BUSY :
        r==A733_RAIL_RETAINED ? fault(p) : A733_PMIC_INVALID);
    s->request=(struct a733_pmic_request){identity(p),p->next_id++,owner};
    s->snapshot=(struct a733_pmic_snapshot){.rail=which};s->deadline=deadline;s->state=QUEUED;
    s->write=write;s->expected=expected;s->target=target;
    atomic_fetch_add_explicit(&p->queued,1,memory_order_release);
    *out=s->request;leave(p,A733_PMIC_PENDING);
    if(p->kick)SS_STACK_CALL(a733_power_domain_ops.notify, p->kick)(p->kick_context);
    return A733_PMIC_PENDING;
}
enum a733_pmic_status a733_pmic_submit(struct a733_pmic *p,uint64_t owner,
    const struct a733_rail_token *rail,enum a733_rail which,uint64_t deadline,struct a733_pmic_request *out)
{return submit(p,owner,rail,which,0,0,0,deadline,out);}
enum a733_pmic_status a733_pmic_submit_write(struct a733_pmic *p,uint64_t owner,
    const struct a733_rail_token *rail,enum a733_rail which,uint8_t expected,uint8_t target,
    uint64_t deadline,struct a733_pmic_request *out)
{return submit(p,owner,rail,which,REQUEST_SELECTOR,expected,target,deadline,out);}
enum a733_pmic_status a733_pmic_submit_power_on(struct a733_pmic *p,uint64_t owner,
    const struct a733_rail_token *rail,enum a733_rail which,uint8_t target,
    uint64_t deadline,struct a733_pmic_request *out)
{return submit(p,owner,rail,which,REQUEST_POWER_ON,0,target,deadline,out);}
enum a733_pmic_status a733_pmic_submit_power_off(struct a733_pmic *p,uint64_t owner,
    const struct a733_rail_token *rail,enum a733_rail which,uint8_t target,
    uint64_t deadline,struct a733_pmic_request *out)
{return submit(p,owner,rail,which,REQUEST_POWER_OFF,0,target,deadline,out);}
static struct a733_pmic_slot *request(struct a733_pmic *p,const struct a733_pmic_request *r)
{
    if(!same(p,&r->lifetime) || !r->id)return 0;
    for(unsigned i=0;i<A733_PMIC_REQUESTS;++i)if(p->slots[i].state!=FREE &&
       p->slots[i].request.id==r->id && p->slots[i].request.owner==r->owner)return &p->slots[i];
    return 0;
}
enum a733_pmic_status a733_pmic_result(struct a733_pmic *p,const struct a733_pmic_request *r,
    struct a733_pmic_snapshot *out)
{
    if(!p || p->self!=p || !outside(p,r,sizeof(*r)) || !outside(p,out,sizeof(*out)) ||
       !a733_ranges_disjoint(r,sizeof(*r),out,sizeof(*out)))return A733_PMIC_INVALID;
    if(!enter(p))return A733_PMIC_BUSY;
    struct a733_pmic_slot *s=request(p,r);if(!s)return leave(p,A733_PMIC_INVALID);
    if(p->failed)return leave(p,A733_PMIC_RETAINED);
    if(!authorized(p))return leave(p,fault(p));
    if(s->state==DONE){*out=s->snapshot;return leave(p,A733_PMIC_COMPLETE);}
    return leave(p,s->state==EXPIRED ? A733_PMIC_EXPIRED : A733_PMIC_PENDING);
}
enum a733_pmic_status a733_pmic_reap(struct a733_pmic *p,const struct a733_pmic_request *r)
{
    if(!p || p->self!=p || !outside(p,r,sizeof(*r)))return A733_PMIC_INVALID;
    if(!enter(p))return A733_PMIC_BUSY;
    struct a733_pmic_slot *s=request(p,r);if(!s)return leave(p,A733_PMIC_INVALID);
    if(p->failed)return leave(p,A733_PMIC_RETAINED);
    if(s->state!=DONE && s->state!=EXPIRED)return leave(p,A733_PMIC_PENDING);
    enum a733_rail_result result=a733_rail_end_borrow(p->rails,&s->borrow);
    /* INVALID: the client's rail claims went with its fault; the slot is freed all the same. */
    if(result!=A733_RAIL_READY && result!=A733_RAIL_INVALID)
        return leave(p,result==A733_RAIL_BUSY ? A733_PMIC_BUSY : fault(p));
    *s=(struct a733_pmic_slot){0};return leave(p,A733_PMIC_COMPLETE);
}
static int await_status(struct a733_pmic *p,unsigned expected)
{
    uint32_t control;if(!rd(p,TWI+0xc,&control))return -1;
    if(!(control&8))return 0;
    if((control&0xf4)!=0x40)return -1;
    if(!rd(p,TWI+0x10,&p->last_status) || p->last_status!=expected)return -1;
    return 1;
}
/* The phases that wait for a flag or status; every other phase except
 * P_DATA and P_PUBLISH writes the control register to start a bus event. */
static int waits(unsigned phase)
{
    return phase==P_WAIT_START || phase==P_WAIT_ADDRESS || phase==P_WAIT_REGISTER ||
        phase==P_WAIT_RESTART || phase==P_WAIT_READ_ADDRESS || phase==P_WAIT_RECEIVE ||
        phase==P_WAIT_WRITE || phase==P_WAIT_STOP;
}
static enum a733_pmic_status phase(struct a733_pmic *p)
{
    struct a733_pmic_slot *s=&p->slots[p->active];struct profile f;profile(s->snapshot.rail,&f);
    const uint8_t regs[]={0xff,0x0e,0x0f,f.enable,f.selector,0xff,f.selector,f.selector,f.enable,f.enable};
    const uint8_t written=(uint8_t)((p->values[4]&~f.mask)|s->target);
    const uint8_t enabled=(uint8_t)(s->write==REQUEST_POWER_OFF ? p->values[3]&~BIT(f.bit) : p->values[3]|BIT(f.bit));
    const unsigned count=request_bytes(s->write);
    int ok=1;uint32_t value;
    switch(p->phase) {
    case P_START:case P_RESTART:ok=wr(p,TWI+0xc,0x68);break;
    case P_ADDRESS:case P_READ_ADDRESS:
        ok=wr(p,TWI+8,p->phase==P_ADDRESS ? 0x6c : 0x6d) && wr(p,TWI+0xc,0x48);break;
    case P_REGISTER:ok=wr(p,TWI+8,regs[p->byte_index]) && wr(p,TWI+0xc,0x48);break;
    case P_RECEIVE:ok=wr(p,TWI+0xc,0x48);break;
    case P_WAIT_START:ok=await_status(p,8);break;
    case P_WAIT_ADDRESS:ok=await_status(p,0x18);break;
    case P_WAIT_REGISTER:ok=await_status(p,0x28);break;
    case P_WAIT_RESTART:ok=await_status(p,0x10);break;
    case P_WAIT_READ_ADDRESS:ok=await_status(p,0x40);break;
    case P_WAIT_RECEIVE:ok=await_status(p,0x58);break;
    case P_WRITE:
        /* The check of submit() is repeated on the byte that goes to the bus: a slot is ordinary memory between the
         * submit and this write, and a changed target must not reach the rail whatever the grant says. */
        if(s->write==REQUEST_SELECTOR && p->byte_index!=ENABLE_INDEX &&
           (((written^p->values[4])&~f.mask) || !writable(s->snapshot.rail,(uint8_t)(written&f.mask))))return fault(p);
        ok=wr(p,TWI+8,p->byte_index==ENABLE_INDEX ? enabled : written) && wr(p,TWI+0xc,0x48);break;
    case P_WAIT_WRITE:ok=await_status(p,0x28);break;
    case P_DATA:if(!rd(p,TWI+8,&value))return fault(p);p->values[p->byte_index]=(uint8_t)value;break;
    case P_STOP:ok=wr(p,TWI+0xc,0x58);break;
    case P_WAIT_STOP:
        /* Wait for M_STP to clear, then for the idle status 0xf8, each
         * bounded by A733_PMIC_PHASE_STALL_US. The bootloader's twi_stop() waits
         * for 0xf8 alone; the provider adds the M_STP wait. The STOP write
         * cleared INT_FLAG and M_STA cleared after the START, so CNTR then
         * holds BUS_EN alone (A733 manual 18.11.10.4); any other value is an
         * error state. Line control is read after the final STOP; a line
         * held after an earlier STOP stops the next START. */
        if(!rd(p,TWI+0xc,&value))return fault(p);
        if(value&0x10)return A733_PMIC_PENDING;
        if((value&0xff)!=0x40 || !rd(p,TWI+0x10,&value))return fault(p);
        if((value&0xff)!=0xf8)return A733_PMIC_PENDING;
        if(p->byte_index+1==count && !match(p,TWI+0x20,0x35,0x30))return fault(p);
        if((p->byte_index==0 && p->values[0]!=0) || (p->byte_index==1 && p->values[1]!=3) ||
           (p->byte_index==2 && p->values[2]!=0) || (p->byte_index==5 && p->values[5]!=0))return fault(p);
        /* A write needs the enabled output at the selector the client read.
         * After the data byte, only an exact readback ends the request. */
        if(s->write==REQUEST_SELECTOR && p->byte_index==5 && (!(p->values[3]&BIT(f.bit)) ||
           (p->values[4]&f.mask)!=s->expected))return fault(p);
        /* A power-on request starts from a disabled output only. An enabled
         * output keeps its programmed voltage: its consumers may already
         * depend on it. Nothing is written when the output is not off. */
        if(s->write==REQUEST_POWER_ON && p->byte_index==5 && (p->values[3]&BIT(f.bit)))return fault(p);
        /* A power-off starts from the output this driver turned on, still at its programmed code. */
        if(s->write==REQUEST_POWER_OFF && p->byte_index==5 && (!(p->values[3]&BIT(f.bit)) ||
           (p->values[4]&f.mask)!=s->target))return fault(p);
        if(p->byte_index==WRITE_INDEX && writes_at(s->write,WRITE_INDEX))p->values[WRITE_INDEX]=written;
        if(p->byte_index==WRITE_INDEX+1 && writes_at(s->write,WRITE_INDEX) && p->values[WRITE_INDEX+1]!=p->values[WRITE_INDEX])return fault(p);
        if(p->byte_index==ENABLE_INDEX)p->values[ENABLE_INDEX]=enabled;
        if(p->byte_index==ENABLE_INDEX+1 && p->values[ENABLE_INDEX+1]!=p->values[ENABLE_INDEX])return fault(p);
        if(++p->byte_index<count){p->phase=P_START;return A733_PMIC_PENDING;}break;
    case P_PUBLISH: {
        /* The bus was idle after the last STOP; startup verified the rest.
         * The state word was checked after that STOP, or at the entry of
         * this poll. */
        struct a733_pmic_snapshot snapshot;
        a733_pmic_decode(s->snapshot.rail,p->values[s->write==REQUEST_POWER_ON||s->write==REQUEST_POWER_OFF ? 9 : 3],
            p->values[s->write ? 7 : 4],&snapshot);
        snapshot.page_before=p->values[0];snapshot.chip=p->values[1];snapshot.revision=p->values[2];snapshot.page_after=p->values[5];
        SS_STACK_CALL(a733_pmic_ops.leave, p->pmic_bus_ops.leave)(p->cookie);p->held=0;
#ifdef SUNSTONE_SYSINFO
        if(os_obs_pmic)os_obs_pmic(&snapshot);
#endif
        s->snapshot=snapshot;s->state=DONE;p->active=A733_PMIC_REQUESTS;return A733_PMIC_READY;
    }
    default:return fault(p);
    }
    if(ok<0 || (!ok && !waits(p->phase)))return fault(p);
    /* The write byte sends its data after the register index, then STOP. */
    if(ok>0)p->phase=p->phase==P_WAIT_REGISTER && writes_at(s->write,p->byte_index) ? P_WRITE :
        p->phase==P_WAIT_WRITE ? P_STOP : p->phase+1;
    return A733_PMIC_PENDING;
}
/* One poll advances consecutive bus phases while the I2C mutex stays held, so
 * a snapshot does not cost one scheduler tick per phase. The poll ends at the
 * first wait phase whose flag is still clear, recorded in waiting, and after
 * POLL_PHASES phases. The provider object is held only for those few register
 * accesses; result() and reap() callers on other cores see BUSY only then.
 * The state word is checked again before each further phase. */
static enum a733_pmic_status transfer(struct a733_pmic *p)
{
    for(unsigned n=1;;++n) {
        const unsigned before=p->phase,index=p->byte_index;
        enum a733_pmic_status r=phase(p);
        if(r!=A733_PMIC_PENDING)return r;
        /* A wait that found its flag or status not yet set ends the poll
         * without a time read: the time read before it, after the previous
         * phase or at the entry of this poll, is at most two reads old, and
         * the next poll reads the time before any access. */
        if(p->phase==before && p->byte_index==index){
            if(p->last_now-p->phase_at>=A733_PMIC_PHASE_STALL_US)return fault(p);
            p->waiting=1;return r;
        }
        /* One time read per completed phase: after a phase-start write, the
         * time the service spins from and a stall is measured from. */
        if(!time_now(p))return fault(p);
        if(!waits(before) && before!=P_DATA)p->phase_at=p->last_now;
        if(n==POLL_PHASES)return r;
        if(!authorized(p))return fault(p);
    }
}
enum a733_pmic_status a733_pmic_poll(struct a733_pmic *p)
{
    if(!p || p->self!=p || SS_STACK_CALL(a733_pmic_ops.current, p->pmic_bus_ops.current)(p->cookie)!=1)return A733_PMIC_INVALID;
    if(!enter(p))return A733_PMIC_BUSY;
    p->waiting=0;
    if(p->failed)return leave(p,fault(p));
    if(!time_now(p))return leave(p,fault(p));
    if(p->stage!=S_READY && p->last_now>=p->deadline)return leave(p,fault(p));
    if(p->stage==S_CLOCK) {
        enum a733_clock_result r=a733_clock_acquire(p->clocks,p->config.owner,A733_CLOCK_APBS0|A733_CLOCK_APBS1,
            A733_CLOCK_S_TWI0,p->deadline,&p->clock);
        if(r==A733_CLOCK_BUSY)return leave(p,A733_PMIC_BUSY);
        if(r!=A733_CLOCK_OK)return leave(p,fault(p));p->stage=S_BASELINE;return leave(p,A733_PMIC_PENDING);
    }
    /* The registry is queried during startup; afterwards each request is
     * admitted against it once, and the state word reports revocation. */
    int live=p->stage==S_READY && p->active<A733_PMIC_REQUESTS ? (authorized(p) ? 1 : -1) : clock_live(p);
    if(live!=1)return leave(p,live==0 ? A733_PMIC_BUSY : fault(p));
    if(p->stage==S_PINS) {
        struct a733_pin_request_banked requests[2]={0};
        for(unsigned i=0;i<2;++i)requests[i]=(struct a733_pin_request_banked){
            .bank=A733_PIN_L,.pin=i,.expected=p->config.pins[i],.desired=p->config.pins[i]};
        enum a733_pins_result r=a733_pins_acquire_banked(p->pins,p->config.owner,requests,2,&p->pin,p->deadline);
        if(r==A733_PINS_BUSY)return leave(p,A733_PMIC_BUSY);
        if(r!=A733_PINS_OK)return leave(p,fault(p));p->stage=S_VERIFY;return leave(p,A733_PMIC_PENDING);
    }
    if(p->stage==S_BASELINE || p->stage==S_VERIFY) {
        if(p->stage==S_BASELINE){
            const int open=open_twi0(p);
            if(open<0)return leave(p,fault(p));
            if(!open)return leave(p,A733_PMIC_BUSY);
        }
        if(SS_STACK_CALL(a733_pmic_ops.enter, p->pmic_bus_ops.enter)(p->cookie,p->deadline)!=1)return leave(p,A733_PMIC_BUSY);p->held=1;
        if(!baseline(p))return leave(p,fault(p));
        SS_STACK_CALL(a733_pmic_ops.leave, p->pmic_bus_ops.leave)(p->cookie);p->held=0;
        if(!timely(p))return leave(p,fault(p));
        p->stage=p->stage==S_BASELINE ? S_PINS : S_READY;
        if(p->stage==S_READY)a733_power_authority_set(&p->rails->authority,A733_POWER_PROVIDER_READY);
        return leave(p,p->stage==S_READY ? A733_PMIC_READY : A733_PMIC_PENDING);
    }
    /* An active transfer runs to its end: the client's deadline admitted it, and from then on only a stuck bus phase
     * (A733_PMIC_PHASE_STALL_US, checked in transfer) ends it early. A client whose deadline passes meanwhile is late,
     * which is the client's own matter; the provider keeps serving the others. */
    if(p->active<A733_PMIC_REQUESTS)return leave(p,transfer(p));
    unsigned selected=A733_PMIC_REQUESTS;
    for(unsigned i=0;i<A733_PMIC_REQUESTS;++i)if(p->slots[i].state==QUEUED &&
       (selected==A733_PMIC_REQUESTS || p->slots[i].request.id<p->slots[selected].request.id))selected=i;
    if(selected==A733_PMIC_REQUESTS)return leave(p,A733_PMIC_READY);
    struct a733_pmic_slot *s=&p->slots[selected];p->deadline=s->deadline;
    if(p->last_now>=p->deadline){
        s->state=EXPIRED;atomic_fetch_sub_explicit(&p->queued,1,memory_order_relaxed);
        return leave(p,A733_PMIC_EXPIRED);
    }
    enum a733_rail_result r=a733_rail_borrow_status(p->rails,&s->borrow);
    if(r==A733_RAIL_BUSY)return leave(p,A733_PMIC_BUSY);
    /* The client faulted and its rail claims were released (a733_rail_retain): its request expires; the provider and
     * the other clients' requests are unaffected. */
    if(r==A733_RAIL_INVALID){
        s->state=EXPIRED;atomic_fetch_sub_explicit(&p->queued,1,memory_order_relaxed);
        return leave(p,A733_PMIC_EXPIRED);
    }
    if(r!=A733_RAIL_READY)return leave(p,fault(p));
    /* The pin check waits for REGISTER_LOCK and the bus for the I2C mutex.
     * Both waits run without the provider object, so a live() caller that
     * holds either lock never waits for this poll. Only this task changes the
     * pin lease, the deadline and a queued slot. The poll takes the object
     * back before it uses either result; if another caller holds it then, the
     * poll releases the untouched mutex and returns BUSY. */
    const uint64_t deadline=p->deadline;leave(p,A733_PMIC_BUSY);
    int held=0;enum a733_pins_result pins=a733_pins_held_banked(p->pins,&p->pin,&held,deadline);
    int bus=pins==A733_PINS_OK && held && SS_STACK_CALL(a733_pmic_ops.enter, p->pmic_bus_ops.enter)(p->cookie,deadline)==1;
    if(!enter(p)){if(bus)SS_STACK_CALL(a733_pmic_ops.leave, p->pmic_bus_ops.leave)(p->cookie);return A733_PMIC_BUSY;}
    if(bus && !authorized(p)){SS_STACK_CALL(a733_pmic_ops.leave, p->pmic_bus_ops.leave)(p->cookie);bus=0;}
    if(!authorized(p))return leave(p,fault(p));
    if(pins==A733_PINS_BUSY)return leave(p,A733_PMIC_BUSY);
    if(pins!=A733_PINS_OK || !held)return leave(p,fault(p));
    if(!bus)return leave(p,A733_PMIC_BUSY);
    p->held=1;
    /* Startup verified the gate, reset and engines, which only the provider
     * could change while it holds S_TWI0. Admission rereads the clock route
     * and divisor, which set the bus timing, and requires an idle bus. Each
     * STOP is followed by the idle control and status values, and the final
     * STOP of a request by the idle line state. */
    if(!route(p) || !bus_idle(p) || !time_now(p))return leave(p,fault(p));
    /* The deadline passed during admission's reads: nothing was written, so the request expires and the bus is free. */
    if(p->last_now>=p->deadline){
        SS_STACK_CALL(a733_pmic_ops.leave, p->pmic_bus_ops.leave)(p->cookie);p->held=0;
        s->state=EXPIRED;atomic_fetch_sub_explicit(&p->queued,1,memory_order_relaxed);
        return leave(p,A733_PMIC_EXPIRED);
    }
    p->active=selected;s->state=ACTIVE;p->byte_index=0;p->phase=P_START;p->phase_at=p->last_now;
    atomic_fetch_sub_explicit(&p->queued,1,memory_order_relaxed);
    return leave(p,A733_PMIC_PENDING);
}
