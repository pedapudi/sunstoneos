/* SPDX-License-Identifier: Apache-2.0 */
/* CPU cluster clock and voltage transitions through the actual PMIC provider,
 * rail ledger, clock registry and thermal policy. CPU PLL, mux and SID words
 * and the policy's samples are modeled; the rail is modeled as ramping at the
 * board's 250 uV/us. */
#define PMIC_MODEL_NO_MAIN 1
#include "a733-pmic.c"
#include "a733_cpu_clock.h"
#include "register_latency.h"
#define PLL(d) (UINT32_C(0x08871000)+UINT32_C(0x1000)*(d))
#define SEL(d) (PLL(d)+0x1c)
#define LOCKED UINT32_C(0xf8000000)
#define L0(n) (UINT32_C(0xf8800000)|((uint32_t)(n)<<8)) /* Recorded CPU-L word with N. */
#define REG_DCDC3 0x14
#define REG_DCDC5 0x16
struct event { uint64_t at; unsigned pmic; uint32_t address, value; };
struct cpu_model {
    unsigned bin, stuck_update, stuck_lock, ignore_pmic, reads, writes, count, read_ns, frac_ns;
    uint64_t update_us, lock_us; /* Defaults: UPDATE 10 us, LOCK 20 us. */
    struct register_latency update[3], lock[3];
    uint32_t staged_n[3]; /* N reads stay old until UPDATE completes. */
    unsigned old_n_reads, wrong_update, fail_update_read;
    unsigned stage_us, fail_stage_time, stop_stage_time;
    uint64_t stage_at[3];
    uint32_t captured_n[3];
    unsigned lock_delay_before_us, lock_delay_after_us, fail_post_read, fail_next_time;
    uint64_t park_ns[3]; /* Time of each domain's latest park write, in nanoseconds. */
    /* Lock reads while parked: consecutive set reads counted at least 3 us
     * apart, the time of the last counted one and of the third. glitch makes
     * that many lock reads after the first set one read clear. */
    unsigned lock_run[3], glitch, max_lock_run;
    uint64_t lock_seen_ns[3], lock_third_ns[3];
    struct { uint32_t from_uv, to_uv; uint64_t at; } ramp[2]; /* DCDC5, DCDC3. */
    struct event events[64];
};
static struct pmic_model pm;
static struct cpu_model cm;
static struct a733_cpu_clock cpu;
static struct a733_thermal_policy policy;
static uint32_t sequence;
static int notify(void *v,enum a733_thermal_level level){(void)v;(void)level;return 1;}
/* One valid sample of all five channels: CPUL at the given temperature, the
 * others at 50 C. 95 C throttles, 115 C is critical. */
static enum a733_thermal_level heat(int32_t cpul)
{
    struct a733_thermal_sample s={.observed_us=pm.now,.sequence=++sequence,.valid=31};
    for(unsigned i=0;i<A733_THERMAL_SENSORS;++i)s.millicelsius[i]=i==3 ? cpul : 50000;
    return a733_thermal_policy_update(&policy,pm.now,A733_THERMAL_SAMPLE,&s);
}
static uint32_t *word(uintptr_t a){return pmic_model_word(&pm,a);}
static uint32_t selector_uv(uint8_t s){s&=127;return s<=70 ? 500000u+10000u*s : 1200000u+20000u*(s-70u);}
static uint32_t effective_uv(unsigned r)
{
    uint64_t dt=pm.now-cm.ramp[r].at;uint32_t from=cm.ramp[r].from_uv,to=cm.ramp[r].to_uv;
    if(to<=from)return to; /* A falling rail is assumed at its target at once. */
    return dt*250u>=to-from ? to : from+(uint32_t)(dt*250u);
}
static uint64_t rate(unsigned d)
{
    uint32_t pll=*word(PLL(d)),sel=*word(SEL(d));unsigned source=(sel>>24)&7;
    if(source<=2)return 26000000u;
    assert(source==3 && (pll&LOCKED)==LOCKED && !(pll&(1u<<26)));
    return (26000000ull*((pll>>8)&255))>>((sel>>16)&3);
}
/* Lowest table voltage for the bin at or above a rate, as the rail must supply. */
static uint32_t need_uv(unsigned d,uint64_t hz)
{
    unsigned count;const struct a733_cpu_opp *t=a733_cpu_clock_opps(d,&count);
    for(unsigned i=0;i<count;++i){uint32_t mv=a733_cpu_clock_opp_mv(&t[i],cm.bin);
        if(mv && t[i].mhz*1000000ull>=hz)return mv*1000u;}
    assert(0);return 0;
}
/* Every applied rate must be covered by the rail voltage at that instant. */
static void covered(void)
{
    assert(effective_uv(0)>=need_uv(A733_CPU_LITTLE,rate(A733_CPU_LITTLE)));
    assert(effective_uv(0)>=need_uv(A733_CPU_DSU,rate(A733_CPU_DSU)));
    assert(effective_uv(1)>=need_uv(A733_CPU_BIG,rate(A733_CPU_BIG)));
}
static void record(unsigned pmic,uint32_t a,uint32_t v)
{assert(cm.count<64);cm.events[cm.count++]=(struct event){pm.now,pmic,a,v};}
static void pmic_written(void *v,uint8_t reg,uint8_t value)
{
    (void)v;assert(reg==REG_DCDC5 || reg==REG_DCDC3);
    unsigned r=reg==REG_DCDC3;uint32_t old=effective_uv(r);
    if(cm.ignore_pmic){pm.pmic[reg]=(uint8_t)cm.ignore_pmic;return;}
    cm.ramp[r].from_uv=old;cm.ramp[r].to_uv=selector_uv(value);cm.ramp[r].at=pm.now;
    record(1,reg,value);covered();
}
/* Model time runs in nanoseconds; each CPU clock time read costs read_ns
 * and returns whole microseconds, as the counter clock does (ticks / 24), so
 * a settle that trusts its first quantized reading can end early. */
static uint64_t model_ns(void){return pm.now*1000u+cm.frac_ns;}
static int cpu_now(void *v,uint64_t *out)
{
    (void)v;if(cm.fail_next_time){cm.fail_next_time=0;return 0;}
    int r=pmic_model_now(&pm,out);
    cm.frac_ns+=cm.read_ns;pm.now+=cm.frac_ns/1000u;cm.frac_ns%=1000u;
    return r;
}
static void advance(unsigned d)
{
    uint32_t *pll=word(PLL(d));
    cm.update[d].stuck=cm.stuck_update;
    cm.lock[d].stuck=cm.stuck_lock || cm.stuck_update;
    cm.update[d].value=cm.captured_n[d]^(cm.wrong_update ? 1u<<8 : 0);
    *pll=reg_latency_apply(&cm.update[d],pm.now,*pll);
    if(!cm.update[d].pending)*pll=reg_latency_apply(&cm.lock[d],pm.now,*pll);
}
static int cpu_read(void *v,uintptr_t a,uint32_t *out)
{
    (void)v;assert(a733_cpu_clock_address(a,0));++cm.reads;
    *out=*word(a);
    for(unsigned d=0;d<3;++d) {
        if(a!=PLL(d))continue;
        if(cm.fail_update_read && (*word(a)&(1u<<26)))return 0;
        if(cpu.state==10 && d==cpu.cluster){
            pm.now+=cm.lock_delay_before_us;cm.lock_delay_before_us=0;
        }
        advance(d);*out=*word(a);
        if((*out&(1u<<26)) && (*out&(255u<<8))!=cm.staged_n[d])++cm.old_n_reads;
        if(((*word(SEL(d))>>24)&7) || (*out&(1u<<26)))continue;
        if((*out&(1u<<28)) && cm.glitch && cm.lock_run[d]){--cm.glitch;*out&=~(1u<<28);}
        if(!(*out&(1u<<28))){cm.lock_run[d]=0;continue;}
        if(!cm.lock_run[d] || model_ns()>=cm.lock_seen_ns[d]+3000u){
            cm.lock_seen_ns[d]=model_ns();
            if(++cm.lock_run[d]==3)cm.lock_third_ns[d]=model_ns();
            if(cm.lock_run[d]>cm.max_lock_run)cm.max_lock_run=cm.lock_run[d];
        }
        if(cpu.state==10 && d==cpu.cluster){
            /* The MMIO observation precedes this modeled preemption. */
            pm.now+=cm.lock_delay_after_us;cm.lock_delay_after_us=0;
            if(cm.fail_post_read){cm.fail_post_read=0;cm.fail_next_time=1;}
        }
    }
    return 1;
}
static int cpu_write(void *v,uintptr_t a,uint32_t value)
{
    (void)v;assert(a733_cpu_clock_address(a,1));++cm.writes;record(0,(uint32_t)a,value);
    for(unsigned d=0;d<3;++d) {
        if(a==PLL(d)) {
            /* The PLL changes only while its domain runs from the DCXO, and
             * at least boot0's 20 us after the park. */
            assert(((*word(SEL(d))>>24)&7)==0);
            assert(model_ns()>=cm.park_ns[d]+20000u);
            /* N is staged, not immediately visible (manual 5.1.4.2).
             * UPDATE captures the old N if boot0's staging interval is missing. */
            uint32_t nmask=UINT32_C(255)<<8,visible=*word(a)&(nmask|(1u<<28));
            if(!(value&(1u<<26))){
                cm.staged_n[d]=value&nmask;cm.stage_at[d]=model_ns();
                if(cm.fail_stage_time)cm.fail_next_time=1;
                if(cm.stop_stage_time)cm.read_ns=0;
            }
            *word(a)=(value&~(nmask|(1u<<28)))|visible;
            if(value&(1u<<26)){
                cm.captured_n[d]=model_ns()>=cm.stage_at[d]+(uint64_t)cm.stage_us*1000u ?
                    cm.staged_n[d] : visible&nmask;
                *word(a)&=~(1u<<28);cm.lock_run[d]=0;
                reg_latency_schedule(&cm.update[d],pm.now,cm.update_us ? cm.update_us : 10,
                    nmask|(1u<<26),cm.captured_n[d]);
                reg_latency_schedule(&cm.lock[d],pm.now,cm.lock_us ? cm.lock_us : 20,
                    1u<<28,1u<<28);
            }
        }
        if(a==SEL(d)) {
            unsigned was=(*word(a)>>24)&7,now=(value>>24)&7;
            if(!now && was)cm.park_ns[d]=model_ns();
            /* Selecting the PLL again needs three lock reads at least 3 us
             * apart and then 20 us, as the vendor CCU helper and boot0 wait. */
            if(now==3 && !was)assert(cm.lock_run[d]>=3 && model_ns()>=cm.lock_third_ns[d]+20000u);
            *word(a)=value;covered();
        }
    }
    return 1;
}
static const struct a733_cpu_clock_ops ops={cpu_now,cpu_read,cpu_write};
/* Fresh platform: 26 MHz DCXO with APBS1 on the 24 MHz PLL_REF, CPU-L at the
 * recorded 494 MHz, CPU-B at 1014 MHz and the DSU at a chosen rate. */
static void setup(uint32_t sid,unsigned bin,uint8_t dcdc5,uint8_t dcdc3,unsigned dsu_n,
    const struct a733_cpu_clock_grant *grant)
{
    pmic_model_setup(&pm);
    *word(0x07090160)=0x10008002;*word(0x07010010)=0x04000000;
    *word(0x02002000)=LOCKED|(95u<<8)|(103u<<16);
    pm.pmic[REG_DCDC5]=dcdc5;pm.pmic[REG_DCDC3]=dcdc3;pm.pmic_written=pmic_written;
    memset(&cm,0,sizeof(cm));cm.bin=bin;cm.read_ns=250;
    cm.ramp[0].from_uv=cm.ramp[0].to_uv=selector_uv(dcdc5);
    cm.ramp[1].from_uv=cm.ramp[1].to_uv=selector_uv(dcdc3);
    *word(0x0300624c)=sid;
    *word(PLL(0))=0xf8802600;*word(SEL(0))=0x03010000;
    *word(PLL(1))=LOCKED|(39u<<8);*word(SEL(1))=0x03000000;
    *word(PLL(2))=LOCKED|(dsu_n<<8);*word(SEL(2))=0x03000000;
    for(unsigned i=0;i<16 && a733_pmic_live(&pm.provider,&pm.lifetime)!=A733_PMIC_READY;++i)
        assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
    assert(a733_pmic_live(&pm.provider,&pm.lifetime)==A733_PMIC_READY);
    memset(&cpu,0,sizeof(cpu));memset(&policy,0,sizeof(policy));sequence=0;
    const struct a733_cpu_clock_config config={4242,grant ? *grant : (struct a733_cpu_clock_grant){0}};
    assert(!a733_cpu_clock_init(&cpu,&config,&ops,&cm,&pm.clocks,&pm.rails,&pm.provider,&policy) && !cpu.self);
    assert(a733_thermal_policy_init(&policy,pm.now,notify,0));
    assert(a733_cpu_clock_init(&cpu,&config,&ops,&cm,&pm.clocks,&pm.rails,&pm.provider,&policy));
    cm.reads=cm.writes=0;
}
/* Owner task and PMIC task each poll once per 50 us tick. */
static enum a733_cpu_clock_status run(unsigned limit)
{
    for(unsigned i=0;i<limit;++i) {
        assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED || cpu.failed || pm.provider.failed);
        enum a733_cpu_clock_status r=a733_cpu_clock_poll(&cpu);
        pm.now+=50;
        if(r!=A733_CPU_CLOCK_PENDING)return r;
    }
    return A733_CPU_CLOCK_PENDING;
}
static int ledger_failed(void)
{return (atomic_load(&pm.rails.authority.word)&A733_POWER_LEDGER_FAULT)!=0;}
static int released(void)
{
    for(unsigned i=0;i<pm.clocks.holder_count;++i)if(pm.clocks.holders[i].token.id && pm.clocks.holders[i].token.owner==4242)return 0;
    for(unsigned i=0;i<pm.rails.holder_count;++i)if(pm.rails.holders[i].slot.id)return 0;
    return !cpu.clock.id && !cpu.rail.id && !atomic_load(&pm.clocks.failed) && !ledger_failed();
}
static unsigned first(unsigned pmic)
{for(unsigned i=0;i<cm.count;++i)if(cm.events[i].pmic==pmic)return i;return cm.count;}
static void retained(void)
{
    assert(cpu.failed && atomic_load(&pm.clocks.failed) && ledger_failed() && cpu.clock.id && cpu.rail.id);
    unsigned writes=cm.writes,count=cm.count;
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_RETAINED && cm.writes==writes && cm.count==count);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,416,pm.now+1000000)==A733_CPU_CLOCK_RETAINED);
}
static const struct a733_cpu_clock_grant both={77,3,{1404,1508},8,0};
/* Exercise adoption through the same read-only inspection used by the OS.
 * Only the register and thermal samples are modeled; leases, PMIC snapshots,
 * bin/OPP admission and transition control execute their actual providers. */
static void inherited_cases(void)
{
    for(unsigned cluster=0;cluster<2;++cluster){
        setup(0x00000100,1,45,45,30,&both);
        *word(PLL(cluster))=LOCKED|(46u<<8);*word(SEL(cluster))=0x03000000;
        assert(a733_cpu_clock_inspect(&cpu,cluster,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[cluster]==1196 &&
            cpu.inherited==1u<<cluster && !cm.writes && first(1)==cm.count && cpu.changes==8);
        assert(heat(95000)==A733_THERMAL_THROTTLE);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[cluster]==1014 && cpu.changes==7);
        assert(first(1)==cm.count && released());
        assert(heat(50000)==A733_THERMAL_NORMAL);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[cluster]==1196 && cpu.changes==6);
        assert(first(1)==cm.count && released() && cpu.inherited==1u<<cluster);
        assert(heat(95000)==A733_THERMAL_THROTTLE);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[cluster]==1014 && cpu.changes==5);
        printf("BUDGET inherited_cluster=%u repeated_clock_writes=%u pmic_writes=%u changes=%u\n",
            cluster,cm.writes,cm.count-first(1),cpu.changes);
        assert(cm.writes==15 && first(1)==cm.count);
    }
    for(unsigned mode=0;mode<19;++mode){
        struct a733_cpu_clock_grant grant=both;
        if(mode==0)grant=(struct a733_cpu_clock_grant){0};
        if(mode==1)grant.changes=0;
        if(mode==2)grant.clusters=2;
        if(mode==3)grant.max_mhz[0]=416;
        if(mode==4)grant.session=0;
        if(mode==10)grant.max_mhz[0]=1014; /* Lower allowed, restoration is not. */
        if(mode==11)grant.changes=1;
        setup(0x00000100,1,45,45,30,&grant);
        *word(PLL(0))=LOCKED|(46u<<8);*word(SEL(0))=0x03000000;
        if(mode==5)*word(0x0300624c)=0x1100; /* Unknown bin. */
        if(mode==6)*word(PLL(0))=LOCKED|(48u<<8); /* 1248 MHz absent from table. */
        if(mode==7)*word(PLL(0)+4)=1u<<29;
        if(mode==16)*word(PLL(0))=LOCKED|(69u<<8); /* 1794 MHz unsupported in this bin. */
        if(mode==17)pm.pmic[REG_DCDC5]=30; /* Insufficient rail at inspection. */
        if(mode==18)*word(PLL(2))=LOCKED|(44u<<8); /* DSU requires more than observed rail. */
        assert(a733_cpu_clock_inspect(&cpu,A733_CPU_LITTLE,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && !cm.writes && first(1)==cm.count);
        unsigned changes=cpu.changes;
        if(mode==8){*word(PLL(0))=LOCKED|(32u<<8);*word(SEL(0))=0x03010000;} /* External 416 MHz. */
        if(mode==9)pm.pmic[REG_DCDC5]=30; /* Insufficient inherited rail after inspection. */
        if(mode==12){assert(heat(115000)==A733_THERMAL_CRITICAL);assert(run(400)==A733_CPU_CLOCK_READY);}
        else {
            if(mode==13){pm.now+=1000000;assert(a733_thermal_policy_update(&policy,pm.now,A733_THERMAL_AGAIN,0)==A733_THERMAL_THROTTLE);}
            else assert(heat(95000)==A733_THERMAL_THROTTLE);
            enum a733_cpu_clock_status r=run(400);
            if(mode<=7 || mode>=16)assert(r==A733_CPU_CLOCK_READY && cpu.changes==changes);
            else if(mode==8 || mode==9){
                /* Refused before any write: the change is not consumed. */
                assert(r==A733_CPU_CLOCK_REFUSED && cpu.changes==changes && released());
                unsigned reads=cm.reads;
                assert(run(400)==A733_CPU_CLOCK_READY && cm.reads==reads && cpu.changes==changes);
                assert(heat(50000)==A733_THERMAL_NORMAL && run(400)==A733_CPU_CLOCK_READY);
                *word(PLL(0))=LOCKED|(46u<<8);*word(SEL(0))=0x03000000;pm.pmic[REG_DCDC5]=45;
                assert(heat(95000)==A733_THERMAL_THROTTLE);
                assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.changes==changes-1 && first(1)==cm.count);
            } else {
                assert(r==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[0]==1014 && cpu.changes==changes-1);
                if(mode==14)pm.pmic[REG_DCDC5]=30; /* Restore must not raise voltage. */
                if(mode==15){*word(PLL(0))=LOCKED|(32u<<8);*word(SEL(0))=0x03010000;}
                unsigned writes=cm.writes;
                assert(heat(50000)==A733_THERMAL_NORMAL);
                r=run(400);
                if(mode==10 || mode==11)assert(r==A733_CPU_CLOCK_READY && cm.writes==writes);
                else if(mode>=14)assert(r==A733_CPU_CLOCK_REFUSED && cm.writes==writes && released());
                else assert(r==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[0]==1196);
            }
        }
        if(mode<=7 || mode==12 || mode>=16)assert(!cm.writes && cpu.changes==changes);
        assert(first(1)==cm.count);
    }
    puts("PASS inherited thermal: both clusters, repeated lower/restore, grant limits, unsupported source, "
        "source changes, insufficient rail, stale sensors, critical, bounded retry; zero PMIC writes");
}
/* S_PARK is state 8 in the driver: the next poll would make the first mux
 * write. Reach it through the actual PMIC completion and ramp paths. */
static void before_park(void)
{
    for(unsigned i=0;i<400 && cpu.state!=8;++i){
        assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);
        pm.now+=50;
    }
    assert(cpu.state==8 && !cpu.request.id && cpu.clock.id && cpu.rail.id);
    covered();
}
static void late_policy_cases(int reproduce)
{
    unsigned cases=0;
    for(unsigned cluster=0;cluster<2;++cluster){
        for(unsigned ramp=0;ramp<2;++ramp)for(unsigned critical=0;critical<2;++critical){
            setup(0x00000100,1,ramp?30:45,ramp?30:45,30,&both);
            *word(PLL(cluster))=LOCKED|(39u<<8);*word(SEL(cluster))=0x03000000;
            assert(heat(50000)==A733_THERMAL_NORMAL);
            assert(a733_cpu_clock_inspect(&cpu,cluster,pm.now+120000)==A733_CPU_CLOCK_PENDING);
            assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[cluster]==1014);
            assert(a733_cpu_clock_request(&cpu,cluster,1404,pm.now+120000)==A733_CPU_CLOCK_PENDING);
            before_park();
            assert(!cm.writes && (first(1)<cm.count)==ramp);
            uint32_t uv=effective_uv(cluster);unsigned events=cm.count;
            /* A rail already above the point stays as it is during a raise. */
            assert(uv>=cpu.to_uv && uv==cpu.rail_uv[cluster]);
            assert(heat(critical?115000:95000)==(critical?A733_THERMAL_CRITICAL:A733_THERMAL_THROTTLE));
            enum a733_cpu_clock_status result=run(400);
            if(reproduce){
                assert(!critical && !ramp && result==A733_CPU_CLOCK_COMPLETE && cm.writes==5 &&
                    rate(cluster)==1404000000 && released());
                puts("REPRODUCED late THROTTLE: 5 clock writes, 1014 -> 1404 MHz after policy change");
                return;
            }
            assert(result==A733_CPU_CLOCK_REFUSED && !cm.writes && cm.count==events && released());
            assert(rate(cluster)==1014000000 && cpu.applied_mhz[cluster]==1014 &&
                effective_uv(cluster)==uv && cpu.rail_uv[cluster]==uv);
            covered();++cases;
        }
        /* Inherited restore was admitted at NORMAL; THROTTLE returns only
         * after its PMIC read. Refuse without consuming a second attempt. */
        setup(0x00000200,2,45,45,30,&both);
        *word(PLL(cluster))=LOCKED|(46u<<8);*word(SEL(cluster))=0x03000000;
        assert(a733_cpu_clock_inspect(&cpu,cluster,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE);
        assert(heat(95000)==A733_THERMAL_THROTTLE);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[cluster]==1014);
        assert(heat(50000)==A733_THERMAL_NORMAL);
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);
        before_park();unsigned writes=cm.writes,events=cm.count,changes=cpu.changes;
        assert(heat(95000)==A733_THERMAL_THROTTLE);
        assert(run(400)==A733_CPU_CLOCK_REFUSED && released() && cm.writes==writes && cm.count==events);
        assert(cpu.applied_mhz[cluster]==1014 && rate(cluster)==1014000000 && cpu.changes==changes);
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY && cm.writes==writes);++cases;
        /* A user point at the ceiling remains permitted at THROTTLE. */
        setup(0x00000200,2,45,45,30,&both);
        *word(PLL(cluster))=LOCKED|(30u<<8);*word(SEL(cluster))=0x03000000;
        assert(heat(50000)==A733_THERMAL_NORMAL);
        assert(a733_cpu_clock_request(&cpu,cluster,1014,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        before_park();assert(heat(95000)==A733_THERMAL_THROTTLE);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && rate(cluster)==1014000000);++cases;
        /* Cooling does not cancel an already admitted safe lowering. */
        setup(0x00000200,2,45,45,30,&both);
        *word(PLL(cluster))=LOCKED|(46u<<8);*word(SEL(cluster))=0x03000000;
        assert(a733_cpu_clock_inspect(&cpu,cluster,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && heat(95000)==A733_THERMAL_THROTTLE);
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);
        before_park();assert(heat(50000)==A733_THERMAL_NORMAL);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && rate(cluster)==1014000000 &&
            first(1)==cm.count);++cases;
    }
    printf("PASS late thermal policy: %u cases, both clusters, sufficient voltage and completed ramp, "
        "critical, inherited restore, ceiling request and safe lowering\n",cases);
}
/* Port 3-3's recorded state: fuse word 0x496 (vf0400), DCDC3 and DCDC5 at
 * selector 30 (800 mV), CPU-L and the DSU at 494 MHz, CPU-B at 1,014 MHz. */
static void board33(const struct a733_cpu_clock_grant *grant)
{
    setup(0x00000496,4,30,30,38,grant);
    *word(SEL(2))=0x03010105;
    assert(heat(50000)==A733_THERMAL_NORMAL);
}
static enum a733_cpu_clock_status settle_run(enum a733_cpu_domain d,uint32_t mhz)
{
    enum a733_cpu_clock_status r=a733_cpu_clock_request(&cpu,d,mhz,pm.now+120000);
    return r==A733_CPU_CLOCK_PENDING ? run(400) : r;
}
static unsigned pmic_writes(void){unsigned n=0;for(unsigned i=0;i<cm.count;++i)n+=cm.events[i].pmic;return n;}
/* Close after actual inspection/raise: DCDC3 was read at 800 mV, while
 * CPU-B now runs at 2002 MHz/1050 mV. Begin the downclock in a fast burst so
 * at least one UPDATE read sees N=77 while N=39 is staged. */
static void close_update_setup(void)
{
    const struct a733_cpu_clock_grant g={77,2,{0,2002},4,0};
    board33(&g);
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_BIG,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.rail_uv[1]==800000);
    assert(settle_run(A733_CPU_BIG,2002)==A733_CPU_CLOCK_COMPLETE);
    assert(rate(A733_CPU_BIG)==2002000000 && pm.pmic[REG_DCDC3]==55);
    cm.count=cm.writes=cm.old_n_reads=0;cm.read_ns=80;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,1014,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    before_park();
}
static void update_cases(void)
{
    close_update_setup();
    assert(a733_cpu_clock_burst(&cpu,200)==A733_CPU_CLOCK_PENDING && !cpu.failed);
    assert(cm.old_n_reads && rate(A733_CPU_BIG)==1014000000 && pm.pmic[REG_DCDC3]==55);
    assert(cm.writes==5 && !pmic_writes()); /* No voltage lowering before lock/unpark. */
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && pm.pmic[REG_DCDC3]==30);
    assert(cm.writes==5 && pmic_writes()==1 && cpu.applied_mhz[A733_CPU_BIG]==1014);
    unsigned last_clock=0;
    for(unsigned i=0;i<cm.count;++i)if(!cm.events[i].pmic)last_clock=i;
    assert(last_clock<first(1));covered();
    /* The same staged-readback rule applies to a raise at sufficient voltage. */
    const struct a733_cpu_clock_grant g={77,2,{0,2002},2,0};
    board33(&g);pm.pmic[REG_DCDC3]=55;
    cm.ramp[1].from_uv=cm.ramp[1].to_uv=1050000;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,2002,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    before_park();assert(a733_cpu_clock_burst(&cpu,200)==A733_CPU_CLOCK_PENDING);
    assert(cm.old_n_reads && !cpu.failed && run(400)==A733_CPU_CLOCK_COMPLETE && released());
    for(unsigned mode=0;mode<3;++mode){
        close_update_setup();
        if(mode==0)cm.wrong_update=1;
        if(mode==1)cm.stuck_update=1;
        if(mode==2)cm.fail_update_read=1;
        /* One poll starts UPDATE; the next reads, so read failure is targeted. */
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.state==9);
        uint64_t began=pm.now;
        assert(run(400)==A733_CPU_CLOCK_RETAINED && cpu.failed);
        assert(pm.pmic[REG_DCDC3]==55 && !pmic_writes() && ((*word(SEL(1))>>24)&7)==0);
        if(mode==1)assert(pm.now-began>=10000);
        retained();
    }
    puts("PASS update readback: 5 cases; staged N on raise/close, wrong completed N, stuck UPDATE, read fault");
}
/* Hypothesis fixture: the old-N board result is reproduced if UPDATE can
 * capture N before a 20 us stage interval. The physical run tests the timing
 * correction; the fixture does not claim measured silicon staging latency. */
static void stage_cases(void)
{
    close_update_setup();cm.stage_us=20;
    assert(a733_cpu_clock_burst(&cpu,200)==A733_CPU_CLOCK_PENDING && !cpu.failed);
    assert(rate(A733_CPU_BIG)==1014000000 && pm.pmic[REG_DCDC3]==55);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && pm.pmic[REG_DCDC3]==30);
    assert(cm.writes==5 && pmic_writes()==1);covered();
    for(unsigned mode=0;mode<2;++mode){
        close_update_setup();cm.stage_us=20;
        if(mode==0)cm.fail_stage_time=1;else cm.stop_stage_time=1;
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_RETAINED && cpu.failed);
        assert(cm.writes==2 && !pmic_writes() && pm.pmic[REG_DCDC3]==55);
        assert(!(*word(PLL(1))&(1u<<26)) && ((*word(SEL(1))>>24)&7)==0);
        retained();
    }
    puts("PASS N staging: 3 cases; delayed capture, failed and stopped post-N counter");
}
/* Driver LOCK is state 10. Inject preemption on either side of MMIO so
 * a sample timestamp alone cannot establish the actual observation gap. */
static void lock_timing_setup(void)
{
    close_update_setup();
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.state==9);
    pm.now+=50;
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.state==10);
    cm.read_ns=0;
}
static void lock_timing_cases(void)
{
    for(unsigned mode=0;mode<2;++mode){
        lock_timing_setup();
        if(mode==0)cm.lock_delay_before_us=20;
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.lock.locked==1);
        /* Next observation is immediate, or only 1 us later. Preemption
         * after an early read must not make that read eligible to count. */
        if(mode==1){++pm.now;cm.lock_delay_after_us=20;}
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);
        if(cpu.lock.locked!=1)fprintf(stderr,"LOCK timing mode=%u counted=%u\n",mode,cpu.lock.locked);
        assert(cpu.lock.locked==1);
        cm.read_ns=80;pm.now+=5;
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.lock.locked==2);
        pm.now+=5;
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.state==11);
        assert(cm.lock_run[1]>=3 && model_ns()>=cm.lock_third_ns[1]+20000u);
        assert(pm.pmic[REG_DCDC3]==55 && !pmic_writes());
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && pm.pmic[REG_DCDC3]==30);
    }
    lock_timing_setup();cm.fail_post_read=1;
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_RETAINED && cpu.failed);
    assert(pm.pmic[REG_DCDC3]==55 && !pmic_writes());retained();
    /* An early observation still resets qualification when LOCK is clear. */
    lock_timing_setup();
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.lock.locked==1);
    cm.stuck_lock=1;*word(PLL(1))&=~(1u<<28);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && !cpu.lock.locked);
    /* Keep the counter fixed inside the gap, but expire the lock timer. */
    cm.stuck_lock=0;*word(PLL(1))|=1u<<28;
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.lock.locked==1);
    cpu.timer=pm.now;
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_RETAINED && cpu.failed);
    assert(pm.pmic[REG_DCDC3]==55 && !pmic_writes());retained();
    puts("PASS LOCK observation timing: 5 cases; preemption before/after MMIO, time fault, early unlock, timeout");
}
/* The steps of docs/designs/cpu-top-opp.md on a modeled port 3-3. */
static void top_cases(void)
{
    /* Step 1: CPU-B 1,014 -> 1,404 -> 1,014 MHz at the inherited 800 mV, with
     * a lock that reads clear twice after it first sets: the driver selects
     * the PLL only after three consecutive lock reads and 20 us. */
    const struct a733_cpu_clock_grant step1={77,2,{0,1404},2,0};
    board33(&step1);cm.glitch=2;
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_BIG,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.rail_uv[1]==800000 && !cm.writes);
    assert(settle_run(A733_CPU_BIG,1404)==A733_CPU_CLOCK_COMPLETE && released() && !cm.glitch);
    assert(*word(PLL(1))==(LOCKED|(54u<<8)) && *word(SEL(1))==0x03000000 && cm.max_lock_run>=3);
    const uint64_t parked=cpu.parked_max_us;
    assert(settle_run(A733_CPU_BIG,1014)==A733_CPU_CLOCK_COMPLETE && released() && !cpu.changes);
    assert(*word(PLL(1))==(LOCKED|(39u<<8)) && !pmic_writes() && cm.writes==10 && pm.pmic[REG_DCDC3]==30);
    assert(*word(PLL(0))==0xf8802600 && *word(SEL(0))==0x03010000 && *word(SEL(2))==0x03010105);
    printf("BUDGET step1 clock_writes=%u pmic_writes=%u model_parked_us=%llu,%llu\n",cm.writes,pmic_writes(),
        (unsigned long long)parked,(unsigned long long)cpu.parked_max_us);
    /* A 10 mV raise still waits the vendor's whole millisecond. */
    const struct a733_cpu_clock_grant ten={77,2,{0,1508},1,0};
    board33(&ten);pm.pmic[REG_DCDC3]=31;cm.ramp[1].from_uv=cm.ramp[1].to_uv=810000;
    assert(settle_run(A733_CPU_BIG,1508)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC3]==32);
    assert(first(1)<first(0) && cm.events[first(0)].at-cm.events[first(1)].at>=1000);
    /* The top point: DCDC3 to 1,050 mV, CPU-B to 2,002 MHz; DCDC5 to 1,000 mV,
     * CPU-L to 1,794 MHz; then the DSU to 1,274 MHz with no voltage write. The
     * DSU is refused first, while three quarters of the faster cluster is
     * below it, and while DCDC5 does not cover it. */
    const struct a733_cpu_clock_grant top={77,3,{1794,2002},8,0};
    board33(&top);
    /* 910 MHz needs only 800 mV, but three quarters of 1,014 MHz is 754 MHz. */
    assert(settle_run(A733_CPU_DSU,910)==A733_CPU_CLOCK_REFUSED && !cm.writes && !pmic_writes() && released());
    assert(settle_run(A733_CPU_DSU,1274)==A733_CPU_CLOCK_REFUSED && !cm.writes && !pmic_writes() && released());
    assert(settle_run(A733_CPU_BIG,2002)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC3]==55);
    unsigned events=cm.count;
    assert(settle_run(A733_CPU_DSU,1274)==A733_CPU_CLOCK_REFUSED && cm.count==events && released());
    assert(settle_run(A733_CPU_LITTLE,1794)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==50);
    events=cm.count;
    assert(settle_run(A733_CPU_DSU,1274)==A733_CPU_CLOCK_COMPLETE && released() && cpu.applied_mhz[2]==1274);
    assert(*word(PLL(2))==(LOCKED|(49u<<8)) && *word(SEL(2))==0x03000105 && cm.count-events==5);
    for(unsigned i=events;i<cm.count;++i)assert(!cm.events[i].pmic);
    assert(rate(0)==1794000000 && rate(1)==2002000000 && rate(2)==1274000000 && cpu.changes==2); /* Refused requests consume changes too. */
    printf("BUDGET top clock_writes=%u pmic_writes=%u changes_used=%u\n",cm.writes,pmic_writes(),8-cpu.changes);
    /* CPU-L lowered under the raised DSU keeps the DSU's 1,000 mV. */
    events=cm.count;
    assert(settle_run(A733_CPU_LITTLE,1014)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==50);
    for(unsigned i=events;i<cm.count;++i)assert(!cm.events[i].pmic);
    /* DSU lowering writes no voltage either. */
    assert(settle_run(A733_CPU_DSU,780)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==50 && rate(2)==780000000);
    /* A CPU-L grant at 800 mV bounds the DSU at 800 mV points even with a
     * higher DCDC5; without a CPU-L grant the DSU is refused before access. */
    const struct a733_cpu_clock_grant low={77,3,{1196,2002},4,0};
    board33(&low);pm.pmic[REG_DCDC5]=50;cm.ramp[0].from_uv=cm.ramp[0].to_uv=1000000;
    assert(settle_run(A733_CPU_BIG,2002)==A733_CPU_CLOCK_COMPLETE);
    events=cm.count;
    assert(settle_run(A733_CPU_DSU,1066)==A733_CPU_CLOCK_REFUSED && cm.count==events);
    assert(settle_run(A733_CPU_DSU,910)==A733_CPU_CLOCK_COMPLETE && rate(2)==910000000 && cm.count-events==5);
    const struct a733_cpu_clock_grant big_only={77,2,{0,2002},4,0};
    board33(&big_only);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_DSU,598,pm.now+120000)==A733_CPU_CLOCK_REFUSED && !cm.reads);
    /* At THROTTLE the DSU is held to 780 MHz. */
    board33(&top);
    assert(settle_run(A733_CPU_BIG,2002)==A733_CPU_CLOCK_COMPLETE && heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && rate(1)==1014000000);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_DSU,910,pm.now+120000)==A733_CPU_CLOCK_REFUSED);
    /* The DSU point the OS owner requests after the clusters (vendor dsufreq rule). */
    assert(a733_cpu_clock_dsu_top(4,1794,2002)==1274 && a733_cpu_clock_dsu_top(4,1196,2002)==910);
    assert(a733_cpu_clock_dsu_top(4,1014,1014)==598 && a733_cpu_clock_dsu_top(4,1196,1014)==780);
    assert(!a733_cpu_clock_dsu_top(4,494,1014) && a733_cpu_clock_dsu_top(1,1612,1794)==1222);
    puts("PASS top operating points: step 1 at 800 mV with a flickering lock, whole-millisecond settle, "
         "CPU-B 2002 and CPU-L 1794 MHz, DSU 1274 MHz after both with no voltage write, DSU refusals");
}

static void expect_rates(unsigned little,unsigned big,unsigned dsu,unsigned l_mv,unsigned b_mv)
{
    assert(rate(A733_CPU_LITTLE)==(uint64_t)little*1000000);
    assert(rate(A733_CPU_BIG)==(uint64_t)big*1000000);
    assert(rate(A733_CPU_DSU)==(uint64_t)dsu*1000000);
    assert(selector_uv(pm.pmic[REG_DCDC5])==l_mv*1000);
    assert(selector_uv(pm.pmic[REG_DCDC3])==b_mv*1000);
    assert(released());
}

static void set_rates(const struct a733_cpu_clock_grant *grant,unsigned little,unsigned big,unsigned dsu)
{
    board33(grant);
    assert(settle_run(A733_CPU_BIG,big)==A733_CPU_CLOCK_COMPLETE);
    assert(settle_run(A733_CPU_LITTLE,little)==A733_CPU_CLOCK_COMPLETE);
    assert(settle_run(A733_CPU_DSU,dsu)==A733_CPU_CLOCK_COMPLETE);
    cm.count=cm.writes=0;
}

static void expect_steps(const unsigned *domains,size_t count)
{
    for(size_t i=0;i<count;++i) {
        assert(run(400)==A733_CPU_CLOCK_COMPLETE);
        assert(cpu.cluster==domains[i] && released());
        covered();
    }
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);
}

/* The vendor dsufreq rule in every state the close passes through while the DSU is above boot0's 780 MHz: at most
 * three quarters of the faster cluster, rounded down to 26 MHz, and at least 910 MHz while CPU-B runs at 1488 MHz or
 * more. A DSU at or below 780 MHz is boot0's own state, which the close returns to (boot0 leaves it above the 754 MHz
 * cap of its 1014 MHz clusters). */
static void dsu_rule(void)
{
    const uint64_t l=rate(A733_CPU_LITTLE),b=rate(A733_CPU_BIG),s=rate(A733_CPU_DSU);
    uint64_t cap=(l>b ? l : b)*3u/4u;cap-=cap%26000000u;
    assert((s<=cap || s<=780000000u) && (b<1488000000u || s>=910000000u));
}
/* Run a733_cpu_clock_close to READY: each step completes, keeps every rate covered and the vendor DSU rule, consumes no
 * change and releases its leases. steps lists the clock steps' domains in order (a settle is 3 + its cluster). */
static void close_expect(const unsigned *steps,unsigned count,unsigned writes)
{
    const uint32_t changes=cpu.changes;const unsigned before=pmic_writes();
    unsigned n=0;enum a733_cpu_clock_status r;
    while((r=a733_cpu_clock_close(&cpu,pm.now+120000))==A733_CPU_CLOCK_PENDING) {
        assert(n<count && steps[n]==(cpu.settling ? 3u+cpu.cluster : cpu.cluster));++n;
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && released());
        covered();dsu_rule();
    }
    assert(r==A733_CPU_CLOCK_READY && n==count && cpu.changes==changes && pmic_writes()-before==writes);
    assert(cpu.closing && a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);
}
static void thermal_steps(void)
{
    const struct a733_cpu_clock_grant top={77,3,{1794,2002},20,0};
    static const unsigned reduce[]={A733_CPU_DSU,A733_CPU_BIG,A733_CPU_LITTLE};
    static const unsigned restore[]={A733_CPU_LITTLE,A733_CPU_DSU,A733_CPU_BIG};
    set_rates(&top,1794,2002,1274);
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    expect_steps(reduce,3);
    expect_rates(1196,1404,910,800,800);
    assert(pmic_writes()==2 && cm.writes==15 && cpu.changes==17);
    assert(heat(100000)==A733_THERMAL_THROTTLE);
    cm.count=cm.writes=0;
    expect_steps(reduce,3);
    expect_rates(1014,1014,598,800,800);
    assert(!pmic_writes() && cm.writes==15 && cpu.changes==17);
    assert(heat(89000)==A733_THERMAL_THROTTLE && a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);
    assert(heat(87000)==A733_THERMAL_NORMAL);
    expect_steps(restore,3);
    expect_rates(1794,2002,1274,1000,1050);
    assert(cpu.changes==14);

    /* Heat arrives after the confirmed upward voltage write but before the
     * clock switch. The existing clock stays low and the supply settles. */
    set_rates(&top,1794,2002,1274);
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    expect_steps(reduce,3);
    assert(heat(87000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);
    for(unsigned i=0;cpu.rail_uv[A733_CPU_LITTLE]==800000 && i<400;++i)
        assert(run(1)==A733_CPU_CLOCK_PENDING);
    assert(cpu.rail_uv[A733_CPU_LITTLE]==1000000);
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_REFUSED);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    expect_rates(1196,1404,910,800,800);

    /* Heat can clear while a refusal releases its tokens. It still leaves
     * the original rate eligible for restore in this cool interval. */
    assert(heat(87000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    for(unsigned i=0;cpu.state!=12 && i<400;++i)assert(run(1)==A733_CPU_CLOCK_PENDING);
    assert(cpu.state==12 && cpu.heat_cancelled);
    assert(heat(87000)==A733_THERMAL_NORMAL);
    assert(run(400)==A733_CPU_CLOCK_REFUSED && !cpu.restore_failed);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && rate(A733_CPU_LITTLE)==1794000000);
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    expect_rates(1196,1404,910,800,800);

    /* The close from THROTTLE's intermediate point, with no change left: the DSU first (its 910 MHz exceeds the
     * 884 MHz cap that CPU-B's boot point would leave beside CPU-L's 1196), then CPU-B, then CPU-L. Every rate there
     * already runs at 800 mV, so no voltage is written. */
    cpu.changes=0;
    static const unsigned from_middle[]={A733_CPU_DSU,A733_CPU_BIG,A733_CPU_LITTLE};
    close_expect(from_middle,3,0);
    expect_rates(1014,1014,598,800,800);
    assert(!cpu.changes);

    /* A refused DSU step still allows an independent DCDC3 reduction.
     * DCDC5 stays high if the requested CPU-L rate would violate the ratio. */
    set_rates(&top,1794,2002,1274);
    *word(PLL(A733_CPU_DSU)+4)|=1u<<29;
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_REFUSED && released());
    assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    assert(run(400)==A733_CPU_CLOCK_REFUSED && released());
    expect_rates(1794,1404,1274,1000,800);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);
    puts("PASS bin-4 thermal steps, interrupted restore, independent domains and the close from the middle point");
}
/* A fresh image in the same lifetime: the driver and policy start again with
 * a new grant; the clock words, the PMIC and the rail ledger keep their
 * state. */
static void regrant(const struct a733_cpu_clock_grant *grant)
{
    memset(&cpu,0,sizeof(cpu));memset(&policy,0,sizeof(policy));sequence=0;
    const struct a733_cpu_clock_config config={4242,*grant};
    assert(a733_thermal_policy_init(&policy,pm.now,notify,0));
    assert(a733_cpu_clock_init(&cpu,&config,&ops,&cm,&pm.clocks,&pm.rails,&pm.provider,&policy));
    assert(heat(50000)==A733_THERMAL_NORMAL);cm.count=0;cm.writes=0;
}
/* The lifetime of steps 2, 4 and 5 with the grants of bundles 22 to 24
 * (apps/board-bundles-power/cpu-opp-step.c), then a thermal stop of step 5. */
static void lifetime_cases(void)
{
    const struct a733_cpu_clock_grant g22={1,1,{1196,0},5,0},g23={1,3,{1196,2002},7,0},g24={1,1,{1794,0},5,0};
    board33(&g22);cm.count=0;
    assert(settle_run(A733_CPU_LITTLE,1196)==A733_CPU_CLOCK_COMPLETE && *word(PLL(0))==L0(46) &&
        *word(SEL(0))==0x03000000);
    assert(settle_run(A733_CPU_DSU,780)==A733_CPU_CLOCK_COMPLETE && *word(PLL(2))==(LOCKED|(30u<<8)) &&
        *word(SEL(2))==0x03000105 && !pmic_writes() && released());
    regrant(&g23);
    assert(settle_run(A733_CPU_BIG,2002)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC3]==55);
    assert(settle_run(A733_CPU_DSU,910)==A733_CPU_CLOCK_COMPLETE && *word(PLL(2))==(LOCKED|(35u<<8)));
    assert(settle_run(A733_CPU_DSU,598)==A733_CPU_CLOCK_COMPLETE && *word(PLL(2))==(LOCKED|(46u<<8)) &&
        *word(SEL(2))==0x03010105);
    assert(settle_run(A733_CPU_BIG,1014)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC3]==30 &&
        *word(PLL(1))==(LOCKED|(39u<<8)) && pmic_writes()==2 && released());
    regrant(&g24);
    assert(settle_run(A733_CPU_LITTLE,1794)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==50 &&
        *word(PLL(0))==L0(69));
    assert(settle_run(A733_CPU_DSU,1274)==A733_CPU_CLOCK_COMPLETE && *word(PLL(2))==(LOCKED|(49u<<8)) &&
        *word(SEL(2))==0x03000105 && pmic_writes()==1);
    /* A thermal stop lowers the DSU, then CPU-L, which returns DCDC5 to 800 mV. */
    assert(settle_run(A733_CPU_DSU,598)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==50);
    assert(settle_run(A733_CPU_LITTLE,1014)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==30 &&
        cpu.rail_uv[0]==800000 && released());
    puts("PASS lifetime of steps 2, 4 and 5: CPU-L 1196 and DSU 780 MHz at 800 mV, CPU-B 2002 MHz at 1050 mV "
         "with the DSU at 910 then 598 MHz and back, CPU-L 1794 MHz at 1000 mV and the DSU 1274 MHz, then the "
         "thermal-stop lowering to 800 mV");
    /* CPU-B inherited at 2002 MHz, as an image that returned with it raised
     * would leave it (the FEL ROM return does not reset CPU-B). With DCDC3 at
     * 1050 mV, inspection applies the point and a lowering to 1014 MHz then
     * writes DCDC3 to that point's 800 mV: what an earlier image left on the
     * rail is not a floor. */
    const struct a733_cpu_clock_grant g27={1,2,{0,1014},2,0};
    board33(&g27);pm.pmic[REG_DCDC3]=55;pm.pmic[REG_DCDC5]=50;cm.ramp[1].from_uv=cm.ramp[1].to_uv=1050000;
    cm.ramp[0].from_uv=cm.ramp[0].to_uv=1000000;*word(PLL(1))=LOCKED|(77u<<8);cm.count=0;
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_BIG,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.rail_uv[1]==1050000 && cpu.applied_mhz[A733_CPU_BIG]==2002);
    assert(settle_run(A733_CPU_BIG,1014)==A733_CPU_CLOCK_COMPLETE && *word(PLL(1))==(LOCKED|(39u<<8)) &&
        pm.pmic[REG_DCDC3]==30 && cpu.rail_uv[1]==800000 && pmic_writes()==1 && released());
    /* With DCDC3 at 800 mV, below the inherited point's 1050 mV, inspection
     * applies no rate; a lowering to 1014 MHz still runs, frequency first,
     * and needs no PMIC write because 800 mV covers 1014 MHz. */
    board33(&g27);*word(PLL(1))=LOCKED|(77u<<8);cm.count=0;
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_BIG,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[A733_CPU_BIG]==0);
    assert(settle_run(A733_CPU_BIG,1014)==A733_CPU_CLOCK_COMPLETE && *word(PLL(1))==(LOCKED|(39u<<8)) &&
        pm.pmic[REG_DCDC3]==30 && !pmic_writes() && released());
    puts("PASS inherited CPU-B at 2002 MHz: lowered to 1014 MHz, then DCDC3 from 1050 to 800 mV; above "
         "an 800 mV rail the point is not applied and the lowering still runs frequency first");
}
/* A raise that expires after its voltage write leaves the rail above the rate its cluster kept (port 3-3's run
 * 1796799500515299089-6fc4aca4 returned with DCDC5 at 1000 mV for CPU-L at 494 MHz and DCDC3 at 1050 mV for CPU-B at
 * 1014 MHz). a733_cpu_clock_settle lowers it to the present point's voltage: no clock write, no change consumed, allowed
 * at THROTTLE, nothing written when the rail already matches; only LITTLE and BIG, and only granted clusters. */
static void settle_cases(void)
{
    for(unsigned cluster=0;cluster<2;++cluster){
        setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
        cm.lock_us=5000;
        const uint8_t reg=cluster?REG_DCDC3:REG_DCDC5;
        assert(a733_cpu_clock_request(&cpu,cluster,cluster?1508:1196,pm.now+3000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_EXPIRED && released() && !cm.writes && pm.pmic[reg]>30);
        const uint32_t changes=cpu.changes,pll=*word(PLL(cluster)),sel=*word(SEL(cluster));
        assert(heat(95000)==A733_THERMAL_THROTTLE);
        assert(a733_cpu_clock_settle(&cpu,cluster,pm.now+100000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && pm.pmic[reg]==30 && !cm.writes);
        assert(cpu.changes==changes && *word(PLL(cluster))==pll && *word(SEL(cluster))==sel);
        assert(cpu.rail_uv[cluster]==800000 && cpu.applied_mhz[cluster]==(cluster?1014u:494u));
        const unsigned writes=pmic_writes();
        assert(a733_cpu_clock_settle(&cpu,cluster,pm.now+100000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && pmic_writes()==writes && cpu.changes==changes);
    }
    assert(a733_cpu_clock_settle(&cpu,A733_CPU_DSU,pm.now+100000)==A733_CPU_CLOCK_INVALID);
    const struct a733_cpu_clock_grant little={77,1,{1404,0},8,0};
    setup(0x00000100,1,30,40,30,&little);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_settle(&cpu,A733_CPU_BIG,pm.now+100000)==A733_CPU_CLOCK_REFUSED && !pmic_writes());
    puts("PASS settle: an expired raise's rail lowered to its rate's point on each cluster without a clock write or a change, "
        "at THROTTLE; a matching rail unwritten; DSU and ungranted clusters refused");
}
/* The close in each starting state of D8: the top points (and at CRITICAL), a DSU above every cap, a fast CPU-B held
 * by the DSU's 910 MHz floor, a session that raised nothing (FEL and card boot words), rails left raised by an earlier
 * image, a one-cluster grant, an inherited raised cluster, and a raise in flight. Every case ends at the boot points
 * with both rails at 800 mV and no change consumed. */
static void close_cases(void)
{
    const struct a733_cpu_clock_grant top={77,3,{1794,2002},6,0};
    /* From the top points: CPU-B first (the DSU's 1274 MHz fits the 1345 MHz cap that CPU-L leaves), then the DSU to
     * 598 MHz, then CPU-L: three clock steps and two voltage writes, as cpufreq lowering CPU-B then CPU-L would. */
    static const unsigned from_top[]={A733_CPU_BIG,A733_CPU_DSU,A733_CPU_LITTLE};
    set_rates(&top,1794,2002,1274);
    close_expect(from_top,3,2);
    expect_rates(1014,1014,598,800,800);
    cm.count=cm.writes=0;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,2002,pm.now+120000)==A733_CPU_CLOCK_REFUSED);
    assert(a733_cpu_clock_close(&cpu,pm.now+120000)==A733_CPU_CLOCK_READY && !cm.writes && !cm.count);
    /* The same at CRITICAL, which the driver keeps once seen: lowering only reduces heat. */
    set_rates(&top,1794,2002,1274);
    assert(heat(115000)==A733_THERMAL_CRITICAL && heat(50000)==A733_THERMAL_CRITICAL);
    close_expect(from_top,3,2);
    expect_rates(1014,1014,598,800,800);
    /* A DSU above the cap of CPU-B's intermediate point: the DSU to 910 MHz first (not lower while CPU-B is fast),
     * then CPU-B straight to 1014 MHz, the DSU to 598 MHz and CPU-L. */
    const struct a733_cpu_clock_grant constrained={77,3,{1404,2002},5,0};
    static const unsigned from_constrained[]={A733_CPU_DSU,A733_CPU_BIG,A733_CPU_DSU,A733_CPU_LITTLE};
    set_rates(&constrained,1404,2002,1066);
    close_expect(from_constrained,4,2);
    expect_rates(1014,1014,598,800,800);
    /* CPU-B fast, CPU-L at its boot point, the DSU at 910 MHz: the DSU can go no lower and CPU-B's boot point would
     * leave a 754 MHz cap, so CPU-B steps to 1404 MHz first. */
    static const unsigned from_fast_b[]={A733_CPU_BIG,A733_CPU_DSU,A733_CPU_BIG};
    set_rates(&top,1014,2002,910);
    close_expect(from_fast_b,3,1);
    expect_rates(1014,1014,598,800,800);
    /* Nothing raised, FEL boot words (CPU-L and DSU at 494 MHz): no clock step. Without an inspection the close reads
     * each granted rail once and writes nothing; after it, the close reads only the clock words. */
    static const unsigned settles[]={3u+A733_CPU_LITTLE,3u+A733_CPU_BIG};
    board33(&top);
    close_expect(settles,2,0);
    assert(!cm.writes);expect_rates(494,1014,494,800,800);
    board33(&top);
    for(unsigned d=0;d<2;++d){
        assert(a733_cpu_clock_inspect(&cpu,(enum a733_cpu_domain)d,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    }
    cm.count=cm.writes=0;
    close_expect(0,0,0);
    assert(!cm.writes && !cm.count);
    /* Nothing raised, card boot words (boot0: CPU-L and CPU-B at 1014 MHz, the DSU at 780 MHz): boot0's state is the
     * close's target, so no clock step; each rail is read once and needs no write. */
    static const unsigned card[]={3u+A733_CPU_LITTLE,3u+A733_CPU_BIG};
    setup(0x00000496,4,30,30,30,&top);*word(PLL(0))=L0(39);*word(SEL(0))=0x03000000;
    assert(heat(50000)==A733_THERMAL_NORMAL);
    close_expect(card,2,0);
    assert(!cm.writes);expect_rates(1014,1014,780,800,800);
    /* Rails left raised by an earlier image (a watchdog reset does not reset the PMIC) and read at inspection: the
     * close lowers both to 800 mV whatever was read first. */
    setup(0x00000496,4,50,55,30,&top);*word(PLL(0))=L0(39);*word(SEL(0))=0x03000000;
    assert(heat(50000)==A733_THERMAL_NORMAL);
    for(unsigned d=0;d<2;++d){
        assert(a733_cpu_clock_inspect(&cpu,(enum a733_cpu_domain)d,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    }
    assert(cpu.inherited==3 && cpu.rail_uv[0]==1000000 && cpu.rail_uv[1]==1050000);
    close_expect(card,2,2);
    expect_rates(1014,1014,780,800,800);
    /* A CPU-B-only grant is never coordinated and has no authority over the DSU: CPU-B goes straight to its boot point
     * with boot0's 780 MHz DSU above the 754 MHz cap, and CPU-L's rail is not this session's. */
    const struct a733_cpu_clock_grant big_only={77,2,{0,2002},2,0};
    static const unsigned big_step[]={A733_CPU_BIG};
    setup(0x00000496,4,30,30,30,&big_only);*word(PLL(0))=L0(39);*word(SEL(0))=0x03000000;
    assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(settle_run(A733_CPU_BIG,2002)==A733_CPU_CLOCK_COMPLETE);cm.count=cm.writes=0;
    const unsigned before=pmic_writes();
    enum a733_cpu_clock_status r;unsigned n=0;
    while((r=a733_cpu_clock_close(&cpu,pm.now+120000))==A733_CPU_CLOCK_PENDING){
        assert(n<1 && cpu.cluster==big_step[n++] && !cpu.settling);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE && released());covered();
    }
    assert(r==A733_CPU_CLOCK_READY && n==1 && pmic_writes()-before==1);
    expect_rates(1014,1014,780,800,800);
    /* An inherited raised CPU-L (an earlier image's 1794 MHz at 1000 mV) is lowered with its voltage, as a request
     * would, although thermal control of an inherited point is clock-only. */
    static const unsigned inherited[]={A733_CPU_LITTLE};
    board33(&top);*word(PLL(0))=L0(69);*word(SEL(0))=0x03000000;pm.pmic[REG_DCDC5]=50;
    cm.ramp[0].from_uv=cm.ramp[0].to_uv=1000000;
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_LITTLE,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.inherited==1 && cpu.applied_mhz[0]==1794);
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_BIG,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    close_expect(inherited,1,1);
    expect_rates(1014,1014,494,800,800);
    /* A raise in flight when the close begins is refused before any write; the close then finds nothing to do. */
    board33(&top);
    for(unsigned d=0;d<2;++d){
        assert(a733_cpu_clock_inspect(&cpu,(enum a733_cpu_domain)d,pm.now+120000)==A733_CPU_CLOCK_PENDING);
        assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    }
    cm.count=cm.writes=0;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,2002,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(a733_cpu_clock_close(&cpu,pm.now+120000)==A733_CPU_CLOCK_BUSY && cpu.closing);
    assert(run(400)==A733_CPU_CLOCK_REFUSED && released() && !cm.writes && !pmic_writes());
    close_expect(0,0,0);
    expect_rates(494,1014,494,800,800);
    puts("PASS close: top points (also at CRITICAL) in 3 steps, DSU above every cap, fast CPU-B over the 910 MHz floor, "
        "nothing raised from FEL and card boot words (no clock step), rails raised by an earlier image, a CPU-B-only grant, an inherited "
        "raised CPU-L and a raise in flight; every case at 1014/1014 MHz with both rails at 800 mV and no change used");
}
int main(int argc,char **argv)
{
    if(argc==2 && !strcmp(argv[1],"--late-policy-reproduce")){late_policy_cases(1);return 0;}
    if(argc==2 && !strcmp(argv[1],"--late-policy-only")){late_policy_cases(0);return 0;}
    if(argc==2 && !strcmp(argv[1],"--lock-timing-only")){lock_timing_cases();return 0;}
    if(argc==2 && !strcmp(argv[1],"--n-stage-only")){stage_cases();return 0;}
    stage_cases();
    update_cases();
    if(argc==2 && !strcmp(argv[1],"--close-update-only"))return 0;
    lock_timing_cases();
    late_policy_cases(0);
    inherited_cases();
    if(argc==2 && !strcmp(argv[1],"--inherited-only"))return 0;
    settle_cases();
    close_cases();
    /* Read-only report of the recorded configuration: 26 MHz x 38 / 2. */
    setup(0x00000100,1,30,30,30,0);
    struct a733_cpu_clock_report report;
    assert(a733_cpu_clock_report(cpu_read,&cm,&report) && report.dcxo_hz==26000000 &&
        report.binned && report.bin==1 && report.domain[0].hz==494000000 &&
        report.domain[1].hz==1014000000 && report.domain[2].hz==780000000 && !cm.writes);
    struct a733_cpu_clock_domain d;
    a733_cpu_clock_decode(26000000,0xf8802600,0x03030000,&d);assert(d.decoded && d.hz==123500000);
    a733_cpu_clock_decode(26000000,0xf8802600,0x04000000,&d);assert(!d.decoded);
    a733_cpu_clock_decode(26000000,0x78802600,0x03000000,&d);assert(!d.decoded);
    /* Bin selection: dvfs_bak overrides dvfs_ori; codes without a column fail. */
    unsigned bin;
    assert(a733_cpu_clock_bin(0x00150400,&bin) && bin==8 && a733_cpu_clock_bin(0x00000600,&bin) && bin==6);
    assert(a733_cpu_clock_bin(0,&bin) && bin==A733_CPU_VF_ENVELOPE);
    assert(!a733_cpu_clock_bin(0x1100,&bin) && !a733_cpu_clock_bin(0x120000,&bin) && !a733_cpu_clock_bin(0x0700,&bin));
    unsigned count;const struct a733_cpu_opp *t=a733_cpu_clock_opps(A733_CPU_LITTLE,&count);
    assert(a733_cpu_clock_opp_mv(&t[5],A733_CPU_VF_ENVELOPE)==850 && !a733_cpu_clock_opp_mv(&t[12],A733_CPU_VF_ENVELOPE));
    /* Access policy: the three domains' PLL and mux words are written;
     * PLL_CPU_BACK and every other word are not. */
    assert(a733_cpu_clock_address(SEL(2),1) && a733_cpu_clock_address(PLL(2),1) &&
        a733_cpu_clock_address(PLL(2)+0x18,0) && !a733_cpu_clock_address(PLL(2)+0x18,1) &&
        a733_cpu_clock_address(SEL(2),0) && !a733_cpu_clock_address(0x08870000,0) &&
        !a733_cpu_clock_address(0x08870000,1) && !a733_cpu_clock_address(0x0300624c,1) &&
        !a733_cpu_clock_address(0x07090160,1));

    /* The last check before a PLL write holds whatever the grant says: N up to the top row's rate over 26 MHz is
     * written, one more is refused, other bits do not matter, and no other word changes. */
    for(unsigned d=0;d<A733_CPU_DOMAINS;++d){
        unsigned count=0,top=0;const struct a733_cpu_opp *o=a733_cpu_clock_opps((enum a733_cpu_domain)d,&count);
        for(unsigned i=0;i<count;++i)if(o[i].mhz>top)top=o[i].mhz;
        assert(top && a733_cpu_clock_write_allowed(PLL(d),(top/26u)<<8|UINT32_C(0xc0000000)) &&
            !a733_cpu_clock_write_allowed(PLL(d),(top/26u+1u)<<8) && !a733_cpu_clock_write_allowed(PLL(d),255u<<8) &&
            a733_cpu_clock_write_allowed(SEL(d),UINT32_C(0xffffffff)) && !a733_cpu_clock_write_allowed(PLL(d)+0x18,0));
    }
    /* No grant, no CPUL reading, ungranted cluster or point: refused, no access.
     * The policy is NORMAL before its first reading. A CPUB reading alone does
     * not admit the little cluster. */
    assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    const struct a733_cpu_clock_grant little={77,1,{1196,0},2,0};
    setup(0x00000100,1,30,30,30,&little);
    assert(a733_thermal_policy_level(&policy)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    struct a733_thermal_sample cpub={.observed_us=pm.now,.sequence=++sequence,.valid=1,.millicelsius={50000}};
    assert(a733_thermal_policy_update(&policy,pm.now,A733_THERMAL_SAMPLE,&cpub)==A733_THERMAL_NORMAL);
    assert(a733_thermal_policy_seen(&policy)==1);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    assert(heat(50000)==A733_THERMAL_NORMAL && a733_thermal_policy_seen(&policy)==31);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,1014,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1404,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1100,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_DOMAINS,780,pm.now+1000000)==A733_CPU_CLOCK_INVALID);
    assert(!cm.reads && !cm.writes && !cm.count);

    /* Raise, vf0100: DCDC5 800 -> 850 mV, a 200 us ramp, then 494 -> 1196 MHz. */
    pm.pmic[REG_DCDC5]=0x80|30;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1014,pm.now+1000000)==A733_CPU_CLOCK_BUSY);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released());
    assert(pm.pmic[REG_DCDC5]==(0x80|35) && *word(PLL(0))==L0(46) && *word(SEL(0))==0x03000000);
    unsigned v=first(1),f=first(0);
    /* 50 mV ramps in 200 us; the vendor driver rounds the wait up to 1 ms. */
    assert(v<f && cm.events[f].at-cm.events[v].at>=1000 && cm.events[v].address==REG_DCDC5);
    assert(cm.events[f].address==SEL(0) && cm.events[f].value==0x00010000);
    assert(cm.events[cm.count-1].address==SEL(0) && cm.events[cm.count-1].value==0x03000000);
    assert(cpu.applied_mhz[0]==1196 && cpu.changes==1);
    /* Lower to 1014 MHz: frequency first, then DCDC5 back to 800 mV. */
    cm.count=0;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1014,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && !cpu.changes);
    assert(first(0)<first(1) && pm.pmic[REG_DCDC5]==(0x80|30) && *word(PLL(0))==L0(39));
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,416,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);

    /* Enough inherited voltage: no PMIC write. 416 MHz uses N=32, P=/2. */
    setup(0x00000200,2,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && first(1)==cm.count);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,416,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && *word(PLL(0))==L0(32) && *word(SEL(0))==0x03010000);
    /* The big cluster uses DCDC3 only: vf0200 1508 MHz needs 800 mV. vf0100 needs 900. */
    setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,1508,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released());
    assert(pm.pmic[REG_DCDC3]==40 && pm.pmic[REG_DCDC5]==30 && *word(PLL(1))==(LOCKED|(58u<<8)));
    assert(cm.events[first(1)].address==REG_DCDC3 && first(1)<first(0));
    assert(cm.events[first(0)].at-cm.events[first(1)].at>=1000); /* 100 mV: 400 us, rounded to 1 ms. */

    /* DCDC5 also carries the DSU. With DCDC5 inherited at 950 mV and the DSU
     * at 988 MHz (vf0100, 900 mV), CPU-L at 1014 MHz needs no voltage write,
     * and lowering it to 416 MHz writes the DSU's 900 mV: the voltage read at
     * boot is not kept, because no consumer of DCDC5 needs it. */
    setup(0x00000100,1,45,30,38,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1014,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && first(1)==cm.count && pm.pmic[REG_DCDC5]==45);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,416,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==40 && released() && !ledger_failed());
    assert(cm.events[first(1)].address==REG_DCDC5 && cpu.rail_uv[0]==900000);
    /* Code 0 uses the envelope: 1196 MHz needs 850 mV even if the chip is vf0000. */
    setup(0,A733_CPU_VF_ENVELOPE,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==35);

    /* THROTTLE: refuse points above 1014 MHz and lower a raised cluster to it
     * without a change or a voltage write. CRITICAL is terminal. */
    setup(0x00000200,2,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1404,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && pm.pmic[REG_DCDC5]==35);
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    unsigned changes=cpu.changes;cm.count=0;
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && cpu.applied_mhz[0]==1014);
    assert(cpu.changes==changes && first(1)==cm.count && pm.pmic[REG_DCDC5]==35);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);
    /* NORMAL restores the earlier point once, consuming a change. The kept
     * voltage covers it, so no PMIC write occurs. */
    assert(heat(87000)==A733_THERMAL_NORMAL);cm.count=0;
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && cpu.applied_mhz[0]==1404);
    assert(cpu.changes==changes-1 && first(1)==cm.count && *word(PLL(0))==L0(54));
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);
    /* A stale channel throttles without any CPU reading: the lowering needs no
     * reading. Without a change left, NORMAL keeps the ceiling. */
    pm.now+=1100000;
    assert(a733_thermal_policy_update(&policy,pm.now,A733_THERMAL_AGAIN,NULL)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[0]==1014 && cpu.throttled==1);
    cpu.changes=0;assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY && !cpu.throttled && cpu.applied_mhz[0]==1014);
    assert(heat(115000)==A733_THERMAL_CRITICAL && heat(50000)==A733_THERMAL_CRITICAL);
    cpu.changes=1;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,416,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY && cpu.critical);
    /* A restore is refused, before any write, when THROTTLE returns first. */
    setup(0x00000200,2,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,1508,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && cpu.applied_mhz[1]==1014 && heat(50000)==A733_THERMAL_NORMAL);
    changes=cpu.changes;cm.count=0;cm.writes=0;
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING && cpu.thermal==2 && heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_REFUSED && released() && !cm.writes && cpu.changes==changes-1);
    assert(cpu.applied_mhz[1]==1014 && a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);

    /* A throttle lowering that is refused is not retried while idle. */
    setup(0x00000200,2,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1404,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE);
    *word(SEL(2))=0x05000000;assert(heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_REFUSED && released() && cpu.applied_mhz[0]==1404 && !cpu.failed);
    unsigned reads=cm.reads;
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY && a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY);
    assert(cm.reads==reads && !cpu.clock.id && !cpu.rail.id);
    /* The next THROTTLE episode tries again. */
    *word(SEL(2))=0x03000000;assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_READY && cm.reads==reads && !cpu.throttle_failed);
    assert(heat(95000)==A733_THERMAL_THROTTLE);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && cpu.applied_mhz[0]==1014);

    /* Inspection refusals end before any write and release both leases. */
    const uint32_t sids[]={0x1100,0x00000100,0x00000100,0x00000100,0x00000100,0x00000100,0x00000100,
        0x00000100,0x00000100};
    for(unsigned i=0;i<9;++i) {
        setup(sids[i],1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
        if(i==1)*word(0x07090160)=0x10000002;          /* 24 MHz DCXO. */
        if(i==2)*word(SEL(0))=0x04000000;              /* PERI0 2X parent. */
        if(i==3){*word(PLL(0))=0xe8802600;cm.stuck_lock=1;} /* Not locked. */
        if(i==4)*word(SEL(2))=0x05000000;              /* DSU rate unknown. */
        if(i==5)pm.pmic[0x10]=0xef;                    /* DCDC5 snapshot disabled. */
        if(i==6)*word(PLL(0)+0x4)=UINT32_C(0x60000000);  /* PAT0 triangular pattern. */
        if(i==7)*word(PLL(0)+0x8)=UINT32_C(0x80000000);  /* PAT1 lfm_en. */
        if(i==8)*word(PLL(0)+0x18)=UINT32_C(0x80000100); /* LFM ramp enabled. */
        assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
        enum a733_cpu_clock_status r=run(400);
        assert(r==A733_CPU_CLOCK_REFUSED && !cm.writes && first(1)==cm.count && released() && !cpu.failed);
    }
    /* A held CPU_L lease delays admission until the deadline: clean expiry. */
    setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    struct a733_clock_token other;
    assert(a733_clock_acquire(&pm.clocks,99,A733_CLOCK_CPU_L,0,pm.now+1000000,&other)==A733_CLOCK_OK);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+2000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_EXPIRED && !cm.writes && !cm.reads && !cpu.clock.id);
    assert(a733_clock_release(&pm.clocks,&other,pm.now+1000)==A733_CLOCK_OK && released());
    /* A snapshot still queued at the deadline expires without bus effects. */
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+600)==A733_CPU_CLOCK_PENDING);
    for(unsigned i=0;i<4;++i){assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);pm.now+=50;}
    assert(cpu.request.id);pm.now+=1000;assert(pmic_model_step(&pm)==A733_PMIC_EXPIRED);
    assert(run(10)==A733_CPU_CLOCK_EXPIRED && released() && !cm.writes && first(1)==cm.count);

    /* A deadline during the raise ramp wait ends cleanly: the confirmed higher
     * voltage covers the unchanged rate and the PLL was never touched. */
    setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,1508,pm.now+100000)==A733_CPU_CLOCK_PENDING);
    for(unsigned i=0;i<400 && cpu.state!=7;++i)assert(run(1)==A733_CPU_CLOCK_PENDING); /* Ramp wait. */
    assert(cpu.state==7 && pm.pmic[REG_DCDC3]==40);pm.now+=200000;
    assert(run(10)==A733_CPU_CLOCK_EXPIRED && released() && !cm.writes && *word(PLL(1))==(LOCKED|(39u<<8)));
    /* A deadline that cannot cover both PLL waits ends before the PLL is
     * touched, even with a slow but valid lock and after a raise's voltage
     * write. A deadline that covers the waits lets the same lock complete. */
    setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    cm.lock_us=5000;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+3000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_EXPIRED && released() && !cm.writes && pm.pmic[REG_DCDC5]==35);
    assert(*word(PLL(0))==0xf8802600 && *word(SEL(0))==0x03010000 && !cpu.applied_mhz[0]);
    cm.lock_us=60000;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+95000)==A733_CPU_CLOCK_PENDING);
    assert(run(2000)==A733_CPU_CLOCK_COMPLETE && released() && *word(PLL(0))==L0(46) && cpu.applied_mhz[0]==1196);
    assert(cm.events[cm.count-1].at-cm.events[first(0)].at>=60000);
    /* Faults after a write retain both leases and leave the hardware as it is. */
    for(unsigned i=0;i<2;++i) {
        setup(0x00000200,2,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
        if(i)cm.stuck_lock=1;else cm.stuck_update=1;
        assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
        assert(run(2000)==A733_CPU_CLOCK_RETAINED && ((*word(SEL(0))>>24)&7)==0);
        assert(pm.now-cm.events[cm.count-1].at>=(i ? 70000u : 10000u));
        retained();
    }
    /* A rejected PMIC write (readback differs) retains before any PLL access. */
    setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    cm.ignore_pmic=30;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_RETAINED && pm.provider.failed && !cm.writes && cpu.request.id);
    retained();
    /* A selector changed after the snapshot stops the write before its data byte. */
    setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    for(unsigned i=0;i<400 && !cpu.from_uv;++i)run(1);
    assert(cpu.from_uv==800000);pm.pmic[REG_DCDC5]=31;
    assert(run(400)==A733_CPU_CLOCK_RETAINED && pm.provider.failed && !cm.writes && first(1)==cm.count);
    retained();

    /* A queued slot's target changed after submit() reaches no rail: the check is repeated on the byte that goes to the bus
     * (the slot is ordinary memory between the two). 87 is 1,540 mV. */
    setup(0x00000100,1,30,30,30,&both);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    unsigned queued_write=0;
    for(unsigned n=0;n<400 && !queued_write;++n){
        run(1);
        for(unsigned i=0;i<A733_PMIC_REQUESTS;++i)if(pm.provider.slots[i].write==1 && pm.provider.slots[i].state){pm.provider.slots[i].target=87;queued_write=1;}
    }
    assert(queued_write);
    assert(run(400)==A733_CPU_CLOCK_RETAINED && pm.provider.failed && !cm.writes && pm.pmic[REG_DCDC5]!=87);
    retained();

    /* PMIC write admission: CPU rails, exclusive lease, 800-1050 mV only. */
    setup(0x00000100,1,30,30,30,&both);
    struct a733_rail_token shared={0},exclusive={0};struct a733_pmic_request q={0};
    assert(a733_rail_acquire(&pm.rails,5,A733_RAIL_BIT(A733_RAIL_DCDC3),A733_RAIL_BIT(A733_RAIL_DCDC5),pm.now+100000,&exclusive)==A733_RAIL_PENDING);
    assert(a733_rail_poll(&pm.rails,&exclusive)==A733_RAIL_READY);shared=exclusive;
    assert(a733_pmic_submit_write(&pm.provider,5,&shared,A733_RAIL_DCDC3,30,35,pm.now+100000,&q)==A733_PMIC_INVALID);
    assert(a733_pmic_submit_write(&pm.provider,5,&exclusive,A733_RAIL_DCDC5,30,29,pm.now+100000,&q)==A733_PMIC_INVALID);
    assert(a733_pmic_submit_write(&pm.provider,5,&exclusive,A733_RAIL_DCDC5,30,56,pm.now+100000,&q)==A733_PMIC_INVALID);
    assert(a733_pmic_submit_write(&pm.provider,5,&exclusive,A733_RAIL_DCDC5,128,35,pm.now+100000,&q)==A733_PMIC_INVALID);
    assert(!q.id);
    struct a733_rail_token npu={0};
    assert(a733_rail_acquire(&pm.rails,6,0,A733_RAIL_BIT(A733_RAIL_DCDC2),pm.now+100000,&npu)==A733_RAIL_PENDING);
    for(unsigned i=0;i<4;++i)a733_rail_poll(&pm.rails,&npu);
    assert(a733_rail_poll(&pm.rails,&npu)==A733_RAIL_READY);
    assert(a733_pmic_submit_write(&pm.provider,6,&npu,A733_RAIL_DCDC2,30,35,pm.now+100000,&q)==A733_PMIC_INVALID);
    /* DCDC4: the GPU operating points admit 800 mV and the top point's
     * speed-bin voltages (860-960 mV), under an exclusive lease. */
    struct a733_rail_token gpu={0};
    assert(a733_rail_acquire(&pm.rails,7,0,A733_RAIL_BIT(A733_RAIL_DCDC4),pm.now+100000,&gpu)==A733_RAIL_PENDING);
    for(unsigned i=0;i<4;++i)a733_rail_poll(&pm.rails,&gpu);
    assert(a733_rail_poll(&pm.rails,&gpu)==A733_RAIL_READY);
    assert(a733_pmic_submit_write(&pm.provider,7,&gpu,A733_RAIL_DCDC4,30,29,pm.now+100000,&q)==A733_PMIC_INVALID);
    assert(a733_pmic_submit_write(&pm.provider,7,&gpu,A733_RAIL_DCDC4,30,0x2f,pm.now+100000,&q)==A733_PMIC_INVALID);
    assert(a733_pmic_submit_write(&pm.provider,7,&gpu,A733_RAIL_DCDC4,30,0x25,pm.now+100000,&q)==A733_PMIC_INVALID);
    assert(!q.id);
    assert(a733_pmic_submit_write(&pm.provider,7,&gpu,A733_RAIL_DCDC4,30,0x2e,pm.now+100000,&q)==A733_PMIC_PENDING && q.id);
    /* Snapshots of the two new outputs decode like DCDC2/4. */
    struct a733_pmic_snapshot s;
    assert(a733_pmic_decode(A733_RAIL_DCDC3,0x04,40,&s) && s.enabled && s.programmed_uv==900000);
    assert(a733_pmic_decode(A733_RAIL_DCDC5,0x10,87,&s) && s.enabled && s.programmed_uv==1540000);
    assert(a733_pmic_decode(A733_RAIL_DCDC5,0xef,88,&s) && !s.enabled && !s.decoded);

    /* Grant records: nothing granted, a grant bound to its session, and one
     * refusal per field, each leaving the output unchanged. */
    struct a733_cpu_clock_grant_record g={A733_CPU_CLOCK_GRANT_MAGIC,1,96,4242,0,0,0,{0,0},0,0,{0}};
    struct a733_cpu_clock_config loaded;memset(&loaded,0x5a,sizeof(loaded));
    assert(a733_cpu_clock_grant_load(&g,11,12,&loaded) && loaded.owner==4242 && !loaded.grant.session &&
        !loaded.grant.clusters && !loaded.grant.max_mhz[0] && !loaded.grant.max_mhz[1] && !loaded.grant.changes);
    g.epoch=11;g.generation=12;g.clusters=3;g.max_mhz[0]=1196;g.max_mhz[1]=2002;g.changes=64;
    assert(a733_cpu_clock_grant_load(&g,11,12,&loaded) && loaded.grant.session==11 && loaded.grant.clusters==3 &&
        loaded.grant.max_mhz[0]==1196 && loaded.grant.max_mhz[1]==2002 && loaded.grant.changes==64);
    g.clusters=1;g.max_mhz[1]=0;g.changes=2;
    assert(a733_cpu_clock_grant_load(&g,11,12,&loaded) && loaded.grant.clusters==1 && !loaded.grant.max_mhz[1]);
    const struct a733_cpu_clock_config kept=loaded;
    for(unsigned i=0;i<20;++i) {
        struct a733_cpu_clock_grant_record r=g;uint64_t epoch=11,generation=12;
        switch(i) {
        case 0:r.magic^=1;break;            case 1:r.version=2;break;
        case 2:r.bytes=95;break;            case 3:r.owner=0;break;
        case 4:r.epoch=13;break;            case 5:r.generation=13;break;
        case 6:r.epoch=epoch=0;break;       case 7:r.generation=generation=0;break;
        case 8:r.clusters=5;break;          case 9:r.max_mhz[0]=1100;break;
        case 10:r.max_mhz[1]=1014;break;    case 11:r.clusters=2;break; /* 1196 kept for LITTLE. */
        case 12:r.changes=0;break;          case 13:r.changes=65;break;
        case 14:r.reserved[27]=1;break;
        case 15:r=(struct a733_cpu_clock_grant_record){A733_CPU_CLOCK_GRANT_MAGIC,1,96,4242,11,0,0,{0,0},0,0,{0}};break;
        case 16:r.perf=1;break;             /* the performance service needs both clusters: g names one */
        case 17:r.clusters=3;r.max_mhz[1]=2002;r.perf=3;break;
        case 18:r=(struct a733_cpu_clock_grant_record){A733_CPU_CLOCK_GRANT_MAGIC,1,96,4242,0,0,0,{0,0},0,1,{0}};break; /* perf with no clusters */
        case 19:r.reserved[0]=0x80;break;   /* the former approval bytes are not used */
        }
        assert(!a733_cpu_clock_grant_load(&r,epoch,generation,&loaded) && !memcmp(&loaded,&kept,sizeof(kept)));
    }
    {   /* Performance service: both clusters, boot mode 1 or 2, carried into the configuration. */
        struct a733_cpu_clock_grant_record both=g;struct a733_cpu_clock_config c2;
        both.clusters=3;both.max_mhz[1]=2002;both.perf=2;
        assert(a733_cpu_clock_grant_load(&both,11,12,&c2) && c2.grant.perf==2 && c2.grant.clusters==3);
        both.perf=0;assert(a733_cpu_clock_grant_load(&both,11,12,&c2) && !c2.grant.perf);
    }
    assert(!a733_cpu_clock_grant_load(0,11,12,&loaded) && !a733_cpu_clock_grant_load(&g,11,12,0));
    /* The loaded grant admits its point through the actual driver. */
    setup(0x00000100,1,30,30,30,&loaded.grant);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1300,pm.now+1000000)==A733_CPU_CLOCK_REFUSED);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_LITTLE,1196,pm.now+1000000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && cpu.applied_mhz[0]==1196 && cpu.changes==1);

    /* Cycle timing names the core, its cluster and both rates. */
    struct a733_cpu_cycle_sample b={0x410fd055,0x81000000,1000,24000000},e=b;
    struct a733_cpu_timing timing;
    e.cycles+=494000000;e.ticks+=24000000;
    assert(a733_cpu_clock_timing(&b,&e,24000000,&report,&timing) && timing.core==0 &&
        timing.cluster==A733_CPU_LITTLE && timing.cycles==494000000 && timing.ticks==24000000 &&
        timing.measured_hz==494000000 && timing.configured_hz==494000000);
    struct a733_cpu_cycle_sample bb={0x414fd0b1,0x81000700,5,100},be=bb;
    be.cycles+=1014000;be.ticks+=24000;
    assert(a733_cpu_clock_timing(&bb,&be,24000000,&report,&timing) && timing.core==7 &&
        timing.cluster==A733_CPU_BIG && timing.measured_hz==1014000000 && timing.configured_hz==1014000000);
    be.cycles=bb.cycles+10;be.ticks=bb.ticks+7; /* 10 x 24 MHz / 7, rounded down. */
    assert(a733_cpu_clock_timing(&bb,&be,24000000,0,&timing) && timing.measured_hz==34285714 && !timing.configured_hz);
    const struct a733_cpu_timing held=timing;
    for(unsigned i=0;i<10;++i) {
        struct a733_cpu_cycle_sample x=b,y=e;uint32_t hz=24000000;
        switch(i) {
        case 0:y.mpidr=0x81000100;break;               /* Another core. */
        case 1:x.midr=y.midr=0x410fd0b0;break;         /* A76 identity on core 0. */
        case 2:x.mpidr=y.mpidr=0x81000001;break;       /* Aff0 set. */
        case 3:y.midr=0x410fd051;break;                /* Identity changed. */
        case 4:y.ticks=x.ticks;break;
        case 5:y.ticks=x.ticks-1;break;
        case 6:y.cycles=x.cycles-1;break;
        case 7:hz=0;break;
        case 8:y.ticks=x.ticks+UINT64_MAX/hz+1;break;  /* Too long to scale. */
        case 9:y.ticks=x.ticks+1;y.cycles=x.cycles+UINT64_MAX/2;break; /* Rate overflows. */
        }
        assert(!a733_cpu_clock_timing(&x,&y,hz,&report,&timing) && !memcmp(&timing,&held,sizeof(held)));
    }
    /* Read-only inspection, as the OS owner takes for B1: no grant, no
     * write, no change consumed; the voltage and the pattern and LFM words are
     * recorded. Board 3-3's fuse word 0x00000496 selects vf0400. */
    setup(0x00000496,4,35,40,30,0);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,1196,pm.now+120000)==A733_CPU_CLOCK_REFUSED);
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_BIG,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && !cm.writes && first(1)==cm.count);
    assert(cpu.rail_uv[1]==900000 && !cpu.words[1][0] && !cpu.words[1][2]);
    assert(a733_cpu_clock_inspect(&cpu,A733_CPU_LITTLE,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    assert(run(400)==A733_CPU_CLOCK_COMPLETE && released() && !cm.writes && cpu.rail_uv[0]==850000);
    /* A2 on board 3-3: CPU-B 1014 -> 2002 MHz at 1,050 mV with the OS owner's
     * 120 ms deadline, one burst per 1 ms tick with a 200 us budget. A lock of
     * 20 us leaves no tick boundary inside the parked window. */
    const struct a733_cpu_clock_grant a2={77,2,{0,2002},1,0};
    setup(0x00000496,4,35,40,30,&a2);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,2002,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    unsigned ticks=0,parked_ticks=0;enum a733_cpu_clock_status r2=A733_CPU_CLOCK_PENDING;
    for(;r2==A733_CPU_CLOCK_PENDING && ticks<200;++ticks) {
        for(unsigned i=0;i<4;++i)assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
        r2=a733_cpu_clock_burst(&cpu,200);
        if(a733_cpu_clock_parked(&cpu))++parked_ticks;
        pm.now+=1000;
    }
    assert(r2==A733_CPU_CLOCK_COMPLETE && released() && *word(PLL(1))==(LOCKED|(77u<<8)) && pm.pmic[REG_DCDC3]==55);
    assert(cpu.rail_uv[1]==1050000 && cpu.applied_mhz[1]==2002 && !parked_ticks && cpu.parked_max_us<200);
    unsigned writes=0;for(unsigned i=0;i<cm.count;++i)writes+=!cm.events[i].pmic;
    printf("BUDGET raise_with_voltage clock_writes=%u pmic_writes=%u owner_ticks=%u parked_ticks=%u model_parked_us=%llu\n",
        writes,cm.count-writes,ticks,parked_ticks,(unsigned long long)cpu.parked_max_us);
    assert(writes==5 && cm.count-writes==1);
    /* A lock of 300 us exceeds the burst budget: the owner sleeps parked ticks
     * and the parked time is recorded. */
    setup(0x00000496,4,35,55,30,&a2);assert(heat(50000)==A733_THERMAL_NORMAL);cm.lock_us=300;
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,2002,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    ticks=parked_ticks=0;r2=A733_CPU_CLOCK_PENDING;
    for(;r2==A733_CPU_CLOCK_PENDING && ticks<200;++ticks) {
        for(unsigned i=0;i<4;++i)assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
        r2=a733_cpu_clock_burst(&cpu,200);
        if(a733_cpu_clock_parked(&cpu))++parked_ticks;
        pm.now+=1000;
    }
    assert(r2==A733_CPU_CLOCK_COMPLETE && parked_ticks==1 && cpu.parked_max_us>=300 && first(1)==cm.count);
    printf("BUDGET slow_lock parked_ticks=%u model_parked_us=%llu\n",parked_ticks,(unsigned long long)cpu.parked_max_us);
    /* A time source that stops while the cluster is parked: the burst's poll
     * bound ends it in RETAINED instead of spinning. */
    setup(0x00000496,4,35,55,30,&a2);assert(heat(50000)==A733_THERMAL_NORMAL);
    assert(a733_cpu_clock_request(&cpu,A733_CPU_BIG,2002,pm.now+120000)==A733_CPU_CLOCK_PENDING);
    for(unsigned i=0;i<200 && !a733_cpu_clock_parked(&cpu);++i) {
        for(unsigned k=0;k<4;++k)assert(pmic_model_step(&pm)!=A733_PMIC_RETAINED);
        assert(a733_cpu_clock_poll(&cpu)==A733_CPU_CLOCK_PENDING);pm.now+=50;
    }
    assert(a733_cpu_clock_parked(&cpu));cm.read_ns=0;cm.stuck_update=1;
    assert(a733_cpu_clock_burst(&cpu,200)==A733_CPU_CLOCK_RETAINED && cpu.failed);
    top_cases();
    thermal_steps();
    lifetime_cases();
    puts("PASS CPU clock: report, bins, grant records, grant and thermal-policy admission, "
         "voltage-before-frequency raise, frequency-before-voltage lowering, DSU rail share, throttle and "
         "restore, refusals, expiry before the PLL waits, retained faults, cycle timing, settle after "
         "each mux switch, read-only inspection, parked bursts, a stopped time source, the vendor lock "
         "confirmation and voltage settle, and DSU points");
    return 0;
}
