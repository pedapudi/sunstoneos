/* SPDX-License-Identifier: GPL-2.0-only */
/* The power-domain owner's PCK600 sequences over modeled registers, with the
 * actual PMIC provider, rail ledger and supply verification
 * (checks/power-domains-model.h).
 *
 * An OFF domain receives the pinned sun60iw2 delay row, each word read back,
 * and one ON command that preserves the other policy bits; an ON domain is
 * adopted without writes; an incoherent domain is refused without writes.
 * Admission requires the verified supply, the rail token and the domain-level
 * reads, and issues no PMIC transaction: supply verification makes 12 per
 * boot. A slow acknowledgement spins at least 50 us, then costs at most one
 * tick per retry and fails by 10 ms plus one tick, retaining the row, its rail
 * pin and the domain. Domain 5 powers off before GPU-local clock/reset
 * shutdown. Domain 4 refuses OFF; its read-only check writes nothing. Output: one JSON
 * line of measurements, then PASS.
 *
 * With one argument, the check also runs the GPU controller through one
 * power-on and power-off with the owner and writes every register write to
 * that path, one "kind bank offset mask value" line each (kind 0 a write, 1 a
 * masked update; bank 0 CCU, 2 PCK at 0x07060000), the format that
 * checks/a733-gpu-power-reference.py compares with the pinned PCK functions.
 * The owner's policy write is recorded as an update of bits 3:0 after the
 * check confirms that it preserved the other bits. */
#include "power-domains-model.h"

static FILE *gpu_trace;
/* CORE6 PPU words 0..0x20 and IDR0; a policy write, or the power-up state,
 * leaves a transition pending that completes at the first status read
 * after GPU clock/reset progress. */
static uint32_t gpu_core[0x24/4]; /* policy..PWCR, by word */
static unsigned gpu_core_pending;
#define GPU_CORE_IDR0 UINT32_C(0x00031001)
static uint32_t policy_before;
static void owner_written(uintptr_t a,uint32_t v)
{
    const unsigned offset=(unsigned)(a-UINT32_C(0x07060000));
    if((offset&0xfff)==0) {
        assert((v&~15u)==(policy_before&~15u));policy_before=v;
        fprintf(gpu_trace,"1 2 %x f %x\n",offset,v&15);
    } else fprintf(gpu_trace,"0 2 %x 0 %x\n",offset,v);
}
static int gpu_now(void *v,uint64_t *out){(void)v;return pmic_model_now(&m,out);}
static int gpu_acquire(void *v,struct a733_gpu_power_resources *out)
{(void)v;*out=(struct a733_gpu_power_resources){A733_GPU_INITIAL_HZ,A733_GPU_SUPPLY_UV};return 1;}
static int gpu_release(void *v){(void)v;return 1;}
static int gpu_read(void *v,enum a733_gpu_power_bank bank,uint32_t off,uint32_t *out)
{
    (void)v;
    if(bank==A733_GPU_CORE) {
        assert(off==0 || off==8 || off==0x14 || off==0x20 || off==0xfb0);
        if(off==8 && gpu_core_pending && (d.ccu_b20&0x80000000) && (d.ccu_b24&0x10001)==0x10001) {
            gpu_core[2]=gpu_core[0];gpu_core_pending=0;
        }
        *out=off==0xfb0 ? GPU_CORE_IDR0 : gpu_core[off/4];return 1;
    }
    uint32_t *w=level_word((bank==A733_GPU_CCU ? CCU_BASE : RCCU_BASE)+off);assert(w);
    /* PLL_GPU0 locks once enabled with its LDO and lock enable. */
    if(bank==A733_GPU_CCU && off==0xe0)*w=(*w&0xe0000000)==0xe0000000 ? *w|(1u<<28) : *w&~(1u<<28);
    *out=*w;return 1;
}
static int gpu_update(void *v,enum a733_gpu_power_bank bank,uint32_t off,uint32_t clear,uint32_t set)
{
    (void)v;
    if(bank==A733_GPU_CORE) {
        assert(clear==UINT32_MAX && ((off==0 && (set==0 || set==8)) || (off==0x20 && !set)));
        gpu_core[off/4]=set;if(!off)gpu_core_pending=1;
        if(gpu_trace)fprintf(gpu_trace,"1 3 %x %x %x\n",off,clear,set);
        return 1;
    }
    assert(bank==A733_GPU_CCU && (off==0xb20 || off==0xb24 || off==0xe0));
    uint32_t *w=level_word(CCU_BASE+off);*w=(*w&~clear)|set;
    if(off==0xb20)*w&=~(1u<<27); /* the update key reads as zero */
    if(gpu_trace)fprintf(gpu_trace,"1 0 %x %x %x\n",off,clear,set);
    return 1;
}
static void gpu_run(struct a733_gpu_power *g,unsigned on)
{
    assert((on ? a733_gpu_power_on(g,m.now+1000000) : a733_gpu_power_off(g,m.now+1000000))==A733_GPU_POWER_AGAIN);
    enum a733_gpu_power_result r;unsigned n=0;
    while((r=a733_gpu_power_poll(g))==A733_GPU_POWER_AGAIN){assert(++n<10);service_step();}
    assert(r==A733_GPU_POWER_OK && g->phase==(on ? A733_GPU_POWER_ON : A733_GPU_POWER_OFF));
}
static void gpu_trace_run(const char *path)
{
    static const struct a733_gpu_power_ops ops={gpu_now,gpu_acquire,gpu_release,gpu_read,gpu_update};
    static struct a733_gpu_power g;struct a733_rail_token t={0};
    domains_model_setup(0x28,23);d.ack_us=0;memset(&g,0,sizeof(g));
    /* The board's power-up CORE6 state: policy 8, status 0, reset PWCR. */
    memset(gpu_core,0,sizeof(gpu_core));gpu_core[0]=8;gpu_core[8]=A733_GPU_CORE_RESET_PWCR;gpu_core_pending=1;
    assert(a733_gpu_power_init(&g,&ops,0) && a733_power_domain_row_init(&g.row,&d.owner,5,9,&t));
    domains_boot();t=domains_rail(9,A733_RAIL_DCDC4);
    gpu_trace=fopen(path,"w");assert(gpu_trace);policy_before=d.ppu[5][0];d.written=owner_written;
    gpu_run(&g,1);
    assert((d.ppu[5][2]&15)==8 && d.ccu_b20==0x90200100 && d.ccu_b24==0x24690001 && d.ccu_e0==0xf9105300);
    assert(g.core_policy==8 && !g.core_status && g.core_config==A733_GPU_CORE_RESET_PWCR && g.core_seen==0xfff &&
           g.core_note[A733_GPU_NOTE_IDR0]==GPU_CORE_IDR0 && gpu_core[2]==8 && !gpu_core[8]);
    gpu_run(&g,0);
    assert((d.ppu[5][2]&15)==0 && d.ccu_b20==0x10200100 && d.ccu_b24==0x24680000 && d.ccu_e0==0x01105300 &&
           d.ppu[5][0]==0xa5a50000);
    d.written=0;assert(!fclose(gpu_trace));gpu_trace=0;
}

static unsigned writes_since(unsigned from)
{unsigned n=0;for(unsigned i=from;i<d.trace_n;++i)n+=d.trace[i].write;return n;}
static unsigned transactions(void){return m.writes;} /* TWI register writes */
static enum a733_power_row_state settle(struct a733_power_domain_row *r,unsigned *steps)
{
    unsigned n=0;
    while(a733_power_domain_state(r)==A733_POWER_ROW_PENDING) {
        assert(++n<20000);if(d.wake_at!=UINT64_MAX && d.wake_at>m.now)m.now=d.wake_at;service_step();
    }
    if(steps)*steps=n;
    return a733_power_domain_state(r);
}
static void setup(void){domains_model_setup(0x28,23);}
/* verified_at: written once, with the owner's clock at the step that first
 * publishes DCDC2 as verified. A settled supply publishes DCDC2 at its own
 * result, before DCDC4; otherwise both rails publish with the done bit. The
 * value is set before the bit is seen and never changes in later steps. */
static void supply_time_case(unsigned settled)
{
    setup();
    struct a733_rail_token t={0};struct a733_power_domain_row r={0};
    assert(a733_power_domain_row_init(&r,&d.owner,1,59,&t));
    if(settled)assert(a733_power_domains_settled_supply(&d.owner));
    uint64_t first=0,start=0,end=0,seen=0,first_step=0;unsigned dcdc4_after=0;
    d.wake_at=0;
    for(unsigned i=0;i<100000 && !(a733_power_authority_load(&m.rails.authority)&A733_POWER_SUPPLY_DONE);++i) {
        if(d.wake_at!=UINT64_MAX && d.wake_at>m.now)m.now=d.wake_at;
        const uint64_t before=m.now;const uint64_t held=d.owner.verified_at;
        service_step();
        /* started_at: the owner's clock at its first step, kept for every later step. */
        if(!i)first_step=before;
        assert(d.owner.started_at>=first_step && d.owner.started_at<=(i?d.owner.started_at:m.now));
        if(!i)first_step=d.owner.started_at;else assert(d.owner.started_at==first_step);
        const unsigned w=a733_power_authority_load(&m.rails.authority);
        if(!(w&A733_POWER_DCDC2_VERIFIED)) {
            assert(!d.owner.verified_at);
            continue;
        }
        if(!seen){seen=1;first=d.owner.verified_at;start=before;end=m.now;dcdc4_after=!(w&A733_POWER_DCDC4_VERIFIED);}
        else assert(d.owner.verified_at==held && held==first);
    }
    assert(seen && first>=start && first<=end && first);
    /* Settled: DCDC2 publishes alone, before DCDC4 and the done bit. */
    assert(dcdc4_after==settled);
    for(unsigned i=0;i<20;++i){m.now+=TICK_US;service_step();}
    assert(d.owner.verified_at==first);
    const unsigned w=a733_power_authority_load(&m.rails.authority);
    assert((w&(A733_POWER_SUPPLY_DONE|A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED))==
        (A733_POWER_SUPPLY_DONE|A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED));
    if(!settled)assert(first>=first_step+A733_POWER_SUPPLY_SETTLE_US);
    printf("verified-at %s %llu step %llu..%llu, first step %llu\n",settled ? "settled" : "boot",
           (unsigned long long)first,(unsigned long long)start,(unsigned long long)end,(unsigned long long)first_step);
}
/* Holds the rail ledger busy from the first time read after the verification
 * request is queued until the provider expires it, so the request cannot be
 * activated: 1 armed, 2 holding, 3 released after the expiry. */
static unsigned hold_ledger;
static void ledger_hook(struct pmic_model *p)
{
    (void)p;
    if(hold_ledger==1 && d.owner.supply_request.id){atomic_store(&m.rails.busy,1);hold_ledger=2;}
    if(hold_ledger!=2)return;
    for(unsigned i=0;i<A733_PMIC_REQUESTS;++i)if(m.provider.slots[i].state==4) {
        assert(a733_power_authority_load(&m.rails.authority)&A733_POWER_SUPPLY_DONE);
        atomic_store(&m.rails.busy,0);hold_ledger=3;
    }
}
/* Inject elapsed time or one clock failure after a real target-status read.
 * These callbacks retain the ordinary register/clock model everywhere else. */
static uint64_t target_read_finish;
static unsigned target_clock_fault,target_injected,clock_fault_pending;
static unsigned fault_domain=5;
static int deadline_read(void *v,uintptr_t address,uint32_t *out)
{
    const int result=owner_read(v,address,out);
    if(address==A733_POWER_PCK_DOMAIN(fault_domain)+8 && !target_injected) {
        ++target_injected;
        if(target_read_finish)m.now=target_read_finish;
        clock_fault_pending=target_clock_fault;
    }
    return result;
}
static int deadline_clock(void *v,uint64_t *out)
{
    const unsigned fault=clock_fault_pending;clock_fault_pending=0;
    if(fault==1)return 0;
    if(fault==2){*out=0;return 1;}
    return pmic_model_now(v,out);
}
static void transition_deadlines(void)
{
    /* Complete a genuine ON or OFF request just before, at or after its
     * deadline. Later acknowledgements keep the actual row/rail pin. */
    for(unsigned on=0;on<2;++on)for(unsigned mode=0;mode<7;++mode) {
        setup();
        struct a733_rail_token token={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,5,76,&token));
        domains_boot();token=domains_rail(76,A733_RAIL_DCDC4);
        if(!on) {
            assert(a733_power_domain_request(&row,1));service_step();
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON);
        }
        d.stall[5]=1;
        assert(a733_power_domain_request(&row,on));service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_PENDING && row.counted);
        const uint64_t deadline=d.owner.domain[2].deadline;
        m.now=mode==1 ? deadline : mode==2 ? deadline+1 : deadline-1;
        m.now_step=0;d.stall[5]=0;d.ack_at[5]=0;
        target_read_finish=mode==3 ? deadline : mode==4 ? deadline+1 : 0;
        target_clock_fault=mode==5 ? 1 : mode==6 ? 2 : 0;
        target_injected=clock_fault_pending=0;
        d.owner.ops.read=deadline_read;m.provider.pmic_bus_ops.now=deadline_clock;
        const unsigned from=d.trace_n,reads=d.ppu_reads;
        service_step();
        assert(!writes_since(from));
        assert(target_injected==(mode==1 || mode==2 ? 0u : 1u));
        assert(d.ppu_reads-reads==target_injected);
        if(!mode) {
            assert(a733_power_domain_state(&row)==(on ? A733_POWER_ROW_ON : A733_POWER_ROW_OFF));
            assert(row.counted==on && d.owner.domain[2].count==on && !d.owner.failed);
        } else {
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_FAILED && row.counted && d.owner.domain[2].count==1);
            assert(a733_power_authority_load(&m.rails.authority)&A733_POWER_DOMAIN5_FAULT);
            assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_BUSY);
            assert(d.owner.failed==(mode>=5));
        }
    }
    /* An earlier session deadline bounds both directions. A session that
     * already expired cannot write a delay row or a power policy. */
    for(unsigned on=0;on<2;++on)for(unsigned expired=0;expired<2;++expired) {
        setup();
        struct a733_rail_token token={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,5,77,&token));
        domains_boot();token=domains_rail(77,A733_RAIL_DCDC4);
        if(!on) {
            assert(a733_power_domain_request(&row,1));service_step();
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON);
        }
        d.owner.config.deadline=m.now+(expired ? 0 : 1000);
        const unsigned from=d.trace_n;
        d.stall[5]=1;assert(a733_power_domain_request(&row,on));service_step();
        if(!expired) {
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_PENDING);
            assert(d.owner.domain[2].deadline==d.owner.config.deadline);
            m.now=d.owner.config.deadline;m.now_step=0;d.stall[5]=0;d.ack_at[5]=0;
            const unsigned reads=d.ppu_reads;service_step();assert(d.ppu_reads==reads);
        } else assert(!writes_since(from));
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_FAILED && row.counted);
        assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_BUSY);
    }
}
static const unsigned delay_offsets[]={0x170,0x174,0xc00,0xc04,0xc10};
static const uint32_t delay_values[]={0x1f1f1f,0x1f1f,0x08080808,0x0808,8};
static unsigned delay_fault,delay_index,delay_hits;
static int delay_write(void *v,uintptr_t a,uint32_t value)
{
    const int result=owner_write(v,a,value);
    if(delay_fault==1 && a==A733_POWER_PCK_DOMAIN(fault_domain)+delay_offsets[delay_index]) {
        ++delay_hits;return 0; /* the write may already have reached the device */
    }
    return result;
}
static int delay_read(void *v,uintptr_t a,uint32_t *out)
{
    const int result=owner_read(v,a,out);
    if(delay_fault>=2 && a==A733_POWER_PCK_DOMAIN(fault_domain)+delay_offsets[delay_index]) {
        ++delay_hits;
        if(delay_fault==2)return 0;
        if(delay_fault==3)*out^=1;
        if(delay_fault==4)m.now=d.owner.config.deadline;
        if(delay_fault>=5)clock_fault_pending=delay_fault-4;
    }
    return result;
}
static void npu_transition_failures(void)
{
    fault_domain=4;
    for(unsigned fault=1;fault<=6;++fault)for(unsigned index=0;index<(fault<=3 ? 5u : 1u);++index) {
        setup();d.ack_us=0;
        struct a733_rail_token token={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,4,78,&token));
        domains_boot();token=domains_rail(78,A733_RAIL_DCDC2);
        delay_fault=fault;delay_index=fault<=3 ? index : 4;delay_hits=clock_fault_pending=0;
        d.owner.ops.read=delay_read;d.owner.ops.write=delay_write;m.provider.pmic_bus_ops.now=deadline_clock;
        assert(a733_power_domain_request(&row,1));service_step();
        assert(delay_hits==1 && a733_power_domain_state(&row)==A733_POWER_ROW_FAILED && row.counted);
        assert((d.ppu[4][0]&15)==0 && (d.ppu[4][2]&15)==0);
        assert(a733_power_authority_load(&m.rails.authority)&A733_POWER_DOMAIN4_FAULT);
        assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_BUSY);
        delay_fault=0;
    }
    for(unsigned on=1;on<2;++on)for(unsigned mode=0;mode<7;++mode) {
        setup();
        struct a733_rail_token token={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,4,76,&token));
        domains_boot();token=domains_rail(76,A733_RAIL_DCDC2);
        if(!on){assert(a733_power_domain_request(&row,1));service_step();}
        d.stall[4]=1;assert(a733_power_domain_request(&row,on));service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_PENDING && row.counted);
        const uint64_t deadline=d.owner.domain[1].deadline;
        m.now=mode==1 ? deadline : mode==2 ? deadline+1 : deadline-1;
        m.now_step=0;d.stall[4]=0;d.ack_at[4]=0;
        target_read_finish=mode==3 ? deadline : mode==4 ? deadline+1 : 0;
        target_clock_fault=mode==5 ? 1 : mode==6 ? 2 : 0;
        target_injected=clock_fault_pending=0;
        d.owner.ops.read=deadline_read;m.provider.pmic_bus_ops.now=deadline_clock;
        service_step();
        assert(target_injected==(mode==1 || mode==2 ? 0u : 1u));
        assert(a733_power_domain_state(&row)==(!mode ? (on ? A733_POWER_ROW_ON : A733_POWER_ROW_OFF) : A733_POWER_ROW_FAILED));
        assert(row.counted==(!mode ? on : 1));
    }
    fault_domain=5;
    puts("PASS domain4: 18 ON delay I/O/readback/time failures and seven exact ON deadline/clock cases");
}
static void delay_trace(unsigned from,unsigned initialized,unsigned on)
{
    unsigned n=0;
    for(unsigned i=from;i<d.trace_n;++i) {
        const struct access *a=&d.trace[i];
        assert(a->address<A733_POWER_PCK_DOMAIN(4) || a->address>=A733_POWER_PCK_DOMAIN(5));
        if(!a->write)continue;
        if(initialized && n<5) {
            assert(a->address==A733_POWER_PCK_DOMAIN(5)+delay_offsets[n] && a->value==delay_values[n]);
            assert(i+1<d.trace_n && !d.trace[i+1].write && d.trace[i+1].address==a->address &&
                   d.trace[i+1].value==a->value);
        } else assert(n==(initialized ? 5u : 0u) && a->address==A733_POWER_PCK_DOMAIN(5) &&
                      a->value==(0xa5a50000u|(on ? 8u : 0u)));
        ++n;
    }
    assert(n==(initialized ? 6u : 1u));
}
static void transition_delays(void)
{
    /* The new flag uses existing padding, preserving every old field offset. */
    _Static_assert(sizeof(struct a733_power_domain)==32 && offsetof(struct a733_power_domain,id)==0 &&
        offsetof(struct a733_power_domain,state)==4 && offsetof(struct a733_power_domain,count)==8 &&
        offsetof(struct a733_power_domain,delays_ready)==12 &&
        offsetof(struct a733_power_domain,command_at)==16 && offsetof(struct a733_power_domain,deadline)==24,
        "power-domain layout is unchanged");
    for(unsigned inherited=0;inherited<2;++inherited) {
        setup();d.ack_us=0;d.ppu[5][0]|=inherited*8;d.ppu[5][2]|=inherited*8;
        d.ppu[4][0]|=8;d.ppu[4][2]|=8;d.ppu[4][0x170/4]=0x12345678;
        uint32_t npu[0x1000/4];memcpy(npu,d.ppu[4],sizeof(npu));
        struct a733_rail_token token={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,5,77,&token));
        domains_boot();token=domains_rail(77,A733_RAIL_DCDC4);
        for(unsigned cycle=0;cycle<2;++cycle) {
            unsigned from=d.trace_n;
            assert(a733_power_domain_request(&row,1));service_step();
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON && row.counted);
            if(inherited && !cycle)assert(!writes_since(from) && !d.owner.domain[2].delays_ready);
            else delay_trace(from,1,1);
            from=d.trace_n;
            assert(a733_power_domain_request(&row,0));service_step();
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_OFF && !row.counted &&
                   d.owner.domain[2].delays_ready);
            delay_trace(from,inherited && !cycle,0);
        }
        assert(!memcmp(npu,d.ppu[4],sizeof(npu)) && d.owner.domain[1].state==A733_POWER_DOMAIN_UNKNOWN);
        assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_READY);
        printf("delay initialization: inherited %s, two ON/OFF cycles, retained NPU untouched\n",inherited ? "ON" : "OFF");
    }
    /* Fault each first-OFF delay write/read/readback. Also cross the deadline
     * or fail/regress time after the last readback, before the policy write. */
    unsigned faults=0;
    for(unsigned fault=1;fault<=6;++fault)for(unsigned index=0;index<(fault<=3 ? 5u : 1u);++index) {
        setup();d.ack_us=0;d.ppu[5][0]|=8;d.ppu[5][2]|=8;
        struct a733_rail_token token={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,5,78,&token));
        domains_boot();token=domains_rail(78,A733_RAIL_DCDC4);
        assert(a733_power_domain_request(&row,1));service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON && !d.owner.domain[2].delays_ready);
        delay_fault=fault;delay_index=fault<=3 ? index : 4;delay_hits=clock_fault_pending=0;
        d.owner.ops.read=delay_read;d.owner.ops.write=delay_write;m.provider.pmic_bus_ops.now=deadline_clock;
        const unsigned from=d.trace_n;
        assert(a733_power_domain_request(&row,0));service_step();
        assert(delay_hits==1 && a733_power_domain_state(&row)==A733_POWER_ROW_FAILED && row.counted);
        assert(d.owner.domain[2].delays_ready==(fault>=4));
        assert(a733_power_authority_load(&m.rails.authority)&A733_POWER_DOMAIN5_FAULT);
        assert(d.ppu[5][0]==0xa5a50008 && d.ppu[5][2]==0x42000008);
        for(unsigned i=from;i<d.trace_n;++i)assert(!d.trace[i].write ||
            (d.trace[i].address>A733_POWER_PCK_DOMAIN(5) && d.trace[i].address<A733_POWER_PCK_DOMAIN(5)+0x1000));
        assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_BUSY);
        delay_fault=0;const unsigned retained=d.trace_n;
        assert(a733_power_domain_request(&row,1));service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_FAILED && !writes_since(retained));
        ++faults;
    }
    printf("delay initialization: %u injected failures retain row/pin without policy write or revival\n",faults);
    /* After a domain-5 OFF, 0xc10 reads bits 23:16 set, 0x00ff0008, and a
     * write keeps them (board-session-20261025-9, s12-gpo-run). The next ON
     * compares the low 16 bits of its readback and powers the domain on. */
    setup();d.ack_us=0;d.top5_gates=1;d.ppu[5][0]|=8;d.ppu[5][2]|=8;
    struct a733_rail_token token={0};struct a733_power_domain_row row={0};
    assert(a733_power_domain_row_init(&row,&d.owner,5,79,&token));
    domains_boot();token=domains_rail(79,A733_RAIL_DCDC4);
    assert(a733_power_domain_request(&row,1));service_step();
    assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON);
    assert(a733_power_domain_request(&row,0));
    for(unsigned i=0;i<8 && a733_power_domain_state(&row)!=A733_POWER_ROW_OFF;++i)service_step();
    assert(a733_power_domain_state(&row)==A733_POWER_ROW_OFF && d.ppu[5][0xc10/4]==0x00ff0008);
    assert(a733_power_domain_request(&row,1));
    for(unsigned i=0;i<8 && a733_power_domain_state(&row)!=A733_POWER_ROW_ON;++i)service_step();
    assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON && (d.ppu[5][2]&15)==8 && d.ppu[5][0xc10/4]==0x00ff0008);
    puts("delay initialization: an ON after a domain-5 OFF admits 0xc10 bits 23:16");
}


/* The register accesses of domains 1, 4 and 5 for an ON from OFF, an
 * adoption, the read-only check and (domain 5) an OFF, one "write address
 * value" line each. checks/power-domains-owner.py compares this output with
 * checks/data/power-domains-traces.txt, made from the owner before domain 2
 * was added. */
static void print_trace(const char *what,unsigned id,unsigned from)
{
    for(unsigned i=from;i<d.trace_n;++i)
        printf("%s %u %u 0x%08lx 0x%08x\n",what,id,d.trace[i].write,(unsigned long)d.trace[i].address,d.trace[i].value);
}
static void domain_traces(void)
{
    const unsigned ids[]={1,4,5};
    for(unsigned k=0;k<3;++k)for(unsigned adopted=0;adopted<2;++adopted) {
        const unsigned id=ids[k];
        setup();d.ack_us=0;
        if(adopted){d.ppu[id][0]|=8;d.ppu[id][2]|=8;}
        struct a733_rail_token t={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,id,60,&t));
        domains_boot();t=domains_rail(60,id==5 ? A733_RAIL_DCDC4 : A733_RAIL_DCDC2);
        unsigned from=d.trace_n;
        assert(a733_power_domain_check(&d.owner,id,NULL)==1);
        print_trace(adopted ? "check-on" : "check-off",id,from);
        from=d.trace_n;assert(a733_power_domain_request(&row,1));service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON);
        print_trace(adopted ? "adopt" : "on",id,from);
        if(id==5) {
            from=d.trace_n;assert(a733_power_domain_request(&row,0));service_step();
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_OFF);
            print_trace(adopted ? "off-adopted" : "off",id,from);
        }
    }
}

/* Domain 2 (VE_DEC). Its master gates are critical clocks that the decoder
 * handles, so the owner reads none of them; its supply is DCDC2. */
static unsigned gate_reads_since(unsigned from)
{
    unsigned n=0;
    for(unsigned i=from;i<d.trace_n;++i)
        n+=!d.trace[i].write && (d.trace[i].address==CCU_BASE+0x5c0 || d.trace[i].address==CCU_BASE+0x5e0);
    return n;
}
static struct a733_power_domain_row d2_row;
static struct a733_rail_token d2_token;
static void d2_setup(uint32_t policy,uint32_t status,unsigned measure)
{
    setup();
    d.ppu[2][0]=(d.ppu[2][0]&~15u)|policy;d.ppu[2][2]=(d.ppu[2][2]&~15u)|status;
    d2_row=(struct a733_power_domain_row){0};d2_token=(struct a733_rail_token){0};
    assert(a733_power_domain_row_init(&d2_row,&d.owner,2,80,&d2_token));
    if(measure)assert(a733_power_domains_measure_transitions(&d.owner));
    domains_boot();d2_token=domains_rail(80,A733_RAIL_DCDC2);
}
/* The record a consumer reads is the row's copy, which the owner publishes with each answer: it must equal the
 * owner's own record of domain 2, field by field. */
static const struct a733_power_transition *d2_record(void)
{
    const struct a733_power_transition *r=&d2_row.transition,*o=&d.owner.transition[3];
    assert(r->policy_before==o->policy_before && r->status_before==o->status_before &&
           r->policy_written==o->policy_written && r->first_word==o->first_word && r->pending_word==o->pending_word &&
           r->reached_word==o->reached_word && r->all_and==o->all_and && r->all_or==o->all_or && r->reads==o->reads &&
           r->spin_reads==o->spin_reads && r->commands==o->commands && r->command_at==o->command_at &&
           r->first_at==o->first_at && r->pending_at==o->pending_at && r->reached_at==o->reached_at);
    return r;
}
static void domain2_cases(void)
{
    /* OFF to ON with every VE gate closed and bit 8 set in policy and status:
     * no gate read, the delay row and one ON command, a slow acknowledgement
     * past the spin, and the transition record. */
    d2_setup(0,0,0);d.ccu_5c0=d.ccu_5e0=0;d.ppu[2][0]|=0x100;d.ppu[2][2]|=0x100;d.ack_us=120;
    unsigned from=d.trace_n;
    assert(a733_power_domain_request(&d2_row,1));service_step();
    assert(a733_power_domain_state(&d2_row)==A733_POWER_ROW_PENDING);
    assert(settle(&d2_row,NULL)==A733_POWER_ROW_ON && (d.ppu[2][0]&15)==8);
    assert(!gate_reads_since(from));
    const uintptr_t base=A733_POWER_PCK_DOMAIN(2);
    unsigned n=0;
    for(unsigned i=from;i<d.trace_n;++i)if(d.trace[i].write) {
        if(n<5)printf("domain2-delay 0x%03lx 0x%08x\n",(unsigned long)(d.trace[i].address-base),d.trace[i].value);
        else {
            assert(n==5 && d.trace[i].address==base && d.trace[i].value==0xa5a50108); /* bits other than 3:0 kept */
            printf("domain2-policy 0x%08x\n",d.trace[i].value);
        }
        ++n;
    }
    assert(n==6);
    const struct a733_power_transition *r=d2_record();
    assert(r->commands==1 && r->policy_before==0xa5a50100 && (r->status_before&0x10f)==0x100);
    assert(r->policy_written==0xa5a50108 && r->reads>=3 && r->spin_reads>=1 && r->spin_reads<r->reads);
    assert((r->first_word&15)==0 && (r->pending_word&15)==0 && (r->reached_word&15)==8);
    assert(r->first_at>=r->command_at && r->pending_at>=r->first_at && r->reached_at>r->pending_at);
    assert(r->reached_at-r->command_at>=110 && r->pending_at-r->command_at<120);
    assert((r->all_and&0x100) && (r->all_or&0x100) && (r->all_or&15)==8 && !(r->all_and&15));
    printf("domain2-record {\"reads\":%u,\"spin_reads\":%u,\"to_target_us\":%llu,\"last_pending_us\":%llu}\n",
        r->reads,r->spin_reads,(unsigned long long)(r->reached_at-r->command_at),
        (unsigned long long)(r->pending_at-r->command_at));
    /* Domain 2 does not power off. */
    assert(!a733_power_domain_request(&d2_row,0) && d2_row.counted);
    assert(a733_rail_release(&m.rails,&d2_token,m.now+1000)==A733_RAIL_BUSY);

    /* The same acknowledgement with measure_transitions: status read back to
     * back from the command to the target within one service step. */
    d2_setup(0,0,1);d.ack_us=3000;
    assert(a733_power_domain_request(&d2_row,1));service_step();
    assert(a733_power_domain_state(&d2_row)==A733_POWER_ROW_ON);
    r=d2_record();
    assert(r->commands==1 && r->spin_reads==r->reads && r->reads>=100);
    /* The model acknowledges ack_us after the write; command_at follows the
     * write by the clock reads in between. */
    assert(r->reached_at-r->command_at>=2990 && r->reached_at-r->command_at<=3010 && r->reached_at-r->pending_at<=10);
    printf("domain2-measured {\"reads\":%u,\"to_target_us\":%llu,\"bracket_us\":%llu}\n",r->reads,
        (unsigned long long)(r->reached_at-r->command_at),(unsigned long long)(r->reached_at-r->pending_at));
    /* Measured, but never acknowledged: back to back until the bound, then FAILED. */
    d2_setup(0,0,1);d.stall[2]=1;
    assert(a733_power_domain_request(&d2_row,1));service_step();
    assert(a733_power_domain_state(&d2_row)==A733_POWER_ROW_FAILED && d2_row.counted);
    r=d2_record();
    assert(r->reads==r->spin_reads && !r->reached_at && !r->reached_word);
    assert(r->pending_at-r->command_at<A733_POWER_PCK_BOUND_US && r->pending_at-r->command_at>=A733_POWER_PCK_BOUND_US-10);

    /* Adopted ON, gates closed: no write, no gate read, no command. */
    d2_setup(8,8,0);d.ccu_5c0=d.ccu_5e0=0;d.ppu[2][2]|=0x100;
    from=d.trace_n;
    assert(a733_power_domain_request(&d2_row,1));service_step();
    assert(a733_power_domain_state(&d2_row)==A733_POWER_ROW_ON && !writes_since(from) && !gate_reads_since(from));
    r=d2_record();
    assert(!r->commands && !r->reads && (r->policy_before&15)==8 && r->status_before==(d.ppu[2][2]));

    /* Incoherent or unknown: refused with no write and only bit 14 set; a
     * domain-1 row is still admitted afterwards. */
    const uint32_t bad[][2]={{8,0},{0,8},{4,4}};
    for(unsigned k=0;k<3;++k) {
        setup();d.ppu[2][0]|=bad[k][0];d.ppu[2][2]|=bad[k][1];d.ack_us=0;
        d2_row=(struct a733_power_domain_row){0};d2_token=(struct a733_rail_token){0};
        struct a733_power_domain_row de={0};struct a733_rail_token de_token={0};
        assert(a733_power_domain_row_init(&d2_row,&d.owner,2,81,&d2_token));
        assert(a733_power_domain_row_init(&de,&d.owner,1,82,&de_token));
        domains_boot();d2_token=domains_rail(81,A733_RAIL_DCDC2);de_token=domains_rail(82,A733_RAIL_DCDC2);
        from=d.trace_n;assert(a733_power_domain_request(&d2_row,1));service_step();
        assert(a733_power_domain_state(&d2_row)==A733_POWER_ROW_REFUSED && !writes_since(from));
        const unsigned w=a733_power_authority_load(&m.rails.authority);
        assert((w&(A733_POWER_DOMAIN1_FAULT|A733_POWER_DOMAIN2_FAULT|A733_POWER_DOMAIN4_FAULT|A733_POWER_DOMAIN5_FAULT))==
            A733_POWER_DOMAIN2_FAULT);
        assert(a733_power_domain_request(&de,1));service_step();
        assert(a733_power_domain_state(&de)==A733_POWER_ROW_ON);
    }

    /* A domain-2 power-on that times out: FAILED with only bit 14, the row
     * and its pin retained, and a domain-4 row still admitted. */
    struct a733_power_domain_row npu={0};struct a733_rail_token npu_token={0};
    /* Rows register before the service runs: start again with both. */
    setup();d.stall[2]=1;
    d2_row=(struct a733_power_domain_row){0};d2_token=(struct a733_rail_token){0};
    assert(a733_power_domain_row_init(&d2_row,&d.owner,2,83,&d2_token));
    assert(a733_power_domain_row_init(&npu,&d.owner,4,84,&npu_token));
    domains_boot();d2_token=domains_rail(83,A733_RAIL_DCDC2);npu_token=domains_rail(84,A733_RAIL_DCDC2);
    assert(a733_power_domain_request(&d2_row,1));
    service_until(m.now+A733_POWER_PCK_BOUND_US+2*TICK_US); /* per-tick reads to the bound */
    assert(a733_power_domain_state(&d2_row)==A733_POWER_ROW_FAILED && d2_row.counted);
    assert((a733_power_authority_load(&m.rails.authority)&(A733_POWER_DOMAIN2_FAULT|A733_POWER_DOMAIN4_FAULT))==
        A733_POWER_DOMAIN2_FAULT);
    assert(a733_rail_release(&m.rails,&d2_token,m.now+1000)==A733_RAIL_BUSY);
    d.ack_us=0;assert(a733_power_domain_request(&npu,1));
    service_step();assert(a733_power_domain_state(&npu)==A733_POWER_ROW_ON);
    puts("PASS domain 2: no gate read, delay row and ON command, adoption, refusals with bit 14 alone, "
         "timeout retention, no power-off, transition record, back-to-back measurement");
}
/* Domain 3 (VE_ENC), the video encoder's: the same profile as domain 2 (no gate read, DCDC2), on its own slot and
 * fault bit. A request writes the delay row and the ON command at domain 3's PPU block and nothing in another's. */
static void domain3_cases(void)
{
    struct a733_power_domain_row row={0};struct a733_rail_token token={0};
    setup();d.ppu[3][0]=(d.ppu[3][0]&~15u);d.ppu[3][2]=(d.ppu[3][2]&~15u);d.ccu_5c0=d.ccu_5e0=0;d.ack_us=0;
    assert(a733_power_domain_row_init(&row,&d.owner,3,90,&token));
    domains_boot();token=domains_rail(90,A733_RAIL_DCDC2);
    unsigned from=d.trace_n;
    assert(a733_power_domain_request(&row,1));service_step();
    assert(settle(&row,NULL)==A733_POWER_ROW_ON && (d.ppu[3][0]&15)==8 && (d.ppu[3][2]&15)==8);
    assert(!gate_reads_since(from));
    unsigned n=0;
    for(unsigned i=from;i<d.trace_n;++i)if(d.trace[i].write) {
        assert(d.trace[i].address>=A733_POWER_PCK_DOMAIN(3) && d.trace[i].address<A733_POWER_PCK_DOMAIN(3)+0x1000);++n;
    }
    assert(n==6 && d.owner.transition[4].commands==1 && row.transition.commands==1);
    /* Adopted ON: no write. */
    setup();d.ppu[3][0]|=8;d.ppu[3][2]|=8;d.ack_us=0;row=(struct a733_power_domain_row){0};token=(struct a733_rail_token){0};
    assert(a733_power_domain_row_init(&row,&d.owner,3,91,&token));
    domains_boot();token=domains_rail(91,A733_RAIL_DCDC2);
    from=d.trace_n;assert(a733_power_domain_request(&row,1));service_step();
    assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON && !writes_since(from) && !d.owner.transition[4].commands);
    /* Incoherent: refused with no write and only bit 15. */
    setup();d.ppu[3][0]|=8;d.ack_us=0;row=(struct a733_power_domain_row){0};token=(struct a733_rail_token){0};
    assert(a733_power_domain_row_init(&row,&d.owner,3,92,&token));
    domains_boot();token=domains_rail(92,A733_RAIL_DCDC2);
    from=d.trace_n;assert(a733_power_domain_request(&row,1));service_step();
    assert(a733_power_domain_state(&row)==A733_POWER_ROW_REFUSED && !writes_since(from));
    assert((a733_power_authority_load(&m.rails.authority)&(A733_POWER_DOMAIN1_FAULT|A733_POWER_DOMAIN2_FAULT|
        A733_POWER_DOMAIN3_FAULT|A733_POWER_DOMAIN4_FAULT|A733_POWER_DOMAIN5_FAULT))==A733_POWER_DOMAIN3_FAULT);
    puts("PASS domain 3: no gate read, delay row and ON command in its own block, adoption, incoherent refusal on bit 15");
}
/* Domains 0 (VI) and 10 (VO1), the camera's and the HDMI output's: domain 2's profile (no gate read, DCDC2, no
 * power-off), each on its own slot and fault bit. For each: OFF to ON with every gate closed writes the delay row and
 * the ON command in its own block only (printed for checks/power-domains-owner.py to compare with the vendor's VI and
 * VO1 rows); found ON it is adopted with no write; an OFF request is refused at the row and the rail stays pinned; a
 * row whose token does not hold DCDC2 (never acquired, another owner's, or DCDC4 alone) is refused with no PPU access
 * and no fault bit, and the same row is admitted once its token holds DCDC2; an incoherent domain is refused with its
 * own fault bit alone; a power-on that is never acknowledged fails with its own bit and leaves a domain-1 row
 * admissible. */
static void domain_0_10_cases(void)
{
    static const unsigned ids[]={0,10},slots[]={5,6};
    static const unsigned faults[]={A733_POWER_DOMAIN0_FAULT,A733_POWER_DOMAIN10_FAULT};
    const unsigned all=A733_POWER_DOMAIN0_FAULT|A733_POWER_DOMAIN1_FAULT|A733_POWER_DOMAIN2_FAULT|
        A733_POWER_DOMAIN3_FAULT|A733_POWER_DOMAIN4_FAULT|A733_POWER_DOMAIN5_FAULT|A733_POWER_DOMAIN10_FAULT;
    for(unsigned k=0;k<2;++k) {
        const unsigned id=ids[k];const uintptr_t base=A733_POWER_PCK_DOMAIN(id);
        struct a733_power_domain_row row={0};struct a733_rail_token token={0};
        /* OFF to ON. */
        setup();d.ccu_5c0=d.ccu_5e0=0;d.ack_us=120;
        assert(a733_power_domain_row_init(&row,&d.owner,id,100+id,&token));
        domains_boot();token=domains_rail(100+id,A733_RAIL_DCDC2);
        unsigned from=d.trace_n;
        assert(a733_power_domain_request(&row,1));service_step();
        assert(settle(&row,NULL)==A733_POWER_ROW_ON && (d.ppu[id][0]&15)==8 && (d.ppu[id][2]&15)==8);
        assert(!gate_reads_since(from) && !(a733_power_authority_load(&m.rails.authority)&all));
        unsigned n=0;
        for(unsigned i=from;i<d.trace_n;++i) {
            assert(d.trace[i].address==RCCU_BASE+0x1ac || (d.trace[i].address>=base && d.trace[i].address<base+0x1000));
            if(!d.trace[i].write)continue;
            if(n<5)printf("domain%u-delay 0x%03lx 0x%08x\n",id,(unsigned long)(d.trace[i].address-base),d.trace[i].value);
            else {assert(n==5 && d.trace[i].address==base);printf("domain%u-policy 0x%08x\n",id,d.trace[i].value);}
            ++n;
        }
        assert(n==6 && d.owner.transition[slots[k]].commands==1 && row.transition.commands==1);
        /* No power-off: the request is refused before the owner sees it, and the pin holds the rail. */
        assert(!a733_power_domain_request(&row,0) && row.counted && a733_power_domain_state(&row)==A733_POWER_ROW_ON);
        assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_BUSY);

        /* Found ON: adopted with no write and no command. */
        setup();d.ppu[id][0]|=8;d.ppu[id][2]|=8;d.ack_us=0;row=(struct a733_power_domain_row){0};token=(struct a733_rail_token){0};
        assert(a733_power_domain_row_init(&row,&d.owner,id,110+id,&token));
        domains_boot();token=domains_rail(110+id,A733_RAIL_DCDC2);
        from=d.trace_n;assert(a733_power_domain_request(&row,1));service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON && !writes_since(from) &&
               !d.owner.transition[slots[k]].commands && row.counted);

        /* The rail not held: refused with no PPU access and no fault bit, each time. */
        setup();d.ack_us=0;row=(struct a733_power_domain_row){0};token=(struct a733_rail_token){0};
        assert(a733_power_domain_row_init(&row,&d.owner,id,120+id,&token));
        domains_boot();
        for(unsigned c=0;c<3;++c) {
            if(c==1)token=domains_rail(130+id,A733_RAIL_DCDC2);  /* another owner's token */
            if(c==2){assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_READY);
                     token=domains_rail(120+id,A733_RAIL_DCDC4);} /* the row's owner, the wrong rail */
            const unsigned reads=d.ppu_reads,writes=d.ppu_writes;
            assert(a733_power_domain_request(&row,1));service_step();
            assert(a733_power_domain_state(&row)==A733_POWER_ROW_REFUSED && !row.counted);
            assert(d.ppu_reads==reads && d.ppu_writes==writes && !(a733_power_authority_load(&m.rails.authority)&all));
        }
        assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_READY);
        token=domains_rail(120+id,A733_RAIL_DCDC2);
        assert(a733_power_domain_request(&row,1));service_step();
        assert(settle(&row,NULL)==A733_POWER_ROW_ON && row.counted && (d.ppu[id][2]&15)==8);

        /* Incoherent: refused with no write and its own fault bit alone. */
        setup();d.ppu[id][0]|=8;d.ack_us=0;row=(struct a733_power_domain_row){0};token=(struct a733_rail_token){0};
        assert(a733_power_domain_row_init(&row,&d.owner,id,140+id,&token));
        domains_boot();token=domains_rail(140+id,A733_RAIL_DCDC2);
        from=d.trace_n;assert(a733_power_domain_request(&row,1));service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_REFUSED && !writes_since(from));
        assert((a733_power_authority_load(&m.rails.authority)&all)==faults[k]);

        /* Never acknowledged: FAILED at the bound with its own bit, the pin retained; domain 1 still admitted. */
        struct a733_power_domain_row de={0};struct a733_rail_token de_token={0};
        setup();d.stall[id]=1;row=(struct a733_power_domain_row){0};token=(struct a733_rail_token){0};
        assert(a733_power_domain_row_init(&row,&d.owner,id,150+id,&token));
        assert(a733_power_domain_row_init(&de,&d.owner,1,160+id,&de_token));
        domains_boot();token=domains_rail(150+id,A733_RAIL_DCDC2);de_token=domains_rail(160+id,A733_RAIL_DCDC2);
        assert(a733_power_domain_request(&row,1));
        service_until(m.now+A733_POWER_PCK_BOUND_US+2*TICK_US);
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_FAILED && row.counted);
        assert((a733_power_authority_load(&m.rails.authority)&all)==faults[k]);
        assert(a733_rail_release(&m.rails,&token,m.now+1000)==A733_RAIL_BUSY);
        d.ack_us=0;assert(a733_power_domain_request(&de,1));
        service_step();assert(a733_power_domain_state(&de)==A733_POWER_ROW_ON);
    }
    puts("PASS domains 0 and 10: no gate read, delay row and ON command in their own blocks, adoption, no power-off, "
         "refusal without the DCDC2 rail, incoherent refusal and timeout on bits 16 and 17 alone");
}
/* The owner's two row deadlines (include/a733_power_domains.h), for domains 0, 1, 2, 4, 5 and 10 on the actual owner: supply
 * verification ends by the supply deadline taken before the first step, and the ON answer comes by the row deadline
 * taken at the request, also when a busy rail ledger delays the admission by one retry. The worst case acknowledges
 * one tick before the owner's own A733_POWER_PCK_BOUND_US bound, after the retry: the latest ON the owner still
 * answers, which the two ticks must cover. */
static void row_deadline_cases(void)
{
    static const unsigned ids[]={1,2,4,5,0,10};
    for(unsigned k=0;k<6;++k)for(unsigned busy=0;busy<3;++busy) {
        const unsigned worst=busy==2;
        setup();d.ack_us=worst ? A733_POWER_PCK_BOUND_US-TICK_US : 120;
        struct a733_rail_token t={0};struct a733_power_domain_row r={0};
        assert(a733_power_domain_row_init(&r,&d.owner,ids[k],61,&t));
        const uint64_t supply_bound=a733_power_supply_deadline(&d.owner,UINT64_MAX);
        domains_boot();
        const unsigned w=a733_power_authority_load(&m.rails.authority);
        const uint64_t verified=m.now;
        assert((w&A733_POWER_DCDC2_VERIFIED) && verified<=supply_bound);
        t=domains_rail(61,ids[k]==5 ? A733_RAIL_DCDC4 : A733_RAIL_DCDC2);
        if(busy)atomic_store(&m.rails.busy,1);
        assert(a733_power_domain_request(&r,1));
        const uint64_t requested=m.now,bound=a733_power_row_deadline(&d.owner,requested,UINT64_MAX);
        if(busy) {
            /* The service's wake on the request finds the ledger busy and retries one tick later. */
            service_step();
            assert(a733_power_domain_state(&r)==A733_POWER_ROW_PENDING && d.wake_at==m.now+TICK_US);
            atomic_store(&m.rails.busy,0);
        }
        for(unsigned i=0;i<1000 && a733_power_domain_state(&r)==A733_POWER_ROW_PENDING;++i) {
            if(d.notified || m.now>=d.wake_at){service_step();continue;}
            m.now=d.wake_at;
        }
        assert(a733_power_domain_state(&r)==A733_POWER_ROW_ON && m.now<=bound);
        if(worst)assert(m.now-requested>=A733_POWER_PCK_BOUND_US);
        printf("row-deadline domain %u%s: verified by %llu of %llu, ON %llu us after the request of %llu\n",ids[k],
               worst ? " busy ledger, acknowledged at the owner's last check" : busy ? " busy ledger" : "",(unsigned long long)verified,(unsigned long long)supply_bound,
               (unsigned long long)(m.now-requested),(unsigned long long)(bound-requested));
    }
    puts("PASS row deadlines: domains 0, 1, 2, 4, 5 and 10, with and without a busy-ledger retry, and at the worst case");
}
int main(int argc,char **argv)
{
    assert(argc<=3);
    if(argc==2 && !strcmp(argv[1],"--row-deadlines")){row_deadline_cases();return 0;}
    if(argc==3 && !strcmp(argv[1],"--gpu-trace")){gpu_trace_run(argv[2]);puts("PASS focused GPU TOP/CORE write trace");return 0;}
    if(argc==2 && !strcmp(argv[1],"--delays")) {
        transition_delays();puts("PASS first-transition delay initialization and retained failures");return 0;
    }
    if(argc==2 && !strcmp(argv[1],"--deadlines")) {
        transition_deadlines();
    npu_transition_failures();puts("PASS power-domain transition deadline boundaries and retained pins");return 0;
    }
    if(argc==2 && !strcmp(argv[1],"--domain-traces")){domain_traces();return 0;}
    if(argc==2 && !strcmp(argv[1],"--domain2")){domain2_cases();return 0;}
    if(argc==2 && !strcmp(argv[1],"--domain3")){domain3_cases();return 0;}
    if(argc==2 && !strcmp(argv[1],"--domains-0-10")){domain_0_10_cases();return 0;}
    if(argc==2)gpu_trace_run(argv[1]);
    /* An image with no row verifies nothing and reads no PMIC register. */
    setup();domains_boot();
    assert(!(a733_power_authority_load(&m.rails.authority)&(A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED)));
    assert(!m.trace_count && d.steps==1);
    supply_time_case(0);supply_time_case(1);
    /* Boot verification: 12 single-register transactions, both rails verified,
     * and the verification token released afterwards. */
    setup();
    struct a733_rail_token boot_token={0};struct a733_power_domain_row boot_row={0};
    assert(a733_power_domain_row_init(&boot_row,&d.owner,1,59,&boot_token));
    domains_boot();service_step();
    assert(d.owner.supply_stage==6 && a733_rail_status(&m.rails,&d.owner.supply_token)==A733_RAIL_INVALID);
    const unsigned w=a733_power_authority_load(&m.rails.authority);
    assert((w&(A733_POWER_SUPPLY_DONE|A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED))==
        (A733_POWER_SUPPLY_DONE|A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED));
    assert(d.owner.dcdc4.programmed_uv==800000 && (d.owner.dcdc4.selector&127)==30);
    unsigned starts=0;
    for(unsigned i=0;i<m.trace_count;++i)starts+=m.trace[i].address==0x0708300c && m.trace[i].value==0x68;
    const unsigned boot_transactions=starts/2; /* START and repeated START per read */
    assert(boot_transactions==12);
    assert(d.ppu_writes==0 && d.ppu_reads==0);

    /* Domain 1 and 5 power-on from OFF: delay row, ON command, acknowledged
     * within the spin; the row reads ON after the step, with no PMIC traffic. */
    unsigned ppu_on=0,level_on=0;
    const unsigned ids[]={1,5};
    for(unsigned k=0;k<2;++k) {
        setup();d.ack_us=0; /* acknowledged by the first status read */
        struct a733_rail_token t={0};struct a733_power_domain_row row={0};
        assert(a733_power_domain_row_init(&row,&d.owner,ids[k],60,&t));
        domains_boot();t=domains_rail(60,ids[k]==5 ? A733_RAIL_DCDC4 : A733_RAIL_DCDC2);
        const unsigned twi=transactions(),from=d.trace_n,reads=d.ppu_reads,level=d.level_reads;
        assert(a733_power_domain_request(&row,1) && d.notifies==1);
        assert(!a733_power_domain_request(&row,1)); /* unanswered */
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_PENDING);
        service_step();
        assert(a733_power_domain_state(&row)==A733_POWER_ROW_ON && transactions()==twi);
        const uintptr_t base=A733_POWER_PCK_DOMAIN(ids[k]);
        static const unsigned offsets[]={0x170,0x174,0xc00,0xc04,0xc10};
        static const uint32_t values[]={0x1f1f1f,0x1f1f,0x08080808,0x0808,8};
        unsigned n=0;
        for(unsigned i=from;i<d.trace_n;++i)if(d.trace[i].write) {
            if(n<5)assert(d.trace[i].address==base+offsets[n] && d.trace[i].value==values[n]);
            else assert(n==5 && d.trace[i].address==base && d.trace[i].value==0xa5a50008);
            ++n;
        }
        assert(n==6);
        ppu_on=d.ppu_reads-reads+n;level_on=d.level_reads-level;
        /* Pinned: the token cannot be released while the row is counted. */
        assert(a733_rail_release(&m.rails,&t,m.now+1000)==A733_RAIL_BUSY);
        if(ids[k]==1)assert(!a733_power_domain_request(&row,0));
    }
    assert(ppu_on==14);

    /* Adoption of an inherited ON domain writes nothing. */
    setup();d.ppu[1][0]|=8;d.ppu[1][2]|=8;
    struct a733_rail_token t2={0};struct a733_power_domain_row a={0};
    assert(a733_power_domain_row_init(&a,&d.owner,1,61,&t2));
    domains_boot();t2=domains_rail(61,A733_RAIL_DCDC2);
    unsigned from=d.trace_n;assert(a733_power_domain_request(&a,1));service_step();
    assert(a733_power_domain_state(&a)==A733_POWER_ROW_ON && !writes_since(from));

    /* Incoherent adoption: refused with no write, fault bit set, later rows
     * on the domain refused, other domains unaffected. */
    setup();d.ppu[1][0]|=8;
    struct a733_power_domain_row b={0},b2={0};struct a733_rail_token t3={0};
    assert(a733_power_domain_row_init(&b,&d.owner,1,62,&t3) && a733_power_domain_row_init(&b2,&d.owner,1,62,&t3));
    domains_boot();t3=domains_rail(62,A733_RAIL_DCDC2);
    from=d.trace_n;assert(a733_power_domain_request(&b,1));service_step();
    assert(a733_power_domain_state(&b)==A733_POWER_ROW_REFUSED && !writes_since(from));
    assert(a733_power_authority_load(&m.rails.authority)&A733_POWER_DOMAIN1_FAULT);
    assert(a733_power_domain_request(&b2,1));service_step();assert(a733_power_domain_state(&b2)==A733_POWER_ROW_REFUSED);
    assert(a733_rail_release(&m.rails,&t3,m.now+1000)==A733_RAIL_READY);

    /* Domain-level refusals: no PPU write, nothing retained. A GPU clocked
     * and out of reset is no refusal: domain 5 changes with the GPU clocked,
     * as the vendor does. A closed GPU master gate is no refusal for domain 5
     * from OFF either: a TOP5 OFF closes both until the next TOP5 ON, and the
     * GPU controller requires them after it. */
    for(unsigned c=0;c<5;++c) {
        setup();
        uint32_t *words[]={&d.ccu_5c0,&d.ccu_5e0,&d.rccu_1ac,&d.ccu_b20,&d.ccu_b24};
        const uint32_t flip[]={1u<<7,1u<<16,1,1u<<31,0x10001};
        *words[c]^=flip[c];
        struct a733_rail_token t={0};struct a733_power_domain_row r={0};
        assert(a733_power_domain_row_init(&r,&d.owner,5,63,&t));
        domains_boot();t=domains_rail(63,A733_RAIL_DCDC4);
        from=d.trace_n;assert(a733_power_domain_request(&r,1));service_step();
        if(c==2) {
            assert(a733_power_domain_state(&r)==A733_POWER_ROW_REFUSED && !writes_since(from));
            assert(a733_rail_release(&m.rails,&t,m.now+1000)==A733_RAIL_READY);
        } else assert(a733_power_domain_state(&r)==A733_POWER_ROW_ON && writes_since(from));
    }
    /* Domain 5 found ON, and domain 1 from OFF, still refuse a closed master
     * gate, with no PPU write. */
    for(unsigned c=0;c<4;++c) {
        setup();
        const unsigned id=c<2 ? 5 : 1;
        if(id==5){d.ppu[5][0]|=8;d.ppu[5][2]|=8;}
        if(c&1)d.ccu_5e0&=~(1u<<(id==5 ? 16 : 11));else d.ccu_5c0&=~(1u<<(id==5 ? 7 : 5));
        struct a733_rail_token t={0};struct a733_power_domain_row r={0};
        assert(a733_power_domain_row_init(&r,&d.owner,id,64,&t));
        domains_boot();t=domains_rail(64,id==5 ? A733_RAIL_DCDC4 : A733_RAIL_DCDC2);
        from=d.trace_n;assert(a733_power_domain_request(&r,1));service_step();
        assert(a733_power_domain_state(&r)==A733_POWER_ROW_REFUSED && !writes_since(from));
        assert(a733_rail_release(&m.rails,&t,m.now+1000)==A733_RAIL_READY);
    }
    /* A token of another owner, or without the domain's supply, is refused. */
    setup();
    struct a733_rail_token wrong={0};struct a733_power_domain_row r5={0};
    assert(a733_power_domain_row_init(&r5,&d.owner,5,64,&wrong));
    domains_boot();wrong=domains_rail(64,A733_RAIL_DCDC2);
    assert(a733_power_domain_request(&r5,1));service_step();assert(a733_power_domain_state(&r5)==A733_POWER_ROW_REFUSED);

    /* DCDC4 at the GPU operating point's 960 mV, which an earlier GPU image
     * of the lifetime leaves, is verified; DCDC2 at that selector is not. */
    for(unsigned rail=0;rail<2;++rail) {
        setup();m.pmic[rail ? 0x13 : 0x15]=0x2e;
        struct a733_rail_token t960={0};struct a733_power_domain_row r960={0};
        assert(a733_power_domain_row_init(&r960,&d.owner,5,67,&t960));
        domains_boot();
        const unsigned verified=a733_power_authority_load(&m.rails.authority)&
            (A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED);
        assert(rail ? !d.owner.verified_at : d.owner.verified_at!=0);
        assert(rail ? verified==A733_POWER_DCDC4_VERIFIED :
               verified==(A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED) &&
               d.owner.dcdc4.programmed_uv==A733_GPU_SUPPLY_UV);
    }

    /* A DCDC4 selector other than 800 or 960 mV leaves its verified bit
     * clear: the GPU row is refused, domain 1 still powers on. */
    setup();m.pmic[0x15]=31;
    struct a733_rail_token g4={0},g2={0};struct a733_power_domain_row gpu={0},de={0};
    assert(a733_power_domain_row_init(&gpu,&d.owner,5,65,&g4) && a733_power_domain_row_init(&de,&d.owner,1,66,&g2));
    domains_boot();
    assert(!(a733_power_authority_load(&m.rails.authority)&A733_POWER_DCDC4_VERIFIED));
    g4=domains_rail(65,A733_RAIL_DCDC4);g2=domains_rail(66,A733_RAIL_DCDC2);
    assert(a733_power_domain_request(&gpu,1) && a733_power_domain_request(&de,1));service_step();
    assert(a733_power_domain_state(&gpu)==A733_POWER_ROW_REFUSED && a733_power_domain_state(&de)==A733_POWER_ROW_ON);

    /* A row requested before verification waits for it, then is admitted. */
    setup();
    struct a733_rail_token e4=domains_rail(67,A733_RAIL_DCDC4);struct a733_power_domain_row early={0};
    assert(a733_power_domain_row_init(&early,&d.owner,5,67,&e4) && a733_power_domain_request(&early,1));
    unsigned steps=0;assert(settle(&early,&steps)==A733_POWER_ROW_ON);
    assert(d.owner.verify_at && m.now>=d.owner.verify_at);

    /* A provider fault ends verification with no verified bit; rows are
     * refused within the bound instead of waiting forever. */
    setup();
    struct a733_rail_token f4=domains_rail(68,A733_RAIL_DCDC4);struct a733_power_domain_row fr={0};
    assert(a733_power_domain_row_init(&fr,&d.owner,5,68,&f4) && a733_power_domain_request(&fr,1));
    a733_power_authority_set(&m.rails.authority,A733_POWER_LEDGER_FAULT);
    assert(settle(&fr,0)==A733_POWER_ROW_REFUSED);

    /* The verification budget starts when the provider is READY: startup
     * held off for 200 ms by another holder of the PMIC provider still
     * verifies both rails. */
    setup();
    struct a733_rail_token l4=domains_rail(73,A733_RAIL_DCDC4);struct a733_power_domain_row late_start={0};
    assert(a733_power_domain_row_init(&late_start,&d.owner,5,73,&l4));
    atomic_store(&m.provider.busy,1);const uint64_t held_from=m.now;
    while(m.now-held_from<200000){service_step();m.now+=TICK_US;}
    assert(!(a733_power_authority_load(&m.rails.authority)&(A733_POWER_PROVIDER_READY|A733_POWER_SUPPLY_DONE)));
    atomic_store(&m.provider.busy,0);domains_boot();
    assert((a733_power_authority_load(&m.rails.authority)&(A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED))==
        (A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED));

    /* A verification request that expires in the queue, its activation held
     * off by a busy rail ledger, ends verification with no verified bit at
     * once; the expired result is reaped and the token released, so no slot
     * or ledger holder stays behind. */
    setup();
    struct a733_rail_token x4=domains_rail(74,A733_RAIL_DCDC4);struct a733_power_domain_row expired={0};
    assert(a733_power_domain_row_init(&expired,&d.owner,5,74,&x4));
    m.concurrent=ledger_hook;hold_ledger=1;
    for(unsigned i=0;i<1000 && d.owner.supply_stage!=6;++i){service_step();m.now+=TICK_US;}
    m.concurrent=0;assert(hold_ledger==3);
    const unsigned xw=a733_power_authority_load(&m.rails.authority);
    assert((xw&A733_POWER_SUPPLY_DONE) && !(xw&(A733_POWER_DCDC2_VERIFIED|A733_POWER_DCDC4_VERIFIED|A733_POWER_PMIC_TRANSFER)));
    assert(d.owner.supply_stage==6 && !d.owner.supply_request.id);
    assert(a733_rail_status(&m.rails,&d.owner.supply_token)==A733_RAIL_INVALID);
    for(unsigned i=0;i<A733_PMIC_REQUESTS;++i)assert(m.provider.slots[i].state==0);
    assert(a733_power_domain_request(&expired,1));service_step();
    assert(a733_power_domain_state(&expired)==A733_POWER_ROW_REFUSED);

    /* Slow acknowledgement: the command step spins at least 50 us, each later
     * step reads status once and returns one tick, and the domain fails by
     * 10 ms plus one tick, retaining the row, its pin and the fault bit. */
    setup();d.stall[5]=1;
    struct a733_rail_token s4={0};struct a733_power_domain_row slow={0};
    assert(a733_power_domain_row_init(&slow,&d.owner,5,69,&s4));
    domains_boot();s4=domains_rail(69,A733_RAIL_DCDC4);assert(a733_power_domain_request(&slow,1));
    uint64_t before=m.now;assert(service_step()==1);
    const uint64_t spin=m.now-before;assert(spin>=A733_POWER_PCK_SPIN_US);
    const uint64_t commanded=d.owner.domain[2].command_at;
    unsigned retries=0,reads=d.ppu_reads;
    while(a733_power_domain_state(&slow)==A733_POWER_ROW_PENDING) {
        m.now=d.wake_at;const uint32_t ticks=service_step();++retries;assert(retries<20);
        assert(ticks==1 || a733_power_domain_state(&slow)!=A733_POWER_ROW_PENDING);
    }
    const uint64_t failed_after=m.now-commanded;
    assert(a733_power_domain_state(&slow)==A733_POWER_ROW_FAILED);
    assert(failed_after<=A733_POWER_PCK_BOUND_US+TICK_US+100 && d.ppu_reads-reads==retries-1);
    assert(a733_power_authority_load(&m.rails.authority)&A733_POWER_DOMAIN5_FAULT);
    assert(a733_rail_release(&m.rails,&s4,m.now+1000)==A733_RAIL_BUSY);
    /* A later acknowledgement does not revive the failed domain. */
    d.stall[5]=0;assert(a733_power_domain_request(&slow,1));service_step();
    assert(a733_power_domain_state(&slow)==A733_POWER_ROW_FAILED);

    /* An unexpected status during the transition fails the domain at once;
     * at adoption it refuses without a write. */
    setup();d.stall[5]=1;
    struct a733_rail_token u4={0};struct a733_power_domain_row un={0};
    assert(a733_power_domain_row_init(&un,&d.owner,5,70,&u4));
    domains_boot();u4=domains_rail(70,A733_RAIL_DCDC4);assert(a733_power_domain_request(&un,1));
    service_step();assert(a733_power_domain_state(&un)==A733_POWER_ROW_PENDING);
    d.status_override[5]=4;m.now=d.wake_at;service_step();
    assert(a733_power_domain_state(&un)==A733_POWER_ROW_FAILED);
    setup();d.status_override[5]=4;
    struct a733_rail_token v4={0};struct a733_power_domain_row ua={0};
    assert(a733_power_domain_row_init(&ua,&d.owner,5,70,&v4));
    domains_boot();v4=domains_rail(70,A733_RAIL_DCDC4);assert(a733_power_domain_request(&ua,1));
    from=d.trace_n;service_step();assert(a733_power_domain_state(&ua)==A733_POWER_ROW_REFUSED && !writes_since(from));

    /* Domain 5 power-off reaches OFF and drops the pin whether or not the GPU
     * reset is deasserted: the vendor powers TOP5 off before it stops the
     * GPU clocks. */
    for(unsigned open=0;open<2;++open) {
        setup();
        struct a733_rail_token o4={0};struct a733_power_domain_row off={0};
        assert(a733_power_domain_row_init(&off,&d.owner,5,71,&o4));
        domains_boot();o4=domains_rail(71,A733_RAIL_DCDC4);assert(a733_power_domain_request(&off,1));
        service_step();assert(a733_power_domain_state(&off)==A733_POWER_ROW_ON);
        if(open)d.ccu_b24|=1u<<16;
        from=d.trace_n;assert(a733_power_domain_request(&off,0));service_step();
        {
            assert(a733_power_domain_state(&off)==A733_POWER_ROW_OFF && writes_since(from)==1);
            assert((d.ppu[5][0]&15)==0 && (d.ppu[5][2]&15)==0 && d.ppu[5][0]==0xa5a50000);
            assert(a733_rail_release(&m.rails,&o4,m.now+1000)==A733_RAIL_READY);
            /* Reopen: the same row powers on again. */
            o4=domains_rail(71,A733_RAIL_DCDC4);
            assert(a733_power_domain_request(&off,1));service_step();
            assert(a733_power_domain_state(&off)==A733_POWER_ROW_ON);
        }
    }
    /* A failed unpin after power-off leaves the row counted with the domain
     * OFF; its next ON request is answered FAILED instead of left pending. */
    setup();
    struct a733_rail_token k4={0};struct a733_power_domain_row kept={0};
    assert(a733_power_domain_row_init(&kept,&d.owner,5,75,&k4));
    domains_boot();k4=domains_rail(75,A733_RAIL_DCDC4);assert(a733_power_domain_request(&kept,1));
    service_step();assert(a733_power_domain_state(&kept)==A733_POWER_ROW_ON);
    a733_power_authority_set(&m.rails.authority,A733_POWER_LEDGER_FAULT);
    assert(a733_power_domain_request(&kept,0));service_step();
    assert(a733_power_domain_state(&kept)==A733_POWER_ROW_FAILED && (d.ppu[5][2]&15)==0 && kept.counted);
    assert(a733_power_domain_request(&kept,1));service_step();
    assert(a733_power_domain_state(&kept)==A733_POWER_ROW_FAILED);

    /* The NPU interface: a read-only check, then a domain-4 row. */
    setup();
    struct a733_rail_token n2={0};struct a733_power_domain_row npu={0};
    assert(a733_power_domain_row_init(&npu,&d.owner,4,72,&n2));
    domains_boot();
    unsigned seen=99;from=d.trace_n;assert(a733_power_domain_check(&d.owner,4,&seen)==1 && seen==0 && !writes_since(from));
    d.ccu_5e0&=~(1u<<18);assert(a733_power_domain_check(&d.owner,4,NULL)==0);d.ccu_5e0|=1u<<18;
    d.ppu[4][2]|=8;assert(a733_power_domain_check(&d.owner,4,NULL)==0);d.ppu[4][2]&=~8u;
    assert(!writes_since(from) && a733_power_domain_check(&d.owner,6,NULL)==0);
    n2=domains_rail(72,A733_RAIL_DCDC2);assert(a733_power_domain_request(&npu,1));
    service_step();assert(a733_power_domain_state(&npu)==A733_POWER_ROW_ON && (d.ppu[4][0]&15)==8);
    const unsigned request=atomic_load(&npu.request),pins=m.rails.holders[n2.id&m.rails.index_mask].pins;
    from=d.trace_n;const unsigned pmic_writes=m.writes;
    assert(!a733_power_domain_request(&npu,0));
    assert(atomic_load(&npu.request)==request && npu.counted && d.owner.domain[1].count==1);
    assert(m.rails.holders[n2.id&m.rails.index_mask].pins==pins && d.trace_n==from && m.writes==pmic_writes);
    /* Inject a legacy/direct OFF request to test the independent owner defense. */
    atomic_store(&npu.request,request+1);service_step();
    assert(a733_power_domain_state(&npu)==A733_POWER_ROW_REFUSED && npu.counted && d.owner.domain[1].count==1);
    assert(m.rails.holders[n2.id&m.rails.index_mask].pins==pins && !writes_since(from) && m.writes==pmic_writes);
    assert((d.ppu[4][0]&15)==8 && (d.ppu[4][2]&15)==8);
    assert(a733_power_domain_request(&npu,1));service_step();
    assert(a733_power_domain_state(&npu)==A733_POWER_ROW_ON && npu.counted);
    /* Registration closes once the service runs. */
    struct a733_power_domain_row late={0};assert(!a733_power_domain_row_init(&late,&d.owner,4,72,&n2));

    transition_deadlines();
    npu_transition_failures();

    printf("{\"boot_transactions\":%u,\"row_transactions\":0,\"ppu_accesses_per_on\":%u,"
        "\"level_reads_per_admission\":%u,\"slow_ack\":{\"spin_us\":%llu,\"retries\":%u,\"failed_after_us\":%llu}}\n",
        boot_transactions,ppu_on,level_on,(unsigned long long)spin,retries,(unsigned long long)failed_after);
    puts("PASS power-domain owner: delay row and ON command, adoption, incoherence and domain-level refusals, "
         "verified supplies, bounded slow acknowledgement with retention, domain-5 power-off, NPU check");
    return 0;
}
