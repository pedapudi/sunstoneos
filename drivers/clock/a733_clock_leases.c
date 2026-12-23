#include "a733_clock_leases.h"
#include "a733_range.h"
#include <stddef.h>

/* Masks and tokens are private metadata under the 32-bit table lock.
 * Wider masks require rebuilding every consumer; no 128-bit atomic is used. */
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"registry fault publication must be lock-free");
_Static_assert(sizeof(atomic_uint)==sizeof(uint32_t),"32-bit atomic required");
_Static_assert(_Alignof(atomic_uint)==_Alignof(uint32_t),"32-bit atomic alignment required");
_Static_assert(sizeof(a733_clock_mask_t)==16 && _Alignof(a733_clock_mask_t)==16,"128-bit mask ABI");
_Static_assert(sizeof(struct a733_clock_token)==48 && _Alignof(struct a733_clock_token)==16,"private token ABI");
#define OFFSET(type,field,value) _Static_assert(offsetof(struct type,field)==value,"private ABI offset: " #field)
OFFSET(a733_clock_token,id,0); OFFSET(a733_clock_token,owner,8);
OFFSET(a733_clock_token,shared,16); OFFSET(a733_clock_token,exclusive,32);
#undef OFFSET
_Static_assert(sizeof(struct a733_clock_holder)==64,"one holder per cache line");

static a733_clock_mask_t parents(a733_clock_mask_t mask)
{
    a733_clock_mask_t p=0;
    if(mask&A733_CLOCK_LRADC)p|=A733_CLOCK_FABRIC|A733_CLOCK_RTC32K;
    if(mask&A733_CLOCK_GPADC)p|=A733_CLOCK_GPADC24M|A733_CLOCK_FABRIC;
    if(mask&A733_CLOCK_PWM0)p|=A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC;
    if(mask&(A733_CLOCK_TWI11|A733_CLOCK_TWI9|A733_CLOCK_HEADER_TWIS))p|=A733_CLOCK_FABRIC;
    if(mask&(A733_CLOCK_USB0|A733_CLOCK_USB1))p|=A733_CLOCK_USB01_REF;
    if(mask&A733_CLOCK_MAIN_UARTS)p|=A733_CLOCK_APB_UART;
    if(mask&(A733_CLOCK_S_UARTS|A733_CLOCK_S_TWI0|A733_CLOCK_S_TWI1|A733_CLOCK_S_TWI2))p|=A733_CLOCK_APBS1;
    if(mask&A733_CLOCK_THS)p|=A733_CLOCK_GPADC24M;
    if(mask&A733_CLOCK_VO0)p|=A733_CLOCK_DISPLL1;
    if((mask|p)&(A733_CLOCK_DISPLL1|A733_CLOCK_CPU_L|A733_CLOCK_CPU_B|A733_CLOCK_CPU_DSU))p|=A733_CLOCK_OSC;
    if(mask&(A733_CLOCK_AUDIO2|A733_CLOCK_AUDIO5))p|=A733_CLOCK_AUDIO1;
    if((mask|p)&(A733_CLOCK_AUDIO0|A733_CLOCK_AUDIO1|A733_CLOCK_PERI0|A733_CLOCK_PLL_NPU|
        A733_CLOCK_PLL_VIDEO0|A733_CLOCK_PLL_DE|A733_CLOCK_PLL_VE0|A733_CLOCK_PLL_VE1|
        A733_CLOCK_GPADC24M|A733_CLOCK_APB_UART|A733_CLOCK_APBS1|A733_CLOCK_APBS0|A733_CLOCK_USB01_REF))p|=A733_CLOCK_REF;
    if((mask|p)&A733_CLOCK_REF)p|=A733_CLOCK_OSC;
    return p;
}
/* The table lock. Its holder keeps its core's interrupts masked from taking the lock to dropping it, so no task or
 * handler preempts it: every section runs to its end, and a caller on another core waits only for the sections ahead
 * of it. A section is one slot compare or one pass over the holders plus at most one `now` sample, with no call that
 * blocks. A waiter keeps its interrupts open between attempts. Contention is therefore never a result: BUSY is a lease
 * conflict or a full table. Callers run at EL1; hosted builds have no interrupts to mask. */
#if defined(__aarch64__) && !__STDC_HOSTED__
static inline uint32_t irq_mask(void)
{uint64_t saved;__asm__ volatile("mrs %0, daif\n msr daifset, #2":"=r"(saved)::"memory");return (uint32_t)saved;}
static inline void irq_restore(uint32_t saved){__asm__ volatile("msr daif, %0"::"r"((uint64_t)saved):"memory");}
static inline void relax(void){__asm__ volatile("yield");}
#else
static inline uint32_t irq_mask(void){return 0;}
static inline void irq_restore(uint32_t saved){(void)saved;}
static inline void relax(void){}
#endif
static enum a733_clock_result leave(struct a733_clock_leases *m,enum a733_clock_result r)
{
    const uint32_t saved=m->saved_irq;
    atomic_store_explicit(&m->lock,0,memory_order_release);
    irq_restore(saved);
    return r;
}
static enum a733_clock_result enter(struct a733_clock_leases *m)
{
    if(!m || !m->initialized)return A733_CLOCK_INVALID;
    for(;;){
        const uint32_t saved=irq_mask();
        if(!atomic_exchange_explicit(&m->lock,1,memory_order_acquire)){m->saved_irq=saved;break;}
        irq_restore(saved);
        while(atomic_load_explicit(&m->lock,memory_order_relaxed))relax();
    }
    if(atomic_load_explicit(&m->failed,memory_order_acquire))return leave(m,A733_CLOCK_FAULT);
    return A733_CLOCK_OK;
}
/* Latch the registry fault, and report it in the bound power-authority word. */
static enum a733_clock_result fail(struct a733_clock_leases *m)
{
    atomic_store_explicit(&m->failed,1,memory_order_release);
    if(m->authority)a733_power_authority_set(m->authority,A733_POWER_CLOCK_FAULT);
    return A733_CLOCK_FAULT;
}
static enum a733_clock_result clock_check(struct a733_clock_leases *m,uint64_t deadline)
{
    uint64_t now;
    if(m->now(m->context,&now)!=1 || !a733_monotonic_advance(now,&m->last_now))return fail(m);
    return now<deadline ? A733_CLOCK_OK : A733_CLOCK_EXPIRED;
}
static int equal(const struct a733_clock_token *a,const struct a733_clock_token *b)
{return a->id==b->id && a->owner==b->owner && a->shared==b->shared && a->exclusive==b->exclusive;}
static struct a733_clock_holder *find(struct a733_clock_leases *m,const struct a733_clock_token *t)
{
    const unsigned index=(unsigned)t->id&m->index_mask;
    if(!t->id || !t->owner || index>=m->holder_count)return NULL;
    struct a733_clock_holder *h=&m->holders[index];
    return equal(&h->token,t) ? h : NULL;
}
static uint64_t next_identifier(struct a733_clock_leases *m,unsigned slot)
{
    if(!m->next_generation || m->next_generation>(UINT64_MAX>>m->index_bits))return 0;
    return m->next_generation<<m->index_bits|slot;
}
int a733_clock_leases_init(struct a733_clock_leases *m,int (*now)(void *,uint64_t *),void *ctx,
    struct a733_clock_holder *holders,unsigned count)
{
    size_t bytes;
    if(!m || m->initialized || !now || !count || !holders ||
        ((uintptr_t)holders%_Alignof(struct a733_clock_holder)) ||
        __builtin_mul_overflow(sizeof(*holders),count,&bytes) ||
        !a733_ranges_disjoint(m,sizeof(*m),holders,bytes))return 0;
    const unsigned bits=count>1 ? 32u-(unsigned)__builtin_clz(count-1) : 0u;
    *m=(struct a733_clock_leases){.next_generation=1,.now=now,.context=ctx,.initialized=1,
        .holders=holders,.holder_count=count,.index_bits=bits,
        .index_mask=(unsigned)((UINT64_C(1)<<bits)-1)};
    for(unsigned i=0;i<count;++i)
        holders[i]=(struct a733_clock_holder){.token.owner=(uint64_t)i+1};
    atomic_init(&m->lock,0);atomic_init(&m->failed,0);atomic_init(&m->no_temperature,0);return 1;
}
enum a733_clock_result a733_clock_acquire(struct a733_clock_leases *m,uint64_t owner,
    a733_clock_mask_t shared,a733_clock_mask_t exclusive,uint64_t deadline,struct a733_clock_token *out)
{
    const a733_clock_mask_t local=A733_CLOCK_LOCALS|A733_CLOCK_DMA0|A733_CLOCK_NPU|
        A733_CLOCK_MEDIA_LOCALS|A733_CLOCK_THS|A733_CLOCK_MAIN_UARTS|
        A733_CLOCK_S_UARTS|A733_CLOCK_SPIS|A733_CLOCK_CE|A733_CLOCK_USB0|A733_CLOCK_USB1|
        A733_CLOCK_SDC1|A733_CLOCK_RADIO_MODULE|A733_CLOCK_S_TWI0|
        A733_CLOCK_SDC0|A733_CLOCK_SDC2|A733_CLOCK_SDC3|A733_CLOCK_PCIE0|A733_CLOCK_COMB1|A733_CLOCK_COMB0|
        A733_CLOCK_TWI11|A733_CLOCK_TWI9|A733_CLOCK_S_TWI1|A733_CLOCK_HEADER_TWIS|A733_CLOCK_S_TWI2|A733_CLOCK_USB2|A733_CLOCK_PWM0|A733_CLOCK_GPADC|A733_CLOCK_LRADC;
    if(!owner || !(shared|exclusive) || ((shared|exclusive)&~A733_CLOCK_ALL) ||
        (shared&exclusive) || (shared&local) ||
        !a733_clock_storage_disjoint(m,out,sizeof(*out)))return A733_CLOCK_INVALID;
    shared|=parents(shared|exclusive);shared&=~exclusive;
    enum a733_clock_result r=enter(m);if(r!=A733_CLOCK_OK)return r;
    const unsigned slot=m->free_slot;
    if(slot==m->holder_count)return leave(m,A733_CLOCK_BUSY);
    for(unsigned i=0;i<m->holder_count;++i) {
        const struct a733_clock_token *t=&m->holders[i].token;
        if(!t->id)continue;
        if((exclusive&(t->shared|t->exclusive)) || (shared&t->exclusive))return leave(m,A733_CLOCK_BUSY);
    }
    const uint64_t id=next_identifier(m,slot);
    if(!id)return leave(m,A733_CLOCK_EXHAUSTED);
    r=clock_check(m,deadline);if(r!=A733_CLOCK_OK)return leave(m,r);
    struct a733_clock_token t={id,owner,shared,exclusive};
    struct a733_clock_holder *h=&m->holders[slot];
    m->free_slot=(unsigned)h->token.owner;
    ++m->next_generation;h->token=t;*out=t;return leave(m,A733_CLOCK_OK);
}
enum a733_clock_result a733_clock_release(struct a733_clock_leases *m,
    const struct a733_clock_token *token,uint64_t deadline)
{
    if(!a733_clock_storage_disjoint(m,token,sizeof(*token)))return A733_CLOCK_INVALID;
    enum a733_clock_result r=enter(m);if(r!=A733_CLOCK_OK)return r;
    struct a733_clock_holder *h=find(m,token);
    if(!h)return leave(m,A733_CLOCK_INVALID);
    r=clock_check(m,deadline);if(r!=A733_CLOCK_OK)return leave(m,r);
    h->token=(struct a733_clock_token){.owner=m->free_slot};
    m->free_slot=(unsigned)(h-m->holders);
    return leave(m,A733_CLOCK_OK);
}
enum a733_clock_result a733_clock_publish_audio(struct a733_clock_leases *m,
    const struct a733_clock_token *token,a733_clock_mask_t output,uint64_t deadline,struct a733_clock_token *out)
{
    if(!output || (output & ~(A733_CLOCK_AUDIO0|A733_CLOCK_AUDIO5)))return A733_CLOCK_INVALID;
    if(!a733_clock_storage_disjoint(m,token,sizeof(*token)) ||
        !a733_clock_storage_disjoint(m,out,sizeof(*out)) || !a733_ranges_disjoint(token,sizeof(*token),out,sizeof(*out)))
        return A733_CLOCK_INVALID;
    enum a733_clock_result r=enter(m);if(r!=A733_CLOCK_OK)return r;
    struct a733_clock_holder *h=find(m,token);
    if(!h || token->exclusive!=A733_CLOCK_AUDIO_CHANGE ||
        token->shared!=(A733_CLOCK_REF|A733_CLOCK_OSC))return leave(m,A733_CLOCK_INVALID);
    const uint64_t id=next_identifier(m,(unsigned)(h-m->holders));
    if(!id)return leave(m,A733_CLOCK_EXHAUSTED);
    r=clock_check(m,deadline);if(r!=A733_CLOCK_OK)return leave(m,r);
    struct a733_clock_token t={id,token->owner,parents(output)|output,0};
    ++m->next_generation;h->token=t;
    *out=t;return leave(m,A733_CLOCK_OK);
}
enum a733_clock_result a733_clock_reclaim_audio(struct a733_clock_leases *m,
    const struct a733_clock_token *token,uint64_t deadline,struct a733_clock_token *out)
{
    if(!a733_clock_storage_disjoint(m,token,sizeof(*token)) ||
       !a733_clock_storage_disjoint(m,out,sizeof(*out)) ||
       !a733_ranges_disjoint(token,sizeof(*token),out,sizeof(*out)))return A733_CLOCK_INVALID;
    const struct a733_clock_token old=*token;
    enum a733_clock_result r=enter(m);if(r!=A733_CLOCK_OK)return r;
    struct a733_clock_holder *h=find(m,&old);
    const a733_clock_mask_t outputs=old.shared&(A733_CLOCK_AUDIO0|A733_CLOCK_AUDIO5);
    if(!h || old.exclusive || !outputs || old.shared!=(parents(outputs)|outputs))return leave(m,A733_CLOCK_INVALID);
    const a733_clock_mask_t shared=A733_CLOCK_REF|A733_CLOCK_OSC;
    for(unsigned i=0;i<m->holder_count;++i){
        const struct a733_clock_token *t=&m->holders[i].token;
        if(t==&h->token || !t->id)continue;
        if((A733_CLOCK_AUDIO_CHANGE&(t->shared|t->exclusive)) ||
           (shared&t->exclusive))return leave(m,A733_CLOCK_BUSY);
    }
    const uint64_t id=next_identifier(m,(unsigned)(h-m->holders));
    if(!id)return leave(m,A733_CLOCK_EXHAUSTED);
    r=clock_check(m,deadline);if(r!=A733_CLOCK_OK)return leave(m,r);
    struct a733_clock_token next={id,old.owner,shared,A733_CLOCK_AUDIO_CHANGE};
    ++m->next_generation;h->token=next;
    *out=next;return leave(m,A733_CLOCK_OK);
}
enum a733_clock_result a733_clock_publish_stable(struct a733_clock_leases *m,
    const struct a733_clock_token *token,a733_clock_mask_t stable,uint64_t deadline,struct a733_clock_token *out)
{
    const a733_clock_mask_t supported=A733_CLOCK_PLL_NPU|A733_CLOCK_DISPLL1|A733_CLOCK_USB01_REF|A733_CLOCK_GPADC24M;
    if(!stable || (stable&~supported) || !a733_clock_storage_disjoint(m,token,sizeof(*token)) ||
        !a733_clock_storage_disjoint(m,out,sizeof(*out)) || !a733_ranges_disjoint(token,sizeof(*token),out,sizeof(*out)))
        return A733_CLOCK_INVALID;
    /* Snapshot before any callback; no caller bytes are consulted at commit. */
    const struct a733_clock_token old=*token;
    enum a733_clock_result r=enter(m);if(r!=A733_CLOCK_OK)return r;
    struct a733_clock_holder *h=find(m,&old);
    if(!h || (old.exclusive&stable)!=stable)return leave(m,A733_CLOCK_INVALID);
    const uint64_t id=next_identifier(m,(unsigned)(h-m->holders));
    if(!id)return leave(m,A733_CLOCK_EXHAUSTED);
    r=clock_check(m,deadline);if(r!=A733_CLOCK_OK)return leave(m,r);
    struct a733_clock_token next=old;
    next.id=id;next.shared|=stable;next.exclusive&=~stable;
    /* No fallible callback or additional refusal after the atomic commit. */
    ++m->next_generation;h->token=next;
    *out=next;return leave(m,A733_CLOCK_OK);
}
/* The return address of the first a733_clock_retain or a733_clock_retain_token call: a diagnostic of the first fault. */
uintptr_t a733_clock_failed_by;
/* A device's fault releases exactly that device's claims: its slot is freed as in a733_clock_release, but with no
 * deadline, because a faulted holder may have none left. The registry and every other token are unaffected, and the
 * device acquires again when it restarts after resetting its block. */
__attribute__((noinline)) enum a733_clock_result a733_clock_retain_token(struct a733_clock_leases *m,const struct a733_clock_token *token)
{
    if(!a733_clock_failed_by)a733_clock_failed_by=(uintptr_t)__builtin_return_address(0);
    if(!a733_clock_storage_disjoint(m,token,sizeof(*token)))return A733_CLOCK_INVALID;
    enum a733_clock_result r=enter(m);if(r!=A733_CLOCK_OK)return r;
    struct a733_clock_holder *h=find(m,token);
    if(!h)return leave(m,A733_CLOCK_INVALID);
    /* The thermal owner's fault: no temperature reading, so no clock may rise (a733_clock_rise). */
    if(h->token.exclusive&A733_CLOCK_THS)atomic_store_explicit(&m->no_temperature,1,memory_order_release);
    h->token=(struct a733_clock_token){.owner=m->free_slot};
    m->free_slot=(unsigned)(h-m->holders);
    return leave(m,A733_CLOCK_OK);
}
__attribute__((noinline)) enum a733_clock_result a733_clock_retain(struct a733_clock_leases *m,const struct a733_clock_token *token)
{return a733_clock_retain_token(m,token);}

/* Status writes nothing, so a token stored inside the registry cannot change
 * its result; only a NULL token is refused. */
enum a733_clock_result a733_clock_token_status(struct a733_clock_leases *m,const struct a733_clock_token *token)
{
    if(!token)return A733_CLOCK_INVALID;
    enum a733_clock_result r=enter(m);if(r!=A733_CLOCK_OK)return r;
    struct a733_clock_holder *h=find(m,token);
    return leave(m,!h ? A733_CLOCK_INVALID : A733_CLOCK_OK);
}
