/* SPDX-License-Identifier: Apache-2.0 */
/* Include with PMIC_MODEL_NO_MAIN for actual-provider consumer composition. */
#include "a733_pmic.h"
#include "a733_pmic_native.h"
#include "a733_pins_native.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
/* MODEL_THREADS, off by default, runs the models of this file and of
 * checks/power-domains-model.h and checks/npu-startup-host.c under real
 * threads. Each model callback then takes one recursive model lock for its
 * register access and reads model time under it, as a bus serializes one
 * access at a time; driver code runs outside the lock. The lock is a ticket
 * lock, so that it grants in arrival order: an unfair mutex let a thread
 * that samples registers continuously starve the others. The provider
 * worker identity is then thread-local. Without the option, MODEL_GUARD()
 * is empty and PMIC_WORKER() names the model's field. */
#ifdef MODEL_THREADS
/* With MODEL_DRIVER_RACES as well, ThreadSanitizer does not instrument the
 * model callbacks and the model lock. The lock edge of every register access
 * otherwise orders many driver accesses of two threads and can hide their
 * races; without the edges, a report names driver synchronization. The build
 * without it instruments the model too and finds races in the model. */
#ifdef MODEL_DRIVER_RACES
#define MODEL_UNSANITIZED __attribute__((no_sanitize("thread")))
#else
#define MODEL_UNSANITIZED
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
static atomic_uint model_next,model_serving;
static _Thread_local unsigned model_depth;
MODEL_UNSANITIZED static inline void model_lock(void)
{
    if(model_depth++)return;
    const unsigned ticket=atomic_fetch_add_explicit(&model_next,1,memory_order_relaxed);
    while(atomic_load_explicit(&model_serving,memory_order_acquire)!=ticket)sched_yield();
}
MODEL_UNSANITIZED static inline void model_unlock(int *held)
{(void)held;if(!--model_depth)atomic_fetch_add_explicit(&model_serving,1,memory_order_release);}
#define MODEL_GUARD() model_lock();int model_guard_ __attribute__((cleanup(model_unlock),unused))=1
#define MODEL_TLS _Thread_local
static _Thread_local unsigned model_worker;
#define PMIC_WORKER(m) model_worker
#else
#define MODEL_UNSANITIZED
#define MODEL_GUARD()
#define MODEL_TLS
#define PMIC_WORKER(m) ((m)->worker)
#endif
struct pmic_model_word { uintptr_t address; uint32_t value; };
struct pmic_model {
    struct a733_pmic provider;
    struct a733_clock_leases clocks;
    struct a733_clock_holder clock_holders[8];

    struct a733_rail_leases rails;
    struct a733_rail_holder rail_holders[A733_PMIC_REQUESTS+4];
    struct a733_gpu_resource_manager gpu;
#ifdef PMIC_MODEL_PCK_CLIENT
    struct a733_gpu_resource_client pck_client;
#endif
    struct a733_pins pins;
    struct a733_pmic_lifetime lifetime;
    struct pmic_model_word words[256];unsigned word_count;
    uint64_t now;
    /* Optional bus timing: now advances by now_step per call, and each wire
     * event sets its flag wire_us after the write. Zero keeps instant flags. */
    uint64_t now_step,wire_us,flag_at;uint32_t flag_value;
    /* Optional finer timing: each time read costs now_ns and each register
     * access access_ns nanoseconds instead of now_step, and START, repeated
     * START and STOP complete edge_us after their write instead of wire_us.
     * With now_ns set, a flag sets at flag_ns: the write's completion time
     * in nanoseconds plus its wire time, so its fraction of a microsecond
     * counts. */
    uint64_t now_ns,access_ns,frac_ns,edge_us,flag_ns;
    /* Optional board costs: a write costs write_ns instead of access_ns when
     * set, and each provider poll costs poll_ns at its task check. */
    uint64_t write_ns,poll_ns;
    /* Optional STOP behaviour: the control register reads stop_control
     * instead of 0x40 once M_STP clears; after each STOP the status register
     * reads 0x58 until its stop_status_reads-th read, which gives 0xf8; after the k-th
     * STOP of a setup (k < 8) line control reads stop_line[k] when nonzero,
     * else 0x30. */
    uint32_t stop_control,stop_status_reads,stop_line[8],status_late;unsigned stops,status_waits,line_reads;
    /* Optional deadline probe: accesses that start at or after late_after,
     * when it is nonzero. */
    uint64_t late_after;unsigned late;
    /* Optional concurrent consumer: each bus access also calls live(), and
     * concurrent(), when set, models a caller on another core; it also runs
     * at every time read, which includes the service task's spins. */
    unsigned probe_live,live_busy;
    void (*concurrent)(struct pmic_model *);
    /* in_time_read: concurrent() runs from a time read, between bus
     * accesses, and not from a register access. stop_read: the first time
     * read after the latest STOP write. */
    unsigned in_time_read,stop_pending;uint64_t stop_read;
    unsigned worker,register_held,i2c_held,retained,wire,selected,reads,writes;
    /* S_TWI0's opening at startup and its reset on a fault (a733_pmic.c open_twi0, contain): accesses of R_CCU's TWI
     * gate/reset word under the register lock, counted apart from the bus's, the written values kept in order;
     * registers_busy keeps the lock from the provider. */
    unsigned bgr_reads,bgr_writes,registers_busy;uint32_t bgr_written[8];
    unsigned fail_phase,fail_status,stall_phase,stop_stall;
    /* Optional observer of each PMIC register data write. */
    void (*pmic_written)(void *,uint8_t reg,uint8_t value);void *observer;
    struct a733_rail_token *replace_parent;
    struct a733_rail_token replacement;
    uint8_t pmic[256];
    struct pmic_model_word trace[4096];unsigned trace_count;
};
static int pmic_model_separate(const void *a,size_t n,const void *b,size_t k)
{return (uintptr_t)a<=(uintptr_t)b ? (uintptr_t)b-(uintptr_t)a>=n : (uintptr_t)a-(uintptr_t)b>=k;}
MODEL_UNSANITIZED static uint32_t *pmic_model_word(struct pmic_model *m,uintptr_t address)
{
    for(unsigned i=0;i<m->word_count;++i)if(m->words[i].address==address)return &m->words[i].value;
    assert(m->word_count<256);m->words[m->word_count].address=address;
    return &m->words[m->word_count++].value;
}
MODEL_UNSANITIZED static int pmic_model_now(void *v,uint64_t *out)
{
    struct pmic_model *m=v;MODEL_GUARD();
    if(m->replace_parent){*m->replace_parent=m->replacement;m->replace_parent=0;}
    m->in_time_read=1;
    if(m->concurrent)m->concurrent(m);
    m->in_time_read=0;
    *out=m->now;
    if(m->stop_pending){m->stop_read=m->now;m->stop_pending=0;}
    if(m->now_ns){m->frac_ns+=m->now_ns;m->now+=m->frac_ns/1000;m->frac_ns%=1000;}
    else m->now+=m->now_step;
    return 1;
}
MODEL_UNSANITIZED static void pmic_model_cost(struct pmic_model *m,uint64_t ns)
{m->frac_ns+=ns;m->now+=m->frac_ns/1000;m->frac_ns%=1000;}
MODEL_UNSANITIZED static int pmic_model_current(void *v)
{struct pmic_model *m=v;MODEL_GUARD();if(m->poll_ns)pmic_model_cost(m,m->poll_ns);return PMIC_WORKER(m)==1;}
static int pmic_model_outside(void *v,const void *p,size_t n)
{
    struct pmic_model *m=v;
    /* Model callbacks access these fields; embedded provider/managers are
     * independently excluded by the actual core. */
    return p && pmic_model_separate(p,n,m->words,sizeof(m->words)) &&
        pmic_model_separate(p,n,&m->now,sizeof(*m)-(size_t)((char *)&m->now-(char *)m));
}
MODEL_UNSANITIZED static int pmic_model_enter(void *v,uint64_t deadline)
{
    struct pmic_model *m=v;MODEL_GUARD();assert(PMIC_WORKER(m) && !m->register_held);
    if(m->retained || m->i2c_held || m->now>=deadline)return 0;
    m->i2c_held=1;return 1;
}
MODEL_UNSANITIZED static void pmic_model_leave(void *v)
{struct pmic_model *m=v;MODEL_GUARD();assert(PMIC_WORKER(m) && m->i2c_held && !m->retained);m->i2c_held=0;}
MODEL_UNSANITIZED static void pmic_model_retain(void *v)
{struct pmic_model *m=v;MODEL_GUARD();assert(PMIC_WORKER(m) && m->i2c_held);m->retained=1;}
MODEL_UNSANITIZED static void pmic_model_probe(struct pmic_model *m,unsigned write)
{
    if(m->late_after && m->now>=m->late_after)++m->late;
    const uint64_t ns=write && m->write_ns ? m->write_ns : m->access_ns;
    if(ns)pmic_model_cost(m,ns);
    if(m->probe_live && a733_pmic_live(&m->provider,&m->lifetime)==A733_PMIC_BUSY)++m->live_busy;
    if(m->concurrent)m->concurrent(m);
}
/* The register lock as the provider's fault path takes it: on the provider task, after it gave the I2C mutex back (the
 * model's retain keeps i2c_held set, so a retained mutex counts as given back). */
MODEL_UNSANITIZED static int pmic_model_registers_enter(void *v,uint64_t deadline)
{
    struct pmic_model *m=v;MODEL_GUARD();assert(PMIC_WORKER(m) && (!m->i2c_held || m->retained));
    if(m->register_held || m->registers_busy || m->now>=deadline)return 0;m->register_held=1;return 1;
}
MODEL_UNSANITIZED static void pmic_model_registers_leave(void *v)
{struct pmic_model *m=v;MODEL_GUARD();assert(PMIC_WORKER(m) && m->register_held);m->register_held=0;}
/* R_CCU 0x0701019c under the register lock: the native adapter's rule, only S_TWI0's gate and reset bits change. */
MODEL_UNSANITIZED static int pmic_model_bgr(struct pmic_model *m,uintptr_t address,uint32_t *value,unsigned write)
{
    if(address!=0x0701019c || !m->register_held || !PMIC_WORKER(m))return 0;
    uint32_t *word=pmic_model_word(m,address);
    if(!write){++m->bgr_reads;*value=*word;return 1;}
    assert(!((*word^*value)&~UINT32_C(0x10001)) && *value!=*word && m->bgr_writes<8);
    m->bgr_written[m->bgr_writes++]=*value;*word=*value;return 1;
}
MODEL_UNSANITIZED static int pmic_model_read(void *v,uintptr_t address,uint32_t *out)
{
    struct pmic_model *m=v;MODEL_GUARD();
    if(pmic_model_bgr(m,address,out,0))return 1;assert(PMIC_WORKER(m) && m->i2c_held && !m->retained);pmic_model_probe(m,0);
    assert(a733_pmic_native_address(address,0));++m->reads;
    if(address==0x0708300c && m->flag_at && (m->now_ns ? m->now*1000+m->frac_ns>=m->flag_ns : m->now>=m->flag_at)){*pmic_model_word(m,address)=m->flag_value;m->flag_at=0;}
    if(address==0x07083010 && m->status_late){++m->status_waits;if(!--m->status_late)*pmic_model_word(m,address)=0xf8;}
    if(address==0x07083020)++m->line_reads;
    *out=*pmic_model_word(m,address);return 1;
}
MODEL_UNSANITIZED static int pmic_model_write(void *v,uintptr_t address,uint32_t value)
{
    struct pmic_model *m=v;MODEL_GUARD();
    if(pmic_model_bgr(m,address,&value,1))return 1;assert(PMIC_WORKER(m) && m->i2c_held && !m->retained);pmic_model_probe(m,1);
    assert(a733_pmic_native_address(address,1) && value<=255);++m->writes;
    assert(m->trace_count<4096);m->trace[m->trace_count++]=(struct pmic_model_word){address,value};
    if(address==0x07083008){*pmic_model_word(m,address)=value;return 1;}
    unsigned data=*pmic_model_word(m,0x07083008),status=0;
    if(value==0x68) {
        assert(m->wire==0 || m->wire==3);status=m->wire==0 ? 8 : 0x10;++m->wire;
    } else if(value==0x48) {
        switch(m->wire) {
        case 1:assert(data==0x6c);status=0x18;break;
        case 2:m->selected=data;status=0x28;break;
        case 3: /* Data byte after the register index: a register write. */
            m->pmic[m->selected]=(uint8_t)data;status=0x28;m->wire=5;
            if(m->pmic_written)m->pmic_written(m->observer,(uint8_t)m->selected,(uint8_t)data);
            break;
        case 4:assert(data==0x6d);status=0x40;break;
        case 5:*pmic_model_word(m,0x07083008)=m->pmic[m->selected];status=0x58;break;
        default:assert(0);
        }
        ++m->wire;
    } else {
        assert(value==0x58 && m->wire==6);m->stop_pending=1;
        if(m->stop_stall){*pmic_model_word(m,address)=0x58;return 1;}
        m->wire=0;m->status_late=m->stop_status_reads;*pmic_model_word(m,0x07083010)=m->status_late ? 0x58 : 0xf8;
        *pmic_model_word(m,0x07083020)=m->stops<8 && m->stop_line[m->stops] ? m->stop_line[m->stops] : 0x30;++m->stops;
        const uint32_t idle=m->stop_control ? m->stop_control : 0x40;
        if(m->wire_us){*pmic_model_word(m,address)=0x50;m->flag_at=m->now+(m->edge_us ? m->edge_us : m->wire_us);m->flag_ns=m->flag_at*1000+m->frac_ns;m->flag_value=idle;}
        else *pmic_model_word(m,address)=idle;
        return 1;
    }
    uint32_t done=m->wire==m->stall_phase ? 0x40 : 0x48;
    if(m->wire_us){*pmic_model_word(m,address)=0x40;
        m->flag_at=m->now+(value==0x68 && m->edge_us ? m->edge_us : m->wire_us);m->flag_ns=m->flag_at*1000+m->frac_ns;m->flag_value=done;}
    else *pmic_model_word(m,address)=done;
    *pmic_model_word(m,0x07083010)=m->wire==m->fail_phase ? m->fail_status : status;return 1;
}
MODEL_UNSANITIZED static int pmic_model_pin_enter(void *v,uint64_t deadline)
{
    struct pmic_model *m=v;MODEL_GUARD();assert(!(PMIC_WORKER(m) && m->i2c_held));
    if(m->register_held || m->now>=deadline)return 0;m->register_held=1;return 1;
}
MODEL_UNSANITIZED static void pmic_model_pin_leave(void *v)
{struct pmic_model *m=v;MODEL_GUARD();assert(m->register_held);m->register_held=0;}
MODEL_UNSANITIZED static int pmic_model_pin_read(void *v,uintptr_t a,uint32_t *out)
{struct pmic_model *m=v;MODEL_GUARD();assert(m->register_held && a733_pins_native_address(a,0));*out=*pmic_model_word(m,a);return 1;}
MODEL_UNSANITIZED static int pmic_model_pin_write(void *v,uintptr_t a,uint32_t value)
{struct pmic_model *m=v;MODEL_GUARD();assert(m->register_held && a733_pins_native_address(a,1));*pmic_model_word(m,a)=value;return 1;}
static int pmic_model_gpu_read(void *v,uintptr_t a,uint32_t *out)
{(void)v;(void)a;(void)out;assert(0);return 0;}
static int pmic_model_gpu_write(void *v,uintptr_t a,uint32_t r,uint32_t s,uint64_t d)
{(void)v;(void)a;(void)r;(void)s;(void)d;assert(0);return 0;}
static int pmic_model_gpu_rail(void *v,struct a733_gpu_resource_rail *out,uint64_t d)
{(void)v;(void)out;(void)d;assert(0);return 0;}
static void pmic_model_setup(struct pmic_model *m)
{
    memset(m,0,sizeof(*m));m->now=100;
    *pmic_model_word(m,0x07090160)=0x10000002;
    *pmic_model_word(m,0x0701019c)=0x10001;
    *pmic_model_word(m,0x07025000)=0x22;
    *pmic_model_word(m,0x07025014)=0x11;
    *pmic_model_word(m,0x07025024)=5;
    *pmic_model_word(m,0x0708300c)=0x40;
    *pmic_model_word(m,0x07083010)=0xf8;
    *pmic_model_word(m,0x07083014)=0x28;
    *pmic_model_word(m,0x07083020)=0x30;
    *pmic_model_word(m,0x07083200)=0x00f81000;
    *pmic_model_word(m,0x07083210)=0x80c0;
    *pmic_model_word(m,0x07083218)=0x00100010;
    m->pmic[0x0e]=3;m->pmic[0x10]=0xff;m->pmic[0x21]=0xff;
    m->pmic[0x12]=23;m->pmic[0x13]=m->pmic[0x15]=30;m->pmic[0x19]=100;
    m->pmic[0x2e]=m->pmic[0x2f]=13;
    assert(a733_clock_leases_init(&m->clocks,pmic_model_now,m,A733_CLOCK_HOLDERS(m->clock_holders)));
    const struct a733_gpu_resource_ops gpu={pmic_model_now,pmic_model_gpu_read,pmic_model_gpu_write,pmic_model_gpu_rail};
#if defined(PMIC_MODEL_PCK_CLIENT) && !defined(a733_gpu_resources_init)
    m->pck_client.id=PMIC_MODEL_PCK_CLIENT;
    assert(a733_gpu_resources_init_clients(&m->gpu,&gpu,m,&m->pck_client,1));
#else
    assert(a733_gpu_resources_init(&m->gpu,&gpu,m));
#endif
    const struct a733_rail_binding binding={&m->clocks,&m->gpu,900,pmic_model_now,m};
    assert(a733_rail_leases_init(&m->rails,&binding,A733_RAIL_HOLDERS(m->rail_holders)));
    const struct a733_pins_operations pin_ops={pmic_model_pin_enter,pmic_model_pin_leave,
        pmic_model_now,pmic_model_pin_read,pmic_model_pin_write};
    struct a733_pin_handoff handoff={0};
    for(unsigned b=1;b<A733_PIN_BANKS;++b)handoff.authorized[b]=a733_pin_bank_mask(b);
    for(unsigned i=0;i<2;++i)handoff.latch[i]=(struct a733_pin_latch_handoff){100+i,900,a733_pin_bank_mask(A733_PIN_L+i),0};
    assert(a733_pins_init_banks(&m->pins,&pin_ops,m,&handoff));
    const struct a733_pmic_config config={777,888,{{2,1,1},{2,1,1}}};
    const struct a733_pmic_ops ops={pmic_model_now,pmic_model_current,pmic_model_enter,
        pmic_model_leave,pmic_model_retain,pmic_model_read,pmic_model_write,pmic_model_outside,
        pmic_model_registers_enter,pmic_model_registers_leave};
    assert(a733_pmic_init(&m->provider,&config,&ops,m,&m->clocks,&m->rails,&m->pins));
    assert(a733_pmic_identity(&m->provider,&m->lifetime)==A733_PMIC_READY);
}
static enum a733_pmic_status pmic_model_step(struct pmic_model *m)
{PMIC_WORKER(m)=1;enum a733_pmic_status r=a733_pmic_poll(&m->provider);PMIC_WORKER(m)=0;return r;}
#ifndef PMIC_MODEL_NO_MAIN
static void ready(struct pmic_model *m)
{for(unsigned i=0;i<16 && a733_pmic_live(&m->provider,&m->lifetime)!=A733_PMIC_READY;++i)assert(pmic_model_step(m)!=A733_PMIC_RETAINED);assert(a733_pmic_live(&m->provider,&m->lifetime)==A733_PMIC_READY);}
static struct a733_rail_token rail(struct pmic_model *m,unsigned owner,a733_rail_mask_t mask)
{
    struct a733_rail_token t={0};assert(a733_rail_acquire(&m->rails,owner,mask,0,m->now+1000000,&t)==A733_RAIL_PENDING);
    enum a733_rail_result r=A733_RAIL_PENDING;
    for(unsigned i=0;i<16 && r!=A733_RAIL_READY;++i)r=a733_rail_poll(&m->rails,&t);
    assert(r==A733_RAIL_READY);return t;
}
static void finish(struct pmic_model *m,const struct a733_pmic_request *q,struct a733_pmic_snapshot *out)
{
    for(unsigned i=0;i<150 && a733_pmic_result(&m->provider,q,out)==A733_PMIC_PENDING;++i)
        assert(pmic_model_step(m)!=A733_PMIC_RETAINED);
    assert(a733_pmic_result(&m->provider,q,out)==A733_PMIC_COMPLETE);
}
static struct pmic_model m;
static enum a733_pmic_status run(struct pmic_model *m,const struct a733_pmic_request *q,unsigned steps)
{
    struct a733_pmic_snapshot s;enum a733_pmic_status r=A733_PMIC_PENDING;
    for(unsigned i=0;i<steps && (r=a733_pmic_result(&m->provider,q,&s))==A733_PMIC_PENDING;++i)pmic_model_step(m);
    return a733_pmic_result(&m->provider,q,&s);
}
/* The STOP wait and line control of docs/designs/pmic-access.md: the status
 * reaching 0xf8 late, never, a control value other than 0x40, and a held
 * line after an intermediate and after the final STOP. */
static void stop_cases(void)
{
    struct a733_rail_token t;struct a733_pmic_request q;struct a733_pmic_snapshot s;
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.stop_status_reads=3;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    finish(&m,&q,&s);
    assert(s.programmed_uv==3300000 && m.status_waits==6*3 && !m.retained && !m.i2c_held);
    assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
    /* Never 0xf8: pending with no further write while the STOP phase is younger than A733_PMIC_PHASE_STALL_US, whatever
     * the client's deadline; a poll that still finds it unfinished at the stall bound retains. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.stop_status_reads=UINT32_MAX;
    const uint64_t client_deadline=m.now+50;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,client_deadline,&q)==A733_PMIC_PENDING);
    assert(run(&m,&q,40)==A733_PMIC_PENDING && m.stops==1 && m.writes==10 && m.status_waits>=20);
    const uint64_t stop_at=m.provider.phase_at;
    m.now=stop_at+A733_PMIC_PHASE_STALL_US-2;assert(m.now>=client_deadline);
    assert(pmic_model_step(&m)==A733_PMIC_PENDING && !m.retained && !m.provider.failed && m.writes==10);
    m.now=stop_at+A733_PMIC_PHASE_STALL_US;
    assert(pmic_model_step(&m)==A733_PMIC_RETAINED && m.retained && m.i2c_held && m.writes==10);
    assert(a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_RETAINED);
    /* A control value other than 0x40 once M_STP clears is an error state. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.stop_control=0x48;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    assert(run(&m,&q,40)==A733_PMIC_RETAINED && m.retained && m.stops==1 && m.writes==10);
    /* Line control: read at admission and after the final STOP only. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.stop_line[0]=0x10;
    const unsigned before=m.line_reads;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    finish(&m,&q,&s);assert(m.line_reads==before+2 && m.stops==6);
    assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.stop_line[5]=0x10;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    assert(run(&m,&q,60)==A733_PMIC_RETAINED && m.retained && m.stops==6);
}
/* The client's deadline decides admission only: each register access costs
 * 1 us and a time read nothing, so a deadline k us after submission falls
 * before the k-th access. A deadline that passes during admission expires the
 * request in the admitting poll, before any transfer write, with the I2C mutex
 * given back and the provider serving the next request; one that passes during
 * the transfer leaves it to run to its end and complete, the client late. */
static void deadline_cases(void)
{
    struct a733_rail_token t;struct a733_pmic_request q;
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    const unsigned reads=m.reads;assert(pmic_model_step(&m)==A733_PMIC_PENDING && !m.writes);
    const unsigned admission=m.reads-reads;
    assert(admission>=7);
    unsigned admitted=0,transferred=0,completed=0,worst=0;
    for(unsigned k=1;k<=260;++k) {
        pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
        m.access_ns=1000;const uint64_t deadline=m.now+k;m.late_after=deadline;
        assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,deadline,&q)==A733_PMIC_PENDING);
        if(k<=admission) {
            assert(pmic_model_step(&m)==A733_PMIC_EXPIRED && !m.writes && !m.retained && !m.i2c_held && !m.provider.failed);
            assert(a733_pmic_result(&m.provider,&q,&(struct a733_pmic_snapshot){0})==A733_PMIC_EXPIRED);
            assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
            /* The provider serves the next request. */
            assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,m.now+1000000,&q)==A733_PMIC_PENDING);
            assert(run(&m,&q,200)==A733_PMIC_COMPLETE && !m.provider.failed);
            ++admitted;continue;
        }
        const enum a733_pmic_status r=run(&m,&q,200);
        assert(r==A733_PMIC_COMPLETE && !m.provider.failed && !m.retained && !m.i2c_held);
        if(m.late){++transferred;if(m.late>worst)worst=m.late;}else ++completed;
    }
    assert(admitted==admission && transferred>=150 && completed);
    printf("deadline: %u admission reads; %u deadlines inside admission expire, %u inside the transfer complete late (up to %u accesses after), %u complete in time\n",
        admission,admitted,transferred,worst,completed);
}
/* Revocation between phases: a clock fault that another core sets while the
 * provider reads the time after a phase stops the transfer before its next
 * access, read or write, for a fault at each time read the provider makes
 * while it holds the I2C mutex, so a fault between any two phases is covered. The
 * poll's entry check and result() would see the fault later, after further
 * bus phases. */
static unsigned revoke_after,revoked,revoked_writes,revoked_reads,held_reads;
static void revoke(struct pmic_model *m)
{
    if(!m->in_time_read || revoked || !m->provider.held || ++held_reads<revoke_after)return;
    a733_power_authority_set(&m->rails.authority,A733_POWER_CLOCK_FAULT);
    revoked=1;revoked_writes=m->writes;revoked_reads=m->reads;
}
static void phase_cases(void)
{
    struct a733_rail_token t;struct a733_pmic_request q;struct a733_pmic_snapshot s;
    unsigned total=0,cases=0;
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    held_reads=0;revoked=0;revoke_after=~0u;m.concurrent=revoke;
    finish(&m,&q,&s);total=held_reads;m.concurrent=0;assert(total>=6);
    for(revoke_after=1;revoke_after<=total;++revoke_after,++cases) {held_reads=0;
        pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
        assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
        revoked=0;m.concurrent=revoke;
        for(unsigned i=0;i<150 && !m.provider.failed;++i)pmic_model_step(&m);
        assert(revoked && m.provider.failed && m.retained && m.i2c_held);
        assert(m.writes==revoked_writes && m.reads==revoked_reads);
        assert(a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_RETAINED);
    }
    /* A provider task that is not scheduled for longer than the stall bound
     * is not a stuck bus: a late poll that finds each phase finished goes on. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,m.now+1000000,&q)==A733_PMIC_PENDING);
    for(unsigned i=0;i<200 && a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_PENDING;++i){
        m.now+=A733_PMIC_PHASE_STALL_US+1000;pmic_model_step(&m);
    }
    assert(!m.provider.failed && a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_COMPLETE && s.programmed_uv==3300000);
    /* The STOP spin starts at the time read after the STOP write. With a
     * 25 us byte and a 5 us edge, a spin from the receive phase's write
     * would end before the next poll's quarter bit. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    m.now_ns=40;m.access_ns=200;m.wire_us=25;m.edge_us=5;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    for(unsigned i=0;i<4000 && !(m.stops==1 && m.provider.waiting &&
        m.trace[m.trace_count-1].address==0x0708300c && m.trace[m.trace_count-1].value==0x58);++i)
        assert(pmic_model_step(&m)==A733_PMIC_PENDING);
    assert(m.stops==1 && m.provider.waiting);
    const uint64_t bit_ns=m.provider.bit_ns,stop_end=m.stop_read+(2*bit_ns+999)/1000,
        respin=m.now+(bit_ns/4+999)/1000;
    uint64_t until=0;
    assert(a733_pmic_work(&m.provider,m.now,&until)&A733_PMIC_WORK_WAITING);
    assert(stop_end>respin && until==stop_end);
    const uint64_t stop_spin_us=stop_end-m.stop_read;
    assert(run(&m,&q,20000)==A733_PMIC_COMPLETE && a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
    printf("phases: revocation at each of %u time reads under the I2C mutex stops the transfer before its next access; "
           "STOP spin ends %llu us after the STOP time read\n",
           cases,(unsigned long long)stop_spin_us);
}
static void rejects_pck_storage_aliases(void)
{
    union {
        struct a733_gpu_resource_client client;
        struct a733_rail_holder holder;
        struct a733_rail_token rail_token;
        struct a733_pmic provider;
        struct a733_pmic_lifetime lifetime;
    } backing={0};
    struct a733_gpu_resource_manager gpu={0};
    struct a733_clock_leases clocks={0};
    struct a733_clock_holder clock_holder;
    struct a733_rail_leases rails={0};
    struct a733_rail_holder rail_holder;
    struct a733_pmic provider={0};
    struct a733_pmic_lifetime lifetime;

    pmic_model_setup(&m);
    assert(a733_gpu_resources_init_clients(&gpu,&m.gpu.ops,&m,&backing.client,1));
    assert(a733_clock_leases_init(&clocks,pmic_model_now,&m,&clock_holder,1));
    const struct a733_rail_binding binding={&clocks,&gpu,900,pmic_model_now,&m};
    assert(!a733_rail_leases_init(&rails,&binding,&backing.holder,1));
    assert(a733_rail_leases_init(&rails,&binding,&rail_holder,1));
    assert(a733_rail_acquire(&rails,10,A733_RAIL_BIT(A733_RAIL_DCDC1),0,1000000,
        &backing.rail_token)==A733_RAIL_INVALID);
    assert(!a733_pmic_init(&backing.provider,&m.provider.config,&m.provider.pmic_bus_ops,&m,&clocks,&rails,&m.pins));
    assert(a733_pmic_init(&provider,&m.provider.config,&m.provider.pmic_bus_ops,&m,&clocks,&rails,&m.pins));
    assert(a733_pmic_identity(&provider,&backing.lifetime)==A733_PMIC_INVALID);
    assert(a733_pmic_identity(&provider,&lifetime)==A733_PMIC_READY);
}
/* A client's fault releases exactly its own claims (a733_rail_retain): its queued request expires and is reaped,
 * the provider and a second client's request keep working, and the faulted client acquires again to restart. */
static void fault_containment_cases(void)
{
    struct a733_pmic_request qa,qb;struct a733_pmic_snapshot s;
    pmic_model_setup(&m);ready(&m);
    struct a733_rail_token a=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1)),b=rail(&m,11,A733_RAIL_BIT(A733_RAIL_CLDO1));
    assert(a733_pmic_submit(&m.provider,10,&a,A733_RAIL_DCDC1,1000000,&qa)==A733_PMIC_PENDING);
    assert(a733_pmic_submit(&m.provider,11,&b,A733_RAIL_CLDO1,1000000,&qb)==A733_PMIC_PENDING);
    assert(a733_rail_retain(&m.rails,&a)==A733_RAIL_READY);
    assert(a733_rail_status(&m.rails,&a)==A733_RAIL_INVALID && a733_rail_status(&m.rails,&b)==A733_RAIL_READY);
    finish(&m,&qb,&s);assert(s.rail==A733_RAIL_CLDO1 && s.programmed_uv==1800000 && !m.provider.failed);
    assert(a733_pmic_reap(&m.provider,&qb)==A733_PMIC_COMPLETE);
    assert(a733_pmic_result(&m.provider,&qa,&s)==A733_PMIC_EXPIRED && a733_pmic_reap(&m.provider,&qa)==A733_PMIC_COMPLETE);
    assert(a733_pmic_live(&m.provider,&m.lifetime)==A733_PMIC_READY);
    a=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&a,A733_RAIL_DCDC1,1000000,&qa)==A733_PMIC_PENDING);
    finish(&m,&qa,&s);assert(s.programmed_uv==3300000 && a733_pmic_reap(&m.provider,&qa)==A733_PMIC_COMPLETE);
    assert(a733_rail_release(&m.rails,&a,m.now+1000000)==A733_RAIL_READY && !m.provider.failed);
    puts("PASS PMIC and rail ledger: a client's fault releases its own claims; the provider and another client keep working");
    /* A provider fault (a bus status the transfer did not expect) ends with S_TWI0 gated and then held in reset, its
     * two bits of the shared R_CCU word cleared and S_TWI1's and S_TWI2's as they were, every PMIC output as it was
     * programmed, a fault order number taken; every client then sees the provider RETAINED. */
    pmic_model_setup(&m);*pmic_model_word(&m,0x0701019c)=0x70007;ready(&m);
    uint8_t outputs[256];memcpy(outputs,m.pmic,sizeof(outputs));
    a=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.fail_phase=2;m.fail_status=0x20;
    assert(a733_pmic_submit(&m.provider,10,&a,A733_RAIL_DCDC1,1000000,&qa)==A733_PMIC_PENDING);
    for(unsigned i=0;i<40 && !m.provider.failed;++i)pmic_model_step(&m);
    assert(m.provider.failed && m.provider.contained==A733_PMIC_CONTAINED && m.provider.fault_order);
    assert(*pmic_model_word(&m,0x0701019c)==0x60006 && m.bgr_writes==2 && !m.register_held);
    assert(!memcmp(outputs,m.pmic,sizeof(outputs)));
    assert(a733_pmic_live(&m.provider,&m.lifetime)==A733_PMIC_RETAINED &&
           a733_pmic_result(&m.provider,&qa,&s)==A733_PMIC_RETAINED);
    assert(a733_pmic_work(&m.provider,0,NULL)==A733_PMIC_WORK_FAILED);
    const uint32_t first=m.provider.fault_order;
    /* A fault that a client finds (here a clock fault in the state word, seen by result) is latched on the client's
     * task; the provider task's next poll takes the fault steps, and only then is RETAIN clear. */
    pmic_model_setup(&m);ready(&m);
    a=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&a,A733_RAIL_DCDC1,1000000,&qa)==A733_PMIC_PENDING);
    a733_power_authority_set(&m.rails.authority,A733_POWER_CLOCK_FAULT);
    assert(a733_pmic_result(&m.provider,&qa,&s)==A733_PMIC_RETAINED && m.provider.failed && !m.provider.contained);
    assert(a733_pmic_work(&m.provider,0,NULL)==(A733_PMIC_WORK_FAILED|A733_PMIC_WORK_RETAIN));
    assert(m.provider.fault_order>first && *pmic_model_word(&m,0x0701019c)==0x10001);
    assert(pmic_model_step(&m)==A733_PMIC_RETAINED && m.provider.contained==A733_PMIC_CONTAINED);
    assert(!*pmic_model_word(&m,0x0701019c) && a733_pmic_work(&m.provider,0,NULL)==A733_PMIC_WORK_FAILED);
    /* The register lock held elsewhere past the fault path's wait: S_TWI0 is left as it was and the record says so. */
    pmic_model_setup(&m);ready(&m);m.registers_busy=1;
    a=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.fail_phase=2;m.fail_status=0x20;
    assert(a733_pmic_submit(&m.provider,10,&a,A733_RAIL_DCDC1,1000000,&qa)==A733_PMIC_PENDING);
    for(unsigned i=0;i<40 && !m.provider.failed;++i)pmic_model_step(&m);
    assert(m.provider.contained==A733_PMIC_CONTAIN_NO_LOCK && *pmic_model_word(&m,0x0701019c)==0x10001 && !m.bgr_writes);
    /* Init from reset: a fault's containment leaves S_TWI0 closed (neighbors set here); a new provider lifetime, with
     * that word and the PMIC outputs as the fault left them, opens S_TWI0 at startup in the Type-C provider's order,
     * reset released then gate opened, reaches READY and completes a request. A word found open is only read. */
    pmic_model_setup(&m);*pmic_model_word(&m,0x0701019c)=0x70007;ready(&m);
    assert(m.bgr_reads==1 && !m.bgr_writes);
    a=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.fail_phase=2;m.fail_status=0x20;
    assert(a733_pmic_submit(&m.provider,10,&a,A733_RAIL_DCDC1,1000000,&qa)==A733_PMIC_PENDING);
    for(unsigned i=0;i<40 && !m.provider.failed;++i)pmic_model_step(&m);
    assert(m.provider.contained==A733_PMIC_CONTAINED && *pmic_model_word(&m,0x0701019c)==0x60006);
    memcpy(outputs,m.pmic,sizeof(outputs));
    pmic_model_setup(&m);*pmic_model_word(&m,0x0701019c)=0x60006;memcpy(m.pmic,outputs,sizeof(outputs));ready(&m);
    assert(*pmic_model_word(&m,0x0701019c)==0x70007 && m.bgr_writes==2 &&
           m.bgr_written[0]==0x70006 && m.bgr_written[1]==0x70007 && !m.register_held && !m.provider.failed);
    a=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&a,A733_RAIL_DCDC1,1000000,&qa)==A733_PMIC_PENDING);
    finish(&m,&qa,&s);assert(s.programmed_uv==3300000 && a733_pmic_reap(&m.provider,&qa)==A733_PMIC_COMPLETE);
    puts("PASS PMIC provider fault: S_TWI0 gated and held in reset, its neighbors and every PMIC output unchanged, the fault order taken; without the register lock, left as it was; a new lifetime opens S_TWI0 from reset and serves a request");
}
static void count_data_write(void *count,uint8_t reg,uint8_t value){(void)reg;(void)value;++*(unsigned *)count;}
int main(int argc,char **argv)
{
    if(argc==2 && !strcmp(argv[1],"--decode")) {
        const enum a733_rail ids[]={A733_RAIL_DCDC1,A733_RAIL_DCDC2,A733_RAIL_DCDC3,A733_RAIL_DCDC4,A733_RAIL_DCDC5,A733_RAIL_DCDC8,A733_RAIL_BLDO5,A733_RAIL_CLDO1};
        const char *names[]={"dcdc1","dcdc2","dcdc3","dcdc4","dcdc5","dcdc8","bldo5","cldo1"};
        for(unsigned i=0;i<8;++i)for(unsigned code=0;code<256;++code){struct a733_pmic_snapshot s;
            assert(a733_pmic_decode(ids[i],255,code,&s));if(s.decoded)printf("%s %u %u\n",names[i],code,s.programmed_uv/1000);}
        return 0;
    }
    rejects_pck_storage_aliases();
    fault_containment_cases();
    pmic_model_setup(&m);ready(&m);
    const enum a733_rail ids[]={A733_RAIL_DCDC1,A733_RAIL_DCDC2,A733_RAIL_DCDC4,A733_RAIL_DCDC8,A733_RAIL_BLDO5,A733_RAIL_CLDO1};
    const unsigned uv[]={3300000,800000,800000,0,1800000,1800000};
    for(unsigned i=0;i<6;++i) {
        struct a733_rail_token t=rail(&m,10+i,A733_RAIL_BIT(ids[i]));struct a733_pmic_request q;
        assert(a733_pmic_submit(&m.provider,t.owner,&t,ids[i],1000000,&q)==A733_PMIC_PENDING);
        assert(a733_rail_release(&m.rails,&t,1000000)!=A733_RAIL_READY);
        struct a733_pmic_snapshot s;finish(&m,&q,&s);
        assert(s.rail==ids[i] && s.enabled && s.decoded==!!uv[i] && s.programmed_uv==uv[i]);
        assert(!m.i2c_held && s.chip==3 && !s.page_before && !s.page_after && !s.revision);
        assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
        assert(a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_INVALID);
    }
    /* DCDC2 supplies SoC/DRAM outside this ledger. Even a sole exclusive
     * software holder cannot retune it. The selector API offers no enable
     * operation; all target bytes, including apparent gate values, refuse
     * before any transport access or queued request. */
    for(unsigned exclusive=0;exclusive<2;++exclusive) {
        pmic_model_setup(&m);ready(&m);
        struct a733_rail_token supply={0};const a733_rail_mask_t mask=A733_RAIL_BIT(A733_RAIL_DCDC2);
        assert(a733_rail_acquire(&m.rails,10,exclusive ? 0 : mask,exclusive ? mask : 0,
            m.now+1000000,&supply)==A733_RAIL_PENDING);
        assert(a733_rail_status(&m.rails,&supply)==A733_RAIL_READY);
        const unsigned reads=m.reads,writes=m.writes;
        for(unsigned target=0;target<256;++target) {
            struct a733_pmic_request refused={0};
            assert(a733_pmic_submit_write(&m.provider,10,&supply,A733_RAIL_DCDC2,30,(uint8_t)target,
                m.now+1000000,&refused)==A733_PMIC_INVALID);
            assert(!refused.id && m.reads==reads && m.writes==writes);
        }
        assert(a733_rail_release(&m.rails,&supply,m.now+1000000)==A733_RAIL_READY);
    }
    /* Power-on of an enabled BLDO5 never writes: its programmed voltage stays. */
    {
        static unsigned data_writes;data_writes=0;
        pmic_model_setup(&m);ready(&m);m.observer=&data_writes;
        m.pmic_written=count_data_write;
        struct a733_rail_token io={0};struct a733_pmic_request request;
        assert(a733_rail_acquire(&m.rails,10,0,A733_RAIL_BIT(A733_RAIL_BLDO5),m.now+1000000,&io)==A733_RAIL_PENDING);
        assert(a733_pmic_submit_power_on(&m.provider,10,&io,A733_RAIL_BLDO5,13,m.now+1000000,&request)==A733_PMIC_PENDING);
        for(unsigned i=0;i<200 && !m.provider.failed;++i)pmic_model_step(&m);
        assert(m.provider.failed && m.retained && !data_writes && m.pmic[0x2e]==13);
        pmic_model_setup(&m);ready(&m);m.observer=&data_writes;m.pmic_written=count_data_write;
        m.pmic[0x21]&=(uint8_t)~4u;m.pmic[0x2e]=0x3a;
        assert(a733_rail_acquire(&m.rails,10,0,A733_RAIL_BIT(A733_RAIL_BLDO5),m.now+1000000,&io)==A733_RAIL_PENDING);
        assert(a733_pmic_submit_power_on(&m.provider,10,&io,A733_RAIL_BLDO5,13,m.now+1000000,&request)==A733_PMIC_PENDING);
        struct a733_pmic_snapshot got;finish(&m,&request,&got);
        assert(data_writes==2 && m.pmic[0x2e]==0x2d && m.pmic[0x21]==0xff && got.enabled && got.decoded &&
            got.programmed_uv==1800000 && got.selector==0x2d && got.enable==0xff && !m.i2c_held);
        assert(a733_pmic_reap(&m.provider,&request)==A733_PMIC_COMPLETE);
        /* The reverse: only the output this driver turned on, at its code; the selector is not written. */
        data_writes=0;
        assert(a733_pmic_submit_power_off(&m.provider,10,&io,A733_RAIL_CLDO1,13,m.now+1000000,&request)==A733_PMIC_INVALID);
        assert(a733_pmic_submit_power_off(&m.provider,10,&io,A733_RAIL_BLDO5,12,m.now+1000000,&request)==A733_PMIC_INVALID);
        assert(a733_pmic_submit_power_off(&m.provider,10,&io,A733_RAIL_BLDO5,13,m.now+1000000,&request)==A733_PMIC_PENDING);
        finish(&m,&request,&got);
        assert(data_writes==1 && m.pmic[0x21]==0xfb && m.pmic[0x2e]==0x2d && !got.enabled && got.enable==0xfb && !m.i2c_held);
        assert(a733_pmic_reap(&m.provider,&request)==A733_PMIC_COMPLETE);
        /* Already off: nothing to turn off, no write. */
        data_writes=0;
        assert(a733_pmic_submit_power_off(&m.provider,10,&io,A733_RAIL_BLDO5,13,m.now+1000000,&request)==A733_PMIC_PENDING);
        for(unsigned i=0;i<200 && !m.provider.failed;++i)pmic_model_step(&m);
        assert(m.provider.failed && !data_writes && m.pmic[0x21]==0xfb);
    }
    /* Independent DMA/autonomous engines refuse before pin transition. */
    const uintptr_t dirty[]={0x07083200,0x07083314,0x07083218,0x0340011c};
    const uint32_t bits[]={1,1,0x100,1u<<11};
    for(unsigned i=0;i<4;++i){pmic_model_setup(&m);*pmic_model_word(&m,dirty[i])|=bits[i];
        assert(pmic_model_step(&m)==A733_PMIC_PENDING);assert(pmic_model_step(&m)==A733_PMIC_RETAINED);
        assert(m.retained && !m.provider.pin.id && !m.writes);}
    /* Arbitration loss never causes STOP, reset, retry or result publication. */
    pmic_model_setup(&m);ready(&m);struct a733_rail_token t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    struct a733_pmic_request q;struct a733_pmic_snapshot s={.programmed_uv=99};
    m.fail_phase=2;m.fail_status=0x38;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    for(unsigned i=0;i<20 && !m.provider.failed;++i)pmic_model_step(&m);
    assert(m.provider.failed && m.retained && m.i2c_held);
    for(unsigned i=0;i<m.trace_count;++i)assert(m.trace[i].address!=0x0708300c || m.trace[i].value!=0x58);
    assert(a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_RETAINED && s.programmed_uv==99);
    assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_RETAINED);
    /* Queued expiry has no bus effects and can be reaped; an admitted request runs to its end. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,200,&q)==A733_PMIC_PENDING);
    m.now=200;assert(pmic_model_step(&m)==A733_PMIC_EXPIRED && !m.writes);
    assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
    /* The bus is still busy when the client's deadline passes: a slow bus that answers is not a stuck one, so the
     * transfer runs to its end, the client reads its result late and the provider stays ready. */
    m.wire_us=1000;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,300,&q)==A733_PMIC_PENDING);
    assert(pmic_model_step(&m)==A733_PMIC_PENDING);assert(pmic_model_step(&m)==A733_PMIC_PENDING);
    m.now=300;assert(pmic_model_step(&m)==A733_PMIC_PENDING && !m.retained && !m.provider.failed);
    for(unsigned i=0;i<2000 && a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_PENDING;++i){m.now+=100;pmic_model_step(&m);}
    assert(a733_pmic_result(&m.provider,&q,&s)==A733_PMIC_COMPLETE && !m.provider.failed && !m.i2c_held);
    assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
    /* Aliased outputs never corrupt the actual provider/registry/rail state. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,
        (struct a733_pmic_request *)&m.pins)==A733_PMIC_INVALID);
    /* Admission snapshots caller token before any callback can replace it. */
    struct a733_rail_token original=t;
    m.replacement=rail(&m,11,A733_RAIL_BIT(A733_RAIL_DCDC1));m.replace_parent=&t;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    assert(t.owner==11 && m.provider.slots[0].borrow.parent.owner==10 &&
        m.provider.slots[0].borrow.parent.id==original.id);
    finish(&m,&q,&s);assert(a733_pmic_reap(&m.provider,&q)==A733_PMIC_COMPLETE);
    /* Two owners queue copied requests; wrong owner cannot consume a result. */
    struct a733_pmic_request first,second,wrong;
    assert(a733_pmic_submit(&m.provider,10,&original,A733_RAIL_DCDC1,1000000,&first)==A733_PMIC_PENDING);
    assert(a733_pmic_submit(&m.provider,11,&t,A733_RAIL_DCDC1,1000000,&second)==A733_PMIC_PENDING);
    wrong=first;wrong.owner=11;
    assert(a733_pmic_result(&m.provider,&wrong,&s)==A733_PMIC_INVALID);
    finish(&m,&first,&s);assert(a733_pmic_reap(&m.provider,&first)==A733_PMIC_COMPLETE);
    finish(&m,&second,&s);assert(a733_pmic_reap(&m.provider,&second)==A733_PMIC_COMPLETE);
    /* STOP timeout retains the bus even after all six wire phases succeeded. */
    pmic_model_setup(&m);ready(&m);t=rail(&m,10,A733_RAIL_BIT(A733_RAIL_DCDC1));m.stop_stall=1;
    assert(a733_pmic_submit(&m.provider,10,&t,A733_RAIL_DCDC1,1000000,&q)==A733_PMIC_PENDING);
    for(unsigned i=0;i<24;++i)assert(pmic_model_step(&m)==A733_PMIC_PENDING);
    m.now=1000000;assert(pmic_model_step(&m)==A733_PMIC_RETAINED && m.retained);
    assert(!a733_pmic_native_address(0x07083018,1) && !a733_pmic_native_address(0x07083314,1) &&
        !a733_pmic_native_address(0x07083014,1));
    stop_cases();deadline_cases();phase_cases();
    puts("PASS actual PMIC state machine, shared rail borrows, six snapshots, engine exclusion, arbitration, admission expiry and a transfer completing past the client deadline, "
         "late and missing STOP status, STOP control error, line control at the final STOP, a stuck phase retained at the stall bound, "
         "revocation between phases, a late poll is no stall, STOP spin from its write");
    return 0;
}
#endif
