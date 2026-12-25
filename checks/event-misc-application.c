/* Real application wait functions, with FreeRTOS task switching and the real
 * deadline runtime. Device producers and the board's liveness are modeled here. */
#include "host_rtos.h"
#include "../apps/os/application.h"
#include "application-limits.h"   /* OS_NO_DEADLINE_US, from apps/os/os.h (checks/event-misc-application.py) */
#include "sunstone_deadline.h"
#include "sunstone_notify.h"
#include "sunstone_gpio.h"
#include "wallclock.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static TaskHandle_t main_task;
static atomic_uint main_wake_pending;
static uint64_t os_application_window_us=1000000;
enum {OS_TASK_APPLICATION};
static unsigned complete,progresses,waits,race,past,certificates,refuse;
static uint64_t expected_sequence;
static void os_wake(TaskHandle_t);
static int board_service_blocked_until(unsigned service,uint64_t until)
{
    /* As apps/os/services.c: no certificate for a wait whose end and window have passed. */
    if(refuse){
        if(race)os_wake(main_task);
        return 0;
    }
    if(past){
        struct sunstone_deadline_record r;
        assert(sunstone_deadline_owner_record(main_task,&r)&&!r.failed&&!r.armed);
        expected_sequence=r.sequence+1;
        return until>host_time_us();
    }
    /* An application wait without a deadline of its own: the far deadline plus the application's window. */
    assert(service==OS_TASK_APPLICATION&&until==OS_NO_DEADLINE_US+os_application_window_us);
    if(race){complete=1;os_wake(main_task);}
    return 1;
}
/* As apps/os/services.c: the wait's end plus the window, never past the cutoff. */
static int board_service_blocked_wait(unsigned service,uint64_t until,uint64_t cutoff)
{++certificates;const uint64_t w=os_application_window_us;uint64_t limit=until>UINT64_MAX-w?UINT64_MAX:until+w;
 return board_service_blocked_until(service,limit<cutoff?limit:cutoff);}
static int board_live(void *unused){assert(!unused);return 1;}
void ss_progress(void){++progresses;}
_Noreturn void ss_fail(uint32_t site){fprintf(stderr,"failure %u\n",site);abort();}
static uint64_t time_generation;
static int publish_before_registration;
void ss_time_status(struct ss_time_status *status)
{
    *status=(struct ss_time_status){.generation=time_generation};
    if(publish_before_registration){
        publish_before_registration=0;
        ++time_generation;
        os_time_changed();
    }
}
int __real_sunstone_deadline_task_wait_until(uint64_t,unsigned);
int __wrap_sunstone_deadline_task_wait_until(uint64_t until,unsigned index)
{
    assert(index==SS_NOTIFY_DEADLINE);
    if(xTaskGetCurrentTaskHandle()==main_task)++waits;
    return __real_sunstone_deadline_task_wait_until(until,index);
}
static uint32_t gpio_edge;
uint32_t ss_pin_events(void){return gpio_edge;}
static uint64_t a733_smp_counter(void){return host_time_us()*24;}
#include "application-events.inc"
static int done(void){return complete;}
static void observe(void *unused)
{
    (void)unused;
    assert(!complete&&progresses==1&&waits==1);
    assert(eTaskGetState(main_task)==eBlocked);
}
static void publish(void *unused)
{(void)unused;complete=1;os_wake(main_task);}
static void owner(void *unused)
{
    (void)unused;main_task=xTaskGetCurrentTaskHandle();
    assert(sunstone_deadline_register());
    if(!race){host_run_at(1000000,observe,NULL);host_run_at(2000000,publish,NULL);}
    application_wait_for(done,WAIT_TASK,1);
    /* A publication during certification now reaches the registered waiter. */
    assert(complete&&progresses==1&&waits==1&&!main_wake_pending);
    assert(host_time_us()==(race?0u:2000000u));
    assert(!waiters);
}
static void publish_time(void *unused)
{
    (void)unused;
    ++time_generation;
    os_time_changed();
}
static void serial_irq(void *unused)
{
    (void)unused;
    BaseType_t woken=pdFALSE;
    os_application_serial_changed_from_isr(&woken);
    portYIELD_FROM_ISR(woken);
}
static int gpio_ready(void *unused){(void)unused;return gpio_edge;}
static void gpio_irq(void *unused)
{
    (void)unused;
    BaseType_t woken=pdFALSE;
    ++gpio_edge;
    os_application_changed_from_isr(WAIT_GPIO,&woken);
    portYIELD_FROM_ISR(woken);
}
static void serial_worker(void *unused)
{
    (void)unused;
    ss_serial_wait(ss_serial_events(),5000);
    assert(host_time_us()==1000&&!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));
    assert(os_application_wait_event(WAIT_GPIO,5000,gpio_ready,NULL)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(host_time_us()==2000);
    complete=1;
    vTaskSuspend(NULL);
}
static void serial_owner(void *unused)
{
    (void)unused;
    main_task=xTaskGetCurrentTaskHandle();
    assert(sunstone_deadline_register());
    uint32_t seen=ss_serial_events();
    os_application_serial_changed();
    ss_serial_wait(seen,5000);
    assert(!host_time_us()&&!main_wake_pending&&!waiters);
    assert(host_task_create("reader",serial_worker,NULL,5));
    host_irq_at(1000,serial_irq,NULL);
    ss_serial_wait(ss_serial_events(),5000);
    assert(!complete&&host_time_us()==1000);
    host_irq_at(1500,serial_irq,NULL);
    host_irq_at(2000,gpio_irq,NULL);
    assert(os_application_wait_event(WAIT_GPIO,5000,gpio_ready,NULL)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(complete&&host_time_us()==2000&&!waiters);
    assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));
    host_irq_at(2500,gpio_irq,NULL);
    host_irq_at(2700,serial_irq,NULL);
    assert(application_wait_until(3000)==SUNSTONE_DEADLINE_EXPIRED&&!main_wake_pending);
}
static void publish_usb(void *unused)
{(void)unused;os_application_usb_changed();}
static void usb_worker(void *unused)
{
    (void)unused;
    const uint64_t seen=ss_usb_generation();
    host_run_now(publish_usb,NULL);
    ss_usb_wait_since(seen,5000000);
    assert(!host_time_us()&&!waiters);

    host_run_at(1000,publish_time,NULL);
    host_run_at(2000,publish_usb,NULL);
    ss_usb_wait_since(ss_usb_generation(),5000000);
    assert(host_time_us()==2000&&!waiters&&!certificates);
    assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));

    host_run_at(3000,publish_usb,NULL);
    assert(application_wait_until(4000)==SUNSTONE_DEADLINE_EXPIRED);
    assert(host_time_us()>=4000&&!waiters);

    const unsigned all=SS_WAIT_USB|SS_WAIT_SERIAL|SS_WAIT_GPIO;
    struct ss_wait_set set=ss_wait_snapshot(all);
    assert(ss_wait_set_until(set,UINT64_MAX-1)==-1&&!waiters);
    const uint64_t now=host_time_us();
    xTaskNotifyGive(xTaskGetCurrentTaskHandle());
    host_irq_at(now+1000,serial_irq,NULL);
    assert(ss_wait_set_until(set,now+5000)==SS_WAIT_SERIAL&&host_time_us()==now+1000);
    host_run_now(publish_usb,NULL);
    assert(ss_wait_set_until(set,now+5000)==(SS_WAIT_USB|SS_WAIT_SERIAL)&&host_time_us()==now+1000);

    set=ss_wait_snapshot(all);
    host_irq_at(now+2000,gpio_irq,NULL);
    assert(ss_wait_set_until(set,now+5000)==SS_WAIT_GPIO&&host_time_us()==now+2000);
    assert(ss_wait_set_until(set,now+2000)==SS_WAIT_GPIO&&!waiters);
    set.sources&=~(SS_WAIT_GPIO|SS_WAIT_SERIAL);
    host_irq_at(now+2250,serial_irq,NULL);
    host_irq_at(now+2500,gpio_irq,NULL);
    host_run_at(now+3000,publish_usb,NULL);
    assert(ss_wait_set_until(set,now+5000)==SS_WAIT_USB&&host_time_us()==now+3000);
    assert(!waiters&&ulTaskNotifyTake(pdTRUE,0)==1);
    assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));

    main_task=xTaskGetCurrentTaskHandle();
    past=1;
    assert(sunstone_deadline_register());
    set=ss_wait_snapshot(all);
    host_run_at(now+4000,publish_usb,NULL);
    assert(ss_wait_set_until(set,now+5000)==SS_WAIT_USB&&host_time_us()==now+4000);
    assert(!waiters&&!main_wake_pending);
    set=ss_wait_snapshot(all);
    set.sources&=~SS_WAIT_USB;
    const unsigned before=waits;
    host_run_at(now+4500,publish_usb,NULL);
    assert(ss_wait_set_until(set,now+5000)==0&&host_time_us()==now+5000);
    assert(waits==before+1); /* A detached USB event must not interrupt the wait. */
    assert(!waiters&&main_wake_pending==MAIN_WAKE_USB&&!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));

    /* The USB event published during the non-USB wait stays pending for the next USB wait. */
    assert(application_wait_until(now+6000)==SUNSTONE_DEADLINE_NOTIFIED&&waits==before+1&&!main_wake_pending);
    host_run_now(publish_usb,NULL);
    assert(application_wait_until(now+6000)==SUNSTONE_DEADLINE_NOTIFIED&&waits==before+1&&!main_wake_pending);
    host_run_at(now+5500,publish_usb,NULL);
    assert(application_wait_until(now+6000)==SUNSTONE_DEADLINE_NOTIFIED&&host_time_us()==now+5500&&waits==before+2);
}
static void time_owner(void *unused)
{
    (void)unused;
    assert(!sunstone_deadline_registered());
    xTaskNotifyGive(xTaskGetCurrentTaskHandle());
    host_run_at(2000,publish_time,NULL);
    assert(ss_time_wait(0,5000000)==1);
    assert(host_time_us()==2000&&!waiters);
    assert(ulTaskNotifyTake(pdTRUE,0)==1);
    assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));

    publish_before_registration=1;
    assert(ss_time_wait(1,5000000)==1);
    assert(host_time_us()==2000&&!waiters);
    assert(ss_time_wait(2,3000)==0);
    assert(host_time_us()>=3000&&!waiters&&!waits);

    const uint64_t now=host_time_us();
    struct ss_wait_set set=ss_wait_snapshot(SS_WAIT_TIME|SS_WAIT_USB);
    host_run_at(now+1000,publish_time,NULL);
    assert(ss_wait_set_until(set,now+3000)==SS_WAIT_TIME);
    assert(host_time_us()==now+1000&&!waiters);
    set.sources&=~SS_WAIT_TIME;
    host_run_at(now+1500,publish_time,NULL);
    host_run_at(now+2000,publish_usb,NULL);
    assert(ss_wait_set_until(set,now+3000)==SS_WAIT_USB);
    assert(host_time_us()==now+2000&&!waiters);
}
/* sunstone_app.h: a deadline at or before the current time returns at once, however long ago it passed. A deadline
 * older than the supervision window took the board down from the main task (card run 1797314090040347818-1092737a). */
static void past_owner(void *unused)
{
    (void)unused;main_task=xTaskGetCurrentTaskHandle();
    assert(sunstone_deadline_register());
    assert(sunstone_deadline_wait_until(5000000)==SUNSTONE_DEADLINE_EXPIRED);
    const uint64_t now=host_time_us();
    const uint64_t ends[]={now,now-1,now-os_application_window_us-1,1,0};
    for(unsigned i=0;i<sizeof(ends)/sizeof(*ends);++i)
        assert(application_wait_event(ends[i],NULL,NULL,0,1)==SUNSTONE_DEADLINE_EXPIRED);
    assert(host_time_us()==now&&!waiters);
}
/* A wait past the time it was certified for (a device owner that has not finished): the main task blocks with no certificate,
 * so the supervisor stops renewing the watchdogs, and the owner's finish still ends it. */
static int finished(void *unused){(void)unused;return complete;}
static void overdue_owner(void *unused)
{
    (void)unused;main_task=xTaskGetCurrentTaskHandle();
    assert(sunstone_deadline_register());
    host_run_at(500000,publish_usb,NULL);
    host_run_at(1000000,publish,NULL);
    const unsigned before=certificates;
    (void)os_application_wait_overdue(finished,NULL);
    assert(complete&&certificates==before&&waits==1&&host_time_us()==1000000&&!waiters);
    assert(main_wake_pending==MAIN_WAKE_USB&&!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));
}
static void publish_from_isr(void *unused)
{
    (void)unused;
    BaseType_t woken=pdFALSE;
    complete=1;
    os_application_wake_task_from_isr(main_task,(long *)&woken);
    portYIELD_FROM_ISR(woken);
}
static void publish_usb_done(void *unused)
{
    (void)unused;
    complete=1;
    os_application_usb_changed();
}
/* Main-task private waits ignore unrelated USB events without dropping them, while
 * generic public waits, USB waits and USB result consumers still wake promptly. */
static void private_owner(void *unused)
{
    (void)unused;
    main_task=xTaskGetCurrentTaskHandle();
    assert(sunstone_deadline_register());
    xTaskNotifyGive(main_task);

    taskENTER_CRITICAL();
    assert(!os_application_wake_task_locked(main_task)&&!main_wake_pending);
    taskEXIT_CRITICAL();

    /* A USB event halfway through the request must leave just one certified sleep. */
    host_run_at(1000,publish_usb,NULL);
    host_run_at(2000,publish,NULL);
    assert(os_application_wait_ready(5000,finished,NULL)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(complete&&host_time_us()==2000&&waits==1&&certificates==1&&main_wake_pending==MAIN_WAKE_USB);
    struct sunstone_deadline_record r;
    assert(sunstone_deadline_owner_record(main_task,&r)&&!r.armed&&!r.failed);
    assert(r.sequence==expected_sequence&&r.deadline_us==5000&&r.woken_us==2000);

    /* An already pending USB hint survives a private interrupt and a timeout. */
    complete=0;
    host_irq_at(3000,publish_from_isr,NULL);
    assert(os_application_wait_unless(5000,done)==SUNSTONE_DEADLINE_NOTIFIED&&complete);
    complete=0;
    assert(os_application_wait_ready(4000,finished,NULL)==SUNSTONE_DEADLINE_EXPIRED);
    assert(host_time_us()==4000&&waits==3&&main_wake_pending==MAIN_WAKE_USB);
    os_wake(main_task);
    assert(main_wake_pending==(MAIN_WAKE_TASK|MAIN_WAKE_USB));
    assert(os_application_wait_ready(5000,finished,NULL)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(main_wake_pending==MAIN_WAKE_USB);
    ss_wait_until(5000);
    assert(!main_wake_pending&&waits==3&&certificates==3);

    /* Active USB waits and the final retirement in ss_finish use the USB source. */
    host_run_at(4500,publish_usb,NULL);
    ss_usb_wait(5000);
    assert(host_time_us()==4500&&waits==4);
    host_run_at(5000,publish_usb_done,NULL);
    application_wait_for(done,WAIT_USB,1);
    assert(complete&&host_time_us()==5000&&waits==5&&certificates==5&&!main_wake_pending&&!waiters);
    assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0)&&ulTaskNotifyTake(pdTRUE,0)==1);
}
static void sleep_hint(void *task)
{
    assert(eTaskGetState(task)==eBlocked);
    assert(!waiters);
    if(task==main_task){
        struct sunstone_deadline_record r;
        assert(main_wake_pending&&sunstone_deadline_owner_record(task,&r));
        assert(r.armed&&r.sequence==expected_sequence);
    }
    os_wake(task);
    if(task!=main_task)xTaskNotifyGiveIndexed(task,SS_NOTIFY_DEADLINE);
}
static void sleeper(void *unused)
{
    (void)unused;
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
    assert(!ss_sleep_until(OS_NO_DEADLINE_US)&&!ss_sleep_until(UINT64_MAX));
    assert(ss_sleep_until(0)&&!host_time_us());
    for(unsigned main=0;main<2;++main){
        if(main){
            main_task=self;
            assert(sunstone_deadline_register());
            os_wake(self); /* A hint before registration and one while blocked. */
        }
        xTaskNotifyGive(self);
        const uint64_t until=host_time_us()+3500+(main?os_application_window_us:0);
        host_run_at(until-2500,sleep_hint,self);
        assert(ss_sleep_until(until));
        const uint64_t now=host_time_us();
        assert(now>=until&&!waiters&&main_wake_pending==main);
        assert(ulTaskNotifyTake(pdTRUE,0)==1);
        assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));
        assert(ss_sleep_until(1)&&host_time_us()==now);
        if(main){
            struct sunstone_deadline_record r;
            assert(now==until&&certificates==1&&waits==1);
            assert(sunstone_deadline_owner_record(self,&r)&&!r.armed&&!r.failed);
            assert(r.sequence==expected_sequence&&r.deadline_us==until&&r.woken_us==until);
            assert(application_wait_until(now+1000)==SUNSTONE_DEADLINE_NOTIFIED);
            assert(!main_wake_pending&&!waiters&&certificates==1&&r.sequence==expected_sequence);
            complete=1;
            assert(application_wait_until_unless(now+1000,done)==SUNSTONE_DEADLINE_NOTIFIED);
            assert(!waiters&&certificates==1&&sunstone_deadline_owner_record(self,&r));
            assert(r.sequence==expected_sequence&&r.deadline_us==until&&r.woken_us==until);
            assert(waits==1&&host_time_us()==now);
        }else assert(!certificates&&!waits);
    }
    refuse=1;
    assert(!ss_sleep_until(host_time_us()+1000)&&!waiters);
    race=1;
    assert(application_wait_until(host_time_us()+1000)==SUNSTONE_DEADLINE_ERROR);
    assert(!waiters&&!main_wake_pending&&waits==1);
    assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0));
}
int main(int argc,char **argv)
{
    host_timer_handler(sunstone_deadline_irq);
    if(argc>1&&!strcmp(argv[1],"serial")){
        past=1;
        host_rtos_run(serial_owner,NULL,4,6000000);
        puts("PASS serial and GPIO interrupts wake both subscribers and leave unrelated waits alone");
        return 0;
    }
    if(argc>1&&!strcmp(argv[1],"usb")){
        host_rtos_run(usb_worker,NULL,4,6000000);
        puts("PASS USB changes before and after worker registration leave other waits alone");
        return 0;
    }
    if(argc>1&&!strcmp(argv[1],"sleep")){
        past=1;
        host_rtos_run(sleeper,NULL,4,6000000);
        puts("PASS timer sleeps preserve main task hints and match supervision records");
        return 0;
    }
    if(argc>1&&!strcmp(argv[1],"private")){
        past=1;
        host_rtos_run(private_owner,NULL,4,6000000);
        puts("PASS private waits ignore unrelated USB without losing hints and USB subscribers wake promptly");
        return 0;
    }
    if(argc>1&&!strcmp(argv[1],"overdue")){
        host_rtos_run(overdue_owner,NULL,4,6000000);
        puts("PASS an overdue wait carries no certificate and still ends with the call");
        return 0;
    }
    if(argc>1&&!strcmp(argv[1],"past")){
        past=1;
        host_rtos_run(past_owner,NULL,4,6000000);
        puts("PASS a wait whose deadline passed long ago returns at once");
        return 0;
    }
    if(argc>1&&!strcmp(argv[1],"time")){
        host_rtos_run(time_owner,NULL,4,6000000);
        puts("PASS UTC wait wakes an application task without a deadline slot and closes the publication race");
        return 0;
    }
    race=argc>1;
    host_rtos_run(owner,NULL,4,6000000);
    puts("PASS application blocks without an event and observes publication across wait registration");
}
