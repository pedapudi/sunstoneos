/* Device owners (apps/os/device-owner.h): the call queue and the owner-side helpers. */
#include "device-owner.h"
#include "storage.h"
#include "os.h"
#include "application.h"
#include "board.h"
#include "a733_clock_reference.h"
#include "a733_gpu_resources.h"
#include "a733_mmio.h"
#include "a733_platform_locks.h"
#include "a733_pmic.h"
#include "a733_power_domains.h"
#include "a733_pins.h"
#include "sunstone_deadline.h"
#include "os_priority_order.h"
#include <stddef.h>

#define CCU UINT32_C(0x02002000)

struct os_owner_call {
    unsigned op;
    void *arg;
    int result;
    atomic_uint done;
    TaskHandle_t waiter;
    struct os_owner *owner;
    struct os_owner_call *next;
};
static int call_done(void *c)
{return (int)atomic_load_explicit(&((struct os_owner_call *)c)->done,memory_order_acquire);}
static uint64_t add_saturating(uint64_t a,uint64_t b){return b>UINT64_MAX-a?UINT64_MAX:a+b;}
/* An init hook can create workers that run before application main and before boot.txt has
 * been read. Wait for the decision, including when there is no volume. Never wait in init. */
static TaskHandle_t owner_task(const struct os_owner *o)
{
    if(!o)return NULL;
    TaskHandle_t task=atomic_load_explicit(&o->task,memory_order_acquire);
    if(!task&&xTaskGetSchedulerState()==taskSCHEDULER_RUNNING){
        (void)os_storage_mounted();
        task=atomic_load_explicit(&o->task,memory_order_acquire);
    }
    return task;
}
int os_owner_call_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra_us)
{
    TaskHandle_t task=owner_task(o);
    if(!task)return -1;
    struct os_owner_call c={.op=op,.arg=arg,.result=-1,.waiter=xTaskGetCurrentTaskHandle(),.owner=o};
    atomic_init(&c.done,0);
    const uint64_t now=sunstone_deadline_now_us();
    uint64_t until=UINT64_MAX;
    /* A caller above the owner lends it its priority until the call returns (include/os_priority_order.h). */
    const int lent=os_owner_lend(task,o->priority);
    taskENTER_CRITICAL();
    if(atomic_load_explicit(&o->unserved,memory_order_relaxed)){taskEXIT_CRITICAL();os_owner_lend_end(lent);return -1;}
    /* This call ends within its bound after the work ahead of it, which ends by the bounds of its own calls. */
    if(o->bound_us&&extra_us!=UINT64_MAX&&o->committed_us!=UINT64_MAX)
        until=add_saturating(add_saturating(o->committed_us>now?o->committed_us:now,o->bound_us),extra_us);
    o->committed_us=until;
    if(o->tail)o->tail->next=&c;else o->head=&c;
    o->tail=&c;
    taskEXIT_CRITICAL();
    xTaskNotifyGive(task);
    /* The waiter registers before it tests the flag, and the owner sets the flag before it wakes: one of the two sees
     * the other (os_application_wait_ready). A wait runs to the time it was certified for and no longer: an owner that
     * has not finished by then hangs, and the wait that follows carries no certificate (os_application_wait_overdue). */
    while(!call_done(&c)){
        if(until==UINT64_MAX)(void)os_application_wait_ready(UINT64_MAX,call_done,&c);
        else if(sunstone_deadline_now_us()<until)(void)os_application_wait_ready(until,call_done,&c);
        else (void)os_application_wait_overdue(call_done,&c);
    }
    os_owner_lend_end(lent);
    return c.result;
}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){return os_owner_call_for(o,op,arg,0);}
static enum os_service owner_service(const struct os_owner *o){return (enum os_service)(o->quiesce.device-1u);}
int os_owner_start(struct os_owner *o)
{
    return owner_task(o)&&os_service_open(owner_service(o))>=0;
}
int os_owner_open_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra_us)
{
    if(!os_owner_start(o))return -1;
    const int r=os_owner_call_for(o,op,arg,extra_us);
    if(r==1)os_service_ready(owner_service(o));
    return r;
}
int os_owner_open(struct os_owner *o,unsigned op,void *arg){return os_owner_open_for(o,op,arg,0);}
struct os_owner_call *os_owner_take(struct os_owner *o)
{
    taskENTER_CRITICAL();
    struct os_owner_call *c=o->head;
    if(c){o->head=c->next;if(!o->head)o->tail=NULL;}
    taskEXIT_CRITICAL();
    return c;
}
unsigned os_owner_call_op(const struct os_owner_call *c){return c->op;}
void *os_owner_call_arg(const struct os_owner_call *c){return c->arg;}
void os_owner_finish(struct os_owner_call *c,int result)
{
    c->result=result;
    /* The work ahead of a later call ends with the last one: an owner with none queued has nothing committed. */
    struct os_owner *const o=c->owner;
    TaskHandle_t waiter=c->waiter;
    taskENTER_CRITICAL();
    if(!o->head)o->committed_us=0;
    /* Publishing done lets the caller reclaim c. The same lock protects its registered wait. */
    atomic_store_explicit(&c->done,1,memory_order_release);
    os_application_wake_task_locked(waiter);
    taskEXIT_CRITICAL();
}
struct os_owner_call *os_owner_next_until(struct os_owner *o,uint64_t until,int *stop)
{
    *stop=0;
    const int stopping=os_quiesce_requested(&o->quiesce);
    if(stopping&&os_quiesce_result(&o->quiesce)==OS_QUIESCE_PENDING){*stop=1;return NULL;}
    struct os_owner_call *c=os_owner_take(o);
    if(c&&!stopping)return c;
    if(c)os_owner_finish(c,-1);
    else (void)sunstone_deadline_wait_until(until);
    return NULL;
}
struct os_owner_call *os_owner_next(struct os_owner *o)
{
    for(int stop;;){
        struct os_owner_call *c=os_owner_next_until(o,OS_NO_DEADLINE_US,&stop);
        if(c||stop)return c;
    }
}
void os_owner_closed(struct os_owner *o,int result)
{
    if(result==1)os_quiesce_complete(&o->quiesce);
    else (void)os_quiesce_fault(&o->quiesce,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x906u,
        (uint32_t)result,SUNSTONE_CRUMB_HERE());
}
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail)
{
    if(os_quiesce_stopping(&o->quiesce)||os_quiesce_recorded(&o->quiesce))return;
    (void)os_quiesce_fault(&o->quiesce,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x907u,
        step<<24|(detail&0xffffffu),SUNSTONE_CRUMB_HERE());
}
void os_owner_begin(struct os_owner *o)
{
    if(sunstone_deadline_register()==1)return;
    os_quiesce_contained(&o->quiesce);
    os_owner_fault(o,0xff,0);
    struct os_owner_call *c;
    taskENTER_CRITICAL();
    atomic_store_explicit(&o->unserved,1,memory_order_relaxed);
    c=o->head;
    o->head=o->tail=NULL;
    taskEXIT_CRITICAL();
    while(c){struct os_owner_call *next=c->next;os_owner_finish(c,-1);c=next;}
    for(;;)vTaskSuspend(NULL);
}
/* A service that no application has opened, or whose owner could not start, has nothing to close, and its device is
 * not touched. */
static enum os_quiesce_result owner_quiesce_step(struct os_quiesce *q)
{
    struct os_owner *const o=(struct os_owner *)((char *)q-offsetof(struct os_owner,quiesce));
    if(atomic_load_explicit(&o->unserved,memory_order_relaxed)||!os_service_started((enum os_service)(q->device-1u)))os_quiesce_complete(q);
    else if(os_quiesce_result(q)==OS_QUIESCE_PENDING)xTaskNotifyGive(o->task);
    return os_quiesce_result(q);
}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{
    o->quiesce.owner=who;o->quiesce.order=OS_QUIESCE_DEVICES;o->quiesce.device=OS_QUIESCE_DEVICE(service);
    o->quiesce.step=owner_quiesce_step;
    return os_quiesce_register(&o->quiesce);
}

uint32_t os_owner_rd(uintptr_t a){return a733_mmio_read32_dsb_sy_both(a);}
void os_owner_wr(uintptr_t a,uint32_t v){a733_mmio_write32_dsb_sy_both(a,v);}
uint16_t os_owner_rd16(uintptr_t a){return a733_mmio_read16_dsb_sy_both(a);}
void os_owner_wr16(uintptr_t a,uint16_t v){a733_mmio_write16_dsb_sy_both(a,v);}
uint8_t os_owner_rd8(uintptr_t a){return a733_mmio_read8_dsb_sy_both(a);}
void os_owner_wr8(uintptr_t a,uint8_t v){a733_mmio_write8_dsb_sy_both(a,v);}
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
        if(ready(context))return 1;
        if(os_owner_now_us()>=until)return 0;
        (void)sunstone_deadline_wait_until(until);
    }
}
int os_owner_settle(int (*ready)(void *),void *context,uint64_t until,uint64_t step_us)
{
    while(!ready(context)){
        if(os_owner_now_us()>=until)return 0;
        os_owner_sleep_us(step_us);
    }
    return 1;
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
    if(a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,lease_now()+OS_OWNER_LOCK_US)!=1)return 0;
    const uint32_t next=(os_owner_rd(a)&~mask)|(value&mask);
    os_owner_wr(a,next);
    const int ok=(os_owner_rd(a)&mask)==(value&mask);
    a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);
    return ok;
}
int os_owner_clock(uint64_t owner_id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *token)
{
    const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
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
    if(a733_clock_release(&providers.shared.clocks,token,lease_now()+OS_OWNER_LEASE_US)!=A733_CLOCK_OK)return 0;
    *token=(struct a733_clock_token){0};
    return 1;
}
int os_owner_pins(uint64_t owner_id,const struct a733_pin_request_banked *requests,unsigned count,
    struct a733_pin_lease_banked *lease,int *retained)
{
    const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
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
    const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
    for(;;){
        const enum a733_pins_result r=a733_pins_release_banked(&providers.shared.pins,lease,1,limit);
        if(r==A733_PINS_OK)break;
        if(r!=A733_PINS_BUSY||lease_now()>=limit)return 0;
        os_owner_sleep_us(50);
    }
    *lease=(struct a733_pin_lease_banked){0};
    return 1;
}
int os_owner_pins_write(const struct a733_pin_lease_banked *lease,unsigned bank,uint32_t mask,uint32_t levels,uint64_t until)
{
    uint64_t now;
    if(a733_counter_clock_now(&providers.shared.counter,&now)!=1)return 0;
    if(now>=until)return 0;
    const uint64_t limit=until-now<OS_OWNER_LEASE_US?until:now+OS_OWNER_LEASE_US;
    for(;;){
        const enum a733_pins_result r=a733_pins_write_outputs(&providers.shared.pins,lease,bank,mask,levels,limit);
        if(r==A733_PINS_OK)return 1;
        if(r!=A733_PINS_BUSY||a733_counter_clock_now(&providers.shared.counter,&now)!=1||now>=limit)return 0;
        if(limit-now<=50)return 0;
        os_owner_sleep_us(50);
    }
}
static int pmic_retry(uint64_t deadline,uint64_t step)
{
    const uint64_t now=os_owner_now_us();
    if(now>=deadline)return 0;
    const uint64_t until=step<deadline-now?now+step:deadline;
    while(os_owner_now_us()<until)(void)sunstone_deadline_wait_until(until);
    return 1;
}
int os_owner_rail_snapshot(uint64_t owner_id,unsigned rail,const struct a733_rail_token *lease,
    uint64_t deadline,uint64_t reap_until,unsigned poll_us,struct a733_pmic_snapshot *shot,uint32_t *detail)
{
    struct a733_pmic *pmic=&providers.shared.pmic;
    struct a733_pmic_request request={0};
    enum a733_pmic_status s;
    *detail=0;
    do s=a733_pmic_submit(pmic,owner_id,lease,(enum a733_rail)rail,deadline,&request);
    while(s==A733_PMIC_BUSY&&pmic_retry(deadline,50));
    if(s!=A733_PMIC_PENDING||!request.id){*detail=0x700u|s;return 0;}
    /* There is no completion notification. Clip the backoff at the request deadline. */
    for(uint64_t step=poll_us?poll_us:100;;){
        s=a733_pmic_result(pmic,&request,shot);
        if((s!=A733_PMIC_PENDING&&s!=A733_PMIC_BUSY)||!pmic_retry(deadline,step))break;
        if(!poll_us)step*=2;
    }
    /* Expiry takes effect on the provider's next pass. Even a successful
     * read leaves a borrow until the provider confirms the reap. */
    enum a733_pmic_status r;
    do r=a733_pmic_reap(pmic,&request);
    while((r==A733_PMIC_BUSY||r==A733_PMIC_PENDING)&&pmic_retry(reap_until,50));
    if(r!=A733_PMIC_COMPLETE){*detail=0x900u|r;return -1;}
    if(s!=A733_PMIC_COMPLETE){*detail=0x800u|s;return 0;}
    return 1;
}

/* Bound the lease as for clocks. Allow one service tick beyond the power
 * owner's supply verification budget and one lease interval for cleanup. */
int os_owner_rail(uint64_t owner_id,unsigned rail,struct a733_rail_token *lease,unsigned *enabled,uint32_t *uv)
{
    if(!lease||!enabled||!uv||rail>=A733_RAIL_COUNT)return 0;
    const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
    while(!lease->id){
        const enum a733_rail_result r=a733_rail_acquire(&providers.shared.rails,owner_id,A733_RAIL_BIT(rail),0,
            OS_NO_DEADLINE_US,lease);
        if(r==A733_RAIL_READY||r==A733_RAIL_PENDING)break;
        *lease=(struct a733_rail_token){0};
        if(r!=A733_RAIL_BUSY||lease_now()>=limit)return 0;
        os_owner_sleep_us(50);
    }
    for(;;){
        const enum a733_rail_result r=a733_rail_poll(&providers.shared.rails,lease);
        if(r==A733_RAIL_READY)break;
        if((r!=A733_RAIL_BUSY&&r!=A733_RAIL_PENDING)||lease_now()>=limit)return 0;
        os_owner_sleep_us(50);
    }
    const uint64_t deadline=lease_now()+A733_POWER_SUPPLY_BUDGET_US+providers.domains.config.tick_us;
    struct a733_pmic_snapshot shot={0};
    uint32_t detail;
    if(os_owner_rail_snapshot(owner_id,rail,lease,deadline,deadline+OS_OWNER_LEASE_US,0,&shot,&detail)!=1||
       shot.rail!=(enum a733_rail)rail||!shot.decoded)return 0;
    *enabled=shot.enabled;*uv=shot.programmed_uv;
    return 1;
}
int os_owner_rail_release(struct a733_rail_token *lease)
{
    if(!lease||!lease->id)return 1;
    const uint64_t limit=lease_now()+OS_OWNER_LEASE_US;
    for(;;){
        const enum a733_rail_result r=a733_rail_release(&providers.shared.rails,lease,OS_NO_DEADLINE_US);
        if(r==A733_RAIL_READY){*lease=(struct a733_rail_token){0};return 1;}
        if((r!=A733_RAIL_BUSY&&r!=A733_RAIL_PENDING)||lease_now()>=limit)return 0;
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

/* Power domains (device-owner.h): the G2D service's order (apps/os/g2d.c), with each wait on the owner's notification,
 * which the power-domain owner gives through the row's wake and the stop gives through the quiesce step. */
void os_owner_domain_wake(void *context)
{
    const struct os_owner *o=context;
    TaskHandle_t task=o?atomic_load_explicit(&o->task,memory_order_acquire):NULL;
    if(task)xTaskNotifyGive(task);
}
/* A wait ends too when the owner's stop has been requested: the call then fails and the stop closes the device. */
static int owner_stopping(const struct os_owner_domain *d){return d->owner&&os_quiesce_requested(&d->owner->quiesce);}
static int supply_ended(void *context)
{
    return (a733_power_authority_load(&providers.shared.rails.authority)&
        (A733_POWER_SUPPLY_DONE|A733_POWER_DCDC2_VERIFIED))!=0||owner_stopping(context);
}
static int row_answered(void *context)
{
    const struct os_owner_domain *d=context;
    return a733_power_domain_state(&d->row)!=A733_POWER_ROW_PENDING||owner_stopping(d);
}
/* The power service's clock, in which the owner's records time the verification and the row. */
static uint64_t power_now_us(void)
{
    uint64_t t=0;
    return a733_pmic_now(&providers.shared.pmic,&t)==1?t:0;
}
int os_owner_domain_register(struct os_owner_domain *d,const struct os_owner *o,unsigned domain,uint64_t owner_id)
{
    if(!d||!o||!a733_power_domain_row_init(&d->row,&providers.domains,domain,owner_id,&d->rail))return 0;
    d->row.wake=os_owner_domain_wake;
    d->row.wake_context=(void *)o;
    d->owner=o;
    return 1;
}
/* The rail and PCK registries refuse with BUSY while another owner's change is in progress; their changes take
 * microseconds, so the same 50 ms as os_owner_clock bounds the retries. */
int os_owner_domain_rail(struct os_owner_domain *d,uint32_t *detail)
{
    *detail=0;
    const uint64_t retry_until=os_owner_now_us()+OS_OWNER_LEASE_US;
    while(!d->rail.id){
        const enum a733_rail_result r=a733_rail_acquire(&providers.shared.rails,d->row.owner,
            A733_RAIL_BIT(A733_RAIL_DCDC2),0,OS_NO_DEADLINE_US,&d->rail);
        if(r==A733_RAIL_READY||r==A733_RAIL_PENDING)break;
        if(r!=A733_RAIL_BUSY||os_owner_now_us()>=retry_until){*detail=1u<<24|r;return 0;}
        os_owner_sleep_us(50);
    }
    for(;;){
        const enum a733_rail_result r=a733_rail_poll(&providers.shared.rails,&d->rail);
        if(r==A733_RAIL_READY)break;
        if((r!=A733_RAIL_BUSY&&r!=A733_RAIL_PENDING)||os_owner_now_us()>=retry_until){*detail=1u<<24|r;return 0;}
        os_owner_sleep_us(50);
    }
    return 1;
}
int os_owner_domain_pck(struct os_owner_domain *d,unsigned pck_client,uint32_t *detail)
{
    *detail=0;
    const uint64_t retry_until=os_owner_now_us()+OS_OWNER_LEASE_US;
    while(!d->pck_token){
        struct a733_gpu_power_resources ready={0};
        const enum a733_gpu_resource_result r=a733_gpu_resources_acquire(&providers.shared.gpu,pck_client,
            A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,OS_NO_DEADLINE_US,&d->pck_token,&ready);
        if(r==A733_GPU_RESOURCE_OK)break;
        d->pck_token=0;
        if(r!=A733_GPU_RESOURCE_BUSY||os_owner_now_us()>=retry_until){*detail=2u<<24|r;return 0;}
        os_owner_sleep_us(50);
    }
    return 1;
}
int os_owner_domain_hold(struct os_owner_domain *d,unsigned pck_client,uint64_t limit,uint32_t *detail)
{
    if(!os_owner_domain_rail(d,detail)||!os_owner_domain_pck(d,pck_client,detail))return 0;
    /* The owner verifies DCDC2 once per boot and wakes every row when it publishes the result, within the bound the
     * owner's header derives (a733_power_supply_deadline), which the caller's limit clips. */
    (void)os_owner_wait(supply_ended,d,
        a733_power_supply_deadline(&providers.domains,limit));
    const unsigned w=a733_power_authority_load(&providers.shared.rails.authority);
    if(!(w&A733_POWER_DCDC2_VERIFIED)){*detail=3u<<24|w;return 0;}
    if(!d->verified_us)d->verified_us=power_now_us();
    return 1;
}
int os_owner_domain_on(struct os_owner_domain *d,unsigned pck_client,uint64_t limit,uint32_t *detail)
{
    *detail=0;
    if(a733_power_domain_state(&d->row)==A733_POWER_ROW_ON)return 1;
    if(!os_owner_domain_hold(d,pck_client,limit,detail))return 0;
    d->request_us=power_now_us();
    if(!a733_power_domain_request(&d->row,1)){*detail=4u<<24;return 0;}
    (void)os_owner_wait(row_answered,d,
        a733_power_row_deadline(&providers.domains,os_owner_now_us(),limit));
    const enum a733_power_row_state s=a733_power_domain_state(&d->row);
    /* The words the power service's admission reads: the domain's PCK policy and status (bits 3:0 must agree at 0 or
     * 8), the PPU clock gate (R_CCU 0x1ac bit 0) and the authority word's domain-fault and transfer bits. */
    if(s!=A733_POWER_ROW_ON){
        const uintptr_t pck=A733_POWER_PCK_DOMAIN(d->row.domain);
        *detail=5u<<24|(os_owner_rd(pck+8)&255u)<<16|(os_owner_rd(pck)&255u)<<8|(os_owner_rd(UINT32_C(0x070101ac))&1u)<<3|s;
        return 0;
    }
    d->on_us=power_now_us();
    return 1;
}
