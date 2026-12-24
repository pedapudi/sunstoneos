/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Actual native provider, TWI, PMIC, pin/rail/clock managers and common locks.
 * The runner models MMIO and FreeRTOS scheduling, never electrical authority. */
#include "a733_typec_native.h"
#include "a733_pmic_native.h"
#include "a733_pins_native.h"
#include "a733_counter_clock.h"
#include "a733_platform_locks.h"
#include "task.h"
#include <assert.h>
static struct a733_counter_clock counter;
static struct a733_platform_locks locks;
static struct a733_clock_leases clocks;
static struct a733_rail_leases rails;
static struct a733_gpu_resource_manager gpu;
static struct a733_pins pins;
static struct a733_pins_native pin_native;
static struct a733_pmic pmic;
static struct a733_pmic_native pmic_native;
static struct a733_typec_native port,copied;
static struct a733_typec_native_config config;
static struct a733_typec_token token;
static unsigned scheduler,current_task=1;
static TaskHandle_t queue_owner[A733_PLATFORM_LOCK_COUNT];
uint64_t ullPortInterruptNesting;
volatile uint64_t ullCriticalNesting;
uint64_t typec_test_time=100;
volatile unsigned typec_block_only,typec_pd_ack;
volatile unsigned typec_fault_case,typec_mmio_count,typec_translation_count,typec_checkpoint_id;
volatile unsigned typec_wire_fault,typec_partner_cc=1,typec_external_vbus,typec_vbus_stuck,typec_delay_stop;
volatile uint64_t typec_monitor_request;
volatile unsigned typec_steady_polls,typec_steady_reads,typec_steady_mmio,typec_wait_mutant;
volatile unsigned typec_provider_wakes,typec_power_wakes,typec_notified[4];
volatile unsigned typec_stop_case,typec_low_fault,typec_restore_fault,typec_pin_restore_fault;
volatile uint64_t typec_shared_deadline,typec_access_deadline;
volatile unsigned typec_cross_deadline,typec_deadline_crossed,typec_late_mmio,typec_pin_delay;
volatile unsigned typec_cross_clock;
static unsigned stop_check(void);
BaseType_t xTaskGetSchedulerState(void)
{return scheduler?taskSCHEDULER_RUNNING:taskSCHEDULER_NOT_STARTED;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (TaskHandle_t)(uintptr_t)current_task;}
UBaseType_t uxTaskBasePriorityGet(const TaskHandle_t task){(void)task;return 4u;}
BaseType_t xTaskGenericNotify(TaskHandle_t task,UBaseType_t index,uint32_t value,eNotifyAction action,uint32_t *previous)
{
    (void)value;(void)previous;uintptr_t t=(uintptr_t)task;
    assert(!index&&action==eIncrement&&(t==1||t==3));++typec_notified[t];return pdPASS;
}
QueueHandle_t xQueueCreateMutexStatic(const uint8_t type,StaticQueue_t *buffer)
{(void)type;return (QueueHandle_t)buffer;}
static unsigned queue_index(QueueHandle_t q)
{for(unsigned i=0;i<A733_PLATFORM_LOCK_COUNT;i++)if(q==locks.mutex[i])return i;assert(0);return 0;}
TaskHandle_t xQueueGetMutexHolder(QueueHandle_t q){return queue_owner[queue_index(q)];}
BaseType_t xQueueSemaphoreTake(QueueHandle_t q,TickType_t wait)
{
    assert(wait<=1);
    unsigned i=queue_index(q);
    if(queue_owner[i]){typec_test_time+=wait?1000:0;return pdFALSE;}
    queue_owner[i]=xTaskGetCurrentTaskHandle();return pdTRUE;
}
BaseType_t xQueueGenericSend(QueueHandle_t q,const void *item,TickType_t wait,const BaseType_t position)
{
    (void)item;(void)wait;(void)position;unsigned i=queue_index(q);
    assert(queue_owner[i]==xTaskGetCurrentTaskHandle());queue_owner[i]=0;return pdTRUE;
}
static int forbidden_read(void *p,uintptr_t a,uint32_t *out)
{(void)p;(void)a;(void)out;assert(0);return 0;}
static int forbidden_update(void *p,uintptr_t a,uint32_t r,uint32_t s,uint64_t d)
{(void)p;(void)a;(void)r;(void)s;(void)d;assert(0);return 0;}
static int forbidden_rail(void *p,struct a733_gpu_resource_rail *out,uint64_t d)
{(void)p;(void)out;(void)d;assert(0);return 0;}
__attribute__((noinline)) void typec_checkpoint(unsigned id)
{typec_checkpoint_id=id;}
static uint64_t shared_deadline(void *unused)
{(void)unused;return typec_shared_deadline;}
static void setup(void)
{
    assert(a733_counter_clock_init(&counter,24000000));
    assert(a733_platform_locks_init(&locks,a733_counter_clock_now,&counter));
    locks.deadline=shared_deadline;
    static struct a733_clock_holder clock_holders[3];
    assert(a733_clock_leases_init(&clocks,a733_counter_clock_now,&counter,A733_CLOCK_HOLDERS(clock_holders)));
    const struct a733_gpu_resource_ops gpu_ops={a733_counter_clock_now,forbidden_read,forbidden_update,forbidden_rail};
    assert(a733_gpu_resources_init(&gpu,&gpu_ops,&counter));
    const struct a733_rail_binding rail_binding={&clocks,&gpu,900,a733_counter_clock_now,&counter};
    static struct a733_rail_holder rail_holders[1];
    assert(a733_rail_leases_init(&rails,&rail_binding,A733_RAIL_HOLDERS(rail_holders)));
}
static int pin_now(void *p,uint64_t *out)
{struct a733_platform_locks *l=p;return a733_platform_lock_live(l)&&l->now(l->context,out);}
static int pin_enter(void *p,uint64_t deadline)
{return a733_platform_lock_step(p,A733_PLATFORM_REGISTER_LOCK,deadline)==1;}
static void finish_setup(void)
{
    const struct a733_pins_locks pin_locks={pin_enter,locks.callbacks.register_leave,pin_now,&locks};
    assert(a733_pins_native_init(&pin_native,&pin_locks));
    struct a733_pin_handoff handoff={0};
    for(unsigned b=1;b<A733_PIN_BANKS;b++)handoff.authorized[b]=a733_pin_bank_mask(b);
    handoff.irq_banks=1u<<A733_PIN_L;
    for(unsigned b=0;b<2;b++)handoff.latch[b]=(struct a733_pin_latch_handoff){100+b,900,a733_pin_bank_mask(A733_PIN_L+b),0};
    assert(a733_pins_init_banks(&pins,&pin_native.operations,&pin_native,&handoff));
    assert(a733_pmic_native_init(&pmic_native,&locks,(void *)2));
    const struct a733_pmic_config pmic_config={777,888,{{2,1,1},{2,1,1}}};
    assert(a733_pmic_native_bind(&pmic,&pmic_config,&pmic_native,&clocks,&rails,&pins));
    config=(struct a733_typec_native_config){.clocks=&clocks,.pins=&pins,.rails=&rails,.pmic=&pmic,.locks=&locks,
        .provider_task=(void *)1,.power_task=(void *)3,
        .electrical={.usb2_only=1,.owner=42,.generation=51,.source_min_mv=4750,
        .source_max_mv=5250,.source_ma=500,.zero_threshold_max_mv=600,.device_id=0x80}};
    typec_checkpoint(5);
    if(typec_fault_case>=20)config.electrical.source_ma=1200;
    assert(a733_typec_native_init(&port,&config));
    assert(!a733_typec_native_init(&copied,&config));
    scheduler=1;typec_checkpoint(9);
    if(!typec_stop_case)assert(a733_typec_begin(&port.provider)==0);
}
static int service(unsigned run_provider)
{
    typec_test_time+=25;
    current_task=2;
    if(!port.provider.prepared)assert(a733_pmic_poll(&pmic)!=A733_PMIC_RETAINED);
    current_task=3;int power=a733_typec_native_power_poll(&port);
    /* Every fourth provider pass inside a transfer finds another owner in the rail lease registry (its try-lock held):
     * the transfer goes on (platform/a733/typec_native.c bus_owned), as on the board under all-services load. */
    static unsigned registry_turn;
    const unsigned registry_held=run_provider&&port.bus.state==A733_TWI_WAIT&&!(++registry_turn&3u);
    if(registry_held)atomic_store(&rails.busy,1);
    current_task=1;int result=run_provider?a733_typec_poll(&port.provider):0;
    if(registry_held)atomic_store(&rails.busy,0);
    /* The OS provider clears PL9's pending bit before each wait on INT_N (apps/os/typec-wait.h). */
    if(run_provider&&port.provider.wait_irq)assert(a733_typec_native_irq_arm(&port,typec_test_time+1000)==1);
    if(!atomic_load(&port.provider.revoked))assert(power>=0);
    return result;
}
/* The OS loop of apps/os/typec-wait.h over `span` microseconds: each owner runs when the wait it chose after its
 * last pass ends. An I2C transfer in flight is not a wake: it is polled again one byte time (nine SCL periods) after a
 * poll that leaves the controller shifting a byte, as the provider sleeps then, and 25 us after any other poll (and
 * after every poll in the mutant, the older loop). INT_N stays high in these cases,
 * so no interrupt wakes an owner; a notification wakes the task it names at once. The mutant restores the one-tick
 * sleep of the polling loop. */
static uint64_t power_wait(uint64_t now)
{return typec_wait_mutant?now+1000:a733_typec_native_power_next(&port,now);}
static void paced(uint64_t span)
{
    const uint64_t end=typec_test_time+span;
    typec_notified[1]=typec_notified[3]=0;
    uint64_t q=power_wait(typec_test_time),p=port.provider.wait_until;
    if(typec_wait_mutant&&p)p=typec_test_time+1000;
    for(;;){
        const uint64_t now=typec_test_time;
        if(typec_notified[1]){typec_notified[1]=0;if(p)p=now;}
        if(typec_notified[3]){typec_notified[3]=0;q=now;}
        const uint64_t step=!typec_wait_mutant&&port.bus.state==A733_TWI_WAIT&&port.rate_hz?(9000000u+port.rate_hz-1)/port.rate_hz:25;
        const uint64_t at=!p?now+step:p<q?p:q;
        if(at>=end)break;
        typec_test_time=at>now?at:now+step;
        if(q<=typec_test_time){
            ++typec_power_wakes;current_task=3;
            if(!atomic_load(&port.provider.revoked))assert(a733_typec_native_power_poll(&port)>=0);
            q=power_wait(typec_test_time);
        }
        if(!p||p<=typec_test_time){
            if(p)++typec_provider_wakes;
            unsigned idle=!port.provider.transaction;
            current_task=1;assert(a733_typec_poll(&port.provider)>=0&&!atomic_load(&port.provider.revoked));
            ++typec_steady_polls;
            if(idle&&port.provider.transaction&&port.bus.reg==0x40)++typec_steady_reads;
            if(port.provider.wait_irq)assert(a733_typec_native_irq_arm(&port,typec_test_time+1000)==1);
            p=port.provider.wait_until;
            if(typec_wait_mutant&&p)p=typec_test_time+1000;
            if(port.provider.state==A733_TYPEC_MONITOR){
                struct a733_typec_token t;
                assert(a733_typec_snapshot(&port.provider,&t,typec_test_time+1000)==1);
                assert(typec_test_time-t.observed_us<A733_TYPEC_FRESH_US);
            }
        }
    }
    typec_test_time=end;
}
/* Both owners sleep to the earlier of their waits. */
static void sleep_to_next(void)
{
    const uint64_t power=a733_typec_native_power_next(&port,typec_test_time);
    const uint64_t until=port.provider.wait_until<power?port.provider.wait_until:power;
    if(until!=UINT64_MAX&&until>typec_test_time+25)typec_test_time=until-25;
}
static void retained(void)
{
    assert(port.clock.id&&port.rail.id&&port.pin.id);
    assert(port.requests[0].id&&port.requests[1].id);
    assert(atomic_load(&port.output_state)==1);
    assert(a733_clock_token_status(&clocks,&port.clock)==A733_CLOCK_OK);
    assert(a733_rail_release(&rails,&port.rail,typec_test_time+1000)!=A733_RAIL_READY);
    struct a733_typec_token untouched={.owner=123};
    assert(a733_typec_snapshot(&port.provider,&untouched,typec_test_time+1000)==-1&&untouched.owner==123);
}
unsigned typec_native_check(void)
{
    setup();finish_setup();unsigned look_saved=0,safe_saved=0,bounced=0;
    if(typec_stop_case)return stop_check();
    if(typec_fault_case>=20){
        struct a733_typec_config bad=port.provider.config;
        bad.source_max_mv=5251;
        assert(!a733_typec_init(&copied.provider,&bad));
        /* The peer marks PS_RDY or Reject when the driver reads the last byte of its GoodCRC. */
        for(unsigned i=0;i<40000&&!typec_pd_ack;i++){
            if(port.provider.prepared)sleep_to_next();
            assert(service(1)>=0&&!port.provider.published.pd_ma);
        }
        assert(typec_pd_ack==(typec_fault_case==22?4u:6u));
        /* A second offer and refused increase must leave the original contract live. */
        paced(typec_fault_case==20?50000:A733_TYPEC_FRESH_US);
        if(typec_fault_case==20)assert(typec_pd_ack==4);
        assert(a733_typec_snapshot(&port.provider,&token,typec_test_time+1000)==1);
        assert(token.pd_ma==(typec_fault_case==20?1200u:typec_fault_case==21?900u:0u));
        assert(atomic_load(&port.provider.usb2_ma)==(token.pd_ma?token.pd_ma:500u));
        assert(a733_typec_validate(&port.provider,&token,typec_test_time+1000)==1);
        struct a733_typec_dp_token dp;
        assert(a733_typec_dp_snapshot(&port.provider,&dp,typec_test_time+1000)==0);
        if(typec_fault_case==21){
            token.pd_ma=1200;
            assert(a733_typec_validate(&port.provider,&token,typec_test_time+1000)==-1);
            assert(a733_typec_live(&port.provider)==1);
        }
        return 0;
    }
    for(unsigned i=0;i<40000&&!token.provider;i++){
        typec_checkpoint(10+port.stage);
        if(typec_stop_case)return stop_check();
        if(typec_fault_case==19){
            /* A sink becomes Ra during debounce. The open comparator alone cannot see this change. */
            if(port.provider.state==A733_TYPEC_DEBOUNCE&&port.provider.step==1)typec_partner_cc=5;
            if(port.provider.dropped[3]){
                assert(!port.provider.revoked&&atomic_load(&port.output_state)==1);return 0;
            }
        }
        if(typec_fault_case==12&&!bounced&&port.provider.state==A733_TYPEC_MEASURE&&
           port.provider.after_measure==A733_TYPEC_DEBOUNCE&&port.provider.step==0){
            /* The contact opens between classification and the debounce measurement. */
            typec_partner_cc=0;bounced=1;
        }
        if(typec_fault_case==12&&bounced&&port.provider.dropped[1]&&!typec_partner_cc){
            assert(port.provider.state==A733_TYPEC_LOOK&&!port.provider.revoked&&atomic_load(&port.output_state)==1);
            typec_partner_cc=1;
        }
        if(typec_fault_case==11&&port.provider.dropped[4]&&!typec_partner_cc){
            assert(port.provider.state==A733_TYPEC_LOOK&&!port.provider.revoked&&atomic_load(&port.output_state)==1);
            typec_partner_cc=1;
        }
        if(typec_vbus_stuck&&port.provider.dropped[5]){
            /* VBUS did not come up: the port is off, not failed, and looks for the sink again once VBUS is low. */
            assert(port.provider.state==A733_TYPEC_REOFF&&!atomic_load(&port.provider.revoked));
            typec_vbus_stuck=0;if(typec_fault_case==17)typec_external_vbus=1;
        }
        /* VBUS stays high: go to the discharge limit instead of repeating the measurement until then. */
        if(typec_fault_case==17&&port.provider.state==A733_TYPEC_REOFF&&port.provider.measure_result&&
           typec_test_time<port.provider.candidate_since+649900)typec_test_time=port.provider.candidate_since+649900;
        if(port.provider.state==A733_TYPEC_ENABLE&&atomic_load(&port.command)==2&&atomic_load(&port.output_state)!=2){
            typec_checkpoint(20);if(typec_stop_case)return stop_check();
        }
        if(port.stage==7){
            typec_checkpoint(4);
            if(typec_fault_case==13||typec_fault_case==14||typec_fault_case==15){
                /* Preparation finds SDA low. Three pulses free a device stopped inside a byte (3-3); a device that holds
                 * SDA for good fails preparation at the line control register, with the pulses given (9), SCL seen low
                 * under them and SDA never seen high (entry 1797262662786320820-62e0b2ac on 3-1). */
                for(unsigned k=0;k<200&&port.stage<9&&!port.setup_fault;k++)(void)service(1);
                /* The failed preparation's containment clears once more before the gate (block_off): SDA stays low. */
                assert(port.lcr_found==0x20&&port.bus_clears==(typec_fault_case==13?2u:1u)&&port.fault_clears==(typec_fault_case==13));
                /* 15: a STATUS1 read stopped after bit 7: two pulses bring bit 5 (1) out, and the START and STOP under
                 * SCL high end the read with no further shift. */
                if(typec_fault_case==14||typec_fault_case==15){assert(port.stage==9&&!port.setup_fault);return 0;}
                assert(port.setup_fault&&port.check_address==0x07084020&&port.check_value==(0x20u|0x20u<<8|9u<<16|1u<<20));
                return 0;
            }
            if(typec_fault_case==7){
                unsigned accesses=typec_mmio_count;pmic.failed=1;
                /* PMIC fault() publishes loss through the shared authority;
                 * live() reads that publication without the PMIC mutex. */
                a733_power_authority_set(&rails.authority,A733_POWER_PROVIDER_FAULT);
                assert(a733_typec_poll(&port.provider)==-1&&port.setup_fault&&!port.pin.id);
                assert(typec_mmio_count==accesses&&port.clock.id&&port.rail.id);return 0;
            }
        }
        if(port.provider.state==A733_TYPEC_LOOK&&!look_saved){
            look_saved=1;typec_checkpoint(1);
            if(typec_fault_case==1)typec_partner_cc=2;
            if(typec_fault_case==10)typec_partner_cc=3; /* Rd on both CC lines: a debug accessory */
            if(typec_fault_case==18||typec_fault_case==19)typec_partner_cc=4; /* Rd/Ra */
            if(typec_fault_case==9){
                /* An empty port: toggling finds nothing, and both owners wait for an event alone. */
                typec_partner_cc=0;paced(100000);
                assert(port.provider.state==A733_TYPEC_LOOK&&port.provider.wait_until==UINT64_MAX&&port.provider.wait_irq);
                assert(a733_typec_native_power_next(&port,typec_test_time)==UINT64_MAX&&atomic_load(&port.output_state)==1);
                return 0;
            }
        }
        if(port.provider.state==A733_TYPEC_SAFE0&&!safe_saved){
            safe_saved=1;typec_checkpoint(2);
            if(typec_fault_case==2)typec_external_vbus=1;
            /* The sink leaves after debounce, before VBUS: the port is unattached again, not failed. It returns below. */
            if(typec_fault_case==11)typec_partner_cc=0;
            if(typec_fault_case==16||typec_fault_case==17)typec_vbus_stuck=1;
        }
        if(port.provider.state==A733_TYPEC_MONITOR&&port.provider.step==0&&!port.provider.transaction){
            typec_monitor_request=typec_test_time+25;typec_delay_stop=1;
        }
        if(typec_fault_case>=16)sleep_to_next();
        int r=service(1);
        if(typec_fault_case==2&&atomic_load(&port.provider.revoked)){
            assert(atomic_load(&port.output_state)!=2);
            for(unsigned k=0;k<1000&&port.provider.state!=A733_TYPEC_OFF_RETAINED&&port.provider.state!=A733_TYPEC_UNCERTAIN;k++)service(1);
            assert(atomic_load(&port.output_state)==1);return 0;
        }
        if(typec_fault_case==17&&atomic_load(&port.provider.revoked)){
            /* Something else drives VBUS: the port fails, with its own switch off. */
            assert(port.provider.dropped[5]==1&&atomic_load(&port.output_state)==1);return 0;
        }
        assert(r>=0);
        if(r==1){assert(a733_typec_snapshot(&port.provider,&token,typec_test_time+1000)==1);}
    }
    assert(typec_fault_case!=19);
    if(typec_fault_case==18)assert(port.provider.cc[0]==1&&port.provider.cc[1]==2&&!port.provider.debug_accessory);
    assert(token.provider==(uintptr_t)&port.provider&&token.polarity==(typec_fault_case==1?2u:1u)&&!token.pd_ma);
    assert(port.provider.dropped[4]==(typec_fault_case==11)&&!port.provider.fault_record);
    assert(port.provider.dropped[1]==(typec_fault_case==12));
    assert(port.provider.dropped[5]==(typec_fault_case==16));
    assert(token.observed_us==typec_monitor_request&&typec_test_time-token.observed_us>=250);
    assert(a733_typec_validate(&port.provider,&token,typec_test_time+1000)==1);
    assert(typec_translation_count>=8&&port.supplies[0].programmed_uv==3300000&&port.supplies[1].programmed_uv==3300000);
    typec_checkpoint(3);
    if(typec_stop_case)return stop_check();
    if(typec_block_only){
        uint8_t bytes[3]={0};
        assert(a733_twi_request_block(&port.bus,0x22,1,1,NULL,3,typec_test_time+5000)==0);
        int result=0;
        for(unsigned i=0;i<200&&!result;i++){
            typec_test_time+=25;current_task=3;
            assert(a733_typec_native_power_poll(&port)>=0);current_task=1;
            result=a733_twi_poll(&port.bus);
        }
        assert(result==1&&a733_twi_take_block(&port.bus,bytes,3)==1);
        assert(bytes[0]==0x80&&bytes[1]==0x80&&bytes[2]==0x80);
        assert(!port.bus.held&&!queue_owner[A733_PLATFORM_I2C1_LOCK]&&!port.bus_fault);
        return 0;
    }
    if(typec_fault_case==3){
        typec_wire_fault=1;
        /* Monitoring reaches the bus at its next status read, at most A733_TYPEC_STATUS_US away, then fails the
         * transfer within its 5 ms deadline. */
        for(unsigned k=0;k<(A733_TYPEC_STATUS_US+10000)/25&&!port.bus_fault;k++)service(1);
        /* The faulted holder gives the I2C lock back (a733_platform_lock_retain), then contains S_TWI1 under the register
         * lock, given back too: its gate off and reset asserted, S_TWI0's (the PMIC bus) bits as they were. */
        assert(port.bus_fault&&!atomic_load(&locks.retained)&&!queue_owner[A733_PLATFORM_I2C1_LOCK]&&
               !queue_owner[A733_PLATFORM_REGISTER_LOCK]);
        assert(port.block==A733_FAULT_BLOCK_OFF&&port.fault_order&&(*(volatile uint32_t *)0x0701019c&0x30003)==0x10001);
        for(unsigned k=0;k<10&&atomic_load(&port.output_state)!=1;k++)service(1);
        retained();return 0;
    }
    if(typec_fault_case==4){
        for(unsigned k=0;k<500&&!atomic_load(&port.provider.revoked);k++)service(0);
        assert(atomic_load(&port.provider.revoked));retained();return 0;
    }
    if(typec_fault_case==5){
        ++token.generation;assert(a733_typec_validate(&port.provider,&token,typec_test_time+1000)==-1);
        service(0);retained();return 0;
    }
    if(typec_fault_case==8){
        /* 100 ms of attached monitoring under the OS waits. Every published token stays fresh while both owners
         * sleep between status refreshes. */
        unsigned mmio=typec_mmio_count;
        paced(100000);
        typec_steady_mmio=typec_mmio_count-mmio;
        assert(port.provider.state==A733_TYPEC_MONITOR&&typec_steady_reads);return 0;
    }
    if(typec_fault_case==6){
        /* The pin lock held by another task does not concern a source that stays on. */
        current_task=3;queue_owner[A733_PLATFORM_REGISTER_LOCK]=(void *)4;
        assert(a733_typec_native_power_poll(&port)==1&&!port.power_fault);
        assert(!atomic_load(&port.provider.revoked)&&atomic_load(&port.output_state)==2);
        /* The provider's progress deadline stops the source, with the write repeated until the lock is free. */
        typec_test_time=atomic_load(&port.provider.progress_until);
        /* The lease registry is busy at that poll: the recorded reason is still the deadline. */
        atomic_store(&rails.busy,1);
        assert(a733_typec_native_power_poll(&port)==-1&&!port.power_fault&&port.stop_reason==3);
        atomic_store(&rails.busy,0);
        assert(a733_typec_native_power_poll(&port)==-1&&!port.power_fault);
        assert(atomic_load(&port.provider.revoked)&&atomic_load(&port.output_state)==2);
        queue_owner[A733_PLATFORM_REGISTER_LOCK]=0;typec_test_time+=25;
        assert(a733_typec_native_power_poll(&port)==-1&&!port.power_fault);
        retained();return 0;
    }
    /* The sink leaves and another comes, twice, with the plug turned each time: VBUS goes off within the provider's
     * lease, no observation is left, and the port attaches again. Nothing is revoked. */
    for(unsigned turn=1;turn<=2;++turn){
        typec_partner_cc=0;
        const uint64_t left=typec_test_time;
        while(atomic_load(&port.output_state)!=1){assert(service(1)>=0&&typec_test_time-left<A733_TYPEC_FRESH_US);}
        for(unsigned k=0;k<40000&&port.provider.state!=A733_TYPEC_LOOK;k++){sleep_to_next();assert(service(1)>=0);}
        struct a733_typec_token none={.owner=123};
        assert(port.provider.state==A733_TYPEC_LOOK&&port.provider.dropped[6]==turn&&atomic_load(&port.output_state)==1);
        assert(!atomic_load(&port.provider.usb2_ma));
        assert(a733_typec_snapshot(&port.provider,&none,typec_test_time+1000)==0&&none.owner==123&&a733_typec_live(&port.provider)==1);
        paced(100000);
        assert(port.provider.state==A733_TYPEC_LOOK&&port.provider.wait_until==UINT64_MAX&&port.provider.wait_irq);
        typec_partner_cc=turn&1?2:1;
        int r=0;for(unsigned k=0;k<40000&&r!=1;k++){sleep_to_next();assert((r=service(1))>=0);}
        assert(r==1&&atomic_load(&port.output_state)==2&&!port.provider.fault_record);
        assert(a733_typec_snapshot(&port.provider,&token,typec_test_time+1000)==1&&token.polarity==typec_partner_cc);
        assert(a733_typec_validate(&port.provider,&token,typec_test_time+1000)==1);
    }
    /* Then the stop's order: revoked, the port turns off and stays off. */
    a733_typec_revoke(&port.provider);
    for(unsigned k=0;k<2000&&port.provider.state!=A733_TYPEC_OFF_RETAINED;k++)service(1);
    assert(port.provider.state==A733_TYPEC_OFF_RETAINED&&!queue_owner[0]&&!queue_owner[1]&&!queue_owner[2]);
    typec_checkpoint(21);if(typec_stop_case)return stop_check();
    retained();return 0;
}
static unsigned stop_check(void)
{
    const unsigned which=typec_stop_case,stage=port.stage;
    if(which==2||which==3||which==7||which==15||which==18||which==19){
        /* Monitoring's next status read comes within A733_TYPEC_STATUS_US. */
        for(unsigned i=0;i<(A733_TYPEC_STATUS_US+10000)/25&&port.bus.state!=A733_TWI_WAIT;i++)assert(service(1)>=0);
        assert(port.bus.held&&port.provider.transaction);
        if(which==3)typec_wire_fault=1;
        if(which==7)typec_test_time=port.bus.deadline;
        if(which==15)a733_typec_revoke(&port.provider);
    }
    if(which==27){
        /* Unplugged in the middle of an I2C read, long before the stop: the read ends, then VBUS and the chip go off. */
        for(unsigned i=0;i<(A733_TYPEC_STATUS_US+10000)/25&&port.bus.state!=A733_TWI_WAIT;i++)assert(service(1)>=0);
        assert(port.bus.state==A733_TWI_WAIT&&port.provider.transaction);
        a733_typec_revoke(&port.provider);
        for(unsigned i=0;i<40000&&port.provider.state<A733_TYPEC_OFF_RETAINED;i++)(void)service(1);
        assert(port.provider.state==A733_TYPEC_OFF_RETAINED&&!port.bus_fault&&port.bus.state==A733_TWI_READY);
    }
    if(which==9){
        assert(stage==4||stage==5);
        unsigned index=stage-4;
        for(unsigned i=0;i<1000&&!port.requests[index].id;i++)assert(service(1)>=0);
        assert(port.requests[index].id);
    }
    if(which>=23&&which<=26){
        /* The provider was revoked before the stop (the board stopped being live) and is inside its own shutdown's
         * discharge measurement when the stop arrives: MEASURE step which-23 (entry 1797254996404240015-6a9baa4b
         * stalled there, revoked, shutdown begun, the bus idle). */
        a733_typec_revoke(&port.provider);
        for(unsigned i=0;i<4000&&!(port.provider.shutdown_attempted&&port.provider.state==A733_TYPEC_MEASURE&&
            port.provider.measuring==which-23);i++)(void)service(1);
        assert(port.provider.shutdown_attempted&&port.provider.state==A733_TYPEC_MEASURE&&port.provider.measuring==which-23);
    }
    if(which==4)typec_external_vbus=1;
    if(which==5)typec_low_fault=1;
    if(which==12)typec_restore_fault=1;
    if(which==13)typec_pin_restore_fault=1;
    if(which==14)port.stage=10;
    if(which==16){
        assert(stage==8);queue_owner[A733_PLATFORM_REGISTER_LOCK]=(void *)4;
        uint64_t start=typec_test_time;current_task=1;
        assert(a733_typec_poll(&port.provider)==0&&!port.setup_fault);
        assert(typec_test_time-start<=1000);
    }
    if(which==17){
        assert(port.provider.state==A733_TYPEC_OFF_RETAINED&&atomic_load(&port.output_state)==1);
        typec_test_time+=10000;
    }
    uint64_t deadline=typec_test_time+(which==6?1:3000000);
    if(which==18||which==19){
        typec_cross_deadline=1;typec_access_deadline=typec_test_time+500;
        if(which==18)deadline=typec_access_deadline;
        else typec_shared_deadline=typec_access_deadline;
    }
    if(which==22)typec_shared_deadline=typec_access_deadline=typec_test_time+500;
    if(which==20)typec_pin_delay=1;
    current_task=4;
    assert(a733_typec_native_stop_request(&port,deadline)==1);
    assert(a733_typec_native_stop_request(&port,deadline)==1);
    assert(a733_typec_native_stop_request(&port,deadline+1)==-1);
    unsigned accesses=typec_mmio_count;
    assert(a733_typec_native_provider_stop_poll(&port)==-1);
    assert(a733_typec_native_power_stop_poll(&port)==-1);
    assert(typec_mmio_count==accesses&&a733_typec_native_stop_result(&port)==0);
    if(which==22){
        uint64_t sample=0;current_task=1;typec_test_time=typec_shared_deadline-1;
        /* The shared live check samples just before its deadline. The native
         * time callback must also reject its own later sample at the limit. */
        typec_cross_clock=2;
        assert(port.bus_ops.now(&port,&sample)==0);
        assert(typec_deadline_crossed==1&&sample==typec_shared_deadline);
    }
    if(which==8||which==21)queue_owner[A733_PLATFORM_REGISTER_LOCK]=(void *)4;
    if(which==10){
        current_task=1;
        for(unsigned i=0;i<20;i++){
            typec_test_time+=25;
            assert(a733_typec_native_provider_stop_poll(&port)==0);
            assert(port.pin.id&&a733_typec_native_stop_result(&port)==0);
        }
    }
    unsigned power_terminal=0,provider_terminal=0,saw_drain=0,saw_contention=0;
    uint64_t transaction_deadline=port.bus.deadline;
    for(unsigned i=0;i<120000&&(!power_terminal||!provider_terminal);i++){
        /* A persistent high comparator has already completed a measurement.
         * Exercise its specified expiry directly instead of repeating it. */
        if(which==4&&port.provider.state==A733_TYPEC_DISCHARGE&&port.provider.measure_result)
            typec_test_time=port.provider.shutdown_deadline-25;
        typec_test_time+=25;current_task=2;
        if(!pmic.failed)(void)a733_pmic_poll(&pmic);
        current_task=3;
        int power=a733_typec_native_power_stop_poll(&port);
        if(which==21&&port.power_stop_deadline&&!saw_contention){
            assert(!power&&!port.power_fault&&typec_test_time<port.power_stop_deadline);
            assert(!atomic_load(&locks.retained));saw_contention=1;
            queue_owner[A733_PLATFORM_REGISTER_LOCK]=0;
        }
        if(power)power_terminal=1;
        current_task=1;
        int provider=a733_typec_native_provider_stop_poll(&port);
        if(provider)provider_terminal=1;
        if(which==2&&!atomic_load(&port.provider.revoked)){
            assert(port.bus.deadline==transaction_deadline);saw_drain=1;
        }
        if(stage>=8&&!atomic_load(&port.power_stopped))assert(port.pin.id);
        if(a733_typec_native_stop_result(&port)==1)assert(provider_terminal&&power_terminal);
    }
    assert(provider_terminal&&power_terminal);
    int expected=(which==1||which==2||which==9||which==10||which==15||which==17||which==20||which==21||(which>=23&&which<=27))?1:-1;
    assert(a733_typec_native_stop_result(&port)==expected);
    if(expected==1){
        assert(!port.pin.id&&!port.requests[0].id&&!port.requests[1].id);
        if(stage>=8)assert(atomic_load(&port.output_state)==1);
        if(stage>=1)assert(port.clock.id);
        if(stage>=2)assert(port.rail.id);
        if(stage==9)assert(port.provider.state==A733_TYPEC_OFF_RETAINED&&!port.bus.held);
        assert(!queue_owner[A733_PLATFORM_REGISTER_LOCK]&&!queue_owner[A733_PLATFORM_I2C1_LOCK]);
        if(which==2)assert(saw_drain);
    }else{
        if(stage>=8)assert(port.pin.id);
        /* A failed stop still gives the shared PMIC its two snapshot slots back (provider_stop_fault). */
        if(!pmic.failed)assert(!port.requests[0].id&&!port.requests[1].id);
    }
    if(which==3||which==7)assert(port.bus_fault&&port.bus.state==A733_TWI_FAULT);
    if(which==4)assert(atomic_load(&port.output_state)==1&&typec_test_time<deadline);
    if(which==18||which==19){
        assert(typec_deadline_crossed==1&&!typec_late_mmio&&port.bus_fault);
        assert(port.bus.deadline==transaction_deadline);
    }
    if(which==20)assert(!typec_pin_delay);
    if(which==21)assert(saw_contention);
    if(which==22)assert(!typec_late_mmio);
    accesses=typec_mmio_count;
    for(unsigned i=0;i<3;i++){
        current_task=3;assert(a733_typec_native_power_stop_poll(&port)!=0);
        current_task=1;assert(a733_typec_native_provider_stop_poll(&port)!=0);
        assert(a733_typec_native_stop_result(&port)==expected);
    }
    assert(accesses==typec_mmio_count);return 0;
}
