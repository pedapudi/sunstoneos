/* Execute the actual OS request predicates. RTOS waits and runtime replies
 * are modeled; no MMIO or accelerator work occurs. */
#include "../apps/os/npu.c"
#include "../apps/os/npu-declaration.c"
#include "../apps/os/quiesce.c"
#include "npu-queue-unlinked.c"
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
/* Request failures precede supervisor return. The real registry must leave
 * these failures with the existing board failure path. */
int os_stop_requested(void){return 0;}
uint64_t os_stop_deadline_us(void){return 0;}  /* no stop: the NPU's end is the session's */
int os_cpu_return_failing(void){return 0;}
int os_npu_complete(void){abort();}
int os_granted(unsigned mask){(void)mask;abort();}
struct board_application board;
/* The guard check of the stop step reads memory that the model keeps coherent; this run reserves no guard. */
int aarch64_device_cache(enum aarch64_cache_op op,uintptr_t cpu,size_t bytes){(void)op;return cpu&&bytes;}
struct board_provider providers;
static unsigned mode,live_value=1,send_calls,collect_calls,board_failures;
static uint32_t first_site,first_value;
static const void *first_caller;
static uint64_t now_value=1000;
static uint64_t application_finish, return_cutoff, sent_until, sent_timeout, ready_at;
static const uint64_t sent_ticket=UINT64_C(0x123456789abc);
static jmp_buf suspended;
_Noreturn void __assert_func(const char *file,int line,const char *function,const char *condition)
{(void)file;(void)line;(void)function;(void)condition;abort();}
/* Model successful worker parking before the stop-refusal case. The complete
 * linked lifecycle fixture establishes the actual worker park transition. */
int npu_service_runtime_parked(const struct npu_service *service)
{assert(service==&npu.device->runtime.service);return 1;}
int board_live(void *context){assert(!context);return (int)live_value;}
/* A supervised session: the lifetime the NPU service reads (apps/os/lifetime.c, apps/os/sealed.c); it reports no
 * resident progress. */
unsigned board_session_lifetime(void){return return_cutoff?A733_LIFETIME_RETURN:A733_LIFETIME_SUPERVISED;}
uint64_t os_cpu_return_cutoff(void){assert(return_cutoff);return return_cutoff*24;}
uint64_t os_application_finish_by_us(void){return application_finish;}
unsigned os_lifetime(void){return A733_LIFETIME_SUPERVISED;}
void board_service_progress(unsigned service){(void)service;}
uint32_t board_live_refusal(void){return live_value?0:UINT32_C(1)<<28;}
void os_application_wake_main(void){}   /* the application's end wait (apps/os/application.c); no application runs here */
int os_task_at_el1(void){return 1;}   /* the failure records are made as the NPU's own (EL1) tasks here */
void board_fail_note(uint32_t site,uint32_t value,const void *caller)
{if(!first_site){first_site=site;first_value=value;first_caller=caller;}}
void board_fail(void *context){assert(!context);++board_failures;live_value=0;}
void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{board_fail_note(site,value,caller);board_fail(NULL);}
int a733_counter_clock_now(void *context,uint64_t *out)
{assert(context==&providers.shared.counter);*out=now_value;return mode!=15;}
int npu_runtime_send(struct npu_runtime *r,unsigned slot,enum npu_service_operation op,unsigned model,
                     uint64_t timeout,TickType_t wait,uint64_t *ticket)
{
    /* The caller never blocks inside the queue: it waits for the reply's
     * notification or its exact deadline (apps/os/npu.c call). */
    assert(r==&npu.device->runtime&&!slot&&!wait);
    assert(op==NPU_SERVICE_LOAD&&model==2&&!timeout);
    ++send_calls;if(mode==1)return 0;*ticket=sent_ticket;return 1;
}
int npu_runtime_submit_until(struct npu_runtime *r,unsigned slot,uint64_t timeout,uint64_t until,
                             TickType_t wait,uint64_t *ticket)
{
    assert(r==&npu.device->runtime&&!slot&&!wait&&mode>=20);
    ++send_calls;sent_timeout=timeout;sent_until=until;*ticket=sent_ticket;return 1;
}
int npu_runtime_collect(struct npu_runtime *r,unsigned slot,uint64_t ticket,
                        struct npu_service_reply *reply,TickType_t wait)
{
    assert(r==&npu.device->runtime&&!slot&&ticket==sent_ticket&&!wait);
    ++collect_calls;if(mode==2||mode==10||now_value<ready_at)return 0;
    *reply=(struct npu_service_reply){.ticket=ticket,.result=NPU_SERVICE_OK,
        .fault=A733_NPU_NO_FAULT,.state=A733_NPU_READY};
    if(mode>=20)reply->state=A733_NPU_DONE;
    if(mode==22){reply->result=NPU_SERVICE_EXPIRED;reply->state=A733_NPU_READY;}
    if(mode==3)++reply->ticket;
    if(mode==4)reply->result=NPU_SERVICE_DENIED;
    if(mode==5)reply->fault=A733_NPU_TIMEOUT;
    if(mode==6)reply->state=A733_NPU_RUNNING;
    if(mode==7)live_value=0;
    if(mode==8)board_fail_note(0xa234,0xfedcba98,(const void *)(uintptr_t)0x40012340);
    if(mode==9)reply->ticket+=UINT64_C(1)<<40;
    return 1;
}
BaseType_t xTaskGenericNotify(TaskHandle_t task,UBaseType_t index,uint32_t value,eNotifyAction action,uint32_t *prior)
{(void)task;(void)index;(void)value;(void)action;(void)prior;return pdPASS;}
uint32_t ulTaskGenericNotifyTake(UBaseType_t index,BaseType_t clear,TickType_t wait)
{(void)index;(void)clear;(void)wait;abort();}
/* The owners wait on precise deadlines (runtime/deadline.c). No reply
 * notification arrives in this model, so each wait expires exactly at its
 * deadline. The service health window is the board's, not under test. */
static unsigned deadline_waits;
static uint64_t last_until;
int sunstone_deadline_register(void){return 1;}
uint64_t sunstone_deadline_now_us(void){return now_value;}
int sunstone_deadline_wait_until(uint64_t until)
{
    assert(until>now_value);last_until=until;++deadline_waits;
    if(ready_at&&ready_at<until){now_value=ready_at;return SUNSTONE_DEADLINE_NOTIFIED;}
    now_value=until;return SUNSTONE_DEADLINE_EXPIRED;
}
int board_service_blocked_until(unsigned service,uint64_t until){(void)service;(void)until;return 1;}
int board_service_blocked_wait(unsigned service,uint64_t until,uint64_t cutoff){(void)cutoff;return board_service_blocked_until(service,until);}
void vTaskSuspend(TaskHandle_t task){assert(!task);longjmp(suspended,1);}
/* The modeled session grants no performance service (apps/os/perf.c), so a stopped bootstrap suspends. */
int os_perf_enabled(void){return 0;}
unsigned os_perf_boot_mode(void){return 0;}
void vTaskDelay(TickType_t ticks){(void)ticks;abort();}
enum a733_npu_platform_result npu_runtime_startup_poll(struct npu_runtime *r)
{assert(r==&npu.device->runtime);return mode==11?A733_NPU_PLATFORM_RETAINED:A733_NPU_PLATFORM_READY;}
enum npu_service_result npu_service_activate(struct npu_service *s)
{assert(s==&npu.device->runtime.service);return mode==12?NPU_SERVICE_DENIED:NPU_SERVICE_OK;}
enum a733_npu_platform_result npu_runtime_stop_poll(struct npu_runtime *r)
{assert(r==&npu.device->runtime);return A733_NPU_PLATFORM_RETAINED;}
uint32_t a733_npu_startup_wait_ticks(struct a733_npu_startup *s)
{(void)s;abort();}
static void emit_record(void)
{printf("%u %u %u %u\n",first_site,first_value,(uint32_t)os_npu_first_failure.ticket,os_npu_first_failure.operation);}
static struct npu_runtime_slot slot_zero; /* the slot table is carved at prepare; no runtime is prepared here */
static struct os_npu_device device; /* what a granted admission takes from the ledger */
static void submit_deadline(void)
{
    static struct npu_service_runtime_state service={.open_timeout_us=1000000};
    const uint64_t recovery=service.open_timeout_us+A733_NPU_RECOVERY_CANCEL_US;
    RT.service.runtime=&service;
    npu.end=10000000;
    atomic_store(&npu.gate,(npu.end<<3)|ALLOW);
    if(mode==20) {
        ready_at=now_value+2500000;
        assert(call(NPU_SERVICE_SUBMIT,0,3000000)==1);
        assert(sent_timeout==3000000&&sent_until==npu.end-recovery);
        assert(now_value==ready_at&&deadline_waits==1&&last_until==npu.end);
    } else if(mode==21) {
        application_finish=now_value+recovery;
        assert(call(NPU_SERVICE_SUBMIT,0,1)==0&&!send_calls&&!collect_calls);
    } else if(mode==22) {
        application_finish=now_value+recovery+25;
        ready_at=now_value+25;
        assert(call(NPU_SERVICE_SUBMIT,0,UINT64_MAX)==0);
        assert(sent_timeout==25&&sent_until==ready_at&&last_until==application_finish);
    } else {
        return_cutoff=5000000;
        application_finish=6000000;
        const uint64_t usable=return_cutoff-OS_NPU_RETIREMENT_MARGIN_TICKS/24;
        assert(call(NPU_SERVICE_SUBMIT,0,UINT64_MAX)==1);
        assert(sent_until==usable-recovery&&sent_timeout==sent_until-now_value);
    }
    assert(!board_failures&&!atomic_load(&npu.failed));
    emit_record();
}
int main(int argc,char **argv)
{
    assert(argc==2);npu.device=&device;device.runtime.service.signals=&npu.signals;npu.device->runtime.slot=&slot_zero;mode=(unsigned)strtoul(argv[1],NULL,10);
    npu.started=1;npu.end=1000000;npu.initial_deadline=2000;
    atomic_store(&npu.gate,(UINT64_C(900000)<<3)|ALLOW);
    atomic_store(&npu.device->runtime.slot[0].state,NPU_RUNTIME_READY);
    if(mode>=20){submit_deadline();return 0;}
    if(mode==10)npu.end=now_value+1;
        if(mode==14)live_value=0;
    if(mode==16)now_value=npu.end;
    if(mode==17)atomic_store(&npu.gate,(now_value<<3)|STOP);
    if(mode==18)npu.started=0;
    if(mode==19)atomic_store(&npu.failed,1);
    if(mode>=11&&mode<=13) {
        if(mode==13) {
            atomic_store(&npu.closed,1);
            atomic_store(&npu.signals.irq_stopped,1);
        }
        if(!setjmp(suspended))bootstrap(NULL);
        assert(board_failures==1&&atomic_load(&os_npu_first_failure.ready)==2);
        unsigned op=mode==13?NPU_SERVICE_CLOSE:NPU_SERVICE_OPEN;
        assert(os_npu_first_failure.operation==op);
        assert(os_npu_first_failure.observed==(mode==12?NPU_SERVICE_DENIED:A733_NPU_PLATFORM_RETAINED));
        assert(!send_calls&&!collect_calls);emit_record();return 0;
    }
    const int result=call(NPU_SERVICE_LOAD,2,0);
    if(mode==0||mode==8) {
        assert(result==1&&!board_failures&&!atomic_load(&os_npu_first_failure.ready));
        if(mode==8) {
            (void)FAIL_REQUEST(NPU_SERVICE_LOAD,2,sent_ticket,NULL,1,99);
            assert(first_site==0xa234&&first_value==0xfedcba98&&first_caller==(const void *)(uintptr_t)0x40012340);
        }
        emit_record();return 0;
    }
    assert(result==-1&&board_failures==1&&atomic_load(&npu.failed));
    const struct os_npu_failure *f=&os_npu_first_failure;
    assert(atomic_load(&f->ready)==2&&f->operation==NPU_SERVICE_LOAD&&f->model==2);
    assert(f->ticket==(mode==1||mode>=14?0:sent_ticket));
    assert(f->reply_valid==(mode>=3&&mode<=9));
    assert(first_site==f->site&&first_value==(uint32_t)f->observed);
    assert((first_site&0xf000)==SUNSTONE_CRUMB_FAIL_NPU<<12);
    assert(first_site&SUNSTONE_CRUMB_NPU_REQUEST);
    assert((first_site>>24&7)==NPU_SERVICE_LOAD&&(first_site>>16&255)==(f->ticket&255));
    if(mode==3||mode==9)assert(f->expected==sent_ticket&&f->observed==sent_ticket+(mode==3?1:UINT64_C(1)<<40));
    if(mode==4)assert(f->expected==NPU_SERVICE_OK&&f->observed==NPU_SERVICE_DENIED);
    if(mode==5)assert(f->expected==A733_NPU_NO_FAULT&&f->observed==A733_NPU_TIMEOUT);
    if(mode==6)assert(f->expected==A733_NPU_READY&&f->observed==A733_NPU_RUNNING);
    if(mode==7)assert(f->watch_valid&&f->expected==1&&f->observed==0);
    if(mode==14||mode==15||mode==18)assert(f->watch_valid&&f->expected==1&&f->observed==0);
    if(mode==16)assert(f->watch_valid&&f->now==npu.end&&f->expected==npu.end&&f->observed==npu.end);
    if(mode==17)assert(f->watch_valid&&f->now==now_value&&f->expected==now_value&&f->observed==now_value&&(f->gate&STOP));
    if(mode==19)assert(f->watch_valid&&f->expected==0&&f->observed==1);
    /* A window shorter than one scheduler tick is not refused: the caller
     * waits once to its exact deadline, rechecks the reply, then reports it
     * missing. */
    if(mode==10)assert(send_calls==1&&collect_calls==2&&deadline_waits==1&&last_until==npu.end);
    /* Later downstream refusal preserves both the original RTC latch and
     * the first local native snapshot, including full 64-bit operands. */
    uint32_t saved=first_site;uint64_t observed=f->observed;
    (void)FAIL_REQUEST(NPU_SERVICE_CLOSE,7,4,NULL,0,123);
    assert(first_site==saved&&f->observed==observed&&f->operation==NPU_SERVICE_LOAD);
    emit_record();
}
