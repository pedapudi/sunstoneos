/* Application execution and the application's calls. Device ownership stays in the
 * USB, capture, thermal and clock service tasks. */
#include "os.h"
#include <errno.h>
#include "sunstone_log.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "boot-timeline.h"
#undef os_application_wait_ready
#undef os_application_wait_unless
#undef os_application_wait_overdue
#ifdef SUNSTONE_SYSINFO
#include "sunstone_obs_owner.h"
#endif
#include "os-task.h"
#include "os_space.h"
#include "a733_rt_partition.h"
#include "sunstone_notify.h"
#include "board.h"
#include "a733_mapping_check.h"
#include "a733_storage_digest.h"
#include "sunstone_crumb.h"
#include "quiesce.h"
#include "cpu-return.h"
#include "sunstone_ble.h"
#include "sunstone_deadline.h"
#include "wallclock.h"
#ifndef SUNSTONE_OMIT_GPU
#include "gpu-share.h"
#include "owner-memory.h"
#include "pvr_compute_queue.h"
extern const struct ss_gpu_share ss_gpu_share __attribute__((weak));
extern const struct ss_gpu_share_set ss_gpu_shares __attribute__((weak));
int os_gpu_queue_quiesce(void);
struct gpu_peer {
    uint32_t core;
    StaticTask_t task_state;
    TaskHandle_t task;
    const struct ss_gpu_share *declaration;
    unsigned client;
    atomic_uint done;
};
static struct gpu_peer *gpu_peers;
static unsigned gpu_peer_count;
static atomic_uint peer_ready;
static struct pvr_compute_queue *peer_queue;

static int peer_declarations(const struct ss_gpu_share **declarations, unsigned *count)
{
    if (&ss_gpu_shares) {
        if (&ss_gpu_share || !ss_gpu_shares.peers || !ss_gpu_shares.count ||
            ss_gpu_shares.count >= configNUMBER_OF_CORES) return 0;
        *declarations = ss_gpu_shares.peers;
        *count = ss_gpu_shares.count;
    } else {
        *declarations = &ss_gpu_share;
        *count = &ss_gpu_share != NULL;
    }
    return 1;
}
unsigned os_application_gpu_peer_count(void) { return gpu_peer_count; }
int os_application_gpu_peer_capacity(unsigned *count)
{
    const struct ss_gpu_share *declarations;
    return peer_declarations(&declarations, count);
}
void os_application_gpu_peer_memory(void)
{
    const struct ss_gpu_share *declarations;
    unsigned count;
    if (!peer_declarations(&declarations, &count) || !count) return;
    /* Each peer requires a separate worker core. The declaration count is
     * bounded by the board's core count before reading peer records. */
    for (unsigned i = 0; i < count; ++i) {
        uint32_t bytes = declarations[i].stack_bytes;
        if (bytes < 1024 || (bytes & 15u)) return;
    }
    gpu_peers = os_owner_memory(count * sizeof(*gpu_peers), _Alignof(struct gpu_peer), OS_MEMORY_CACHED);
    if (!gpu_peers) return;
    for (unsigned i = 0; i < count; ++i)
        gpu_peers[i].declaration = &declarations[i];
    gpu_peer_count = count;
}
int pvr_compute_queue_runtime_program(const struct gpu_queue_program *program)
{ return !gpu_peer_count || program == gpu_peers[0].declaration->program; }
int os_application_gpu_share_bind(struct pvr_compute_queue *q)
{
    for (unsigned i = 0; i < gpu_peer_count; ++i) {
        if (!pvr_compute_queue_client_register(q, gpu_peers[i].task)) return 0;
        gpu_peers[i].client = q->client_count - 1;
    }
    peer_queue = q;
    return 1;
}
#endif
#include "boot.h"
#include "sunstone_usb_service.h"
#ifdef SUNSTONE_NEWLIB
#include "runtime.h"
#endif
#include <string.h>
#include "npu.h"
#include "sunstone_npu_service.h"
#include "cpu-return.h"
#include "owner-memory.h"
#include "thermal-report.h"
/* Where the application's tasks run (place): the main task's core (SS_MAIN_CORE_ANY when it may run on several), the
 * suggested worker cores, and the core whose task may use the NPU queue. */
static uint32_t main_core=SS_MAIN_CORE_ANY,worker_cores,npu_core=SS_NPU_CORE_NONE;
static atomic_uint prepared,finished,usb_ready,activity_generation;
static TaskHandle_t main_task;
extern void (*const __app_task_init_start[])(void) __attribute__((weak));
extern void (*const __app_task_init_end[])(void) __attribute__((weak));
/* The main task, for the virtual board's tests that give it a notification the OS would not (platform/qemu-os). */
TaskHandle_t os_application_main_task(void){return main_task;}
static _Atomic uint64_t main_ticks;  /* the counter as main_entry calls the application's main; 0 before */
#ifndef SUNSTONE_OMIT_GPU
static const struct gpu_peer *current_peer(void)
{
    if(gpu_peer_count){
        const TaskHandle_t task=xTaskGetCurrentTaskHandle();
        for(unsigned i=0;i<gpu_peer_count;++i)if(gpu_peers[i].task==task)return &gpu_peers[i];
    }
    return NULL;
}
/* A GPU peer task has its own core and no worker cores or NPU queue. */
uint32_t ss_main_core(void){const struct gpu_peer *peer=current_peer();return peer?peer->core:main_core;}
uint32_t ss_worker_cores(void){return current_peer()?0:worker_cores;}
uint32_t ss_npu_core(void){return current_peer()?SS_NPU_CORE_NONE:npu_core;}
#else
uint32_t ss_main_core(void){return main_core;}
uint32_t ss_worker_cores(void){return worker_cores;}
uint32_t ss_npu_core(void){return npu_core;}
#endif
int os_application_finished(void)
{return atomic_load_explicit(&finished,memory_order_acquire);}
/* The result record that ss_finish fills. An application that publishes more than the fixed record holds (the 48 bytes
 * of a failure record) declares the most it publishes as ss_result_bytes, and the OS takes a record of that size
 * before the application's tables are built (os_result_memory); without the declaration the fixed record is the one. */
extern const uint32_t ss_result_bytes __attribute__((weak));
static struct ss_result *published;
static size_t published_capacity;
const struct ss_result *os_application_result(void)
{
    const struct ss_result *fixed=(const void *)ss_result_record;
    return published&&fixed->status==SS_RESULT_PUBLISHED?published:fixed;
}
size_t os_application_result_capacity(void){return published_capacity;}
int os_result_memory(void)
{
    if(published)return 0;
    const struct os_boot *boot=os_boot();
    struct ss_result *fixed=(void *)ss_result_record;
    const size_t declared=&ss_result_bytes?ss_result_bytes:0;
    if(declared<=sizeof(struct ss_failure)){
        *fixed=(struct ss_result){SS_RESULT_MAGIC,SS_RESULT_VERSION,OS_RESULT_FIXED_BYTES,boot->epoch,0,0,0};
        published=fixed;published_capacity=sizeof(struct ss_failure);
        return 1;
    }
    const size_t result_bytes=sizeof(struct ss_result)+declared;
    struct ss_result *r=os_owner_memory_below(result_bytes,0,OS_MEMORY_CACHED,UINT64_C(1)<<32);
    if(!r)return 0;
    *r=(struct ss_result){SS_RESULT_MAGIC,SS_RESULT_VERSION,result_bytes,boot->epoch,0,0,0};
    const uint64_t location[2]={(uintptr_t)r,result_bytes};
    *fixed=(struct ss_result){SS_RESULT_MAGIC,SS_RESULT_VERSION,OS_RESULT_FIXED_BYTES,boot->epoch,0,
        SS_RESULT_PUBLISHED,sizeof(location)};
    memcpy(fixed+1,location,sizeof(location));
    published=r;published_capacity=declared;
    return 1;
}
/* The OS's wake-ups of an application task (docs/notifications.md): they use the runtime's index, never the
 * application's index 0, and reach the task only while it sleeps in an OS wait that registered here, so that a
 * deadline wait of the application does not end because of an OS event. A wait registers a node on the waiting task's
 * stack (os_wait_begin) and removes it when it ends (os_wait_end), inside the critical section that os_wake takes. */
unsigned sunstone_deadline_notify_index(void)
{
    /* An application task, tagged when the application starts, waits on the runtime's index; an OS service task on its own. */
    return xTaskGetApplicationTaskTag(NULL)?SS_NOTIFY_DEADLINE:SS_NOTIFY_OWN;
}
struct os_waiter {
    TaskHandle_t task;
    unsigned gave;
    enum wake_source source;
    struct os_waiter *next;
};
static struct os_waiter *waiters;
/* Retained main-task wake hints, kept separate so an unrelated USB change neither
 * wakes a private wait nor is lost across it: MAIN_WAKE_TASK for direct task wakes,
 * MAIN_WAKE_USB for USB changes while the main task is not waiting on USB. */
enum { MAIN_WAKE_TASK=1u, MAIN_WAKE_USB=2u };
static atomic_uint main_wake_pending;
static void os_notify_waiter(struct os_waiter *w)
{
    w->gave=1;
    xTaskNotifyGiveIndexed(w->task,SS_NOTIFY_DEADLINE);
}
/* A synchronous device call has a persistent done flag. If it completes before
 * registration, its caller observes done without carrying a wake into the next call. */
int os_application_wake_task_locked(TaskHandle_t task)
{
    for(struct os_waiter *w=waiters;w;w=w->next)
        if(w->task==task){os_notify_waiter(w);return 1;}
    return 0;
}
static void os_wake(TaskHandle_t task)
{
    if(!task)return;
    taskENTER_CRITICAL();
    if(!os_application_wake_task_locked(task)&&task==main_task)
        atomic_fetch_or_explicit(&main_wake_pending,MAIN_WAKE_TASK,memory_order_release);
    taskEXIT_CRITICAL();
}
/* The OS services that the application's end waits for (the NPU's retirement) wake the main task through here. */
void os_application_wake_main(void){os_wake(main_task);}
/* The application's step of a stop (apps/os/cpu-return.c), the WORK class before every service. The application is
 * threads of the OS, so the stop needs nothing from it: the step suspends every application task where it stands,
 * running, ready or blocked inside an OS call (kernel/scheduler/freertos.c os_space_stop_application), and is done once
 * their cores have taken them off. The services they used then stop in their own classes, as after a failure. Its bound
 * is the stop's shared one; what it waits for is each owner CPU's next scheduling pass. A task still not stopped at the
 * bound is recorded (0x769) with the application's latest progress site. */
static atomic_uint stopped;
int os_application_stopped(void)
{return os_application_finished()||atomic_load_explicit(&stopped,memory_order_acquire);}
static enum os_quiesce_result application_quiesce_step(struct os_quiesce *q)
{
    (void)q;
    /* A finished application too: its main task has ended, the tasks it created run on. */
    if(!main_task||atomic_load_explicit(&stopped,memory_order_acquire))return OS_QUIESCE_DONE;
    if(os_space_stop_application())return OS_QUIESCE_PENDING;
    atomic_store_explicit(&stopped,1,memory_order_release);
    return OS_QUIESCE_DONE;
}
static void application_quiesce_expired(struct os_quiesce *q)
{
    (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|0x769,
        os_application_progress_site(),SUNSTONE_CRUMB_HERE());
}
static struct os_quiesce application_quiesce={.owner=OS_QUIESCE_APPLICATION,.order=OS_QUIESCE_WORK,
    .step=application_quiesce_step,.expired=application_quiesce_expired};
static void notify_waiter_from_isr(struct os_waiter *w,long *woken)
{
    w->gave=1;
    vTaskNotifyGiveIndexedFromISR(w->task,SS_NOTIFY_DEADLINE,(BaseType_t *)woken);
}
/* The same wake-up from an interrupt handler, for a device whose completion interrupt ends an application task's wait
 * (the header I2C class). The kernel critical section is the one os_wake takes; the notification is given from the ISR and
 * the caller yields at the end of its handler when *woken is set. */
void os_application_wake_task_from_isr(TaskHandle_t task,long *woken)
{
    if(!task)return;
    unsigned found=0;
    UBaseType_t mask=taskENTER_CRITICAL_FROM_ISR();
    for(struct os_waiter *w=waiters;w;w=w->next)
        if(w->task==task){found=1;notify_waiter_from_isr(w,woken);}
    if(!found&&task==main_task)atomic_fetch_or_explicit(&main_wake_pending,MAIN_WAKE_TASK,memory_order_release);
    taskEXIT_CRITICAL_FROM_ISR(mask);
}
/* From a task: the wake-up os_wake gives the main task, for any application task. */
void os_application_wake_task(TaskHandle_t task){os_wake(task);}
static void os_wait_begin(struct os_waiter *w)
{
    taskENTER_CRITICAL();
    w->next=waiters;waiters=w;
    taskEXIT_CRITICAL();
}
static void os_wait_end(struct os_waiter *w)
{
    taskENTER_CRITICAL();
    for(struct os_waiter **p=&waiters;*p;p=&(*p)->next)if(*p==w){*p=w->next;break;}
    /* Clear a late OS event before the task's next OS wait. */
    if(w->gave)(void)ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE,pdTRUE,0);
    taskEXIT_CRITICAL();
}
void os_application_usb_ready(void)
{atomic_store_explicit(&usb_ready,1,memory_order_release);os_wake(main_task);}
/* 1 while the board runs and the application has not finished; -1 afterwards. The device classes end a call with it. */
int os_application_live(void)
{return board_live(NULL)&&!os_application_finished()?1:-1;}
static _Atomic uint32_t progress_site;
__attribute__((noinline)) void ss_progress(void)
{
    atomic_store_explicit(&progress_site,(uint32_t)(uintptr_t)__builtin_return_address(0),memory_order_relaxed);
    board_service_progress(OS_TASK_APPLICATION);
}
uint32_t os_application_progress_site(void){return atomic_load_explicit(&progress_site,memory_order_relaxed);}
uint64_t ss_counter_ticks(void)
{
    uint64_t now;__asm__ volatile("isb\n mrs %0,cntpct_el0":"=r"(now)::"memory");return now;
}
void os_application_changed(enum wake_source source)
{
    unsigned main_notified=0;
    taskENTER_CRITICAL();
    for(struct os_waiter *w=waiters;w;w=w->next)
        if(w->source&source){
            if(w->task==main_task)main_notified=1;
            os_notify_waiter(w);
        }
    /* Keep a USB hint while the main task is not waiting on USB. */
    if((source&WAIT_USB)&&main_task&&!main_notified)
        atomic_fetch_or_explicit(&main_wake_pending,MAIN_WAKE_USB,memory_order_release);
    taskEXIT_CRITICAL();
}
void os_application_changed_from_isr(enum wake_source source,long *woken)
{
    unsigned main_notified=0;
    UBaseType_t mask=taskENTER_CRITICAL_FROM_ISR();
    for(struct os_waiter *w=waiters;w;w=w->next)
        if(w->source&source){
            if(w->task==main_task)main_notified=1;
            notify_waiter_from_isr(w,woken);
        }
    if((source&WAIT_USB)&&main_task&&!main_notified)
        atomic_fetch_or_explicit(&main_wake_pending,MAIN_WAKE_USB,memory_order_release);
    taskEXIT_CRITICAL_FROM_ISR(mask);
}

static _Atomic uint64_t usb_generation;
uint64_t ss_usb_generation(void)
{return atomic_load_explicit(&usb_generation,memory_order_acquire);}
void os_application_usb_changed(void)
{
    atomic_fetch_add_explicit(&usb_generation,1,memory_order_release);
    os_application_changed(WAIT_USB);
}
/* Register before reading the predicate so an event either changes the
 * predicate or reaches the task through its notification. */
static int application_wait_event(uint64_t until,int (*ready)(void *),void *context,enum wake_source source,int certified)
{
    /* UINT64_MAX asks for no deadline of the caller's own (sunstone_app.h). The deadline wait refuses UINT64_MAX. */
    if(until==UINT64_MAX)until=OS_NO_DEADLINE_US;
    else if(until>OS_NO_DEADLINE_US)return SUNSTONE_DEADLINE_ERROR;
    struct os_waiter self={.task=xTaskGetCurrentTaskHandle(),.source=source};
    const int is_main=self.task==main_task;
    /* Only generic main waits inherit USB. Private calls supply a predicate. */
    if(is_main&&!ready&&source==WAIT_TASK)self.source=WAIT_USB;
    os_wait_begin(&self);
    int result=SUNSTONE_DEADLINE_NOTIFIED;
    const unsigned want=MAIN_WAKE_TASK|((self.source&WAIT_USB)?MAIN_WAKE_USB:0u);
    const unsigned kept=is_main?(atomic_fetch_and_explicit(&main_wake_pending,~want,memory_order_acq_rel)&want):0u;
    if(!kept&&!(ready&&ready(context))){
        /* An old deadline returns at once. Its supervision window starts now. */
        const uint64_t now=sunstone_deadline_now_us();
        if(until<now)until=now;
        /* Certification names the next recorded wait. A pending hint or
         * satisfied predicate must leave the previous certificate intact. */
        if(is_main&&certified&&!board_service_blocked_wait(OS_TASK_APPLICATION,until,UINT64_MAX))
            result=SUNSTONE_DEADLINE_ERROR;
        /* All application tasks use the same index. The main task registers at entry,
         * so the runtime records its wait against the certificate. */
        else result=sunstone_deadline_task_wait_until(until,SS_NOTIFY_DEADLINE);
    }
    os_wait_end(&self);
    return result;
}
static int call_unless(void *context)
{
    int (**unless)(void)=context;
    return (*unless)();
}
static int application_wait_until_unless(uint64_t until,int (*unless)(void))
{
    return application_wait_event(until,unless?call_unless:NULL,&unless,WAIT_TASK,1);
}
/* Generic public waits on the main task include USB; worker waits stay on direct task wakes. */
static int application_wait_until(uint64_t until)
{
    return application_wait_until_unless(until,NULL);
}

int os_application_wait_event(enum wake_source source,uint64_t until,int (*ready)(void *),void *context)
{
    if(!ready)return SUNSTONE_DEADLINE_ERROR;
    return application_wait_event(until,ready,context,source,1);
}
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context)
{
    return os_application_wait_event(WAIT_TASK,until,ready,context);
}
/* The wait of a caller that is past the time it certified for a call that is still not done: its device owner hangs.
 * Nothing certifies this wait, so that the supervisor, which found the last one run out, stops renewing the watchdogs and
 * the board resets; the call's end still wakes it, so an owner that is only late is waited for. */
int os_application_wait_overdue(int (*ready)(void *),void *context)
{
    if(!ready)return SUNSTONE_DEADLINE_ERROR;
    return application_wait_event(OS_NO_DEADLINE_US,ready,context,WAIT_TASK,0);
}

static int time_generation_changed(void *context)
{
    struct ss_time_status status;
    ss_time_status(&status);
    return status.generation!=*(const uint64_t *)context;
}

/* The network task publishes the generation before waking its subscribers. */
void os_time_changed(void)
{
    os_application_changed(WAIT_TIME);
}

int ss_time_wait(uint64_t generation,uint64_t until_us)
{
    while(!time_generation_changed(&generation)){
        if(sunstone_deadline_now_us()>=until_us)return 0;
        if(os_application_wait_event(WAIT_TIME,until_us,time_generation_changed,&generation)==SUNSTONE_DEADLINE_ERROR)return 0;
    }
    return 1;
}
/* The producer publishes its predicate before waking the task or signaling its source.
 * Registration and the second predicate check in application_wait_event close the race. */
static void application_wait_for(int (*done)(void),enum wake_source source,uint32_t failure)
{
    while(!done()){
        if(!board_live(NULL))ss_fail(failure);
        ss_progress();
        if(application_wait_event(OS_NO_DEADLINE_US,call_unless,&done,source,1)==SUNSTONE_DEADLINE_ERROR)ss_fail(failure);
    }
}
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
#include "owner-wakes.h"
static int usb_empty_never(void){return 0;}
static uint32_t usb_empty_saturate(uint64_t count,unsigned bits)
{const uint64_t most=(UINT64_C(1)<<bits)-1;return (uint32_t)(count<most?count:most);}
static _Noreturn void usb_port_report(void);
/* The empty-port diagnostic's measurement (apps/usb-empty-fail/main.c): one second after the host task reached ATTACH
 * and the Type-C provider LOOK. Fails with the owners' wakes in the window: Type-C in bits 7:0, GPIO power in bits 15:8
 * and the host in bits 31:16, each saturating; the detail carries the FUSB302 Device ID the provider read in bits 23:16
 * and its last CC classification in bits 29:24 (os_usb_empty_observe). A host that started its controller during the
 * window had an attachment, so the launcher reports the port instead. */
static _Noreturn void usb_empty_measure(void)
{
    uint64_t before[5],after[5];
    os_usb_empty_observe(before);
    const uint64_t end=a733_smp_counter()/24+1000000;
    while(a733_smp_counter()/24<end){
        if(os_application_live()<0)ss_fail(0x750);
        ss_progress();
        if(application_wait_until_unless(end,usb_empty_never)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x750);
    }
    os_usb_empty_observe(after);
    if(os_usb_failure_state()&4u)usb_port_report();
    /* A partner that toggling finds but the provider never attaches: fail with detail 0x794, the Device ID and CC
     * classification as for 0x790 and CLASSIFY's abandoned results (a733_typec dropped[0], at most 3) in bits 31:30, and
     * the results abandoned at the later checks (dropped[1] to [4]) as the value, one saturating byte each. */
    const unsigned *dropped=board.typec.provider.dropped;
    if(dropped[0]|dropped[1]|dropped[2]|dropped[3]|dropped[4])
        ss_fail_value(0x794|(uint32_t)(after[3]&0xff)<<16|(uint32_t)(after[4]&0x3f)<<24|(dropped[0]<3?dropped[0]:3u)<<30,
            dropped[1]|(uint32_t)dropped[2]<<8|(uint32_t)dropped[3]<<16|(uint32_t)dropped[4]<<24);
    ss_fail_value(0x790|(uint32_t)(after[3]&0xff)<<16|(uint32_t)(after[4]&0x3f)<<24,usb_empty_saturate(after[0]-before[0],8)|
        usb_empty_saturate(after[1]-before[1],8)<<8|usb_empty_saturate(after[2]-before[2],16)<<16);
}
/* The attached-port report: after the host started its controller on an attachment, wait for it to mount a device, then
 * finish with the port report (os_usb_port_report in apps/os/client.c), which the normal return carries. With no mount
 * within three seconds, fail with detail 0x792, the FUSB302 Device ID in bits 23:16, and the host's state
 * (host_stop_value) as the value. */
static int usb_port_mounted(void){return (os_usb_failure_state()&8u)!=0;}
static _Noreturn void usb_port_report(void)
{
    const uint64_t limit=a733_smp_counter()/24+3000000;
    while(!usb_port_mounted()){
        if(os_application_live()<0||a733_smp_counter()/24>=limit)
            ss_fail_value(0x792|(uint32_t)board.typec.provider.device_id<<16,os_usb_host_state());
        ss_progress();
        if(application_wait_until_unless(limit,usb_port_mounted)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x792);
    }
    uint8_t report[256];const size_t bytes=os_usb_port_report(report,sizeof(report));
    if(!bytes)ss_fail(0x793);
    ss_finish(report,bytes);
}

static _Noreturn void usb_inventory(uint32_t observation_us)
{
    const uint64_t now=a733_smp_counter()/24;
    const uint64_t end=now+observation_us;
    if(!observation_us)ss_fail(0x795);
    while(a733_smp_counter()/24<end){
        if(os_application_live()<0)ss_fail(0x795);
        ss_progress();
        if(application_wait_until_unless(end,usb_empty_never)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x795);
    }
    os_usb_inventory_request();
    application_wait_for(os_usb_inventory_ready,WAIT_TASK,0x795);
    size_t bytes;
    const void *report=os_usb_inventory_result(&bytes);
    ss_finish(report,bytes);
}
#endif
/* The OS wait with a condition test after registration (see application_wait_until_unless). */
int os_application_wait_unless(uint64_t until,int (*unless)(void)){return application_wait_until_unless(until,unless);}
/* The application starts once the volume's mount has settled (mounted, or no volume: apps/os/storage.c), so that its
 * first file call finds its inputs. 1 ready, 0 not yet, -1 the board has failed. */
static int application_entry_ready(void)
{
    if(os_application_live()<0)return -1;
    return os_storage_settled();
}
static int live_changed(void){return application_entry_ready()!=0;}
void ss_wait_until(uint64_t until)
{
    if(application_wait_until(until)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
}
int ss_sleep_until(uint64_t until)
{
    if(until>=OS_NO_DEADLINE_US)return 0;
    if(!until)return 1;
    /* Keep device hints pending for the next event wait. Each main task
     * certificate must be followed by its matching recorded deadline wait. */
    const int is_main=xTaskGetCurrentTaskHandle()==main_task;
    do{
        if(is_main){
            if(sunstone_deadline_now_us()>=until)return 1;
            if(!board_service_blocked_wait(OS_TASK_APPLICATION,until,UINT64_MAX))return 0;
        }
        const int result=sunstone_deadline_task_wait_until(until,SS_NOTIFY_DEADLINE);
        if(result!=SUNSTONE_DEADLINE_NOTIFIED)return result==SUNSTONE_DEADLINE_EXPIRED;
    }while(sunstone_deadline_now_us()<until);
    return 1;
}
/* A serial wait covers all ports. Publish before scanning the registered
 * waits so a task that registers later observes the change in its predicate. */
static atomic_uint serial_generation;
uint32_t ss_serial_events(void){return atomic_load_explicit(&serial_generation,memory_order_acquire);}
void os_application_serial_changed(void)
{
    atomic_fetch_add_explicit(&serial_generation,1,memory_order_release);
    os_application_changed(WAIT_SERIAL);
}
void os_application_serial_changed_from_isr(long *woken)
{
    atomic_fetch_add_explicit(&serial_generation,1,memory_order_release);
    os_application_changed_from_isr(WAIT_SERIAL,woken);
}
struct ss_wait_set ss_wait_snapshot(unsigned sources)
{
    struct ss_wait_set set={.sources=sources,
        .usb=sources&SS_WAIT_USB?ss_usb_generation():0,
        .serial=sources&SS_WAIT_SERIAL?ss_serial_events():0,
        .gpio=sources&SS_WAIT_GPIO?ss_pin_events():0};
    if(sources&SS_WAIT_TIME){
        struct ss_time_status status;
        ss_time_status(&status);
        set.time_generation=status.generation;
    }
    return set;
}
static int wait_changes(void *context)
{
    struct ss_wait_set *set=context;
    int changed=0;
    if((set->sources&SS_WAIT_USB)&&ss_usb_generation()!=set->usb)changed|=SS_WAIT_USB;
    if((set->sources&SS_WAIT_SERIAL)&&ss_serial_events()!=set->serial)changed|=SS_WAIT_SERIAL;
    if((set->sources&SS_WAIT_GPIO)&&ss_pin_events()!=set->gpio)changed|=SS_WAIT_GPIO;
    if((set->sources&SS_WAIT_TIME)&&time_generation_changed(&set->time_generation))changed|=SS_WAIT_TIME;
    return changed;
}
static int wait_once(struct ss_wait_set *set,uint64_t until)
{
    return os_application_wait_event(set->sources,until,wait_changes,set);
}
int ss_wait_set_until(struct ss_wait_set set,uint64_t until_us)
{
    if(!set.sources||(set.sources&~(SS_WAIT_USB|SS_WAIT_SERIAL|SS_WAIT_GPIO|SS_WAIT_TIME)))return -1;
    /* Ignore unrelated task hints and recheck the generations on timeout. */
    while(sunstone_deadline_now_us()<until_us){
        int result=wait_once(&set,until_us);
        if(result==SUNSTONE_DEADLINE_ERROR)return -1;
        int changed=wait_changes(&set);
        if(changed||result==SUNSTONE_DEADLINE_EXPIRED)return changed;
    }
    return wait_changes(&set);
}
void ss_serial_wait(uint32_t seen,uint32_t wait_us)
{
    const uint64_t until=a733_smp_counter()/24+(wait_us?wait_us:1);
    struct ss_wait_set set={.sources=SS_WAIT_SERIAL,.serial=seen};
    if(wait_once(&set,until)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x759);
}
void ss_usb_wait_since(uint64_t generation,uint64_t until_us)
{
    struct ss_wait_set set={.sources=SS_WAIT_USB,.usb=generation};
    if(wait_once(&set,until_us)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
}
void ss_usb_wait(uint32_t wait_us)
{
    const uint64_t until=a733_smp_counter()/24+(wait_us?wait_us:1);
    if(application_wait_event(until,NULL,NULL,WAIT_USB,1)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
}
int ss_throttled(void){return os_thermal_throttled();}
/* A measurement call, not part of the application kit (tools/sunstone-image-link.py): the run the radio's LAN ask names
 * (apps/os/radio.c sets config.lan_run from the boot's epoch), which apps/compose-measure records so that a card boot's
 * result can be compared with the run tools/lan_peer.py --card-boot paired with. */
uint64_t sunstone_lan_run(void){return os_boot()->epoch;}
int ss_clock_ready(void)
{
    return os_cpu_clock_ready();
}
void ss_activity_begin(void)
{
    void os_thermal_record_begin(void);
    atomic_fetch_add_explicit(&activity_generation,1,memory_order_relaxed);
    os_thermal_record_begin();
}
void ss_activity_end(int success)
{
    void os_thermal_record_end(int);os_thermal_record_end(success);
}
int ss_clock_info(char *line,size_t bytes)
{
    int os_cpu_clock_line(char *,size_t);return os_cpu_clock_line(line,bytes);
}
size_t ss_heap_peak(void)
{
#ifdef SUNSTONE_NEWLIB
    return runtime_heap_peak();
#else
    return 0;
#endif
}
unsigned os_application_activity_generation(void)
{return atomic_load_explicit(&activity_generation,memory_order_relaxed);}
int os_application_export_live(void)
{
    if(!board_live(NULL)||atomic_load_explicit(&board.result,memory_order_acquire)==2)return -1;
    return atomic_load_explicit(&usb_ready,memory_order_acquire)?1:0;
}
int os_application_pins(struct a733_pin_handoff *pins)
{
    return pins!=NULL;
}
#ifndef SUNSTONE_OMIT_GPU
static void peer_entry(void *context)
{
    struct gpu_peer *peer = context;
    while (!atomic_load_explicit(&peer_ready,memory_order_acquire)) {
        if (os_application_live() < 0) ss_fail(0x759);
        if(sunstone_deadline_task_wait_until(OS_NO_DEADLINE_US,SS_NOTIFY_DEADLINE)==SUNSTONE_DEADLINE_ERROR)
            ss_fail(0x758);
    }
    peer->declaration->main();
    /* Returning from the entry does not release a GPU-owned buffer. */
    if (!peer_queue || !peer->client) ss_fail(0x75a);
    const uint64_t end = sunstone_deadline_now_us() + os_application_window_us;
    while (atomic_load(&peer_queue->clients[peer->client].client_owed)) {
        if (os_application_live() < 0) ss_fail(0x75b);
        struct gpu_queue_context c = {peer_queue->generation, peer->client};
        struct gpu_queue_record record = {0};
        int result = gpu_queue_wait_until(c, &record, end);
        /* A reset retires a record. Failed isolation leaves it owed. */
        if (!record.sequence || record.result != result) ss_fail(0x75c);
        ss_progress();
    }
    atomic_store_explicit(&peer->done, 1, memory_order_release);
    os_wake(main_task);
    for (;;) vTaskSuspend(NULL);
}
static int peer_finished(void)
{
    for (unsigned i = 0; i < gpu_peer_count; ++i)
        if (!atomic_load_explicit(&gpu_peers[i].done, memory_order_acquire)) return 0;
    return 1;
}
#endif
static void main_entry(void *unused)
{
    (void)unused;
    if(!board_service_deadline_register(OS_TASK_APPLICATION))ss_fail(0x756);
    int live;
    while(!(live=application_entry_ready())){
        /* A stop before entry suspends this task here like any other (application_quiesce_step). */
        ss_progress();
        if(application_wait_until_unless(OS_NO_DEADLINE_US,live_changed)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
    }
    if(live<0)ss_fail(0x750);
    /* Opted-in constructors run with the same task and TLS as main. */
    for (void (*const *entry)(void) = __app_task_init_start; entry != __app_task_init_end; ++entry)
        (*entry)();
#ifndef SUNSTONE_OMIT_GPU
    atomic_store_explicit(&peer_ready, 1, memory_order_release);
    for (unsigned i = 0; i < gpu_peer_count; ++i)
        xTaskNotifyGiveIndexed(gpu_peers[i].task, SS_NOTIFY_DEADLINE);
#endif
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    /* Only this diagnostic waits for empty-port service startup. Keep the
     * private owner predicate out of the application's public ABI. */
    extern int os_usb_failure_ready(void);
    /* The USB host is an optional service that the first class call opens; this diagnostic measures it and makes no
     * class call, so the launcher opens it (entry 1797254085318153752-66586954 waited here until the runner's limit). */
    (void)os_service_open(OS_SERVICE_USB_HOST);
    application_wait_for(os_usb_failure_ready,WAIT_TASK,0x750);
#endif
    atomic_store_explicit(&main_ticks,a733_smp_counter(),memory_order_release);
    ss_application.main();
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    /* The application returns at once. The launcher then takes the observation the input file asks for: /input/observation
     * holds its length in microseconds as four little-endian bytes. */
    {
        uint32_t observation_us;
        const int fd=ss_file_open("/input/observation",SS_FILE_READ);
        if(fd>=0){
            if(ss_file_read(fd,0,&observation_us,sizeof(observation_us))!=(long)sizeof(observation_us))ss_fail(0x795);
            (void)ss_file_close(fd);
            usb_inventory(observation_us);
        }
        /* No such file: the run names no observation. Any other refusal fails with detail 0x800 plus the open's error
         * number (entry 1797254290413277266-88a51f65 placed the file, yet the launcher went on to the port report). */
        if(fd!=-ENOENT)ss_fail(0x800|((uint32_t)-fd&0xffu));
    }
    if(os_usb_failure_state()&4u)usb_port_report();
    usb_empty_measure();
#else
    ss_fail(0x755);
#endif
}
uint64_t os_application_main_ticks(void)
{return atomic_load_explicit(&main_ticks,memory_order_acquire);}
#ifdef SUNSTONE_SYSINFO_LOG
/* The main task dates its entry, after the input hashes, and the USB0 owner logs the date once it sees it. */
void os_application_log_main(void)
{
    static bool logged;
    uint64_t ticks=os_application_main_ticks();
    if(logged||!ticks)return;
    logged=true;
    os_log_milestone_at("application main",ticks);
}
#endif
int os_application_start(void)
{return !ss_application.main||atomic_load_explicit(&prepared,memory_order_acquire);}
int os_large_prepare(void);
const uint64_t *os_large_tag(void);
const void *os_large_task_tag(void);
/* Without a placement call, the main task uses a 64 KiB guarded stack, priority OS_PRIORITY_APPLICATION (1, below every
 * OS task: an application that does not rank its main task leaves every OS task ahead of it), and the application
 * affinity shared by tasks without an explicit placement. */
static struct { unsigned priority; uint32_t stack_bytes, affinity; } placement={
    OS_PRIORITY_APPLICATION,65536u,A733_SMP_APPLICATION_MASK};
static StaticTask_t main_task_state;
SS_LINKED_TASKS(application_main, main_task_state);
static void place(void)
{
    uint32_t affinity=placement.affinity;
    OS_WITH_NPU(npu_core=os_npu_queue_core();)
    const int one=!(affinity&(affinity-1u));
    main_core=one?(uint32_t)__builtin_ctz(affinity):SS_MAIN_CORE_ANY;
    worker_cores=os_worker_cores(affinity,a733_rt_effective_rt_mask());
}
/* Set when the init hook makes a placement call that is refused: the application then does not start, so a hook that
 * ignores the return still cannot run its main task where it did not ask. */
static int hook_refused;
int ss_main_task(unsigned priority,uint32_t stack_bytes,uint32_t affinity)
{
    if(!os_space_app_init_active)return -1;
    if(!priority||priority>=configMAX_PRIORITIES||stack_bytes<configMINIMAL_STACK_SIZE*sizeof(StackType_t)||
       stack_bytes%sizeof(StackType_t)||
       !os_space_affinity_allowed(affinity,a733_rt_effective_rt_mask())){
        hook_refused=1;return -1;
    }
    placement.priority=priority;placement.stack_bytes=stack_bytes;placement.affinity=affinity;
    place();
    return 0;
}
int ss_progress_window(uint64_t window_us)
{
    if(!os_space_app_init_active)return -1;
    if(!window_us){hook_refused=1;return -1;}
    os_application_window_us=window_us;return 0;
}
uint32_t ss_rt_core_mask(void)
{
    return a733_rt_effective_rt_mask();
}
uint32_t ss_bulk_core_mask(void)
{
    return a733_rt_effective_bulk_mask();
}
int os_application_prepare(void)
{
    if(atomic_load_explicit(&prepared,memory_order_acquire))return 0;
    struct a733_rt_plan rt_plan;
    if(a733_rt_plan_image(&rt_plan)!=A733_RT_PLAN_OK)return 0;
    if(rt_plan.active)placement.affinity=rt_plan.effective_app_mask;
    if(!ss_application.main){
        if(!os_host_memory())return 0;
#ifdef SUNSTONE_NEWLIB
        runtime_init();
#endif
        return 1;
    }
    place();
    /* The application's memory comes from the ledger before any task exists; a refusal stops the application. */
    if(!os_large_prepare())return 0;
    atomic_store_explicit(&prepared,1,memory_order_release);
#ifdef SUNSTONE_NEWLIB
    /* The static constructors run only here, after os_large_prepare attached the ledger's region as the C library's
     * heap: a constructor that allocates takes its memory from that heap (checks/qemu-os-boot.py,
     * heap-constructor-allocates). Calling runtime_init earlier would take the block from the linked heap and refuse the
     * region. They and the init hook are the application's: a task or a mutex they create is too (include/os_space.h). */
    os_space_app_init_active=1;
    runtime_init();
    os_space_app_init_active=0;
#endif
    if(ss_application.init){
        /* The hook runs before the scheduler starts and before the main task exists: it may place the main task
         * (ss_main_task), set the supervision window (ss_progress_window) and create tasks, with FreeRTOS directly or
         * with the kit's ss_task_create_static_affinity_set. Either way the task is the application's
         * (include/os_space.h). */
        os_space_app_init_active=1;
        ss_application.init();
        os_space_app_init_active=0;
        if(hook_refused)return 0;
    }
    uint32_t stack_bytes[configNUMBER_OF_CORES] = {placement.stack_bytes};
    if(!stack_bytes[0])stack_bytes[0]=65536u;
    void *stacks[sizeof stack_bytes/sizeof stack_bytes[0]];
    unsigned stack_count=1;
#ifndef SUNSTONE_OMIT_GPU
    const struct ss_gpu_share *declarations;
    unsigned count;
    uint32_t assigned = 0;
    if (!peer_declarations(&declarations, &count) || count != gpu_peer_count) return 0;
    for (unsigned i = 0; i < count; ++i) {
        struct gpu_peer *peer = &gpu_peers[i];
        const struct ss_gpu_share *declaration = peer->declaration;
        if (declaration->program != declarations[0].program ||
            !os_gpu_share_admit(declaration, ss_application.name, placement.priority,
                                placement.affinity, assigned, &peer->core)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (!strcmp(declaration->name, declarations[j].name)) return 0;
        assigned |= SS_CORE(peer->core);
        stack_bytes[stack_count++] = declaration->stack_bytes;
    }
    worker_cores &= ~assigned;
#endif
    if (!os_large_application_stacks(stack_bytes, stacks, stack_count)) return 0;
#ifndef SUNSTONE_OMIT_GPU
    for (unsigned i = 0; i < count; ++i) {
        struct gpu_peer *peer = &gpu_peers[i];
        const struct ss_gpu_share *declaration = peer->declaration;
        /* Created with the application's tag: an application task, at the priority its declaration names. */
        peer->task = os_task_create_static_affinity_set(os_large_task_tag(), peer_entry, declaration->name,
            stack_bytes[i + 1] / sizeof(StackType_t), peer, declaration->priority,
            stacks[i + 1], &peer->task_state, (UBaseType_t)1 << peer->core);
        if (!peer->task) return 0;
    }
#endif
    if(!os_quiesce_register(&application_quiesce))return 0;
    /* Created with the application's tag, at the priority of the placement. */
    main_task=os_task_create_static_affinity_set(os_large_task_tag(),main_entry,ss_application.name,
        stack_bytes[0]/sizeof(StackType_t),NULL,placement.priority,stacks[0],&main_task_state,(UBaseType_t)placement.affinity);
    if(!main_task)return 0;
    return 1;
}
/* The kit's task creation (include/sunstone_app.h): the new task is the application's, whichever task or hook calls. The
 * tag is the caller's when a task calls, and the application's own in the init hook, where nothing runs yet. A caller
 * that carries no tag is not an application's task, and the creation is refused (null). FreeRTOS's own creation calls
 * work as well (include/os_space.h). */
void *ss_task_create_static_affinity_set(void (*entry)(void *),const char *name,uint32_t stack_words,void *arg,
    unsigned long priority,void *stack,void *tcb,unsigned long affinity)
{
    const int hook=xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED;
    const void *space=hook?(os_space_app_init_active?(const void *)os_large_tag():NULL):(const void *)xTaskGetApplicationTaskTag(NULL);
    if(!space||!os_space_affinity_allowed((uint32_t)affinity,a733_rt_effective_rt_mask()))
        return NULL;
    return os_task_create_static_affinity_set(space,entry,name,stack_words,arg,(UBaseType_t)priority,
        (StackType_t *)stack,(StaticTask_t *)tcb,(UBaseType_t)affinity);
}
/* The first-failure record names the detail and the caller of ss_fail. */
/* An application task's failure after a stop has begun is the stop's to end: the task suspends, as the stop's
 * application step would suspend it (application_quiesce_step), and the board does not fail. An OS task's failure is
 * still the board's. */
static void stop_owns_failure(void)
{
    if(os_stop_requested()&&xTaskGetApplicationTaskTag(NULL))for(;;)vTaskSuspend(NULL);
}
__attribute__((noinline)) _Noreturn void ss_fail_value(uint32_t detail,uint32_t value)
{
    stop_owns_failure();
    /* A USB application's failure that names no aux carries the host's state there. */
    uint32_t os_usb_host_snapshot(void);
    if(!(detail&UINT32_C(0x7fff0000)))detail|=(os_usb_host_snapshot()&0x7fffu)<<16;
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|
        (detail&UINT32_C(0x7fff0fff)),value,__builtin_return_address(0));
    for(;;)vTaskSuspend(NULL);
}
__attribute__((noinline)) _Noreturn void ss_fail(uint32_t detail)
{
    stop_owns_failure();
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|(detail&0xfff),detail,
        __builtin_return_address(0));
    for(;;)vTaskSuspend(NULL);
}
_Noreturn void ss_finish(const void *data,size_t bytes)
{
    if(xTaskGetCurrentTaskHandle()!=main_task || (!data&&bytes)||!published||bytes>published_capacity||os_application_finished())ss_fail(0x756);
#ifndef SUNSTONE_OMIT_GPU
    const uint64_t peer_end = sunstone_deadline_now_us() + os_application_window_us;
    while (!peer_finished()) {
        if (os_application_live() < 0 || sunstone_deadline_now_us() >= peer_end) ss_fail(0x75d);
        ss_progress();
        if (application_wait_until_unless(peer_end, peer_finished) == SUNSTONE_DEADLINE_ERROR) ss_fail(0x75d);
    }
    if(!os_gpu_queue_quiesce())ss_fail(0x75e);
#endif
    /* The GPU and the NPU retire here: they stop only through the application's own close, which a stop's device
     * classes (apps/os/cpu-return.c) need, also when the stop comes long after the finish. The NPU's wait is bounded by
     * the application's declared window (ss_progress_window). */
    OS_WITH_NPU(const uint64_t window_end=a733_smp_counter()/24+os_application_window_us;)
#ifndef SUNSTONE_OMIT_GPU
    if(!os_gpu_retire())ss_fail(0x757);
#endif
    os_usb_service_retire();
    application_wait_for(os_usb_service_idle,WAIT_USB,0x758);
    /* The volume keeps serving SSH and the shell; the OS stop unmounts it (apps/os/storage.c storage_quiesce_step). */
#ifndef SUNSTONE_OMIT_NPU
    /* The closed NPU mailbox takes no further run, and its owner publishes its report. */
    (void)ss_npu_service_retire();
    /* SDK CLOSE transfers no bootstrap/local-stop authority. Wait for its
     * immutable client report and revalidate the live IRQ/runtime state. */
    while(!os_npu_retirement_check()){
        /* A failed NPU (a late interrupt or runtime fault at the retirement check, or a fault during the run) is the
         * NPU's "no device": it never completes its retirement, so the finish fails now rather than at the window. */
        const unsigned npu_state=os_npu_retirement_state();
        if(os_application_live()<0||(npu_state&OS_NPU_STATE_FAILED)||a733_smp_counter()/24>=window_end)
            ss_fail_value(0x75f,npu_state);
        ss_progress();
        /* The client's report and the bootstrap's local stop wake the main task (os_application_wake_main). */
        if(application_wait_until_unless(window_end,os_npu_complete)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
    }
#endif
#ifdef SUNSTONE_SYSINFO
    os_obs_app_end();
#endif
    /* os_result_memory wrote the record's header. */
    struct ss_result *r=published;
    r->payload_bytes=bytes;if(bytes)memcpy(r+1,data,bytes);
    /* The result's first word beside the stop reason, before the supervisor can see the finish and stop: a reset loses
     * this record, and the RTC words survive it (include/sunstone_crumb.h, SUNSTONE_CRUMB_RESULT_MAGIC). */
    uint32_t first=0;if(bytes)memcpy(&first,data,bytes<sizeof(first)?bytes:sizeof(first));
    sunstone_crumb_result(first,(uint32_t)bytes);
    r->status=SS_RESULT_FINISHED;
    atomic_store_explicit(&finished,1,memory_order_release);

    for(;;)vTaskSuspend(NULL);
}
/* Two reply pages. The OS's own replies (the result record, thermal reports, the console and refusals) use os_frame,
 * which only the USB0 owner writes. An application's reply uses mailbox.frame, which its task writes, so a pending
 * application request never holds an OS reply back. One page each is enough because the USB0 owner queues one frame at
 * a time and builds the next only after the previous one has gone. */
extern const uint32_t ss_host_reply_limits[SS_HOST_OPERATION_COUNT] __attribute__((weak));
_Static_assert(SS_HOST_OPERATION_COUNT==SS_HOST_OS_FIRST,"application operation range");
enum host_state {HOST_EMPTY, HOST_OFFERED, HOST_RECEIVING, HOST_RECEIVED, HOST_REPLYING, HOST_REPLY};
static struct {
    atomic_uint state;
    _Atomic(TaskHandle_t) waiter;
    struct ss_host_request request;
    struct ss_host_frame *frame;
} mailbox;
static struct ss_host_frame *os_frame;
static size_t os_frame_bytes;

int os_host_memory(void)
{
    /* An application's reply length is independent of the request count. */
    size_t app=0;
    if(ss_application.main){
        if(ss_host_reply_limits){
            for(unsigned op=0;op<SS_HOST_OPERATION_COUNT;++op){
                uint32_t bytes=ss_host_reply_limits[op];
                if(op>=SS_HOST_OS_REPORT_FIRST&&op<=SS_HOST_OS_REPORT_LAST&&bytes)return 0;
                if(app<bytes)app=bytes;
            }
        }else app=SS_HOST_PAYLOAD_BYTES;
        if(app>SIZE_MAX-sizeof(*mailbox.frame))return 0;
    }
    /* The OS's own replies: the result record, the thermal report and a console page. */
    size_t page=sizeof(struct ss_result)+published_capacity;
    if(page<OS_RESULT_FIXED_BYTES)page=OS_RESULT_FIXED_BYTES;
    size_t thermal=os_thermal_report_capacity();
    if(page<thermal)page=thermal;
    if(page<OS_HOST_CONSOLE_PAGE)page=OS_HOST_CONSOLE_PAGE;
    /* The OS paginates records using the request's uint16_t count. */
    if(page>UINT16_MAX)page=UINT16_MAX;
    os_frame=os_owner_memory(sizeof(*os_frame)+page,0,OS_MEMORY_CACHED);
    if(!os_frame)return 0;
    os_frame_bytes=page;
    if(!ss_application.main)return 1;
    mailbox.frame=os_owner_memory(sizeof(*mailbox.frame)+app,0,OS_MEMORY_CACHED);
    return mailbox.frame!=NULL;
}
struct ss_host_frame *os_host_frame(void){return os_frame;}
size_t os_host_frame_bytes(void){return os_frame_bytes;}
static int host_request_pending(void){return atomic_load_explicit(&mailbox.state,memory_order_seq_cst)!=HOST_EMPTY;}
int os_host_offer(const struct ss_host_request *request)
{
    /* The application owns every request number below the OS's except the OS reports. */
    if(!ss_application.main||!request||request->op>=SS_HOST_OS_FIRST||
       (request->op>=SS_HOST_OS_REPORT_FIRST&&request->op<=SS_HOST_OS_REPORT_LAST)||
       atomic_load_explicit(&mailbox.state,memory_order_seq_cst))return 0;
    mailbox.request=*request;atomic_store_explicit(&mailbox.state,HOST_OFFERED,memory_order_seq_cst);
    TaskHandle_t waiter=atomic_load_explicit(&mailbox.waiter,memory_order_seq_cst);
    os_wake(waiter);return 1;
}
int ss_host_recv(struct ss_host_request *request,uint32_t wait_us)
{
    if(!request||!board_live(NULL))return -1;
    /* Publish waiter before checking the request to avoid a lost wake-up. */
    atomic_store_explicit(&mailbox.waiter,xTaskGetCurrentTaskHandle(),memory_order_seq_cst);
    unsigned state=atomic_load_explicit(&mailbox.state,memory_order_seq_cst);
    /* Sleep until a request arrives, the board fails or wait_us has passed; a wake-up for another reason, such as
     * a USB event the OS reports, does not end the call. */
    for(uint64_t until=a733_smp_counter()/24+wait_us;state==HOST_EMPTY&&wait_us&&a733_smp_counter()/24<until&&board_live(NULL);){
        /* The offer wakes only a registered waiter: test the mailbox again once registered. */
        if(application_wait_until_unless(until,host_request_pending)==SUNSTONE_DEADLINE_ERROR)return -1;
        state=atomic_load_explicit(&mailbox.state,memory_order_seq_cst);
    }
    if(!board_live(NULL))return -1;
    if(state!=HOST_OFFERED||!atomic_compare_exchange_strong_explicit(&mailbox.state,&state,HOST_RECEIVING,
        memory_order_acquire,memory_order_relaxed))return 0;
    *request=mailbox.request;
    atomic_store_explicit(&mailbox.state,HOST_RECEIVED,memory_order_release);
    return 1;
}
int ss_host_send(const struct ss_host_reply *reply)
{
    if(!reply||(!reply->data&&reply->bytes)||!mailbox.frame)return -1;
    unsigned state=HOST_RECEIVED;
    if(!atomic_compare_exchange_strong_explicit(&mailbox.state,&state,HOST_REPLYING,
        memory_order_acquire,memory_order_relaxed))return -1;
    const uint8_t op=mailbox.request.op;
    if(reply->bytes>(ss_host_reply_limits?ss_host_reply_limits[op]:SS_HOST_PAYLOAD_BYTES)){
        atomic_store_explicit(&mailbox.state,HOST_RECEIVED,memory_order_release);
        return -1;
    }
    struct ss_host_frame *frame=mailbox.frame;
    *frame=(struct ss_host_frame){.magic=SS_FRAME_MAGIC,.version=reply->version,.state=reply->state,
        .bytes=reply->bytes,.total=reply->total,.offset=mailbox.request.offset,.op=op,
        .epoch=os_boot()->epoch,.generation=os_boot()->generation};
    memcpy(frame->tag,reply->tag,sizeof(frame->tag));
    if(reply->bytes)memcpy(frame+1,reply->data,reply->bytes);
    atomic_store_explicit(&mailbox.state,HOST_REPLY,memory_order_release);
    os_usb0_notify(); /* the USB0 owner waits for the reply */
    return 1;
}
struct ss_host_frame *os_host_reply(void)
{
    return atomic_load_explicit(&mailbox.state,memory_order_acquire)==HOST_REPLY?mailbox.frame:NULL;
}
void os_host_delivered(void){atomic_store_explicit(&mailbox.state,HOST_EMPTY,memory_order_release);}
/* The host reset the channel or left: withdraw a request the application has not taken, and drop a reply it finished.
 * 0 while the application holds the request; the USB0 owner then drops the reply when it comes (os_host_delivered). */
int os_host_abandon(void)
{
    unsigned state=HOST_OFFERED;
    if(atomic_compare_exchange_strong_explicit(&mailbox.state,&state,HOST_EMPTY,memory_order_acq_rel,memory_order_acquire))
        return 1;
    if(state==HOST_REPLY)os_host_delivered();
    return state==HOST_EMPTY||state==HOST_REPLY;
}
