#include "a733_counter_clock.h"
#include "a733_counter_time.h"
#include <stddef.h>

#ifdef SUNSTONE_COUNTER_MODEL
/* Host model: exception level, core and counter reads. */
extern uint64_t a733_counter_model_level(void);
extern uint64_t a733_counter_model_core(void);
extern uint64_t a733_counter_model_ticks(void);
static uint64_t level(void){return a733_counter_model_level();}
static unsigned core(void){return (unsigned)a733_counter_model_core()%A733_COUNTER_CLOCK_CORES;}
static uint64_t ticks_now(void){return a733_counter_model_ticks();}
#else
static uint64_t level(void){uint64_t v;__asm__ volatile("mrs %0, CurrentEL" : "=r"(v));return v;}
/* A733 numbers its cores in MPIDR Aff1. Another value only shares a history line; it stays correct. */
static unsigned core(void){uint64_t v;__asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));return (unsigned)(v>>8)%A733_COUNTER_CLOCK_CORES;}
/* The ISB keeps the read from executing before earlier instructions; the dependent load keeps later loads and stores
 * after it (Linux __arch_counter_get_cntpct and arch_counter_enforce_ordering, arch/arm64/include/asm/arch_timer.h). */
static uint64_t ticks_now(void)
{
    uint64_t v,scratch;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(v) :: "memory");
    __asm__ volatile("eor %0, %1, %1\n add %0, sp, %0\n ldr xzr, [%0]" : "=&r"(scratch) : "r"(v) : "memory");
    return v;
}
#endif

int a733_counter_clock_init(struct a733_counter_clock *c,uint32_t expected)
{
    if (!c || c->initialized || !expected || level()!=4 || a733_counter_time_ready()!=expected) return 0;
    const uint64_t ticks=ticks_now();
    atomic_init(&c->failed,0);
    for (unsigned i=0;i<A733_COUNTER_CLOCK_CORES;++i) atomic_init(&c->history[i].ticks,ticks);
    c->frequency=expected;c->initialized=1;return 1;
}
int a733_counter_clock_now(void *cookie,uint64_t *out)
{
    struct a733_counter_clock *c=cookie;
    if (!c || !c->initialized || !out || atomic_load_explicit(&c->failed,memory_order_acquire)) return 0;
    /* The history only rises. Each sample is taken after the history it is compared with was loaded, so a sample
     * below it is a backward step of the counter. A caller interrupted between its sample and its swap, by a task
     * on the same core that raised the history, fails the swap, loads the history again and samples again. A task
     * moved to another core between its load and its swap may use the first core's line; that shares the line
     * once and stays correct, as readings by different cores are ordered. */
    _Atomic uint64_t *const history=&c->history[core()].ticks;
    uint64_t last=atomic_load_explicit(history,memory_order_relaxed),ticks;
    for(;;) {
        ticks=ticks_now();
        if(ticks<last){atomic_store_explicit(&c->failed,1,memory_order_release);return 0;}
        if(ticks==last||atomic_compare_exchange_weak_explicit(history,&last,ticks,memory_order_relaxed,memory_order_relaxed))break;
    }
    *out=a733_counter_time_us(ticks);
    return 1;
}
