/* Production resident supervision with modeled service progress and WDT0.
 * The FreeRTOS shim supplies task context; no hardware is accessed. The
 * second argument is the application's finish time: nonzero for a bounded
 * session, whose completion requests the stop routine's DEADLINE ending (D2)
 * as the stop-on-finish diagnostic's does, and renewal goes on into the stop. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "host_rtos.h"
#include "os.h"
#include "application.h"
#include "sunstone_session.h"
static uint64_t ticks=12000000;
static unsigned reloads,finished,succeeded,deadline_requests;
/* Declared weak as apps/os/services.c declares it, before this definition. */
int os_stop_deadline_request(void) __attribute__((weak));
int os_stop_deadline_request(void){++deadline_requests;return 1;}
static uint64_t finish_by;
#ifdef SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH
#define STOPS 1
#else
#define STOPS (finish_by!=0)
#endif
uint64_t a733_fault_pending;
uint64_t board_runtime_deadline_us(void){return UINT64_MAX;}
int os_watchdog_reload(void *owner){assert(owner==&ticks);++reloads;return 1;}
/* The GP2 policy word (apps/os/watchdog.c): the running value is written once every service reported, only in a session
 * with no end (no run time and not the stop-on-finish diagnostic), so a bounded session's hang keeps the warm path. */
static int policy_word;static unsigned policy_writes;
int os_watchdog_policy(void *owner,int running)
{assert(owner==&ticks);if(running!=policy_word){++policy_writes;policy_word=running;}return 1;}
const struct ss_run_fact *os_session_run(void){static struct ss_run_fact run;run.run_us=finish_by?1000000:0;return &run;}
int os_application_finished(void){return finished;}
int os_application_succeeded(void){return succeeded;}
uint64_t os_application_finish_by_us(void){return finish_by;}
int os_npu_complete(void){return 0;}
static void model_main(const struct ss_grant *grant){(void)grant;}
const struct ss_application ss_application={.name="model",.main=model_main};
const struct os_session *os_session_admitted(void)
{
#define EVERY(name,bit,with) |OS_GRANT_##name
    static const struct os_session s={.board={.workload=4},.granted=0 OS_GRANT_ROWS(EVERY)};
#undef EVERY
    return &s;
}
const struct os_service os_services[OS_SERVICES]={
    {"pmic",1000000},{"usb0",1000000},{"typec",1000000},
    {"power",1000000},{"usb2",1000000},{"application",1000000},OS_SERVICE_TABLE};
/* Every image links the GPU queue; with no GPU fault and no waiting recognizer its state is idle (0). */
unsigned os_gpu_queue_state(void){return 0;}
#include SERVICES_SOURCE
static void task(void *argument)
{
    unsigned mode=*(unsigned *)argument;
    host_advance_us(1000000);ticks=host_counter();
    if(mode==0){ /* board_live refusal bypasses renewal entirely. */
        assert(board_resident_stop_detail()==(STOPS?0xfff:0));
        return;
    }
    if(mode==1){ /* Completion cannot hide selected services that never report. */
        finished=succeeded=1;
        assert(board_resident_renew(&ticks,4*24000000)==1);
        assert(!reloads&&!deadline_requests&&!policy_writes);return;
    }
    for(unsigned i=0;i<OS_SERVICES;++i)board_service_progress(i);
    assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==1);
    assert(policy_word==!STOPS&&policy_writes==(unsigned)!STOPS);
    finished=1;succeeded=mode!=2;
    if(mode==3)a733_fault_pending=1;
    if(mode==4){host_advance_us(2000000);ticks=host_counter();} /* Stale service. */
    unsigned before=reloads;
    int result=board_resident_renew(&ticks,4*24000000);
    if(mode==3||mode==4){
        assert(result==0&&reloads==before&&!deadline_requests);
        if(mode==4)assert(board_resident_stop_detail()!=0);
        return;
    }
    if(STOPS&&succeeded){
        /* The completion is a stop request, not a renewal that stops: this pass renewed nothing new (OS_RENEW_US). */
        assert(result==1&&reloads==before&&deadline_requests==1);
    }else if(STOPS)assert(result==1&&!deadline_requests);
    else{
        assert(result==1&&!deadline_requests);
        host_advance_us(1000000);ticks=host_counter();
        for(unsigned i=0;i<OS_SERVICES;++i)board_service_progress(i);
        assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==before+1);
    }
}
int main(int argc,char **argv)
{
    assert(argc==3);unsigned mode=(unsigned)atoi(argv[1]);
    finish_by=strtoull(argv[2],NULL,0);
    host_rtos_run(task,&mode,2,10000000);
    puts("PASS resident completion");return 0;
}
