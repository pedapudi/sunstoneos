#include "a733_pmic_native.h"
#include "sunstone_stack_callbacks.h"
#include "a733_platform_locks.h"
#include "a733_counter_clock.h"
#include "task.h"
#include "a733_range.h"
#include "a733_mmio.h"
#include "a733_task_context.h"
#if INCLUDE_xTaskGetSchedulerState != 1 || INCLUDE_xTaskGetCurrentTaskHandle != 1 || INCLUDE_xSemaphoreGetMutexHolder != 1
#error "PMIC provider requires scheduler, task and mutex-owner APIs"
#endif
static int current(void *v)
{
    struct a733_pmic_native *n=v;
    return n && n->initialized && a733_task_context_owner_el1((TaskHandle_t)n->task);
}
/* The provider checks its deadline once per bus phase.
 * Read the architectural counter directly to avoid updating the shared clock
 * history on each phase. Both paths count microseconds from counter zero
 * (counter ticks over ticks per microsecond,
 * divided by a reciprocal that a733_pmic_native_init sets before the
 * scheduler starts, so a reader on any core sees it whole), with no lock.
 * The provider faults on a value that runs backwards, and a fault latched in
 * the shared counter clock refuses the read. */
static int now(void *v,uint64_t *out)
{
    struct a733_pmic_native *n=v;const struct a733_counter_clock *c=n->locks->context;
    if(atomic_load_explicit(&c->failed,memory_order_acquire))return 0;
    uint64_t t;__asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(t) :: "memory");
    *out=a733_pmic_divide(t,&n->ticks_per_us);return 1;
}
/* The task and the kernel's mutex holder are checked once, when the bus is
 * entered. A FreeRTOS mutex changes holder only when its holder gives it, and
 * only leave() gives the I2C mutex on this task, so the holding flag stays
 * exact until then. A retain anywhere sets the retained bit, which every
 * access reads with one acquire load. */
static int enter(void *v,uint64_t deadline)
{
    struct a733_pmic_native *n=v;
    if(!current(n) || n->holding || !a733_platform_lock_enter(n->locks,A733_PLATFORM_I2C_LOCK,deadline))return 0;
    configASSERT(xSemaphoreGetMutexHolder(n->locks->mutex[A733_PLATFORM_I2C_LOCK])==(TaskHandle_t)n->task);
    n->holding=1;return 1;
}
static void leave(void *v)
{struct a733_pmic_native *n=v;n->holding=0;a733_platform_lock_leave(n->locks,A733_PLATFORM_I2C_LOCK);}
static void retain(void *v)
{struct a733_pmic_native *n=v;n->holding=0;configASSERT(a733_platform_lock_retain(n->locks,A733_PLATFORM_I2C_LOCK)==1);}
static int registers_enter(void *v,uint64_t deadline)
{
    struct a733_pmic_native *n=v;
    if(!current(n) || n->holding || n->registers ||
       !a733_platform_lock_enter(n->locks,A733_PLATFORM_REGISTER_LOCK,deadline))return 0;
    n->registers=1;return 1;
}
static void registers_leave(void *v)
{struct a733_pmic_native *n=v;n->registers=0;a733_platform_lock_leave(n->locks,A733_PLATFORM_REGISTER_LOCK);}
/* No task check per access: only a733_pmic_poll() reaches these accessors,
 * and it checks the provider task at entry and holds the provider object
 * (checks/pmic-tree.py keeps both facts). */
static int owned(struct a733_pmic_native *n)
{
    return n->holding && !(atomic_load_explicit(&n->locks->retained,memory_order_acquire)&2u);
}
/* S_TWI0 is Device-nGnRnE: its accesses reach the controller in program
 * order, a read completes before its value is used, and owned()'s acquire
 * load orders each access after the revocation check. Its reads are therefore
 * plain. DATA completes with DSB SY before the dependent
 * CNTR write starts a bus phase. CNTR also completes with DSB SY, so the
 * provider's next time read, which sets phase_at, follows the write's
 * completion. The clock, reset, GIC and pin
 * registers that admission and startup read keep DSB SY on both sides
 * (docs/designs/pmic-access.md, item 6 of section "Change"). */
static int twi(uintptr_t a){return (a&~(uintptr_t)0xfffu)==0x07083000u;}
/* Startup's opening of S_TWI0 and the fault path's closing of it (a733_pmic.c open_twi0 and contain), on the provider
 * task holding the register lock and not the I2C mutex: R_CCU's TWI bus gate/reset word may be read, and written only
 * to change S_TWI0's gate (bit 0) or reset (bit 16), every other bit, S_TWI1's and S_TWI2's among them, as read.
 * registers_enter checked the task, as enter does for owned(). The barriers are those of every other non-TWI register: DSB SY on both sides of a read, after a write. Kept out of line so
 * that the data path keeps its own single barrier (checks/power-write-order.py). */
#define TWI_BGR 0x0701019cu
__attribute__((noinline)) static int bgr_read(struct a733_pmic_native *n,uint32_t *out)
{
    if(!n->registers || n->holding)return 0;
    *out=a733_mmio_read32_dsb_sy_both(TWI_BGR);return 1;
}
__attribute__((noinline)) static int bgr_write(struct a733_pmic_native *n,uint32_t value)
{
    if(!n->registers || n->holding)return 0;
    const uint32_t old=a733_mmio_read32_dsb_sy_both(TWI_BGR);
    if(((old^value)&~0x10001u) || value==old)return 0;
    a733_mmio_write32_dsb_sy_after(TWI_BGR,value);return 1;
}
static int read32(void *v,uintptr_t a,uint32_t *out)
{
    /* Startup's read of the same word goes the I2C mutex's way, below. */
    if(out && a==TWI_BGR && !((struct a733_pmic_native *)v)->holding)return bgr_read(v,out);
    if(!out || !owned(v) || !a733_pmic_native_address(a,0))return 0;
    *out=twi(a) ? a733_mmio_read32(a) : a733_mmio_read32_dsb_sy_both(a);return 1;
}
static int write32(void *v,uintptr_t a,uint32_t value)
{
    if(a==TWI_BGR)return bgr_write(v,value);
    if(!owned(v) || !a733_pmic_native_address(a,1) || value>255 ||
       (a==0x0708300cu && value!=0x48 && value!=0x58 && value!=0x68))return 0;
    a733_mmio_write32_dsb_sy_after(a,value);
    return 1;
}
static int outside(void *v,const void *p,size_t size)
{
    struct a733_pmic_native *n=v;
    return a733_ranges_disjoint(p,size,n,sizeof(*n)) && a733_ranges_disjoint(p,size,n->locks,sizeof(*n->locks)) &&
        a733_ranges_disjoint(p,size,n->locks->context,sizeof(struct a733_counter_clock));
}
int a733_pmic_native_init(struct a733_pmic_native *n,struct a733_platform_locks *locks,void *task)
{
    if(!n || n->initialized || !locks || !locks->initialized || !task ||
       locks->now!=a733_counter_clock_now || !locks->context ||
       !a733_ranges_disjoint(n,sizeof(*n),locks,sizeof(*locks)) ||
       !a733_ranges_disjoint(n,sizeof(*n),locks->context,sizeof(struct a733_counter_clock)))return 0;
    const struct a733_counter_clock *c=locks->context;
    if(!c->initialized || !c->frequency || c->frequency%1000000u ||
       !a733_pmic_divisor_init(c->frequency/1000000u,&n->ticks_per_us))return 0;
    n->locks=locks;n->task=task;n->holding=0;n->registers=0;
    n->pmic_bus_ops=(struct a733_pmic_ops){
        .now=SS_STACK_BIND(a733_pmic_ops.now, now),
        .current=SS_STACK_BIND(a733_pmic_ops.current, current),
        .enter=SS_STACK_BIND(a733_pmic_ops.enter, enter),
        .leave=SS_STACK_BIND(a733_pmic_ops.leave, leave),
        .retain=SS_STACK_BIND(a733_pmic_ops.retain, retain),
        .read=SS_STACK_BIND(a733_pmic_ops.read, read32),
        .write=SS_STACK_BIND(a733_pmic_ops.write, write32),
        .outside=SS_STACK_BIND(a733_pmic_ops.outside, outside),
        .registers_enter=SS_STACK_BIND(a733_pmic_ops.registers_enter, registers_enter),
        .registers_leave=SS_STACK_BIND(a733_pmic_ops.registers_leave, registers_leave),
    };
    n->initialized=1;return 1;
}
