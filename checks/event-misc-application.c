/* Real application wait functions, with FreeRTOS task switching and the real
 * deadline runtime. Device producers and the session are modeled here. */
#include "host_rtos.h"
#include "sunstone_deadline.h"
#include "sunstone_notify.h"
#include "sunstone_stack_callbacks.h"
#include "wallclock.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static TaskHandle_t main_task;
static atomic_uint main_wake_pending;
static struct {struct {uint64_t deadline_us;} session;} board;
static uint64_t os_application_window_us=1000000;
enum {OS_SERVICE_APPLICATION};
static atomic_uint_fast64_t finish_by;
static unsigned complete,progresses,waits,race;
static void os_wake(TaskHandle_t);
static int board_service_blocked_until(unsigned service,uint64_t until)
{
    assert(service==OS_SERVICE_APPLICATION&&until==5000000);
    if(race){complete=1;os_wake(main_task);}
    return 1;
}
/* As apps/os/services.c: the wait's end plus the window, within the session. */
static int board_service_blocked_wait(unsigned service,uint64_t until,uint64_t cutoff)
{const uint64_t w=os_application_window_us,end=board.session.deadline_us;uint64_t limit=until>UINT64_MAX-w?UINT64_MAX:until+w;
 if(cutoff>end)cutoff=end;return board_service_blocked_until(service,limit<cutoff?limit:cutoff);}
static int ss_live(void){return 1;}
static uint64_t a733_smp_counter(void){return host_counter();}
static void ss_progress(void){++progresses;}
static _Noreturn void ss_fail(uint32_t site){fprintf(stderr,"failure %u\n",site);abort();}
unsigned sunstone_deadline_notify_index(void){return SS_NOTIFY_DEADLINE;}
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
int __real_sunstone_deadline_wait_until(uint64_t);
int __wrap_sunstone_deadline_wait_until(uint64_t until)
{++waits;return __real_sunstone_deadline_wait_until(until);}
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
    (void)unused;main_task=xTaskGetCurrentTaskHandle();board.session.deadline_us=5000000;
    atomic_store(&finish_by,4000000);
    assert(sunstone_deadline_register());
    if(!race){host_run_at(1000000,observe,NULL);host_run_at(2000000,publish,NULL);}
    application_wait_for(done,1);
    assert(complete&&progresses==1&&waits==(race?0u:1u));
    assert(host_time_us()==(race?0u:2000000u));
    assert(!waiters);
}
static void publish_time(void *unused)
{
    (void)unused;
    ++time_generation;
    os_time_changed();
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
}
int main(int argc,char **argv)
{
    host_timer_handler(sunstone_deadline_irq);
    if(argc>1&&!strcmp(argv[1],"time")){
        host_rtos_run(time_owner,NULL,4,6000000);
        puts("PASS UTC wait wakes an application task without a deadline slot and closes the publication race");
        return 0;
    }
    race=argc>1;
    host_rtos_run(owner,NULL,4,6000000);
    puts("PASS application blocks without an event and observes publication across wait registration");
}
