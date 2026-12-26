/* Production resident supervision with modeled service progress and WDT0.
 * The FreeRTOS shim supplies task context; no hardware is accessed. The
 * application's completion does not stop the OS: renewal goes on after it. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "host_rtos.h"
#include "os.h"
#include "boot-timeline.h"
#include "application.h"
static uint64_t ticks=12000000;
static unsigned reloads,finished,succeeded;
uint64_t a733_fault_pending;
int os_watchdog_reload(void *owner){assert(owner==&ticks);++reloads;return 1;}
/* The GP2 policy word (apps/os/watchdog.c): the running value is asked for once every service has reported (the
 * watchdog unit writes the card's word only on a card boot). */
static int policy_word;static unsigned policy_writes;
int os_watchdog_policy(void *owner,int running)
{assert(owner==&ticks);if(running!=policy_word){++policy_writes;policy_word=running;}return 1;}
int os_application_finished(void){return finished;}
int os_application_stopped(void){return finished;}
int os_npu_complete(void){return 0;}
static void model_main(void){}
const struct ss_application ss_application={.name="model",.main=model_main};
const struct os_task_row os_task_rows[OS_TASKS]={
    {"pmic",1000000},{"usb0",1000000},{"typec",1000000},
    {"power",1000000},{"usb2",1000000},{"application",0},OS_TASK_TABLE};
/* Every image links the GPU queue; with no GPU fault and no waiting recognizer its state is idle (0). */
unsigned os_gpu_queue_state(void){return 0;}
/* The supervisor's pass at the instant an open reads the clock for its services' first report. */
int board_resident_renew(void *,uint64_t);
static int supervise_in_open;
static uint64_t open_counter(void)
{
    if(supervise_in_open){supervise_in_open=0;assert(board_resident_renew(&ticks,0)==1);}
    return host_counter();
}
#define a733_smp_counter open_counter
#include SERVICES_SOURCE
#undef a733_smp_counter
/* The storage service's startup pass, which services.c declares weak: when it settled, in the supervisor's
 * microseconds; 0 before (mode 7). */
static uint64_t volume_settled_us=1;
uint64_t os_storage_settled_us(void){return volume_settled_us;}
static TaskHandle_t main_task;
TaskHandle_t os_application_main_task(void){return main_task;}
static BaseType_t app_tag(void *arg){(void)arg;return pdPASS;}
static struct ss_worker_watch watch[2];
static uint32_t token[2];
static void arm_worker(void *arg)
{
    unsigned i=(uintptr_t)arg;
    struct ss_worker_watch *w=&watch[i];
    assert(!ss_worker_watch_arm(w,20000)); /* Untagged OS task. */
    vTaskSetApplicationTaskTag(NULL,app_tag);
    uint32_t old=ss_worker_watch_arm(w,20000);
    static struct ss_worker_watch duplicate;
    assert(old&&!ss_worker_watch_arm(w,20000)&&!ss_worker_watch_arm(&duplicate,20000));
    assert(!ss_worker_watch_disarm(w,old));
    token[i]=ss_worker_watch_arm(w,20000);
    assert(token[i]&&ss_worker_progress(w,old)<0&&ss_worker_watch_disarm(w,old)<0);
}
static unsigned completed,healthy;
static struct a733_boot_timeline timeline;
static void advance_worker(void *arg)
{
    unsigned i=(uintptr_t)arg;
    assert(!ss_worker_progress(&watch[i],token[i]));
    ++completed;
}
static void task(void *argument)
{
    unsigned mode=*(unsigned *)argument;
    host_advance_us(1000000);ticks=host_counter();
    if(mode==0){ /* board_live refusal bypasses renewal entirely. */
        assert(board_resident_stop_detail()==0);
        return;
    }
    if(mode==1){ /* Completion cannot hide selected services that never report. */
        finished=succeeded=1;
        assert(board_resident_renew(&ticks,4*24000000)==1);
        assert(!reloads&&!policy_writes);return;
    }
    if(mode==6){ /* An optional service opened after the first expiry is watched only once its windows run. */
        static const uint8_t follows[OS_TASKS]=OS_TASK_SERVICES;
        for(unsigned i=0;i<OS_TASKS;++i)if(follows[i]>=OS_SERVICE_COUNT||service_class[follows[i]]==OS_CORE)board_service_progress(i);
        assert(board_resident_renew(&ticks,0)==1);
        assert(os_service_status(OS_SERVICE_THERMAL)==OS_READY && os_service_status(OS_SERVICE_RADIO)==OS_UNSTARTED);
        supervise_in_open=1;
        assert(os_service_open(OS_SERVICE_RADIO)==0&&!supervise_in_open);
        assert(os_service_status(OS_SERVICE_RADIO)==OS_REQUESTED);
        /* A fault reported while the owner brings the service up is final. */
        os_service_absent(OS_SERVICE_RADIO);os_service_ready(OS_SERVICE_RADIO);
        assert(os_service_failed(OS_SERVICE_RADIO)&&os_service_open(OS_SERVICE_RADIO)==-1);
        return;
    }
    if(mode==7){ /* The radio's tasks wait for the volume: a mount slower than their window does not stop the renewal. */
        static const uint8_t follows[OS_TASKS]=OS_TASK_SERVICES;
        volume_settled_us=0;
        for(unsigned i=0;i<OS_TASKS;++i)if(follows[i]>=OS_SERVICE_COUNT||service_class[follows[i]]==OS_CORE)board_service_progress(i);
        assert(board_resident_renew(&ticks,0)==1);
        assert(os_service_open(OS_SERVICE_RADIO)==0);
        const unsigned before=reloads;
        /* 2.4 s of card open and mount, twice the radio's window, with every other task reporting. */
        for(unsigned step=0;step<4;++step){
            host_advance_us(600000);ticks=host_counter();
            for(unsigned i=0;i<OS_TASKS;++i)if(i!=OS_TASK_RADIO&&i!=OS_TASK_NETWORK)board_service_progress(i);
            assert(board_resident_renew(&ticks,0)==1);
        }
        assert(reloads>=before+2);   /* renewed once per OS_RENEW_US */
        /* The windows start at the settlement: 0.6 s after it the radio's silence is inside them, 1.2 s after it not. */
        volume_settled_us=host_counter()/24;
        for(unsigned step=0;step<2;++step){
            host_advance_us(600000);ticks=host_counter();
            for(unsigned i=0;i<OS_TASKS;++i)if(i!=OS_TASK_RADIO&&i!=OS_TASK_NETWORK)board_service_progress(i);
            assert(board_resident_renew(&ticks,0)==!step);
        }
        assert(board_resident_stop_detail()==OS_TASK_RADIO+1u);
        return;
    }
    for(unsigned i=0;i<OS_TASKS;++i)board_service_progress(i);
    assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==1);
    assert(policy_word==1&&policy_writes==1);
    if(mode==8||mode==9||mode==10){
        main_task=xTaskGetCurrentTaskHandle();
        vTaskSetApplicationTaskTag(NULL,app_tag);
        assert(!ss_worker_watch_arm(&watch[0],20000));
        assert(board_service_deadline_register(OS_TASK_APPLICATION));
        TaskHandle_t a=host_server_create("stalled",3),b=host_server_create("live",3);
        host_call(a,arm_worker,NULL);
        host_call(b,arm_worker,(void *)1);
        host_advance_us(20000);
        assert(board_resident_renew(&ticks,0)==1); /* Exactly at the window. */
        host_call(b,advance_worker,(void *)1);
        if(mode==10)host_call(a,advance_worker,NULL);
        assert(ss_worker_progress(&watch[0],token[0])<0);
        assert(ss_worker_watch_disarm(&watch[0],token[0])<0);
        host_advance_us(1000);
        board_service_progress(OS_TASK_APPLICATION);
        finished=mode==9;
        healthy=board_resident_renew(&ticks,0);
        if(mode==10){assert(healthy==1&&completed==2);return;}
        assert(!healthy&&completed==1);
        uint64_t record=board_resident_stop_record();
        assert((uint32_t)record==token[0]&&record>>60==8&&((record>>32)&0xffffff)==21);
        assert(board_resident_stop_detail()==OS_TASK_APPLICATION+1);
        uint32_t rtc[]={
            [SUNSTONE_CRUMB_FAULT/4]=(uint32_t)SUNSTONE_CRUMB_FAULT_MAGIC<<24|SUNSTONE_CRUMB_FAIL_LEVEL<<16|4u<<8,
            [SUNSTONE_CRUMB_ESR/4]=SUNSTONE_CRUMB_BOARD_STOP,
            [SUNSTONE_CRUMB_ELR/4]=record>>32,[SUNSTONE_CRUMB_FAR/4]=(uint32_t)record
        };
        timeline.retained_stop=board_read_retained_stop((uint32_t)A733_CARD_LOOP_MAGIC<<24|1u,rtc);
        assert(timeline.retained_stop==record);
        assert(board_resident_halt_renew(&ticks)==1);
        return;
    }
    finished=1;succeeded=mode!=2;
    if(mode==3)a733_fault_pending=1;
    if(mode==4){host_advance_us(2000000);ticks=host_counter();} /* Stale service. */
    unsigned before=reloads;
    int result=board_resident_renew(&ticks,4*24000000);
    if(mode==3||mode==4){
        assert(result==0&&reloads==before);
        if(mode==4)assert(board_resident_stop_detail()!=0);
        return;
    }
    assert(result==1);
    host_advance_us(1000000);ticks=host_counter();
    for(unsigned i=0;i<OS_TASKS;++i)board_service_progress(i);
    assert(board_resident_renew(&ticks,4*24000000)==1&&reloads==before+1);
}
int main(int argc,char **argv)
{
    assert(argc==2||argc==5);
    unsigned mode=(unsigned)atoi(argv[1]);
    if(argc==5){
        timeline.slot=argv[2][0]-'A';
        timeline.generation=strtoull(argv[3],NULL,10);
    }
    host_rtos_run(task,&mode,2,10000000);
    if(argc==5)
        printf("%c %llu %s %u %u %u\n",'A'+(int)timeline.slot,(unsigned long long)timeline.generation,
               argv[4],completed,healthy,(uint32_t)timeline.retained_stop);
    else puts("PASS resident completion");
    return 0;
}
