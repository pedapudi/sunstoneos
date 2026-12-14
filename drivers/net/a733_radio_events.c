#include "sunstone_stack_callbacks.h"
#include "a733_radio_events.h"
#include "sunstone_deadline.h"
#include "sunxi_smhc.h"
#include "a733_range.h"
#include "a733_gic_priority.h"
#ifndef A733_RADIO_EVENTS_MMIO_DEFINED
#include "a733_mmio.h"
static uint32_t event_read(uintptr_t address){return a733_mmio_read32_dsb_sy_both(address);}
static void event_write(uintptr_t address,uint32_t value){a733_mmio_write32_dsb_sy_both(address,value);}
static uint64_t event_route(uintptr_t address)
{uint64_t v;__asm__ volatile("dsb sy":::"memory");v=*(volatile uint64_t *)address;__asm__ volatile("dsb sy":::"memory");return v;}
#endif
#define GIC UINT32_C(0x03400000)
#define BIT194 4u
#define SDC UINT32_C(0x04021000)
/* The EL3 image table installs the SDIO route at this stored priority. */
#define SDIO_IRQ_STORED_PRIORITY 0xd8u
#if defined(portPRIORITY_SHIFT)
_Static_assert(SDIO_IRQ_STORED_PRIORITY>=A733_GIC_STORED_API_FLOOR(configMAX_API_CALL_INTERRUPT_PRIORITY<<portPRIORITY_SHIFT),
    "SDIO route priority must permit FreeRTOS FromISR calls");
#endif

int a733_radio_events_init(struct a733_radio_events *e,struct a733_radio_platform *p,TaskHandle_t owner)
{
    if(!e||e->initialized||!p||!p->initialized||!owner||p->interrupt_retire||
       !a733_ranges_disjoint(e,sizeof(*e),p,sizeof(*p))||
       /* Single-threaded construction: before the scheduler starts, or afterwards on the owner task itself. */
       (xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED&&xTaskGetCurrentTaskHandle()!=owner)||
       !sunxi_sdio_bind_events(&p->host))return 0;
    e->platform=p;e->owner=owner;e->irq=(struct gicv3_spi){GIC,194};e->masked=1;
    atomic_init(&e->pending,0);atomic_init(&e->failed,0);atomic_init(&e->interrupts,0);
    p->interrupt_retire=SS_STACK_BIND(a733_radio_platform.interrupt_retire, a733_radio_events_retire);p->interrupt_context=e;
    e->initialized=1;return 1;
}
int a733_radio_events_begin(struct a733_radio_events *e)
{
    if(!e||!e->initialized||e->owner!=xTaskGetCurrentTaskHandle()||
       SS_STACK_LOAD(a733_radio_platform_ops.current, e->platform->ops.current)(e->platform->cookie)!=1||atomic_load(&e->failed))return 0;
    if(e->started)return portGET_CORE_ID()==e->core;
    /* With the distributor's security extension enabled, the stored
     * priority reads as its Nonsecure view. */
    /* IGROUPR/IGRPMODR are RAZ from Nonsecure EL1 with DS=0. The EL3
     * route installer proves those fields; the owner checks readable state.
     * GICD_IROUTER194 is a targeted route (Interrupt_Routing_Mode 0) to the core
     * whose affinity level 1 it holds (irq_table.c, affinity), and the owner
     * runs on that core. */
    const uint64_t route=event_route(GIC+0x6610);
    const unsigned core=(unsigned)(route>>8)&255u;
    if((event_read(GIC+0xc30)&(3u<<4))||
       ((event_read(GIC+0x4c0)>>16)&255u)!=A733_GIC_NS_VIEW(SDIO_IRQ_STORED_PRIORITY)||
       (route&~(UINT64_C(255)<<8))||core!=(unsigned)portGET_CORE_ID()||
       ((event_read(GIC+0x118)|event_read(GIC+0x218)|event_read(GIC+0x318))&BIT194)){
        atomic_store(&e->failed,1);return 0;
    }
    e->core=core;
    if(!sunstone_deadline_register()){atomic_store(&e->failed,1);return 0;}
    e->registered=1;e->started=1;return 1;
}
void a733_radio_events_irq(struct a733_radio_events *e)
{
    if(!e||!e->initialized)return;
    UBaseType_t saved=taskENTER_CRITICAL_FROM_ISR();
    if(!e->masked){
        e->masked=1;
        if(!gicv3_spi_mask(&e->irq))atomic_store_explicit(&e->failed,1,memory_order_release);
    }
    atomic_store_explicit(&e->pending,1,memory_order_release);
    atomic_fetch_add_explicit(&e->interrupts,1,memory_order_relaxed);
    uint64_t none=0;
    (void)atomic_compare_exchange_strong_explicit(&e->irq_us,&none,sunstone_deadline_now_us(),memory_order_relaxed,
        memory_order_relaxed);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    BaseType_t woken=pdFALSE;
    vTaskNotifyGiveFromISR(e->owner,&woken);portYIELD_FROM_ISR(woken);
}
int a733_radio_events_prepare(struct a733_radio_events *e,uint64_t *until)
{
    if(!until||!a733_radio_events_begin(e))return -1;
    if(atomic_load_explicit(&e->failed,memory_order_acquire))return -1;
    /* Mask before inspecting device state; an earlier hint remains in the
     * notification count and the authoritative controller state. */
    taskENTER_CRITICAL();
    int masked=1;
    if(!e->masked){e->masked=1;masked=gicv3_spi_mask(&e->irq);}
    atomic_store_explicit(&e->pending,0,memory_order_release);
    taskEXIT_CRITICAL();
    if(!masked)return -1;
    uint64_t core_until=0;
    int ready=a733_radio_platform_event_prepare(e->platform,&core_until);
    if(ready<0)return -1;
    if(ready)return 1;
    if(core_until&&(!*until||core_until<*until))*until=core_until;
    /* No source is enabled before controller preparation, once shutdown owns the controller, or after retirement. */
    const struct a733_radio_platform *p=e->platform;
    unsigned running=!e->retired&&p->host.event_live&&
        p->host.state!=SUNXI_SDIO_QUIESCED&&p->host.state!=SUNXI_SDIO_FAULT&&
        !p->aborting&&p->stage<=RSTAGE_READY&&
        (!p->stop_requested||(!p->stop_phase&&p->host.state!=SUNXI_SDIO_READY&&p->host.state!=SUNXI_SDIO_UNPREPARED));
    if(running){
        taskENTER_CRITICAL();
        int rearmed=0;
        if(!atomic_load_explicit(&e->pending,memory_order_acquire)){
            rearmed=gicv3_spi_rearm(&e->irq);
            if(rearmed==1)e->masked=0;
        }
        taskEXIT_CRITICAL();
        if(rearmed<0)return -1;
        if(!rearmed){
            uint64_t now=sunstone_deadline_now_us();
            if(now>UINT64_MAX-50)return -1;
            if(!*until||now+50<*until)*until=now+50;
        }
    }
    return 0;
}
int a733_radio_events_wait(struct a733_radio_events *e,uint64_t until)
{
    int ready=a733_radio_events_prepare(e,&until);
    if(ready<0)return 0;
    if(ready)return 1;
    if(!until)return 0; /* A wait without an end is refused: every caller passes its bound. */
    int result=sunstone_deadline_wait_until(until);
    if(result==SUNSTONE_DEADLINE_ERROR)return 0;
    ++e->wakes;
    if(result==SUNSTONE_DEADLINE_EXPIRED)++e->deadline_wakes;
    return 1;
}
int a733_radio_events_retire(void *cookie)
{
    struct a733_radio_events *e=cookie;
    if(!e||!e->initialized)return -1;
    if(e->retired)return 1;
    /* A rejected route may carry an inherited source. It grants no pending
     * clear or controller access and cannot authorize the clock-off path. */
    if(!e->started)return -1;
    taskENTER_CRITICAL();int mask=1;
    if(!e->masked){e->masked=1;mask=gicv3_spi_mask(&e->irq);}
    taskEXIT_CRITICAL();
    if(!mask)return -1;
    struct a733_radio_platform *p=e->platform;
    if(p->host.event_live){
        /* Direct retained platform callbacks remain usable after a core
         * fault. They authenticate the sole EL1 owner and accessible aperture. */
        uint32_t control,got;
        if(SS_STACK_LOAD(a733_radio_platform_ops.current, p->ops.current)(p->cookie)!=1||!SS_STACK_LOAD(a733_radio_platform_ops.write, p->ops.write)(p->cookie,SDC+SUNXI_SMHC_IMASK,0)||
           !SS_STACK_LOAD(a733_radio_platform_ops.read, p->ops.read)(p->cookie,SDC+SUNXI_SMHC_GCTRL,&control)||
           !SS_STACK_LOAD(a733_radio_platform_ops.write, p->ops.write)(p->cookie,SDC+SUNXI_SMHC_GCTRL,control&~SUNXI_SMHC_GCTRL_INT_ENABLE)||
           !SS_STACK_LOAD(a733_radio_platform_ops.barrier, p->ops.barrier)(p->cookie)||!SS_STACK_LOAD(a733_radio_platform_ops.read, p->ops.read)(p->cookie,SDC+SUNXI_SMHC_IMASK,&got)||got||
           !SS_STACK_LOAD(a733_radio_platform_ops.read, p->ops.read)(p->cookie,SDC+SUNXI_SMHC_GCTRL,&got)||(got&SUNXI_SMHC_GCTRL_INT_ENABLE))return -1;
    }
    int disabled=gicv3_spi_masked(&e->irq);
    if(disabled<0)return -1;
    if(!disabled||(event_read(GIC+0x318)&BIT194))return 0;
    /* Controller delivery is now disabled and read back. A stale pending
     * level may be cleared only after the last active handler has returned. */
    event_write(GIC+0x298,BIT194);
    if((event_read(GIC+0x218)|event_read(GIC+0x318))&BIT194)return 0;
    e->retired=1;return 1;
}
