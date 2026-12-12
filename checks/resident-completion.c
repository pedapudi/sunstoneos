/* Production resident supervision with modeled service progress and WDT0.
 * The FreeRTOS shim supplies task context; no hardware is accessed. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "host_rtos.h"
#include "os.h"
#include "application.h"
static uint64_t ticks=12000000;
static unsigned reloads,finished,succeeded,fel_requests,lifetime=A733_LIFETIME_RESIDENT;
uint64_t a733_fault_pending;
uint64_t board_runtime_deadline_us(void){return UINT64_MAX;}
int os_watchdog_reload(void *owner){assert(owner==&ticks);++reloads;return 1;}
int os_watchdog_request_fel(void *owner){assert(owner==&ticks);++fel_requests;return 1;}
unsigned os_lifetime(void){return lifetime;}
int os_application_finished(void){return finished;}
int os_application_succeeded(void){return succeeded;}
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
#include SERVICES_SOURCE
static void task(void *argument)
{
    unsigned mode=*(unsigned *)argument;
    host_advance_us(1000000);ticks=host_counter();
    if(mode==0){ /* board_live refusal bypasses renewal entirely. */
        assert(!board_resident_completion_stop());
        assert(board_resident_stop_detail()==0xfff);
        return;
    }
    if(mode==1){ /* Completion cannot hide selected services that never report. */
        finished=succeeded=1;
        assert(board_resident_renew(&ticks,4*24000000)==1);
        assert(!reloads&&!board_resident_completion_stop());return;
    }
    for(unsigned i=0;i<OS_SERVICES;++i)board_service_progress(i);
    assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==1);
    if(mode>=6){ /* The host stop (SS_HOST_STOP_OP) while the application still runs. */
        if(mode==7)lifetime=A733_LIFETIME_RETURN;
        const int accepted=os_resident_host_stop();
        assert(accepted==(mode!=7));
        if(mode==8){host_advance_us(2000000);ticks=host_counter();} /* A stale service keeps its failure record. */
        else{host_advance_us(1000000);ticks=host_counter();for(unsigned i=0;i<OS_SERVICES;++i)board_service_progress(i);}
        const int result=board_resident_renew(&ticks,4*24000000);
        if(mode==6){
            assert(result==0&&reloads==1&&fel_requests==1&&board_resident_completion_stop());
            assert(board_resident_stop_detail()==0);
            a733_fault_pending=1; /* A later fault cannot retain the deliberate detail. */
            assert(board_resident_stop_detail()!=0);
        }else if(mode==7)assert(result==1&&reloads==2&&!fel_requests&&!board_resident_completion_stop());
        else assert(result==0&&reloads==1&&!fel_requests&&!board_resident_completion_stop()&&board_resident_stop_detail()!=0);
        return;
    }
    finished=1;succeeded=mode!=2;
    if(mode==3)a733_fault_pending=1;
    if(mode==4){host_advance_us(2000000);ticks=host_counter();} /* Stale service. */
    unsigned before=reloads;
    int result=board_resident_renew(&ticks,4*24000000);
    if(mode==3||mode==4){
        assert(result==0&&reloads==before&&!board_resident_completion_stop());
        if(mode==4)assert(board_resident_stop_detail()!=0);
        return;
    }
#ifdef SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH
    if(succeeded){
        assert(result==0&&reloads==before&&board_resident_completion_stop());
        assert(board_resident_stop_detail()==0);
        a733_fault_pending=1; /* A later fault cannot retain a successful detail. */
        assert(board_resident_stop_detail()!=0);
    }else assert(result==1&&!board_resident_completion_stop());
#else
    assert(result==1&&!board_resident_completion_stop());
    host_advance_us(1000000);ticks=host_counter();
    for(unsigned i=0;i<OS_SERVICES;++i)board_service_progress(i);
    assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==before+1);
#endif
}
int main(int argc,char **argv)
{
    assert(argc==2);unsigned mode=(unsigned)atoi(argv[1]);
    host_rtos_run(task,&mode,2,10000000);
    puts("PASS resident completion");return 0;
}
