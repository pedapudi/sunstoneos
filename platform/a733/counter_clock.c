#include "a733_counter_clock.h"
#include "a733_counter_time.h"
#include <stddef.h>

#ifdef SUNSTONE_COUNTER_MODEL
/* Host model: exception level and counter reads. */
extern uint64_t a733_counter_model_level(void);
extern uint64_t a733_counter_model_ticks(void);
static uint64_t level(void){return a733_counter_model_level();}
static uint64_t ticks_now(void){return a733_counter_model_ticks();}
#else
static uint64_t level(void){uint64_t v;__asm__ volatile("mrs %0, CurrentEL" : "=r"(v));return v;}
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
    c->frequency=expected;c->initialized=1;return 1;
}
int a733_counter_clock_now(void *cookie,uint64_t *out)
{
    const struct a733_counter_clock *c=cookie;
    if (!c || !c->initialized || !out) return 0;
    *out=a733_counter_time_us(ticks_now());
    return 1;
}
