/* SPDX-License-Identifier: Apache-2.0 */
#include "a733_ce_events.h"
#include "a733_gic_priority.h"
#include "a733_range.h"
#include "sunstone_deadline.h"
#ifndef A733_CE_EVENTS_MMIO_DEFINED
#include "a733_mmio.h"
static uint32_t ce_gic_read(uintptr_t address){return a733_mmio_read32_dsb_sy_both(address);}
static void ce_gic_write(uintptr_t address,uint32_t value){a733_mmio_write32_dsb_sy_both(address,value);}
static uint64_t ce_gic_route(uintptr_t address)
{uint64_t v;__asm__ volatile("dsb sy":::"memory");v=*(volatile uint64_t *)address;__asm__ volatile("dsb sy":::"memory");return v;}
#endif
#define GIC UINT32_C(0x03400000)
/* INTID 200 = 6*32 + 8 (CE_NS); INTID 201 = 6*32 + 9 (CE_S, permanently masked). */
#define BIT200 (UINT32_C(1)<<8)
#define BIT201 (UINT32_C(1)<<9)
#define CE_IRQ_STORED_PRIORITY 0xd8u
#if defined(portPRIORITY_SHIFT)
_Static_assert(CE_IRQ_STORED_PRIORITY>=A733_GIC_STORED_API_FLOOR(configMAX_API_CALL_INTERRUPT_PRIORITY<<portPRIORITY_SHIFT),
    "CE route priority must permit FreeRTOS FromISR calls");
#endif

static int bound_retry(uint64_t *until)
{
    uint64_t now=sunstone_deadline_now_us();
    if(now>UINT64_MAX-50u)return 0;
    if(!*until||now+50u<*until)*until=now+50u;
    return 1;
}

int a733_ce_events_init(struct a733_ce_events *e,struct a733_ce *engine,TaskHandle_t owner)
{
    if(!e||atomic_load_explicit(&e->initialized,memory_order_acquire)||!engine||!owner||
       !a733_ranges_disjoint(e,sizeof(*e),engine,sizeof(*engine)))return 0;
    e->engine=engine;e->owner=owner;e->irq=(struct gicv3_spi){GIC,A733_CE_NS_INTID};
    e->core=0;e->started=0;e->masked=1;e->retired=0;
    atomic_init(&e->pending,0);atomic_init(&e->failed,0);atomic_init(&e->interrupts,0);
    atomic_store_explicit(&e->initialized,1,memory_order_release);
    return 1;
}

int a733_ce_events_begin(struct a733_ce_events *e)
{
    if(!e||!atomic_load_explicit(&e->initialized,memory_order_acquire)||
       e->owner!=xTaskGetCurrentTaskHandle()||
       atomic_load_explicit(&e->failed,memory_order_acquire))return 0;
    if(e->started)return (unsigned)portGET_CORE_ID()==e->core;
    /* Verify EL3 route (apps/os/image-tables.c): INTID 200 active-high level-sensitive
     * (GICD_ICFGR12 bits 17:16 == 0), stored priority 0xd8 (GICD_IPRIORITYR50 bits 7:0),
     * targeted to this core (GICD_IROUTER200 = Aff1 << 8), quiet (disabled, not pending,
     * not active), and secure INTID 201 masked. */
    const uint64_t route=ce_gic_route(GIC+0x6640);
    const unsigned core=(unsigned)(route>>8)&255u;
    if((ce_gic_read(GIC+0xc30)&(3u<<16))||
       (ce_gic_read(GIC+0x4c8)&255u)!=A733_GIC_NS_VIEW(CE_IRQ_STORED_PRIORITY)||
       (route&~(UINT64_C(255)<<8))||core!=(unsigned)portGET_CORE_ID()||
       ((ce_gic_read(GIC+0x118)|ce_gic_read(GIC+0x218)|ce_gic_read(GIC+0x318))&BIT200)||
       (ce_gic_read(GIC+0x118)&BIT201)){
        atomic_store_explicit(&e->failed,1,memory_order_release);return 0;
    }
    e->core=core;e->started=1;return 1;
}

void a733_ce_events_irq(struct a733_ce_events *e)
{
    if(!e||!atomic_load_explicit(&e->initialized,memory_order_acquire)){
        const struct gicv3_spi line={GIC,A733_CE_NS_INTID};
        (void)gicv3_spi_mask(&line);
        return;
    }
    UBaseType_t saved=taskENTER_CRITICAL_FROM_ISR();
    if(!e->masked){
        e->masked=1;
        if(!gicv3_spi_mask(&e->irq))atomic_store_explicit(&e->failed,1,memory_order_release);
    }
    atomic_store_explicit(&e->pending,1,memory_order_release);
    atomic_fetch_add_explicit(&e->interrupts,1,memory_order_relaxed);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    BaseType_t woken=pdFALSE;
    vTaskNotifyGiveFromISR(e->owner,&woken);
    portYIELD_FROM_ISR(woken);
}

int a733_ce_events_arm_before_submit(struct a733_ce_events *e)
{
    if(!a733_ce_events_begin(e)||e->retired)return -1;
    taskENTER_CRITICAL();
    atomic_store_explicit(&e->pending,0,memory_order_release);
    int rearmed=1;
    if(e->masked){
        rearmed=gicv3_spi_rearm(&e->irq);
        if(rearmed==1)e->masked=0;
    }
    taskEXIT_CRITICAL();
    if(rearmed<0){atomic_store_explicit(&e->failed,1,memory_order_release);return -1;}
    return rearmed;
}

int a733_ce_events_disarm(struct a733_ce_events *e)
{
    if(!e||!atomic_load_explicit(&e->initialized,memory_order_acquire))return 0;
    taskENTER_CRITICAL();
    int ok=1;
    if(!e->masked){e->masked=1;ok=gicv3_spi_mask(&e->irq);}
    atomic_store_explicit(&e->pending,0,memory_order_release);
    taskEXIT_CRITICAL();
    if(!ok)atomic_store_explicit(&e->failed,1,memory_order_release);
    return ok;
}

int a733_ce_events_prepare(struct a733_ce_events *e,uint64_t *until)
{
    if(!until||!a733_ce_events_begin(e))return -1;
    if(e->retired)return 0;
    if(atomic_load_explicit(&e->failed,memory_order_acquire))return -1;
    if(e->engine->fault)return -1;
    if(!a733_ce_waiting(e->engine)){
        /* ADMIT, PREPARE or SUBMIT is ready to advance immediately without sleeping. */
        if(e->engine->initialized&&!a733_ce_idle(e->engine))return 1;
        return 0;
    }
    const uint64_t deadline=e->engine->config.deadline_us;
    if(deadline&&(!*until||deadline<*until))*until=deadline;
    if(atomic_load_explicit(&e->pending,memory_order_acquire))return 1;
    if(!e->masked)return 0;
    /* Unmasking while already in WAIT: re-arm INTID 200 and then re-read CE_ISR_NS in task
     * context under the register lock so a completion racing the unmask cannot be missed. */
    taskENTER_CRITICAL();
    int rearmed=0;
    if(atomic_load_explicit(&e->pending,memory_order_acquire))rearmed=2;
    else{
        rearmed=gicv3_spi_rearm(&e->irq);
        if(rearmed==1)e->masked=0;
    }
    taskEXIT_CRITICAL();
    if(rearmed<0){atomic_store_explicit(&e->failed,1,memory_order_release);return -1;}
    if(rearmed==2||atomic_load_explicit(&e->pending,memory_order_acquire))return 1;
    if(!rearmed)return bound_retry(until)?0:-1;
    const int status=a733_ce_wait_status(e->engine);
    if(status>0)return 1;
    if(status==-2)return bound_retry(until)?0:-1;
    if(status<0)return -1;
    return atomic_load_explicit(&e->pending,memory_order_acquire)?1:0;
}

int a733_ce_events_retire(struct a733_ce_events *e)
{
    if(!e||!atomic_load_explicit(&e->initialized,memory_order_acquire))return 1;
    if(e->retired)return 1;
    if(!e->started){
        if(((ce_gic_read(GIC+0x118)|ce_gic_read(GIC+0x218)|ce_gic_read(GIC+0x318))&BIT200)||
           (ce_gic_read(GIC+0x118)&BIT201))return -1;
        e->retired=1;return 1;
    }
    taskENTER_CRITICAL();
    int mask=1;
    if(!e->masked){e->masked=1;mask=gicv3_spi_mask(&e->irq);}
    atomic_store_explicit(&e->pending,0,memory_order_release);
    taskEXIT_CRITICAL();
    if(!mask)return -1;
    int disabled=gicv3_spi_masked(&e->irq);
    if(disabled<0)return -1;
    if(!disabled||(ce_gic_read(GIC+0x318)&BIT200))return 0;
    /* CE_ICR_NS and CE_ISR_NS are already cleared by engine drain; clear any latched pending bit
     * once the last active handler has returned. */
    ce_gic_write(GIC+0x298,BIT200);
    if((ce_gic_read(GIC+0x218)|ce_gic_read(GIC+0x318))&BIT200)return 0;
    if(ce_gic_read(GIC+0x118)&BIT201)return -1;
    e->retired=1;return 1;
}
