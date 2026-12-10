#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_deadline.h"
#include "a733_counter_time.h"
/* now_us and the counter values of deadlines use the OS's one conversion (include/a733_counter_time.h). */
uint64_t sunstone_deadline_now_us(void)
{
    uint64_t count;__asm__ volatile("isb\n mrs %0,cntpct_el0":"=r"(count)::"memory");
    return a733_counter_time_us(count);
}
/* The first counter value at which now_us reaches until. */
uint64_t sunstone_deadline_counter(uint64_t until)
{
    const uint64_t ticks = a733_counter_time_ticks(until);
    return ticks == UINT64_MAX ? 0 : ticks;
}
void sunstone_deadline_kick(void)
{
#ifdef SUNSTONE_DEADLINE_SINGLE_CORE
    /* The common wait publishes with the timer's API priority masked. This
     * backend is for EL1 tasks; only the SMP backend must cross from EL0. */
    sunstone_deadline_rearm();
#else
    vInterruptCore(0,0);
#endif
}
void sunstone_deadline_program(uint64_t until)
{
    if(!until){__asm__ volatile("msr cntv_ctl_el0,xzr\n isb":::"memory");return;}
    uint64_t ticks=a733_counter_time_ticks(until),enable=1;
    __asm__ volatile("msr cntv_cval_el0,%0\n msr cntv_ctl_el0,%1\n isb"
        ::"r"(ticks),"r"(enable):"memory");
}
