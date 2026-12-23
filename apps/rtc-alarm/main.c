/* Two alarms on the retained calendar. Main and a worker share the second. */
#include "sunstone_app.h"
#include "sunstone_rtc.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_task_capacity.h"

void rtc_alarm_main(void);
void rtc_alarm_init(void);
struct observation { uint64_t start, wake, irq; };
struct report {
    uint64_t magic;
    uint32_t version, failed, step, service_fault;
    struct ss_rtc_info info;
    struct ss_rtc_alarm alarm;
    struct observation main, worker;
    struct ss_rtc_time final;
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);
static StaticTask_t worker;
SS_LINKED_TASKS(worker, worker);
static StackType_t stack[1024];
static struct observation observed;

static void step(int result)
{
    ++report.step;
    if(result==1)return;
    report.failed=report.step;
    (void)ss_rtc_fault(&report.service_fault);
    ss_finish(&report,sizeof report);
}

/* The owner times out after at most eight seconds. Record the last wait
 * separately so an unrelated early wake cannot stand in for the alarm. */
static int collect(struct ss_rtc_alarm *alarm,struct observation *o)
{
    int r;
    while((r=ss_rtc_alarm(alarm))==0){
        o->start=ss_counter_ticks();
        ss_rtc_wait(9000000);
        o->wake=ss_counter_ticks();
        if(o->wake-o->start>=8000000u*24u)return 0;
    }
    if(r!=1||alarm->status!=SS_RTC_ALARM_FIRED||alarm->irq_count!=1)return 0;
    o->irq=alarm->irq_ticks;
    return 1;
}

static void subscribe(void *receiver)
{
    struct ss_rtc_alarm alarm;
    (void)collect(&alarm,&observed);
    xTaskNotifyGive((TaskHandle_t)receiver);
    vTaskSuspend(NULL);
}

void rtc_alarm_init(void)
{
    ss_main_task(2,8192,SS_CORE(2));
    ss_progress_window(2000000);
}

void rtc_alarm_main(void)
{
    while(!ss_clock_ready()||ss_throttled()){ss_progress();ss_usb_wait(1000);}
    report.magic=UINT64_C(0x315f4d4c4152435f);
    report.version=2;
    step(ss_rtc_open_with(&report.info,SS_RTC_KEEP_RC));
    step(ss_rtc_arm(1));
    step(collect(&report.alarm,&report.main));
    ss_progress();
    step(ss_rtc_arm(3));
    /* On this core the higher-priority worker runs until it blocks. */
    step(ss_task_create_static_affinity_set(subscribe,"rtc-wait",sizeof stack/sizeof *stack,
         xTaskGetCurrentTaskHandle(),3,stack,&worker,SS_CORE(2))!=NULL);
    report.main=(struct observation){0};
    step(collect(&report.alarm,&report.main));
    ss_progress();
    /* Index zero joins the worker independently of the RTC wait on index two. */
    step(ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(500))==1);
    report.worker=observed;
    step(ss_rtc_read(&report.final,NULL));
    step(ss_rtc_close());
    ss_finish(&report,sizeof report);
}
