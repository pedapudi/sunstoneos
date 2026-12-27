/* Actual OS thermal/failure event producers; scheduler effects are modeled. */
#include "../apps/os/npu.c"
#include "../apps/os/npu-declaration.c"
#include "../runtime/npu_app.c"
#include "npu-queue-unlinked.c"
#include <assert.h>
#include <stdio.h>
struct board_application board;
int os_service_running(enum os_service s){assert(s==OS_SERVICE_NPU);return 1;}
struct board_provider providers;
static unsigned client_events,bootstrap_events,failures,quiesce_faults;
/* These events precede any stop. Fault capture declines the event so the
 * board failure sink runs; no retirement observer is invoked. */
uint64_t os_stop_deadline_us(void){return 0;}  /* no stop has published a deadline: the NPU's end is npu.end */
int os_quiesce_fault_at(struct os_quiesce *q,uint32_t order,uint32_t site,uint32_t value,const void *caller)
{assert(q==&npu_quiesce&&site);(void)order;(void)value;(void)caller;++quiesce_faults;return 0;}
int os_service_started(enum os_service service){(void)service;return 1;} /* the NPU's retirement is not modeled */
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *q)
{(void)q;assert(0);return OS_QUIESCE_PENDING;}
int os_npu_complete(void){assert(0);return 0;}
BaseType_t xTaskGenericNotify(TaskHandle_t task,UBaseType_t index,uint32_t value,eNotifyAction action,uint32_t *previous)
{
    assert(!index&&!value&&action==eIncrement&&!previous);
    if(task==npu.client)++client_events;
    else {assert(task==npu.bootstrap);++bootstrap_events;}
    return pdPASS;
}
void os_application_wake_main(void){}   /* the application's end wait (apps/os/application.c); no application runs here */
void board_fail_note(uint32_t site,uint32_t value,const void *where)
{assert(site);(void)value;(void)where;}
void board_fail(void *unused){assert(!unused);++failures;}
/* The supervisor's progress record (apps/os/services.c) is outside this model. */
void board_service_progress(unsigned service){(void)service;}
void board_fail_at(uint32_t site,uint32_t value,const void *where)
{board_fail_note(site,value,where);board_fail(NULL);}
static int run(unsigned model,const void *in,size_t ni,void *out,size_t no,uint64_t timeout)
{(void)model;(void)in;(void)ni;(void)out;(void)no;(void)timeout;return 1;}
static int close_backend(void){return 1;}
/* The refusal at a terminal STOP's cutoff runs watch(), on this clock. */
static uint64_t host_now;
/* Deliver a publication at either counter read inside claim(). */
static unsigned publish_at,stop_on_expiry;
int a733_counter_clock_now(void *clock,uint64_t *now)
{
    (void)clock;
    if(publish_at&&!--publish_at){
        host_now=1000000;
        os_npu_thermal(!stop_on_expiry,stop_on_expiry,2000000,host_now,OS_NPU_STOP_THERMAL_LEVEL);
    }
    *now=host_now;return 1;
}
static void check_expiry(void)
{
    const uint64_t expiry=UINT64_C(1000000)<<3;
    atomic_store(&npu.gate,expiry|ALLOW);
    host_now=999999;
    assert(claim());complete();
    host_now=1000000;
    assert(!claim()&&atomic_load(&npu.gate)==expiry);
    os_npu_thermal(1,0,2000000,host_now,OS_NPU_STOP_THERMAL_LEVEL);
    assert(client_events==1&&bootstrap_events==1&&claim());complete();
    for(unsigned stop=0;stop<=1;++stop)for(unsigned read=1;read<=2;++read){
        atomic_store(&npu.gate,expiry|ALLOW);
        host_now=999999;publish_at=read;stop_on_expiry=stop;
        assert(claim()==!stop);
        if(!stop)complete();
        assert(atomic_load(&npu.gate)==(stop?((UINT64_C(6000000)<<3)|STOP):((UINT64_C(2000000)<<3)|ALLOW)));
    }
    assert(client_events==3&&bootstrap_events==3);
    /* Dispatch holds the queue claim through expiry, recovery and STOP. */
    atomic_store(&npu.gate,expiry|ALLOW|ACCEPTED);
    assert(!os_npu_queue_dispatch()&&atomic_load(&npu.gate)==(expiry|ACCEPTED));
    os_npu_thermal(1,0,2000000,host_now,OS_NPU_STOP_THERMAL_LEVEL);
    assert(client_events==4&&bootstrap_events==4&&os_npu_queue_dispatch()==1);
    for(unsigned stop=0;stop<=1;++stop){
        atomic_store(&npu.gate,expiry|ALLOW|ACCEPTED);
        publish_at=1;stop_on_expiry=stop;
        assert(os_npu_queue_dispatch()==!stop);
        assert((atomic_load(&npu.gate)&7)==(ACCEPTED|(stop?STOP:ALLOW)));
    }
    complete();
    assert((atomic_load(&npu.gate)&7)==STOP);
    client_events=bootstrap_events=0;
    host_now=0;
}
int board_live(void *unused){(void)unused;return 1;}
static struct npu_runtime_slot slot_zero; /* the runtime's slot table is carved at prepare; no runtime is prepared here */
static struct os_npu_device device; /* what the open takes from the ledger (apps/os/npu.c device_take) */
int main(void)
{
    npu.device=&device;device.runtime.service.signals=&npu.signals;npu.device->runtime.slot=&slot_zero;
    npu.started=1;npu.end=OS_NO_DEADLINE_US-10000; /* as the open sets it (apps/os/npu.c) */
    npu.client=(TaskHandle_t)&npu.client;npu.bootstrap=(TaskHandle_t)&npu.bootstrap;
    check_expiry();
    atomic_store(&npu.gate,(UINT64_C(1000000)<<3)|ALLOW);
    os_npu_thermal(1,0,1025000,25000,OS_NPU_STOP_UNKNOWN);
    assert(!client_events&&!bootstrap_events);
    assert(atomic_load(&npu.gate)==(UINT64_C(1025000)<<3|ALLOW));
    os_npu_thermal(0,0,1050000,50000,OS_NPU_STOP_THERMAL_LEVEL);
    assert(client_events==1&&bootstrap_events==1);
    os_npu_thermal(0,1,0,75000,OS_NPU_STOP_THERMAL_LEVEL);
    assert(client_events==2&&bootstrap_events==2&&(atomic_load(&npu.gate)&STOP));
    const uint64_t stop=atomic_load(&npu.gate);
    os_npu_thermal(1,0,1100000,100000,OS_NPU_STOP_UNKNOWN);
    assert(client_events==2&&bootstrap_events==2&&atomic_load(&npu.gate)==stop);
    assert(ss_npu_service_bind_event(sdk_notify,NULL));
    const struct ss_npu_model model={"copy",1,1,1,1};
    const struct ss_npu_backend backend={run,close_backend,&model,1,NULL};assert(ss_npu_service_bind(&backend));
    char input=1,output=0;
    assert(ss_npu_run(0,&input,1,&output,1,1)==0&&client_events==3);
    assert(ss_npu_run(0,&input,1,&output,1,1)==0&&client_events==3);
    assert(ss_npu_service_step()==1&&ss_npu_run(0,&input,1,&output,1,1)==1);
    assert(fail()==-1&&failures==1&&quiesce_faults==1&&client_events==4&&atomic_load(&npu.failed));
    /* Each issuer of the terminal STOP: the refusal at its cutoff (5 s after the STOP, capped()) carries the fixed site
     * code and names the issuer, the cutoff and the refusal in ms after the STOP (SUNSTONE_CRUMB_NPU_STOP_CUTOFF).
     * checks/npu-sdk-events.py decodes the printed records with tools/a733-crumbs.py. */
    for(unsigned issuer=OS_NPU_STOP_QUEUES;issuer<=OS_NPU_STOP_THERMAL_EXPIRED;++issuer){
        atomic_store(&npu.failed,0);atomic_store(&npu.gate,(UINT64_C(1000000)<<3)|ALLOW);
        const uint64_t at=UINT64_C(1000000)*(issuer+1);
        os_npu_thermal(0,1,0,at,(enum os_npu_stop_issuer)issuer);
        assert(atomic_load(&npu.gate)==((at+5000000)<<3|STOP));
        uint64_t now;struct watch_failure why;
        host_now=at+4999999;assert(watch(&now,&why));
        host_now=at+5000000+issuer*1000+999;
        assert(!watch(&now,&why)&&why.line==SUNSTONE_CRUMB_NPU_STOP_CUTOFF&&why.expected==at+5000000);
        assert(why.observed==((uint64_t)issuer<<28|UINT64_C(5000)<<14|(5000+issuer)));
        printf("STOP-CUTOFF issuer %u site %#x value %#llx\n",issuer,(unsigned)why.line,(unsigned long long)why.observed);
    }
    puts("PASS actual OS freshness, policy, terminal STOP, mailbox publication and failure wakeups");
}
