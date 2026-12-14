/* Device owners (apps/os/device-owner.h): the call queue and the owner-side helpers. */
#include "device-owner.h"
#include "os.h"
#include "application.h"
#include "../board/application.h"
#include "a733_clock_reference.h"
#include "a733_mmio.h"
#include "a733_platform_locks.h"
#include "a733_pins.h"
#include "sunstone_deadline.h"
#include "sunstone_stack_callbacks.h"

#define CCU UINT32_C(0x02002000)

struct os_owner_call {
    int (*op)(void *);
    void *arg;
    int result;
    atomic_uint done;
    TaskHandle_t waiter;
    struct os_owner_call *next;
};
static int call_done(void *c)
{return (int)atomic_load_explicit(&((struct os_owner_call *)c)->done,memory_order_acquire);}
int os_owner_call(struct os_owner *o,int (*op)(void *),void *arg)
{
    if(!o||!o->task||!op)return -1;
    struct os_owner_call c={.op=op,.arg=arg,.result=-1,.waiter=xTaskGetCurrentTaskHandle()};
    atomic_init(&c.done,0);
    taskENTER_CRITICAL();
    if(o->tail)o->tail->next=&c;else o->head=&c;
    o->tail=&c;
    taskEXIT_CRITICAL();
    xTaskNotifyGive(o->task);
    /* The waiter registers before it tests the flag, and the owner sets the flag before it wakes: one of the two sees
     * the other (os_application_wait_ready). */
    while(!call_done(&c))(void)os_application_wait_ready(UINT64_MAX,call_done,&c);
    return c.result;
}
int os_owner_serve_one(struct os_owner *o)
{
    taskENTER_CRITICAL();
    struct os_owner_call *c=o->head;
    if(c){o->head=c->next;if(!o->head)o->tail=NULL;}
    taskEXIT_CRITICAL();
    if(!c)return 0;
    c->result=SS_STACK_CALL(os_owner.op,c->op)(c->arg);
    /* The call lives on the waiter's stack: nothing of it is touched after done. */
    TaskHandle_t waiter=c->waiter;
    atomic_store_explicit(&c->done,1,memory_order_release);
    os_application_wake_task(waiter);
    return 1;
}
_Noreturn void os_owner_serve(struct os_owner *o)
{
    for(;;)if(!os_owner_serve_one(o))(void)sunstone_deadline_wait_until(OS_NO_DEADLINE_US);
}

uint32_t os_owner_rd(uintptr_t a){return a733_mmio_read32_dsb_sy_both(a);}
void os_owner_wr(uintptr_t a,uint32_t v){a733_mmio_write32_dsb_sy_both(a,v);}
uint16_t os_owner_rd16(uintptr_t a){return a733_mmio_read16_dsb_sy_both(a);}
void os_owner_wr16(uintptr_t a,uint16_t v){a733_mmio_write16_dsb_sy_both(a,v);}
static uint64_t lease_now(void)
{
    uint64_t t=0;
    return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;
}
uint64_t os_owner_now_us(void){return sunstone_deadline_now_us();}
void os_owner_sleep_us(uint64_t us)
{
    const uint64_t until=os_owner_now_us()+us;
    while(os_owner_now_us()<until)(void)sunstone_deadline_wait_until(until);
}
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{
    for(;;){
        if(SS_STACK_CALL(os_owner.ready,ready)(context))return 1;
        if(os_owner_now_us()>=until)return 0;
        (void)sunstone_deadline_wait_until(until);
    }
}
void os_owner_notify_from_isr(const struct os_owner *o)
{
    BaseType_t woken=pdFALSE;
    if(o->task)vTaskNotifyGiveFromISR(o->task,&woken);
    portYIELD_FROM_ISR(woken);
}
/* The register lock is held across one read-modify-write; other holders do the same, so a few milliseconds of
 * lease time bound the wait by far. */
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    if(a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,lease_now()+10000)!=1)return 0;
    const uint32_t next=(os_owner_rd(a)&~mask)|(value&mask);
    os_owner_wr(a,next);
    const int ok=(os_owner_rd(a)&mask)==(value&mask);
    a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);
    return ok;
}
int os_owner_clock(uint64_t owner_id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *token)
{
    const uint64_t limit=lease_now()+50000;
    for(;;){
        const enum a733_clock_result r=a733_clock_acquire(&providers.shared.clocks,owner_id,shared,exclusive,limit,token);
        if(r!=A733_CLOCK_BUSY)return r==A733_CLOCK_OK;
        if(lease_now()>=limit)return 0;
        os_owner_sleep_us(50);
    }
}
int os_owner_clock_release(struct a733_clock_token *token)
{
    if(!token->id)return 1;
    if(a733_clock_release(&providers.shared.clocks,token,lease_now()+50000)!=A733_CLOCK_OK)return 0;
    *token=(struct a733_clock_token){0};
    return 1;
}
int os_owner_pins(uint64_t owner_id,const struct a733_pin_request_banked *requests,unsigned count,
    struct a733_pin_lease_banked *lease,int *retained)
{
    const uint64_t limit=lease_now()+50000;
    *retained=0;
    for(;;){
        const enum a733_pins_result r=a733_pins_acquire_banked(&providers.shared.pins,owner_id,requests,count,lease,limit);
        if(r==A733_PINS_OK)return 1;
        /* RECOVERY means a pad write may have happened: the manager keeps the lease. */
        if(r==A733_PINS_RECOVERY){*retained=1;return 0;}
        if(r!=A733_PINS_BUSY||lease_now()>=limit)return 0;
        os_owner_sleep_us(50);
    }
}
int os_owner_pins_release(struct a733_pin_lease_banked *lease)
{
    if(!lease->id)return 1;
    if(a733_pins_release_banked(&providers.shared.pins,lease,1,lease_now()+50000)!=A733_PINS_OK)return 0;
    *lease=(struct a733_pin_lease_banked){0};
    return 1;
}
int os_owner_pins_write(const struct a733_pin_lease_banked *lease,unsigned bank,uint32_t mask,uint32_t levels)
{
    const uint64_t limit=lease_now()+50000;
    for(;;){
        const enum a733_pins_result r=a733_pins_write_outputs(&providers.shared.pins,lease,bank,mask,levels,limit);
        if(r==A733_PINS_OK)return 1;
        if(r!=A733_PINS_BUSY||lease_now()>=limit)return 0;
        os_owner_sleep_us(50);
    }
}
uint32_t os_owner_apb1_hz(a733_clock_mask_t *shared)
{
    const uint32_t v=os_owner_rd(CCU+0x518),xo=os_owner_rd(0x07090160),ref=os_owner_rd(CCU);
    const uint32_t divider=(v&31)+1;
    *shared=A733_CLOCK_FABRIC|A733_CLOCK_OSC|A733_CLOCK_REF;
    if((v&~UINT32_C(0x0700001f))||!a733_clock_ref24_valid(xo,ref))return 0;
    if(v>>24==0)return 24000000u/divider;
    if(v>>24==3&&a733_clock_peri0_valid(os_owner_rd(CCU+0xa0))){*shared|=A733_CLOCK_PERI0;return 600000000u/divider;}
    return 0;
}
int os_owner_gic_enable(const struct gicv3_spi *g)
{
    /* The distributor confirms an enable within a few register-write propagation times (RWP). */
    for(unsigned tries=0;tries<100;++tries){
        const int r=gicv3_spi_rearm(g);
        if(r)return r>0;
        os_owner_sleep_us(10);
    }
    return 0;
}
int os_owner_gic_disable(const struct gicv3_spi *g)
{
    if(gicv3_spi_mask(g)!=1)return 0;
    for(unsigned tries=0;tries<100;++tries){
        const int r=gicv3_spi_masked(g);
        if(r)return r>0;
        os_owner_sleep_us(10);
    }
    return 0;
}
