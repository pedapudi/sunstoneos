/* Production SD waits with the real FreeRTOS notification/deadline code.
 * Hardware completion is scripted; this does not qualify a card or GIC. */
#include "host_rtos.h"
#include "event_groups.h"
#include "sunstone_deadline.h"
#include "a733_mmc_platform.h"
#include "device_memory_pool.h"
#include "sunstone_notify.h"
#include "sunstone_storage.h"
#include "os_priority_order.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WAIT_INDEX SS_NOTIFY_REQUEST_WAIT
static atomic_int ready;
static TaskHandle_t owner_task, test_task;
static _Atomic(TaskHandle_t) owner;
static atomic_uint posting;
static atomic_int closed;
static _Atomic uint32_t caller_core_mask;
static unsigned mode;
/* The request-bound cases (modes 16 and 17): the kind the main task posts. */
static unsigned bound_kind;
/* The refused-open case (mode 14) requests the CPU return after the first storage call has passed its own check and
 * before the owner's open: the first check answers no, every later one yes. */
static unsigned return_checks;
static int os_stop_requested(void){return mode==14&&++return_checks>1;}
/* The returning lifetime: the card closes at the stop (apps/os/sd_owner.c os_sd_closing). */
static int os_sd_closing(void){return os_stop_requested();}
static struct a733_mmc_platform platform;
static uint64_t sd_deadline(uint64_t value){return value;}
static unsigned polls,retained,events,served;
static int completed;
static uint64_t now_us(void){return host_time_us();}
static int board_live(void *p){(void)p;return 1;}
static int sd_time_left(uint64_t until){return now_us()<until;}
unsigned sunstone_deadline_notify_index(void)
{return xTaskGetCurrentTaskHandle()==test_task?SS_NOTIFY_DEADLINE:SS_NOTIFY_OWN;}
enum a733_mmc_platform_result a733_mmc_platform_poll(struct a733_mmc_platform *p)
{
    assert(p==&platform);++polls;
    return completed?A733_MMC_COMPLETE:A733_MMC_PENDING;
}
enum a733_mmc_platform_result a733_mmc_platform_retain(struct a733_mmc_platform *p)
{assert(p==&platform);++retained;return A733_MMC_RETAINED;}
enum sunxi_mmc_wait sunxi_mmc_wait_hint(const struct sunxi_mmc *p,uint32_t *us)
{assert(p==&platform.core);if(us)*us=0;return mode==10?SUNXI_MMC_WAIT_NONE:SUNXI_MMC_WAIT_IRQ;}
/* The owner loop receives actual request hints, with hardware actions supplied. */
struct os_sd_hw {int unused;};
static const struct os_sd_hw hardware;
static const struct os_sd_hw *hw;
static _Atomic uint64_t idle_us,wake_count,first_us;
static _Atomic uint32_t owner_core_mask;
static atomic_uint storage_state;
static volatile uint8_t entry_seen, entry_tagged;      /* sd_owner.c: the owner's address space at its first instruction */
struct os_quiesce { int unused; };
static struct os_quiesce storage_quiesce;
static unsigned quiesce_completed,fail_notes;
static void os_quiesce_complete(struct os_quiesce *q){assert(q==&storage_quiesce);++quiesce_completed;}
static unsigned opens;
/* The owner's open. In the concurrent-start and failed-open cases it registers the owner's own deadline slot and waits on
 * it for 200 ms, as the real open's bounded waits do (apps/os/large_sd.c os_sd_open_owner); the failed open then returns
 * no device. */
static const struct os_sd_hw *os_sd_open_owner(void)
{
    ++opens;
    if(mode==12||mode==13||mode==15||mode==16||mode==17)assert(sunstone_deadline_register());
    if(mode==12||mode==13||mode==15){
        uint64_t until=now_us()+(mode==15?3000000u:200000u);
        while(now_us()<until)assert(sunstone_deadline_wait_until(until)!=SUNSTONE_DEADLINE_ERROR);
    }
    return mode==13||mode==15?NULL:&hardware;
}
static void board_fail_note(unsigned site,unsigned detail,const void *where)
{(void)site;(void)detail;(void)where;assert((mode==13||mode==15)&&!ready);++fail_notes;}
#define SUNSTONE_CRUMB_FAIL_SITE(group) 1u
#define SUNSTONE_CRUMB_HERE() ((const void *)1)
static unsigned diag_word(void){return 0;}
static int owner_quiesce_step(void){return 0;}
static uint32_t unit_sectors;
#include "event-sd-request.h"           /* enum kind and struct request, from apps/os/sd_owner.c */
static _Atomic(struct request *) writer_slot;
static void finish(struct request *,int);
static struct request *active_write;
static void model_write(struct request *r);
/* How long the owner holds the request it serves in the request-bound cases. */
static uint64_t hold_us[1];
/* The kinds the owner served, in order (the concurrent case checks that each served request is its caller's). */
static enum kind served_kind[8];
static void serve(struct request *r)
{
    const unsigned index=served++;
    if(index<8)served_kind[index]=r->kind;
    if(r->kind==K_UNIT)r->value=8u;
    if(mode==16||mode==17){
        assert(index<1);
        uint64_t until=now_us()+hold_us[index];
        while(now_us()<until)assert(sunstone_deadline_wait_until(until)!=SUNSTONE_DEADLINE_ERROR);
    }
    if(mode==20||mode==21)model_write(r);
    finish(r,1);
    if(mode==0)xTaskNotifyGiveIndexed(test_task,SS_NOTIFY_DEADLINE);
}
#define CORE_STEPS 8u
enum { OPEN, IDENTIFY, READY };
static unsigned core_polls;
static int presence(struct a733_mmc_platform *p){(void)p;return 1;}
static int lock(struct a733_mmc_platform *p){(void)p;return 1;}
static int running(struct a733_mmc_platform *p){(void)p;return 1;}
static int timely(struct a733_mmc_platform *p){(void)p;return 1;}
static enum a733_mmc_platform_result fail(struct a733_mmc_platform *p){(void)p;assert(0);return A733_MMC_RETAINED;}
static enum a733_mmc_platform_result attempt_failure(struct a733_mmc_platform *p){return fail(p);}
int sunxi_mmc_open(struct sunxi_mmc *p,uint64_t until){(void)p;(void)until;assert(0);return 0;}
void sunxi_mmc_poll(struct sunxi_mmc *p){(void)p;++core_polls;}
int sunxi_mmc_recoverable(const struct sunxi_mmc *p){(void)p;return 0;}
/* The service supervisor (apps/os/services.c) for the progress cases (modes 15 and 16), as checks/deadline-host.c runs
 * it. The application's progress window is 1 s. */
#define SUNSTONE_OS_H
#include "../apps/os/application.h"
#include "../apps/os/os-services.h"
#define OS_RENEW_US 1000000u
#define OS_NO_DEADLINE_US (UINT64_MAX/24)     /* include/sunstone_deadline.h */
struct os_task_row { const char *name; uint64_t window_us; };
const struct os_task_row os_task_rows[OS_TASKS]={
    {"pmic",1000000},{"usb0",1000000},{"typec",1000000},{"power",1000000},
    {"usb2",1000000},{"application",1000000},OS_TASK_TABLE};
int os_application_finished(void){return 0;}
int os_application_stopped(void){return 0;}
static int os_watchdog_reload(void *owner){(void)owner;return 1;}
int os_watchdog_policy(void *owner,int running){(void)owner;(void)running;return 1;}
static int os_npu_complete(void){return 0;}
static void application_main(void){}
const struct ss_application ss_application={.main=application_main};
/* The GPU queue is in every image; no queue is open here, so its state is idle (0). */
#define OS_STOP_DETAIL_GPU_LOSS UINT64_C(0x4750554c)
static unsigned os_gpu_queue_state(void){return 0;}
extern uint64_t os_application_window_us;     /* apps/os/os.h; services.c defines it */
#include "../apps/os/services.c"
/* The state of the main task's OS wait (apps/os/application.c), whose functions event-sd.py extracts. The main task is
 * the test task in the progress cases and no task in the others. */
static TaskHandle_t main_task;
static atomic_uint main_wake_pending;
#include "event-sd-production.h"

static void model_write(struct request *r)
{
    assert(sunstone_deadline_register());
    active_write=r;
    if(mode==21){
        /* Progress at once: the allowance shrinks from the post's bound (a step and one progress path) to one path. */
        os_sd_write_progress(OS_SD_WRITE_PROGRESS_US);
        assert(sunstone_deadline_wait_until(now_us()+2000000u)==SUNSTONE_DEADLINE_EXPIRED);
    }
    for(unsigned block=0;mode==20&&block<10;++block){
        os_sd_write_progress(OS_SD_WRITE_PROGRESS_US);
        assert(sunstone_deadline_wait_until(now_us()+250000u)==SUNSTONE_DEADLINE_EXPIRED);
    }
    active_write=NULL;
}
/* The supervisor's verdict on the application while its main task waits: a sample in the shim's script task, where every
 * other service reports progress first. */
static unsigned healthy_samples;
/* A wake of the main task from another OS event (a USB change, say) in the middle of its wait. */
static void stray_wake(void *unused){(void)unused;os_application_wake_task(main_task);}
static void healthy_now(void *unused)
{
    (void)unused;unsigned first=OS_TASKS;
    for(unsigned i=0;i<OS_TASKS;++i)if(i!=OS_TASK_APPLICATION)board_service_progress(i);
    const int state=services_state(now_us(),&first);
    if(state!=1)fprintf(stderr,"supervisor at %llu us: %d, first stale service %u\n",(unsigned long long)now_us(),state,first);
    assert(state==1);++healthy_samples;
}
/* The supervisor's verdict once the main task's request has passed its bound and the progress window: the application is
 * the first stale service. */
static unsigned stale_samples;
static void stale_now(void *unused)
{
    (void)unused;unsigned first=OS_TASKS;
    for(unsigned i=0;i<OS_TASKS;++i)if(i!=OS_TASK_APPLICATION)board_service_progress(i);
    const int state=services_state(now_us(),&first);
    if(state!=0||first!=OS_TASK_APPLICATION)fprintf(stderr,"supervisor at %llu us: %d, first stale service %u\n",(unsigned long long)now_us(),state,first);
    assert(state==0&&first==OS_TASK_APPLICATION);++stale_samples;
}
/* Healthy samples every 500 ms from the first until sample_end (exclusive): the script holds few steps at once, so each
 * sample schedules the next. Returns the number of samples. */
static uint64_t sample_end;
static void healthy_periodic(void *unused)
{
    healthy_now(unused);
    if(now_us()+500000u<sample_end)host_run_at(now_us()+500000u,healthy_periodic,NULL);
}
static unsigned healthy_every(uint64_t first,uint64_t end)
{
    unsigned n=0;
    for(uint64_t t=first;t<end;t+=500000u)++n;
    sample_end=end;
    if(n)host_run_at(first,healthy_periodic,NULL);
    return n;
}
/* The bound each kind should have, written from the derivation's terms in apps/os/sd_hw.h: the expected value of the
 * production table (sd_owner.c request_bound_us), so that a table that gives a kind another bound fails a case. */
#define PROGRESS_WINDOW_US 1000000u
static uint64_t expected_bound(enum kind kind)
{
    switch(kind){
    case K_READ: return OS_SD_STEP_US+OS_SD_READ_WORST(OS_SD_READ_SECTORS);
    case K_CONFIRM: return OS_RENEW_US;
    case K_CLASSIFIED_WRITE: case K_WRITE_RANGE: case K_BOOT_WRITE:
        return OS_SD_STEP_US+SUNXI_SD_WRITE_BUSY_US+SUNXI_SD_WRITE_BUSY_US/2u+2u*(OS_SD_WIRE_BLOCK_MAX_US+OS_SD_PAUSE_US);
    /* A step, then the read of the partition table (the fence) with its recovery ladder, before the fence is bound. */
    case K_FENCE: case K_BOOT_OPEN: case K_BOOT_CLOSE: return 2u*OS_SD_STEP_US+OS_SD_READ_WORST_US;
    case K_UNIT: return OS_SD_STEP_US+SUNXI_SD_READ_ACCESS_US+OS_SD_WIRE_BLOCK_MAX_US+2u*OS_SD_PAUSE_US;
    case K_REGION: case K_RELEASE_REGION: case K_TRANSACTION: return OS_SD_STEP_US;
    case K_CLOSE: return OS_SD_STEP_US+OS_SD_GIC_TRIES*OS_SD_PAUSE_US+OS_SD_CLOSE_WORST_US;
    }
    assert(0);return 0;
}
/* The main task's setup for the progress and request-bound cases: it owns the application's service record, every
 * service has reported, the owner exists and the card is open. */
static void main_task_setup(void)
{
    main_task=test_task;
    assert(board_service_deadline_register(OS_TASK_APPLICATION));
    for(unsigned i=0;i<OS_TASKS;++i)board_service_progress(i);
    owner=owner_task=host_task_create("sd-owner",owner_main,NULL,OS_PRIORITY_SD);
}

static void event(void *p)
{
    ++events;
    BaseType_t woken=pdFALSE;
    if(mode==2)vTaskNotifyGiveIndexedFromISR(test_task,WAIT_INDEX,&woken);   /* a stray hint on the waiting index */
    (void)p;portYIELD_FROM_ISR(woken);
}
/* The owner's publication of the open's result, as a task at a scripted time (modes 1 and 2). */
static void publisher(void *unused)
{
    (void)unused;
    assert(sunstone_deadline_register());
    assert(sunstone_deadline_wait_until(123456u)==SUNSTONE_DEADLINE_EXPIRED);
    publish_ready(1);
    vTaskSuspend(NULL);
}
/* Tasks that hold no deadline slot and start storage (modes 12 to 14): a worker first, then a second task while the
 * owner is still opening the card, then a third after the open's result. In mode 12 they make the storage service's
 * calls: the worker and the third open the card (os_sd_card_open: the fence, then the allocation unit), the second
 * registers a flush region (os_sd_file_region); in modes 13 and 14 they call start(). */
static int started[3];
static uint8_t region[4096];
static void storage_caller(void *which)
{
    unsigned i=(unsigned)(uintptr_t)which;
    started[i]=(mode!=12?start():i==1?write_region(region,sizeof region):card_open())+1;
    xTaskNotifyGiveIndexed(test_task,SS_NOTIFY_DEADLINE);
    vTaskSuspend(NULL);
}
/* The context switches a case may make: each task it creates switches in and out once, the test task sleeps and wakes
 * once, and each scripted interrupt adds one wake of its target. A step scheduled with host_run_at runs in the shim's
 * script task, so it counts as a task. A finite tick wait in an idle phase adds a switch per expiry, 20 a second at 50 ms. */
static unsigned switch_bound(unsigned tasks,unsigned interrupts){return 2u*tasks+2u+interrupts;}
static void test(void *unused)
{
    (void)unused;test_task=xTaskGetCurrentTaskHandle();assert(sunstone_deadline_register());
    host_timer_handler(sunstone_deadline_irq);
    ready_group=xEventGroupCreateStatic(&ready_storage);assert(ready_group);
    if(mode==0){
        uint64_t initial=host_switches();
        owner=owner_task=host_task_create("sd-idle",owner_main,NULL,OS_PRIORITY_SD);
        /* Until a storage call asks, the owner leaves the card unopened and stays asleep. */
        assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_EXPIRED);
        assert(!opens&&!hw&&ready==0);
        assert(host_switches()-initial<=switch_bound(1,0));
        assert(start()==1&&opens==1&&ready==1);
        assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_EXPIRED);
        assert(wake_count==0&&served==0);
        struct request r={0};atomic_store(&writer_slot,&r);xTaskNotifyGive(owner_task);
        assert(sunstone_deadline_wait_until(now_us()+1000u)==SUNSTONE_DEADLINE_NOTIFIED);
        assert(wake_count==1&&served==1&&r.done==1);
        printf("PASS idle SD owner: asleep before the first call, 0 unrequested wakes/s after the open; one request causes one wake\n");
    } else if(mode==1||mode==2){
        uint64_t initial=host_switches();
        host_task_create("sd-publish",publisher,NULL,2);
        if(mode==2)host_irq_at(now_us()+50000,event,NULL);
        assert(wait_ready()==1);assert(now_us()==123456u);
        assert(host_switches()-initial<=switch_bound(1,mode==2)); /* Finite tick waits exceed this before the publication. */
        puts(mode==1?"PASS ready publication wakes its waiter once":"PASS a stray hint on the waiting index leaves the wait for the open");
    } else if(mode==9){
        platform.stage=READY;platform.core.state=SUNXI_MMC_READING;
        assert(controller(&platform)==A733_MMC_PENDING&&core_polls==1);
        puts("PASS platform stops its core batch at the IRQ wait hint");
    } else if(mode==12){
        owner=owner_task=host_task_create("sd-owner",owner_main,NULL,OS_PRIORITY_SD);
        host_task_create("worker",storage_caller,(void *)(uintptr_t)0,OS_PRIORITY_STORAGE);
        assert(sunstone_deadline_wait_until(now_us()+1000u)==SUNSTONE_DEADLINE_EXPIRED);
        assert(storage_state==SD_STARTING&&!started[0]);
        host_task_create("second",storage_caller,(void *)(uintptr_t)1,OS_PRIORITY_STORAGE);
        while(!started[0]||!started[1])
            assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_NOTIFIED);
        /* Both hear the one open. The mailbox holds one request, so a post that finds another task's request there is
         * refused cleanly: every served request is its caller's own, in its caller's order, and a call succeeds exactly
         * when its requests were served. */
        assert(opens==1&&ready==1&&now_us()==200000u);
        unsigned fences=0,units=0,regions=0;
        for(unsigned k=0;k<served;++k){fences+=served_kind[k]==K_FENCE;units+=served_kind[k]==K_UNIT;regions+=served_kind[k]==K_REGION;}
        assert(fences+units+regions==served&&regions==(started[1]==2)&&fences==1&&units==(started[0]==2));
        for(unsigned k=0;k<served;++k)if(served_kind[k]==K_UNIT)assert(k&&served_kind[k-1]!=K_UNIT);
        assert(started[0]==2||started[1]==2);
        assert(started[0]!=2||unit_sectors==8u);
        /* A call after the open returns from the ready wait at once. */
        const unsigned before=served;
        host_task_create("late",storage_caller,(void *)(uintptr_t)2,OS_PRIORITY_STORAGE);
        assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_NOTIFIED);
        assert(started[2]==2&&served==before+2&&served_kind[before]==K_FENCE&&served_kind[before+1]==K_UNIT);
        assert(opens==1&&now_us()==200000u);
        printf("PASS two storage calls during the open: both hear it, %s; a later call returns at once\n",
               started[0]==2&&started[1]==2?"both are served in turn":"one is served and one refused cleanly");
    } else if(mode==13){
        owner=owner_task=host_task_create("sd-owner",owner_main,NULL,OS_PRIORITY_SD);
        host_task_create("worker",storage_caller,(void *)(uintptr_t)0,OS_PRIORITY_STORAGE);
        assert(sunstone_deadline_wait_until(now_us()+1000u)==SUNSTONE_DEADLINE_EXPIRED);
        assert(storage_state==SD_STARTING&&!started[0]);
        host_task_create("second",storage_caller,(void *)(uintptr_t)1,OS_PRIORITY_STORAGE);
        while(!started[0]||!started[1])
            assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_NOTIFIED);
        /* The failure note is published before the ready bit wakes the callers. */
        assert(started[0]==1&&started[1]==1&&opens==1&&ready==-1&&storage_state==SD_FAILED&&fail_notes==1);
        assert(now_us()==200000u);
        host_task_create("late",storage_caller,(void *)(uintptr_t)2,OS_PRIORITY_STORAGE);
        assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_NOTIFIED);
        assert(started[2]==1&&opens==1&&now_us()==200000u);
        puts("PASS a failed open answers every waiting task and every later one");
    } else if(mode==14){
        owner=owner_task=host_task_create("sd-owner",owner_main,NULL,OS_PRIORITY_SD);
        host_task_create("worker",storage_caller,(void *)(uintptr_t)0,OS_PRIORITY_STORAGE);
        while(!started[0])
            assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_NOTIFIED);
        assert(started[0]==1&&!opens&&ready==-1&&storage_state==SD_CLOSED&&quiesce_completed==1);
        host_task_create("late",storage_caller,(void *)(uintptr_t)2,OS_PRIORITY_STORAGE);
        assert(sunstone_deadline_wait_until(now_us()+1000000u)==SUNSTONE_DEADLINE_NOTIFIED);
        assert(started[2]==1&&!opens&&now_us()==0u);
        puts("PASS a CPU return before the open answers the waiting task without touching the card");
    } else if(mode==15){
        /* The main task waits 3 s, longer than its 1 s progress window and inside the open's bound, for an open that fails,
         * with a wake from another OS event at 1.6 s. The supervisor's verdict stays healthy throughout. */
        main_task_setup();
        const uint64_t from=now_us();
        const unsigned samples=5u;
        for(unsigned i=1;i<=samples;++i)host_run_at(from+i*500000u+250000u,healthy_now,NULL);
        host_run_at(from+1600000u,stray_wake,NULL);
        assert(start()==0&&ready==-1&&fail_notes==1&&now_us()==from+3000000u);
        assert(healthy_samples==samples&&os_services_healthy(now_us())==1);
        puts("PASS the main task waits 3 s for an open that fails; it hears the failure at once and the supervisor renews throughout");
    } else if(mode==16||mode==17){
        /* The main task posts one request of bound_kind, which the owner holds 1 us less than the kind's bound (16), or past
         * the bound and the progress window (17). Inside its bound the supervisor stays healthy until the request finishes,
         * and the main task then reports progress as an application does. Past it, the supervisor stays healthy until the
         * bound plus the window and finds the application stale from then on. */
        main_task_setup();
        assert(start()==1&&ready==1);
        const uint64_t bound=expected_bound((enum kind)bound_kind),from=now_us();
        hold_us[0]=mode==16?bound-1u:bound+PROGRESS_WINDOW_US+500000u;
        /* The last healthy sample: just before the finish inside the bound, 1 ms before the window ends past it. */
        const uint64_t last=mode==16?hold_us[0]-1u:bound+PROGRESS_WINDOW_US-1000u;
        unsigned samples=healthy_every(from+250000u,from+last);
        host_run_at(from+last,healthy_now,NULL);++samples;
        if(mode==17)host_run_at(from+bound+PROGRESS_WINDOW_US+1000u,stale_now,NULL);
        struct request r={.kind=(enum kind)bound_kind};
        assert(post(&writer_slot,&r,1)==1&&served==1&&now_us()==from+hold_us[0]);
        assert(healthy_samples==samples&&stale_samples==(mode==17));
        assert(!main_wake_pending && !ulTaskNotifyTakeIndexed(WAIT_INDEX,pdTRUE,0));
        if(mode==16){board_service_progress(OS_TASK_APPLICATION);assert(os_services_healthy(now_us())==1);}
        printf("PASS kind %u: the main task's request held %s its bound of %llu us\n",bound_kind,
               mode==16?"1 us inside":"past",(unsigned long long)bound);
    } else if(mode==20||mode==21){
        main_task_setup();
        assert(start()==1&&ready==1);
        const uint64_t from=now_us();
        const uint64_t hold=mode==20?2500000u:2000000u;
        /* Mode 21: the shortened allowance ends one progress path after the progress; the post's own bound, a step later,
         * must not keep the application healthy. */
        const uint64_t stale_at=from+OS_SD_WRITE_PROGRESS_US+PROGRESS_WINDOW_US+OS_SD_STEP_US/2u;
        const unsigned samples=healthy_every(from+250000u,from+(mode==20?hold:OS_SD_WRITE_PROGRESS_US+PROGRESS_WINDOW_US));
        if(mode==21)host_run_at(stale_at,stale_now,NULL);
        struct request r={.kind=K_WRITE_RANGE,.count=2040};
        assert(post(&writer_slot,&r,1)==1&&served==1&&now_us()==from+hold);
        assert(healthy_samples==samples&&stale_samples==(mode==21));
        assert(!main_wake_pending && !ulTaskNotifyTakeIndexed(WAIT_INDEX,pdTRUE,0));
        puts(mode==20?"PASS observed write progress renews supervision across a long write":
             "PASS a stalled writer's allowance shrinks to one progress interval and the main task hears it");
    }
}
int main(int argc,char **argv)
{
    assert(argc==2||argc==3);mode=(unsigned)atoi(argv[1]);
    if(argc==3)bound_kind=(unsigned)atoi(argv[2]);
    assert((mode==16||mode==17)==(argc==3));
    host_rtos_run(test,NULL,4,11000000u);return 0;
}
