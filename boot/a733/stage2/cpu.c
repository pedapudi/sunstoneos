/* Fixed cold-card CPU owner. Protocol/source pins: cpu-sources.json and
 * docs/designs/cold-cpu-static-off.md. No CORE_RESET or power-rail writes. */
#include <stdint.h>
#include "marks.h"
#include "a733_storage_digest.h"

int a733_stage2_entry_state(void);
int a733_stage2_time_valid(void);
int a733_stage2_cpu_cache_owned(void);
int a733_stage2_cpu_retained(void);
int a733_stage2_hashing(int on);

/* The core's state while the loader copies and hashes a slot (README.md, "Hashing with the SHA-256 instructions").
 * Translation and the data cache stay off. With SCTLR_EL3.M clear every data access is Device-nGnRnE
 * whatever SCTLR_EL3.C holds, so the data cache is unusable without translation tables; C would only let instruction
 * fetches allocate in L2 and the DSU L3. With C clear they allocate in the L1 instruction cache alone, and no load or
 * store looks up L1D, L2 or L3 (Cortex-A55 TRM A6.2.3), so the instruction cache leaves no line that the image, a later
 * Device access or the SD DMA can meet once IC IALLU has run. The image's entry and the loader's entry state check
 * (admission.c) refuse SCTLR_EL3.I, so the loader turns this off after each load and before either.
 * On: invalidate and enable the instruction cache and clear CPTR_EL3.TFP, so the SHA-256 instructions do not trap at EL3;
 * the digest uses them when ID_AA64ISAR0_EL1.SHA2 is nonzero, and the return says whether it does. Off: disable and
 * invalidate the instruction cache, then put CPTR_EL3 back as it was found (TFP resets to 0 on the A55, TRM B2.27). */
int a733_stage2_hashing(int on)
{
    static uint64_t cptr;
    uint64_t v;
    if(on) {
        __asm__ volatile("mrs %0,cptr_el3":"=r"(cptr));
        __asm__ volatile("msr cptr_el3,%1\n ic iallu\n dsb sy\n isb\n mrs %0,sctlr_el3\n orr %0,%0,#0x1000\n"
                         " msr sctlr_el3,%0\n isb\n mrs %0,id_aa64isar0_el1":"=&r"(v):"r"(cptr&~UINT64_C(0x400)):"memory");
        return storage_digest_use_extensions((v>>12&15)!=0);
    }
    __asm__ volatile("mrs %0,sctlr_el3\n bic %0,%0,#0x1000\n msr sctlr_el3,%0\n isb\n ic iallu\n dsb sy\n isb\n"
                     " msr cptr_el3,%1\n isb":"=&r"(v):"r"(cptr):"memory");
    return storage_digest_use_extensions(0);
}

static unsigned attempted, where;
static uint64_t started, last;
static unsigned samples;
static uint32_t rd(uintptr_t a)
{
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t v=*(volatile const uint32_t *)a;
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}
static void wr(uintptr_t a,uint32_t v)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)a=v;
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint64_t now(void)
{
    uint64_t v;
    __asm__ volatile("isb\n mrs %0,cntpct_el0":"=r"(v)::"memory");
    return v;
}
static int bounded(void)
{
    uint64_t v=now();
    if(v<last || v-started>=UINT64_C(2400000) || ++samples>65536)return 0;
    last=v;return 1;
}
static uintptr_t ppu(unsigned core) {return 0x07052000u+(uintptr_t)core*0x1000;}
static uintptr_t control(unsigned core) {return 0x07050200u+(uintptr_t)core*4;}
static int requests_clear(unsigned core)
{return !(rd(control(core))&1) && !(rd(control(core)+0x20)&1);}
int a733_stage2_cpu_retained(void) {return attempted!=0;}

static int owned(void)
{
    uint64_t clidr,selector;
    uint32_t geometry[3];
    /* Fixed A55 L1D32KiB/L2128KiB and DSU L31MiB, each with 64-byte lines.
     * Validate all three before the first maintenance operation. */
    static const uint32_t expected[3]={0x000fe01a,0x003fe01a,0x007fe07a};
    if(attempted || !a733_stage2_entry_state() || !a733_stage2_time_valid() ||
       (rd(0x0701022c)&0x10001)!=0x10001)return 0;
    __asm__ volatile("mrs %0,clidr_el1\n mrs %1,csselr_el1":"=r"(clidr),"=r"(selector));
    where=1;
    if((clidr&0x071fffff)!=0x03000123)return 0;
    for(unsigned level=0;level<3;++level) {
        uint64_t g;
        __asm__ volatile("msr csselr_el1,%1\n isb\n mrs %0,ccsidr_el1":"=r"(g):"r"((uint64_t)level*2):"memory");
        geometry[level]=(uint32_t)g&0x0fffffff;
    }
    __asm__ volatile("msr csselr_el1,%0\n isb"::"r"(selector):"memory");
    where=2;
    for(unsigned level=0;level<3;++level)if(geometry[level]!=expected[level])return 0;
    /* All preflight reads precede the first policy write. AIDR binds the
     * architecture; IIDR binds PCK-600 (revision fields may differ). */
    for(unsigned core=1;core<8;++core) {
        uintptr_t p=ppu(core);
        where=0x10|core;
        uint32_t id=rd(p+0xfb0),policy=rd(p);
        if((rd(p+0xfc8)&0xfff00fff)!=0x0b60043b || rd(p+0xfcc)!=0x11 ||
           (id&0x101101ff)!=0x10110100 || rd(p+4) || (policy&~0x100u) ||
           rd(p+8)!=policy || !requests_clear(core))return 0;
    }
    started=last=now();samples=0;
    for(unsigned core=1;core<8;++core) {
        uintptr_t p=ppu(core);
        where=0x20|core;
        if(!bounded() || !requests_clear(core) || (rd(p)&~0x100u))return 0;
        attempted=1; /* A write may take effect even if subsequent reads fail. */
        wr(p,0);
        for(;;) {
            if(!bounded() || !requests_clear(core) || rd(p))return 0;
            uint32_t state=rd(p+8);
            if(!state)break;
            /* Dynamic acknowledgment may follow an already-started wake.
             * OFF/ON are admitted while waiting, never as completion. */
            if(state&~0x108u)return 0;
        }
        uint32_t c=rd(control(core));
        if(c&1)return 0;
        wr(control(core),c|2);
        if(rd(control(core))!=(c|2))return 0;
    }
    where=0x30;
    for(unsigned core=1;core<8;++core)
        if(!bounded() || rd(ppu(core)) || rd(ppu(core)+8) ||
           !requests_clear(core) || !(rd(control(core))&2))return 0;
    /* An in-flight wake can flush private data into L3 after boot0 cleanup.
     * With every writer now excluded, finish all levels before SD admission.
     * Loop dimensions are bounded by the preflight, not untrusted shifts. */
    __asm__ volatile("dsb sy":::"memory");
    where=0x40;
    for(unsigned level=0;level<3;++level) {
        unsigned ways=level==2?16:4,sets=level==0?128:level==1?512:1024;
        unsigned shift=level==2?28:30;
        for(unsigned way=0;way<ways;++way) {
            if(!bounded())return 0;
            for(unsigned set=0;set<sets;++set) {
                uint64_t operand=((uint64_t)way<<shift)|((uint64_t)set<<6)|(level<<1);
                __asm__ volatile("dc cisw,%0"::"r"(operand):"memory");
            }
        }
        __asm__ volatile("dsb sy":::"memory");
    }
    __asm__ volatile("dsb sy\n isb":::"memory");
    return bounded();
}
/* A refusal records where the owner stopped in the snapshot word, which SD
 * admission would otherwise fill (marks.h): 0 the entry checks, 1 CLIDR, 2 the
 * cache geometry, 0x10|core the preflight, 0x20|core the static OFF write and
 * wait, 0x30 the final recheck, 0x40 the cache clean. */
int a733_stage2_cpu_cache_owned(void)
{
    int granted=owned();
    if(!granted)a733_mark_word(A733_MARK_SNAPSHOT,UINT32_C(0x0c050000)|attempted<<8|where);
    return granted;
}
