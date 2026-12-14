/* Actual application, producer/status and public/private wait entries.
 * Device/report/entropy effects are model boundaries, not board evidence. */
#include "host_rtos.h"
#include "sunstone_app.h"
#include "sunstone_notify.h"
#include "sunstone_deadline.h"
#include "sunstone_stack_callbacks.h"
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* A time the cases wait past: one second. */
#define LIMIT UINT64_C(1000000)
static unsigned scenario,finished,detail,wait_calls,wait_returns,live=1;
static uint64_t finished_at;
static jmp_buf app_return;
static TaskHandle_t main_task;
static atomic_uint main_wake_pending;
enum {OS_SERVICE_APPLICATION};
static uint64_t os_application_window_us=1000000;
/* The OS's session deadline lies beyond every counter value; no case reaches this one, which stands for it. */
#define SESSION_END UINT64_C(3000000)
static struct {struct {uint64_t deadline_us;} session;} board={.session={SESSION_END}};
static int board_service_blocked_until(unsigned service,uint64_t until)
{assert(service==OS_SERVICE_APPLICATION&&until<=board.session.deadline_us);return 1;}
/* As apps/os/services.c: the wait's end plus the window, within the session. */
static int board_service_blocked_wait(unsigned service,uint64_t until,uint64_t cutoff)
{const uint64_t w=os_application_window_us,end=board.session.deadline_us;uint64_t limit=until>UINT64_MAX-w?UINT64_MAX:until+w;
 if(cutoff>end)cutoff=end;return board_service_blocked_until(service,limit<cutoff?limit:cutoff);}
static uint64_t a733_smp_counter(void){return host_time_us()*24;}
unsigned sunstone_deadline_notify_index(void){return SS_NOTIFY_DEADLINE;}
_Noreturn void ss_fail(uint32_t code)
{detail=code;finished_at=host_time_us();finished=1;longjmp(app_return,1);}
#define ss_wait_until actual_ss_wait_until
#define ss_usb_wait actual_ss_usb_wait
#include "event-radio-runtime.h"
#undef ss_wait_until
#undef ss_usb_wait

struct a733_radio_report {struct {uint32_t stage;} head;};
struct a733_radio_assoc {
    uint32_t stage,link,status,supplicant,rsn,eapol_rx,eapol_tx,flags,candidates,frequency_rssi,ms_connect,ms_authorized;
};
struct board_radio {
    struct {unsigned associate;} config;
    struct {uint32_t fail_line,fail_stage;} platform,session;
    struct a733_radio_assoc assoc;
    unsigned address_started;
    uint32_t trail;
};
static struct board_radio radio;
static uint32_t board_radio_trail(const struct board_radio *r){return r->trail;}
static struct a733_radio_report report;
static unsigned publications,faults;
static const struct a733_radio_report *board_radio_report(struct board_radio *r)
{assert(r==&radio);return &report;}
static void publish(struct board_radio *r){assert(r==&radio);++publications;}
static uint32_t fault_value;
static int os_radio_quiesce_fault(uint32_t value,const void *here)
{(void)here;fault_value=value;++faults;return 1;}
static int os_radio_failure_closed(const struct board_radio *r){(void)r;return 0;}
static void board_fail_note(uint32_t site,uint32_t value,const void *here)
{(void)site;(void)value;(void)here;assert(0);}
#define SUNSTONE_CRUMB_FAIL_SITE(group) 0u
#define SUNSTONE_CRUMB_FAIL_RETURN 1u
#include "event-radio-producer.h"

static struct ss_radio_status output;
int ss_live(void){return live?1:-1;}
void ss_progress(void){}
uint64_t ss_counter_ticks(void){return a733_smp_counter();}
static void inject(void)
{
    if(!wait_calls&&scenario==2){report.head.stage=7;os_radio_scan_step(&radio,BOARD_RADIO_SCANNED);}
    if(!wait_calls&&(scenario==5||scenario==6))host_advance_us(250000);
    if(!wait_calls&&scenario==13)host_advance_us(LIMIT+1);
}
void ss_wait_until(uint64_t until)
{inject();++wait_calls;actual_ss_wait_until(until);++wait_returns;}
void ss_usb_wait(uint32_t relative)
{inject();++wait_calls;actual_ss_usb_wait(relative);++wait_returns;}
_Noreturn void ss_finish(const void *data,size_t bytes)
{assert(bytes==16);memcpy(&output,data,bytes);finished_at=host_time_us();finished=1;longjmp(app_return,1);}
void radio_scan_main(const struct ss_grant *);
int ss_main_task(unsigned priority,uint32_t stack_bytes,uint32_t affinity){(void)priority;(void)stack_bytes;(void)affinity;return 0;}
/* Deadline edge cases for ss_wait_until: one microsecond in the past, now,
 * one counter microsecond ahead and one scheduler tick (1 ms) ahead. */
#define EDGE_NOW UINT64_C(500000)
static int64_t edge_offset(void)
{static const int64_t offsets[]={-1,0,1,1000};return offsets[scenario-16];}
static void app_entry(void *unused)
{
    (void)unused;main_task=xTaskGetCurrentTaskHandle();assert(sunstone_deadline_register());
    if(!setjmp(app_return)){
        if(scenario==6)ss_usb_wait((uint32_t)LIMIT);
        else if(scenario==7)(void)application_wait_until(LIMIT+250000);
        else if(scenario==8)actual_ss_wait_until(100000);
        else if(scenario==10)ss_usb_wait(1000);
        else if(scenario==11)actual_ss_wait_until(LIMIT+250000);
        else if(scenario==12)actual_ss_wait_until(LIMIT+1000);
        else if(scenario==14)actual_ss_wait_until(UINT64_MAX);
        else if(scenario>=16&&scenario<=19)actual_ss_wait_until(EDGE_NOW+edge_offset());
        else radio_scan_main(&(struct ss_grant){0});
        finished_at=host_time_us();finished=1;
    }
    for(;;)vTaskSuspend(NULL);
}
static void unarmed(void)
{
    struct sunstone_deadline_record record;
    assert(sunstone_deadline_owner_record(main_task,&record));
    assert(!record.armed&&!record.failed);
}
static void armed_at(uint64_t expected)
{
    struct sunstone_deadline_record record;
    assert(sunstone_deadline_owner_record(main_task,&record));
    assert(record.armed&&record.deadline_us==expected);
}
static void producer_cases(void)
{
    main_task=xTaskGetCurrentTaskHandle();
    for(unsigned i=0;i<10;++i)os_radio_scan_step(&radio,BOARD_RADIO_PENDING);
    assert(!atomic_load(&main_wake_pending));
    report.head.stage=7;os_radio_scan_step(&radio,BOARD_RADIO_SCANNED);
    struct ss_radio_status status;ss_radio_status(&status);
    assert(status.stage==7&&status.done&&!status.failed&&atomic_exchange(&main_wake_pending,0));
    os_radio_scan_step(&radio,BOARD_RADIO_SCANNED);assert(!atomic_load(&main_wake_pending));
    os_radio_scan_step(&radio,BOARD_RADIO_DOWN);
    assert(publications==1&&atomic_exchange(&main_wake_pending,0));
    os_radio_scan_step(&radio,BOARD_RADIO_DOWN);assert(!atomic_load(&main_wake_pending));
    atomic_store(&state,RUNNING);radio.platform.fail_line=3;
    os_radio_scan_step(&radio,BOARD_RADIO_RETAINED);ss_radio_status(&status);
    assert(status.failed&&status.done&&faults==1&&fault_value==3u<<16&&atomic_exchange(&main_wake_pending,0));
    os_radio_scan_step(&radio,BOARD_RADIO_RETAINED);assert(!atomic_load(&main_wake_pending)&&faults==1);
    /* An association miss with no platform or session site names the association tail's codes; a platform site
     * still wins when one exists. Frame counts above 15 saturate. */
    radio.config.associate=1;radio.assoc=(struct a733_radio_assoc){.stage=5,.link=1,.status=17,.eapol_rx=1,.eapol_tx=40};
    atomic_store(&state,RUNNING);
    os_radio_scan_step(&radio,BOARD_RADIO_RETAINED);
    assert(faults==2&&fault_value==(3u<<16)&&atomic_exchange(&main_wake_pending,0));
    atomic_store(&state,RUNNING);radio.platform.fail_line=0;
    os_radio_scan_step(&radio,BOARD_RADIO_RETAINED);
    assert(faults==3&&fault_value==(17u<<16|0x8000u|1u<<12|15u<<8|1u<<4|5u)&&atomic_exchange(&main_wake_pending,0));
    /* Once the address stage has started, the progress trail replaces the tail. */
    radio.address_started=1;radio.trail=0x8a307f45u;atomic_store(&state,RUNNING);
    os_radio_scan_step(&radio,BOARD_RADIO_RETAINED);
    assert(faults==4&&fault_value==0x8a307f45u&&atomic_exchange(&main_wake_pending,0));
    radio.address_started=0;radio.trail=0;
    radio.config.associate=0;radio.assoc=(struct a733_radio_assoc){0};
}
static void test(void *unused)
{
    (void)unused;
    host_timer_handler(sunstone_deadline_irq);
    if(scenario==9){producer_cases();puts("PASS all changed scan/entropy/failure/down states publish once");return;}
    if(scenario==4){host_advance_us(LIMIT);report.head.stage=7;atomic_store(&state,SCANNED);}
    if(scenario==10||scenario==12)host_advance_us(LIMIT);
    if(scenario>=16&&scenario<=19)host_advance_us(EDGE_NOW);
    (void)host_task_create("scan-app",app_entry,NULL,3);
    if(scenario==16||scenario==17){
        /* A deadline at or before now returns at once without arming an alarm. */
        assert(finished&&!detail&&finished_at==EDGE_NOW&&!wait_calls);unarmed();return;
    }
    if(scenario==18||scenario==19){
        const uint64_t until=EDGE_NOW+(uint64_t)edge_offset();
        assert(!finished);armed_at(until);
        host_advance_us(until-1-host_time_us());assert(!finished);
        host_advance_us(1);assert(finished&&!detail&&finished_at==until);unarmed();return;
    }
    if(scenario==2){assert(finished&&!detail&&finished_at==0&&wait_calls==1);return;}
    /* A scan that is done before the application looks finishes at once, however late. */
    if(scenario==4){assert(finished&&!detail&&!wait_calls&&output.done&&!output.failed);return;}
    assert(!finished&&wait_calls==(scenario==7||scenario==8||scenario==11||scenario==12||scenario==14?0u:1u));
    /* A wait for UINT64_MAX waits for the session's deadline, so only a wake ends it. */
    if(scenario==14){armed_at(SESSION_END);os_application_wake_main();assert(finished&&!detail&&finished_at==0);return;}
    /* Waits end at their own deadlines, however long after the start. */
    if(scenario==6||scenario==7||scenario==11){armed_at(LIMIT+250000);host_advance_us(LIMIT+250000-host_time_us());assert(finished&&!detail&&finished_at==LIMIT+250000);return;}
    if(scenario==10||scenario==12){armed_at(LIMIT+1000);assert(wait_calls==(scenario==10)&&!finished);host_advance_us(1000);assert(finished&&!detail&&wait_returns==(scenario==10)&&finished_at==LIMIT+1000);return;}
    if(scenario==8){armed_at(100000);host_advance_us(100000);assert(finished&&!detail&&finished_at==100000);return;}
    armed_at(SESSION_END);
    if(scenario==0){
        for(unsigned i=0;i<10;++i){report.head.stage=i;os_radio_scan_step(&radio,BOARD_RADIO_PENDING);}
        host_advance_us(250000);assert(!finished&&wait_calls==1&&!wait_returns);
    }else if(scenario==1)host_advance_us(123);
    if(scenario==15){live=0;os_application_wake_main();assert(finished&&detail==1);return;}
    if(scenario==0||scenario==1){
        report.head.stage=7;os_radio_scan_step(&radio,BOARD_RADIO_SCANNED);
        assert(finished&&!detail&&output.stage==7&&output.done&&!output.failed);
        assert(finished_at==(scenario==1?123u:250000u)&&wait_returns==1);
        os_radio_scan_step(&radio,BOARD_RADIO_SCANNED);assert(!atomic_load(&main_wake_pending));
    }else{
        if(scenario==3){
            host_advance_us(250000);os_application_wake_main();armed_at(SESSION_END);
            host_advance_us(250000);os_application_wake_main();armed_at(SESSION_END);
            assert(wait_calls==3&&wait_returns==2);
        }
        /* No finish time ends the wait, however late it started (5, 13): the scan's publication does. */
        host_advance_us(LIMIT+250000-host_time_us());assert(!finished);
        report.head.stage=7;os_radio_scan_step(&radio,BOARD_RADIO_SCANNED);
        if(!(finished&&!detail&&output.done&&finished_at==LIMIT+250000))
            fprintf(stderr,"late scan detail=%x finished=%u at=%llu now=%llu waits=%u returns=%u\n",
                detail,finished,(unsigned long long)finished_at,(unsigned long long)host_time_us(),wait_calls,wait_returns);
        assert(finished&&!detail&&output.done&&finished_at==LIMIT+250000);
    }
}
int main(int argc,char **argv)
{assert(argc==2);scenario=(unsigned)strtoul(argv[1],NULL,10);host_rtos_run(test,NULL,2,2000000);puts("PASS radio/public-wait case");return 0;}
