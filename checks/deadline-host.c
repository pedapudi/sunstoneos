/* Execute the common deadline implementation (runtime/deadline.c) and the service
 * supervisor (apps/os/services.c) on the real FreeRTOS kernel under the host
 * shim (checks/host/). Tasks, notifications, critical sections, the tick and the
 * compare timer are the kernel's and the shim's, not models written here; the
 * interleavings come from scheduled interrupts at exact virtual times.
 * Run as `deadline-host runtime` or `deadline-host services`: each scenario
 * needs the common code's fixed owner slots empty. Selected-port compilation is a
 * separate check, not a timing measurement. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "host_rtos.h"
#include "sunstone_deadline.h"

static struct sunstone_deadline_record record;
/* runtime/deadline.c calls this before each scan of the slots (SUNSTONE_DEADLINE_SCAN_CHECK): a scan inside a critical
 * section fails the run. */
void deadline_scan_check(void){assert(!host_critical_depth());}
static TaskHandle_t t1, t2;
static unsigned timer_fires;
static void count_fire(void){++timer_fires;sunstone_deadline_irq();}

static void hint(void *task)
{
    BaseType_t woken=pdFALSE;
    vTaskNotifyGiveFromISR((TaskHandle_t)task,&woken);
    portYIELD_FROM_ISR(woken);
}
static int pending_hint(void){return (int)ulTaskNotifyTake(pdTRUE,0);}
static void hint_index2(void *task)
{
    BaseType_t woken=pdFALSE;
    vTaskNotifyGiveIndexedFromISR((TaskHandle_t)task,2,&woken);
    portYIELD_FROM_ISR(woken);
}
/* An owner whose deadline waits use index 2 (sunstone_deadline_register_index), as the G2D and video decoder owners
 * do: an index-0 input during a wait neither ends it nor is taken by it, and a hint on index 2 ends it. */
static volatile int indexed_done;
static void indexed_owner(void *unused)
{
    (void)unused;
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
    assert(!sunstone_deadline_register_index(configTASK_NOTIFICATION_ARRAY_ENTRIES));
    assert(sunstone_deadline_register_index(2)&&sunstone_deadline_register_index(2)&&sunstone_deadline_register());
    assert(!sunstone_deadline_register_index(1));
    uint64_t at=host_time_us()+200;
    host_irq_at(at-100,hint,self);
    assert(sunstone_deadline_wait_until(at)==SUNSTONE_DEADLINE_EXPIRED&&host_time_us()==at);
    assert(ulTaskNotifyTake(pdTRUE,0)==1);
    at=host_time_us()+200;
    host_irq_at(at-100,hint_index2,self);
    assert(sunstone_deadline_wait_until(at)==SUNSTONE_DEADLINE_NOTIFIED&&host_time_us()==at-100);
    assert(!ulTaskNotifyTake(pdTRUE,0)&&!ulTaskNotifyTakeIndexed(2,pdTRUE,0));
    /* A wait that names its index waits on that index, not on the owner's. */
    at=host_time_us()+200;
    host_irq_at(at-100,hint,self);
    assert(sunstone_deadline_task_wait_until(at,0)==SUNSTONE_DEADLINE_NOTIFIED&&host_time_us()==at-100);
    indexed_done=1;
    vTaskSuspend(NULL);
}

/* The second owner of the simultaneous-owner case. */
static volatile unsigned woke_order[2],woke_count;
static volatile int owner2_result=99, owner2_registered, owner2_leftover=99;
static void owner2(void *unused)
{
    (void)unused;
    ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    owner2_registered=sunstone_deadline_register();
    owner2_result=sunstone_deadline_wait_until(160);
    woke_order[woke_count++]=2;
    owner2_leftover=(int)ulTaskNotifyTake(pdTRUE,0);
    vTaskSuspend(NULL);
}
static void deliver_kick(void *unused){(void)unused;host_deadline_deliver_kick();}
_Static_assert(SUNSTONE_DEADLINE_SLOTS>=3,"The race fixture uses two initial owners and the indexed owner");
static volatile int admitted[SUNSTONE_DEADLINE_SLOTS-1u];
static void admit(void *index){admitted[(uintptr_t)index]=sunstone_deadline_register();vTaskSuspend(NULL);}
static volatile int worker_done;
static bool local_worker;
static unsigned local_takes;
uint64_t sunstone_deadline_counter(uint64_t until)
{return local_worker?until*24:UINT64_MAX;}
int ss_kernel_notify_take_until(UBaseType_t index,uint64_t until)
{
    assert(local_worker&&index==2&&until>host_time_us()*24);
    ++local_takes;
    return 1;
}
static void unregistered_worker(void *unused)
{
    (void)unused;
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
    const uint64_t until=host_time_us()+200;
    const unsigned fires=timer_fires;
    host_irq_at(until-100,hint_index2,self);
    assert(sunstone_deadline_task_wait_until(until,2)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(host_time_us()==until-100);
    assert(sunstone_deadline_task_wait_until(until,2)==SUNSTONE_DEADLINE_EXPIRED);
    assert(host_time_us()>=until&&!sunstone_deadline_owner_slot(self));
    assert(timer_fires==fires);
    local_worker=true;
    xTaskNotifyGiveIndexed(self,2);
    uint64_t now=host_time_us();
    assert(sunstone_deadline_task_wait_until(now-1,2)==SUNSTONE_DEADLINE_EXPIRED);
    assert(sunstone_deadline_task_wait_until(now,2)==SUNSTONE_DEADLINE_EXPIRED);
    assert(!local_takes&&ulTaskNotifyTakeIndexed(2,pdTRUE,0)==1&&host_time_us()==now);
    assert(sunstone_deadline_task_wait_until(now+1,2)==SUNSTONE_DEADLINE_NOTIFIED&&local_takes==1);
    local_worker=false;
    worker_done=1;
    vTaskSuspend(NULL);
}
/* Another task writes the first owner's task-local pointer, here to the second owner's slot. */
static void *intruder_value;
static void intruder(void *unused){(void)unused;vTaskSetThreadLocalStoragePointer(t1,SUNSTONE_DEADLINE_TLS,intruder_value);vTaskSuspend(NULL);}

static void runtime_cases(void *unused)
{
    (void)unused;
    t1=xTaskGetCurrentTaskHandle();
    assert(host_time_us()==100);
    /* Waiting before registration is refused. */
    assert(sunstone_deadline_wait_until(120)==SUNSTONE_DEADLINE_ERROR);
    assert(sunstone_deadline_register()&&sunstone_deadline_register());
    /* Exact expiry: the compare timer wakes the owner at its deadline. */
    assert(sunstone_deadline_wait_until(120)==SUNSTONE_DEADLINE_EXPIRED);
    assert(host_time_us()==120&&timer_fires==1);
    t2=host_task_create("owner2",owner2,NULL,2);
    assert(sunstone_deadline_owner_record(t1,&record)&&record.sequence==1&&record.woken_us==120&&!record.armed&&!record.failed&&!host_timer_compare_us());
    /* Another task's progress report cannot clear this owner's state. */
    sunstone_deadline_owner_progress(t2);
    assert(sunstone_deadline_owner_record(t1,&record)&&record.woken_us==120&&!record.failed);
    sunstone_deadline_owner_progress(t1);
    /* A device hint ends the wait before the deadline. */
    host_irq_at(130,hint,t1);
    assert(sunstone_deadline_wait_until(140)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(sunstone_deadline_owner_record(t1,&record)&&!record.armed&&record.woken_us==130);
    /* A cancelled compare fires once and notifies no idle slot. */
    {uint64_t gives=host_gives_total();host_advance_us(10);assert(host_time_us()==140&&host_gives_total()==gives&&!host_timer_compare_us());}
    /* Two owners arm before CPU0 receives its coalesced SGI. Each due IRQ wakes only
     * one owner, and migration changes no ownership. */
    host_deadline_defer_kicks(1);
    host_run_at(150,deliver_kick,NULL);
    xTaskNotifyGive(t2);
    {uint64_t before=timer_fires;
     assert(sunstone_deadline_wait_until(160)==SUNSTONE_DEADLINE_EXPIRED);
     woke_order[woke_count++]=1;
     vTaskDelay(1);
     /* Equal priorities run in wake order: the earlier slot is woken first. */
     assert(woke_count==2&&woke_order[0]==1&&woke_order[1]==2);
     assert(owner2_registered&&owner2_result==SUNSTONE_DEADLINE_EXPIRED&&owner2_leftover==0);
     assert(timer_fires-before==2&&host_max_gives_per_isr()==1&&!pending_hint()&&!host_timer_compare_us());}
    host_deadline_defer_kicks(0);
    sunstone_deadline_owner_progress(t1);
    /* An external hint wakes the task as the timer wins cancellation: the leftover
     * hint must not leak into the next wait. */
    {uint64_t at=host_time_us()+500;
     host_irq_at(at,hint,t1);
     assert(sunstone_deadline_wait_until(at)==SUNSTONE_DEADLINE_EXPIRED);
     assert(!pending_hint());}
    sunstone_deadline_owner_progress(t1);
    /* The timer is armed before the notification-take call while a completion hint is
     * already pending: the wait returns at once, notified. */
    {uint64_t at=host_time_us()+500;
     xTaskNotifyGive(t1);
     assert(sunstone_deadline_wait_until(at)==SUNSTONE_DEADLINE_NOTIFIED);
     assert(host_timer_compare_us()==at&&!pending_hint());
     {uint64_t gives=host_gives_total();host_advance_us(500);assert(host_time_us()==at&&host_gives_total()==gives);}
     assert(sunstone_deadline_wait_until(UINT64_MAX)==SUNSTONE_DEADLINE_ERROR);
     assert(sunstone_deadline_owner_record(t1,&record)&&record.failed);
     sunstone_deadline_owner_progress(t2);
     assert(sunstone_deadline_owner_record(t1,&record)&&record.failed);
     sunstone_deadline_owner_progress(t1);
     assert(sunstone_deadline_owner_record(t1,&record)&&!record.failed);
     assert(sunstone_deadline_wait_until(at)==SUNSTONE_DEADLINE_EXPIRED);}
    /* Bound once: a second registration keeps the slot the task holds. */
    {void *mine=pvTaskGetThreadLocalStoragePointer(NULL,SUNSTONE_DEADLINE_TLS);
     assert(mine&&sunstone_deadline_register()&&pvTaskGetThreadLocalStoragePointer(NULL,SUNSTONE_DEADLINE_TLS)==mine);
     /* After another task writes this task's pointer, the pointer names a slot this task does not own: registration
      * and waits are refused, and the other owner's slot is untouched. */
     intruder_value=pvTaskGetThreadLocalStoragePointer(t2,SUNSTONE_DEADLINE_TLS);
     assert(intruder_value&&intruder_value!=mine);
     assert(host_task_create("intruder",intruder,NULL,3));
     assert(pvTaskGetThreadLocalStoragePointer(NULL,SUNSTONE_DEADLINE_TLS)==intruder_value);
     assert(!sunstone_deadline_register());
     assert(sunstone_deadline_wait_until(host_time_us()+100)==SUNSTONE_DEADLINE_ERROR);
     assert(sunstone_deadline_owner_record(t2,&record)&&!record.failed&&!record.armed);
     vTaskSetThreadLocalStoragePointer(NULL,SUNSTONE_DEADLINE_TLS,mine);
     assert(sunstone_deadline_register());}
    /* An owner with its own deadline index takes the third slot. The owner count (the leak check's, apps/os/pools.c)
     * follows each slot taken and none refused. */
    assert(sunstone_deadline_owners()==2);
    assert(host_task_create("indexed",indexed_owner,NULL,3));
    while(!indexed_done)vTaskDelay(1);
    assert(sunstone_deadline_owners()==3);
    /* Fill the selected declaration after the three existing owners, then
     * refuse the next owner. Every attempted task must actually exist. */
    const unsigned available=SUNSTONE_DEADLINE_SLOTS-3u;
    for(unsigned i=0;i<available;++i)assert(host_task_create("owner",admit,(void *)(uintptr_t)i,3));
    assert(host_task_create("overflow",admit,(void *)(uintptr_t)available,3));
    for(unsigned i=0;i<available;++i)assert(admitted[i]==1);
    assert(admitted[available]==0);
    assert(sunstone_deadline_owners()==SUNSTONE_DEADLINE_SLOTS);
    /* Every recorded slot is held. The CPU0 worker still takes its event
     * and a finite timeout, with no slot or compare publication. */
    assert(host_task_create("worker",unregistered_worker,NULL,3));
    while(!worker_done)vTaskDelay(1);
    assert(!host_critical_depth());
    puts("PASS deadline arm, notification-before-sleep, exact expiry, cancellation, simultaneous owners, task-handle identity, slot bound once through the task-local pointer, a foreign pointer refused, fixed admission, owner progress, and an owner whose waits use index 2 neither ended nor emptied by an index-0 input");
}

/* Execute the real service supervisor against the same runtime state. */
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
/* Service and task IDs come from apps/os/os-services.h. USB0's board-service window is shortened for the model; the
 * optional services are not opened, so only the core tasks (the PMIC, USB0, the application and thermal) are watched. */
#include "os-services.h"
#define OS_RENEW_US 1000000u
struct os_task_row { const char *name; uint64_t window_us; };
const struct os_task_row os_task_rows[OS_TASKS]={
    {"pmic",1000000},{"usb0",100},{"typec",1000000},{"power",1000000},
    {"usb2",1000000},{"application",0},OS_TASK_TABLE};
static int os_application_stopped(void){return 0;}
static int os_watchdog_reload(void *owner){(void)owner;return 1;}
int os_watchdog_policy(void *owner,int running){(void)owner;(void)running;return 1;}
/* The NPU service is in every image; it is not opened here, so its finished state is never asked. */
static int os_npu_complete(void){return 0;}
/* The GPU queue is in every image; with no GPU fault its state is idle (0). */
#define OS_STOP_DETAIL_GPU_LOSS UINT64_C(0x4750554c)
static unsigned os_gpu_queue_state(void){return 0;}
extern uint64_t os_application_window_us;     /* apps/os/os.h; services.c defines it */
static const struct { void (*main)(void); } ss_application={(void (*)(void))1};
#ifndef SERVICES_SOURCE
#define SERVICES_SOURCE "../apps/os/services.c"
#endif
#include SERVICES_SOURCE

static void healthy_is(uint64_t at,int want)
{assert(host_time_us()==at);assert(os_services_healthy(at)==want);}
static void check_future_alarm(void *unused)
{(void)unused;assert(host_timer_compare_us()==12000);healthy_is(10000,1);}
static void check_woken_owner(void *unused){(void)unused;healthy_is(12000,1);}
static void check_lost_alarm_inside(void *unused){(void)unused;healthy_is(13100,1);}
static void check_lost_alarm_late(void *unused){(void)unused;healthy_is(13101,0);}
static void check_lost_alarm_delivered(void *unused){(void)unused;healthy_is(13102,0);}
static void other_task_progress(void *unused)
{
    (void)unused;
    assert(!board_service_blocked_until(1,20000));
    board_service_progress(1);
    assert(os_services_healthy(host_time_us())==0);
}
static void other_task_blocked(void *unused){(void)unused;assert(!board_service_blocked_until(1,20000));}

static void services_cases(void *unused)
{
    (void)unused;
    t1=xTaskGetCurrentTaskHandle();
    assert(host_time_us()==100);
    assert(board_service_deadline_register(1));
    for(unsigned i=0;i<OS_TASKS;++i)board_service_progress(i);
    assert(os_services_healthy(host_time_us())==1);
    host_run_now(other_task_blocked,NULL);
    host_advance_us(9900);
    assert(os_services_healthy(host_time_us())==0);
    assert(board_service_blocked_until(1,20000));
    assert(os_services_healthy(host_time_us())==0); /* Declaration alone cannot renew. */
    host_run_at(10000,check_future_alarm,NULL);   /* Actual future alarm. */
    host_run_at(12000,check_woken_owner,NULL);    /* Woken owner not yet scheduled. */
    assert(sunstone_deadline_wait_until(12000)==SUNSTONE_DEADLINE_EXPIRED);
    assert(os_services_healthy(host_time_us())==1); /* Cancelled, before device check. */
    /* The supervisor samples between certification and arming. Progress
     * from 100 us is stale, but the previous alarm woke us at 12000 us. */
    assert(board_service_blocked_until(1,21000));
    healthy_is(12000,1);
    assert(board_service_blocked_until(1,22000));
    healthy_is(12000,1);
    host_advance_us(101);
    healthy_is(12101,0); /* The observation window still began at 12000. */
    host_run_now(other_task_progress,NULL);
    board_service_progress(1);assert(os_services_healthy(host_time_us())==1);
    /* A certificate for the next sequence cannot reuse an older completed wait. */
    assert(board_service_blocked_until(1,14000));
    host_advance_us(101);assert(host_time_us()==12202);
    assert(os_services_healthy(host_time_us())==0);
    /* A matured hold supplies its own bounded observation certificate. */
    assert(sunstone_deadline_wait_until(12200)==SUNSTONE_DEADLINE_EXPIRED);
    assert(os_services_healthy(host_time_us())==1);
    host_advance_us(101);assert(host_time_us()==12303);
    assert(os_services_healthy(host_time_us())==0);
    board_service_progress(1);
    assert(board_service_blocked_until(1,12400));
    assert(sunstone_deadline_wait_until(12300)==SUNSTONE_DEADLINE_EXPIRED);
    assert(board_service_blocked_until(1,15000)); /* The old cutoff still applies. */
    host_advance_us(97);assert(host_time_us()==12400);
    assert(os_services_healthy(host_time_us())==0); /* Operation cutoff. */
    board_service_progress(1);assert(os_services_healthy(host_time_us())==1);
    assert(board_service_blocked_until(1,13000));
    assert(sunstone_deadline_wait_until(UINT64_MAX)==SUNSTONE_DEADLINE_ERROR);
    assert(os_services_healthy(host_time_us())==0); /* Failed waiter is sticky. */
    board_service_progress(1);assert(os_services_healthy(host_time_us())==1);
    assert(board_service_blocked_until(1,20000));
    /* The alarm programmed for 13000 reaches the CPU only at 13102. */
    host_timer_hold_until(13102);
    host_run_at(13100,check_lost_alarm_inside,NULL);
    host_run_at(13101,check_lost_alarm_late,NULL);
    host_run_at(13102,check_lost_alarm_delivered,NULL);
    assert(sunstone_deadline_wait_until(13000)==SUNSTONE_DEADLINE_EXPIRED);
    assert(host_time_us()==13102);
    host_timer_hold_until(0);
    assert(os_services_healthy(host_time_us())==0);
    board_service_progress(1);assert(os_services_healthy(host_time_us())==1);
    /* A wait's certificate (board_service_blocked_wait): the wait expires and the owner keeps its window (100 us) to
     * report; a certificate at the wait's own end would be stale at the expiry. */
    uint64_t t=host_time_us();
    assert(board_service_blocked_wait(1,t+200,UINT64_MAX));
    assert(sunstone_deadline_wait_until(t+200)==SUNSTONE_DEADLINE_EXPIRED);
    assert(os_services_healthy(host_time_us())==1);
    host_advance_us(99);assert(os_services_healthy(host_time_us())==1);
    host_advance_us(1);assert(host_time_us()==t+300&&os_services_healthy(host_time_us())==0);
    board_service_progress(1);assert(os_services_healthy(host_time_us())==1);
    /* The caller's own cutoff stays hard: a lost or late alarm cannot extend it. */
    t=host_time_us();
    assert(board_service_blocked_wait(1,t+100,t+150));
    assert(sunstone_deadline_wait_until(t+100)==SUNSTONE_DEADLINE_EXPIRED);
    host_advance_us(49);assert(os_services_healthy(host_time_us())==1);
    host_advance_us(1);assert(os_services_healthy(host_time_us())==0);
    board_service_progress(1);assert(os_services_healthy(host_time_us())==1);
    /* A new wait supersedes the previous limit only after it arms. */
    t=host_time_us();
    assert(board_service_blocked_wait(1,t+200,UINT64_MAX));
    assert(sunstone_deadline_wait_until(t+200)==SUNSTONE_DEADLINE_EXPIRED);
    assert(board_service_blocked_wait(1,t+400,UINT64_MAX));
    healthy_is(t+200,1);
    assert(sunstone_deadline_wait_until(t+400)==SUNSTONE_DEADLINE_EXPIRED);
    healthy_is(t+400,1);
    /* Even before arming, a shorter pending cutoff is binding. */
    assert(board_service_blocked_until(1,t+450));
    host_advance_us(49);healthy_is(t+449,1);
    host_advance_us(1);healthy_is(t+450,0);
    assert(!host_critical_depth());
    puts("PASS service owner binding, actual-wait sequence, mature holds, lost/late alarm bounds, operation expiry, failed-wait progress and wait certificates with the service window");
}
int main(int argc,char **argv)
{
    int services=argc>1&&!strcmp(argv[1],"services");
    assert(argc>1&&(services||!strcmp(argv[1],"runtime")));
    host_timer_handler(count_fire);
    host_set_time_us(100);
    host_rtos_run(services?services_cases:runtime_cases,NULL,2,1000000);
    return 0;
}
