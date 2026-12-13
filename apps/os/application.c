/* Application execution and the EL0-safe calls. Device ownership stays in the
 * USB, capture, thermal and clock service tasks. */
#include "os.h"
#include "sunstone_log.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#undef os_application_wait_ready
#undef os_application_wait_unless
#ifdef SUNSTONE_SYSINFO
#include "sunstone_obs_owner.h"
#endif
#include "os-task.h"
#include "os_space.h"
#include "a733_rt_partition.h"
#include "sunstone_notify.h"
#include "../board/application.h"
#include "../board/session.h"
#include "a733_mapping_check.h"
#include "a733_storage_digest.h"
#include "sunstone_crumb.h"
#include "quiesce.h"
#include "cpu-return.h"
#include "sunstone_ble.h"
#include "sunstone_deadline.h"
#include "sunstone_wifi_credential.h"
#include "wifi-card.h"
#include "wallclock.h"
#ifdef SUNSTONE_A733_OS_GPU
#include "gpu-share.h"
#include "owner-memory.h"
#include "pvr_compute_queue.h"
extern const struct ss_gpu_share ss_gpu_share __attribute__((weak));
extern const struct ss_gpu_share_set ss_gpu_shares __attribute__((weak));
int os_gpu_queue_quiesce(void);
struct gpu_peer {
    struct ss_grant grant;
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
    gpu_peers = os_owner_memory(count * sizeof(*gpu_peers), _Alignof(struct gpu_peer), OS_MEMORY_EL0_WRITE);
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
#ifdef SUNSTONE_A733_OS_USB_CLASSES
#include "sunstone_usb_service.h"
#endif
#ifdef SUNSTONE_NEWLIB
#include "runtime.h"
#endif
#include <string.h>
/* The headset library's capture length: absent (null) in an image that does not link it. */
extern int os_headset_capture_frames(uint32_t *) __attribute__((weak));
#include "npu.h"
#include "sunstone_npu_service.h"
#include "cpu-return.h"
#include "owner-memory.h"
#include "thermal-report.h"
static struct ss_grant grant;
static atomic_uint prepared,finished,usb_ready,activity_generation;
static atomic_uint_fast64_t observed_until;
static struct a733_typec_token attachment;
static TaskHandle_t main_task;
extern void (*const __app_task_init_start[])(void) __attribute__((weak));
extern void (*const __app_task_init_end[])(void) __attribute__((weak));
/* The main task, for the virtual board's tests that give it a notification the OS would not (platform/qemu-os). */
TaskHandle_t os_application_main_task(void){return main_task;}
/* 1 when the caller runs at EL1: a privileged task (the NPU's bootstrap, client and worker among them) or an exception
 * handler. The port's task register, TPIDRRO_EL0, carries the bit; EL0 can read it, and the interrupt and supervisor
 * entries set it. Before the first task, a zero TCB field identifies EL1 startup. The port installs a nonzero TCB
 * before returning to an application task at EL0, where this function returns 0. */
int os_task_at_el1(void)
{
    uint64_t tag=ullPortGetTaskRegister();
    return !(tag&portTASK_REGISTER_TCB_MASK)||(int)((tag>>portTASK_REGISTER_EL1_BIT)&1u);
}
static atomic_uint_fast64_t finish_by;
static _Atomic uint64_t main_ticks;  /* the counter as main_entry calls the application's main; 0 before */
const struct ss_grant *ss_grant(void)
{
    if (!atomic_load_explicit(&prepared,memory_order_acquire)) return NULL;
#ifdef SUNSTONE_A733_OS_GPU
    if (gpu_peer_count) {
        const TaskHandle_t task = xTaskGetCurrentTaskHandle();
        for (unsigned i = 0; i < gpu_peer_count; ++i)
            if (gpu_peers[i].task == task) return &gpu_peers[i].grant;
    }
#endif
    return &grant;
}
int os_application_finished(void)
{return atomic_load_explicit(&finished,memory_order_acquire);}
/* The published result record and its payload capacity, taken at admission (os_result_memory). */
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
    const struct ss_run_fact *run=os_session_run();
    if(published||!run||run->result_bytes>SIZE_MAX-sizeof(struct ss_result))return 0;
    unsigned inputs=0,outputs=0;
    const struct ss_input_fact *in=os_session_inputs(&inputs);
    const struct ss_output_fact *out=os_session_outputs(&outputs);
    /* The grant descriptors share the result's EL0 mapping. The runner reads
     * only the result and its payload, within the 32-bit FEL address range. */
    size_t result_bytes=sizeof(struct ss_result)+(size_t)run->result_bytes;
    const size_t align=_Alignof(struct ss_span);
    size_t span_bytes=((size_t)inputs+outputs)*sizeof(struct ss_span);
    if(result_bytes>SIZE_MAX-(align-1))return 0;
    size_t span_offset=(result_bytes+align-1)&~(align-1);
    struct ss_result *r=os_owner_memory_below(result_bytes,0,OS_MEMORY_EL0_WRITE,UINT64_C(1)<<32);
    if(!r)return 0;
    struct ss_span *spans=NULL;
    if(span_bytes){
        size_t tail=(-span_offset)&(OS_MEMORY_EL0_BLOCK-1);
        spans=span_bytes<=tail?(void *)((uint8_t *)r+span_offset):
            os_owner_memory(span_bytes,0,OS_MEMORY_EL0_READ);
        if(!spans)return 0;
    }
    for(unsigned i=0;i<inputs;++i)spans[i]=(struct ss_span){(void *)(uintptr_t)in[i].address,in[i].bytes};
    for(unsigned i=0;i<outputs;++i)spans[inputs+i]=(struct ss_span){(void *)(uintptr_t)out[i].address,out[i].bytes};
    grant.regions=span_bytes?spans:NULL;
    grant.region_count=inputs+outputs;
    *r=(struct ss_result){SS_RESULT_MAGIC,SS_RESULT_VERSION,result_bytes,board.session.epoch,
        board.session.generation,0,0};
    struct ss_result *fixed=(void *)ss_result_record;
    const uint64_t location[2]={(uintptr_t)r,result_bytes};
    *fixed=(struct ss_result){SS_RESULT_MAGIC,SS_RESULT_VERSION,OS_RESULT_FIXED_BYTES,board.session.epoch,
        board.session.generation,SS_RESULT_PUBLISHED,sizeof(location)};
    memcpy(fixed+1,location,sizeof(location));
    published=r;published_capacity=(size_t)run->result_bytes;
    return 1;
}
int os_application_succeeded(void)
{return os_application_finished()&&published&&published->status==SS_RESULT_FINISHED;}
void os_application_failed(const struct ss_failure *failure,uint64_t epoch,uint64_t generation)
{
    struct ss_result *r=(void *)ss_result_record;
    r->magic=SS_RESULT_MAGIC;r->version=SS_RESULT_VERSION;r->bytes=OS_RESULT_FIXED_BYTES;
    r->epoch=epoch;r->generation=generation;
    memcpy(r+1,failure,sizeof(*failure));r->payload_bytes=sizeof(*failure);
    atomic_thread_fence(memory_order_release);
    r->status=SS_RESULT_FAILED;
    atomic_store_explicit(&finished,1,memory_order_release);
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
struct os_waiter { TaskHandle_t task; unsigned gave, wake_on_time; struct os_waiter *next; };
static struct os_waiter *waiters;
/* A wake-up of the main task that finds it with no registered wait is kept here, and the main task's next OS wait
 * consumes it right after it registers, so an event between the caller's test and the registration is not lost. */
static atomic_uint main_wake_pending;
static void os_notify_waiter(struct os_waiter *w)
{
    w->gave=1;
    xTaskNotifyGiveIndexed(w->task,SS_NOTIFY_DEADLINE);
}
static void os_wake(TaskHandle_t task)
{
    if(!task)return;
    unsigned found=0;
    taskENTER_CRITICAL();
    for(struct os_waiter *w=waiters;w;w=w->next)if(w->task==task){found=1;os_notify_waiter(w);}
    if(!found&&task==main_task)atomic_store_explicit(&main_wake_pending,1,memory_order_release);
    taskEXIT_CRITICAL();
}
/* The OS services that the application's end waits for (the NPU's retirement) wake the main task through here. */
void os_application_wake_main(void){os_wake(main_task);}
/* The application's step of a stop (apps/os/cpu-return.c), the WORK class before every service: ss_stop_requested turns true and
 * the main task's wait returns, and the step is done once the application has finished. Its bound is the window the
 * application declared (ss_progress_window): the time it may already spend without reporting. An application still
 * running at the bound is recorded with its latest progress site (0x769). In the returning lifetime a stop begins only
 * after the result or a claimed failure, so the step is done at once. */
static unsigned stop_told;
static enum os_quiesce_result application_quiesce_step(struct os_quiesce *q)
{
    if(!main_task||os_application_finished()||os_cpu_return_failing())return OS_QUIESCE_DONE;
    q->bound_us=os_application_window_us;
    if(!stop_told){stop_told=1;os_wake(main_task);}
    return OS_QUIESCE_PENDING;
}
static void application_quiesce_expired(struct os_quiesce *q)
{
    (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|0x769,
        os_application_progress_site(),SUNSTONE_CRUMB_HERE());
}
static struct os_quiesce application_quiesce={.owner=OS_QUIESCE_APPLICATION,.order=OS_QUIESCE_WORK,
    .step=application_quiesce_step,.expired=application_quiesce_expired};
int ss_stop_requested(void){return os_stop_requested();}
/* The same wake-up from an interrupt handler, for a device whose completion interrupt ends an application task's wait
 * (the header I2C class). The kernel critical section is the one os_wake takes; the notification is given from the ISR and
 * the caller yields at the end of its handler when *woken is set. */
void os_application_wake_task_from_isr(TaskHandle_t task,long *woken)
{
    if(!task)return;
    unsigned found=0;
    UBaseType_t mask=taskENTER_CRITICAL_FROM_ISR();
    for(struct os_waiter *w=waiters;w;w=w->next)
        if(w->task==task){found=1;w->gave=1;vTaskNotifyGiveIndexedFromISR(task,SS_NOTIFY_DEADLINE,(BaseType_t *)woken);}
    if(!found&&task==main_task)atomic_store_explicit(&main_wake_pending,1,memory_order_release);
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
int ss_live(void)
{
    if(!board_live(NULL)||os_application_finished()||atomic_load_explicit(&board.result,memory_order_acquire)==2)return -1;
    if(!ss_grant()||((grant.devices&SS_DEVICE_USB_DEVICE)&&
       !atomic_load_explicit(&usb_ready,memory_order_acquire)))return 0;
    if(!(grant.devices&SS_DEVICE_USB_STORAGE))return atomic_load_explicit(&board.result,memory_order_acquire)==3;
    return a733_smp_counter()/24<atomic_load_explicit(&observed_until,memory_order_acquire);
}
static _Atomic uint32_t progress_site;
__attribute__((noinline)) void ss_progress(void)
{
    atomic_store_explicit(&progress_site,(uint32_t)(uintptr_t)__builtin_return_address(0),memory_order_relaxed);
    board_service_progress(OS_SERVICE_APPLICATION);
}
uint32_t os_application_progress_site(void){return atomic_load_explicit(&progress_site,memory_order_relaxed);}
uint64_t ss_counter_ticks(void)
{
    uint64_t now;__asm__ volatile("isb\n mrs %0,cntpct_el0":"=r"(now)::"memory");return now;
}
void os_application_usb_changed(void)
{os_wake(main_task);}
/* Register before reading the predicate so an event either changes the
 * predicate or reaches the task through its notification. */
static int application_wait_event(uint64_t until,int (*ready)(void *),void *context,unsigned wake_on_time)
{
    /* UINT64_MAX asks for no deadline of the caller's own (sunstone_app.h); the session's deadline bounds the wait, and
     * a resident session's lies beyond every counter value (apps/board/main.c). The deadline wait refuses UINT64_MAX. */
    if(until==UINT64_MAX)until=board.session.deadline_us;
    struct os_waiter self={.task=xTaskGetCurrentTaskHandle(),.wake_on_time=wake_on_time};
    const int is_main=self.task==main_task;
    if(is_main){
        uint64_t limit=board.session.deadline_us;
        uint64_t window=os_application_window_us;
        uint64_t health=until>UINT64_MAX-window?UINT64_MAX:until+window;
        if(health>limit)health=limit;
        if(!board_service_blocked_until(OS_SERVICE_APPLICATION,health))return SUNSTONE_DEADLINE_ERROR;
    }
    os_wait_begin(&self);
    int result=0;
    const int kept=is_main&&atomic_exchange_explicit(&main_wake_pending,0,memory_order_acq_rel);
    if(!kept&&!(ready&&SS_STACK_CALL(app_wait_ready,ready)(context))){
        result=is_main?sunstone_deadline_wait_until(until):
                       sunstone_deadline_task_wait_until(until,SS_NOTIFY_DEADLINE);
    }
    os_wait_end(&self);
    return result;
}
static int call_unless(void *context)
{
    int (**unless)(void)=context;
    return SS_STACK_CALL(app_wait_unless,*unless)();
}
static int application_wait_until_unless(uint64_t until,int (*unless)(void))
{
    return application_wait_event(until,unless?SS_STACK_BIND(app_wait_ready,call_unless):NULL,&unless,0);
}
static int application_wait_until(uint64_t until){return application_wait_until_unless(until,NULL);}

int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *context)
{
    if(!ready)return SUNSTONE_DEADLINE_ERROR;
    return application_wait_event(until,ready,context,0);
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
    taskENTER_CRITICAL();
    for(struct os_waiter *w=waiters;w;w=w->next)
        if(w->wake_on_time)os_notify_waiter(w);
    taskEXIT_CRITICAL();
}

int ss_time_wait(uint64_t generation,uint64_t until_us)
{
    while(!time_generation_changed(&generation)){
        if(sunstone_deadline_now_us()>=until_us)return 0;
        if(application_wait_event(until_us,SS_STACK_BIND(app_wait_ready,time_generation_changed),&generation,1)==SUNSTONE_DEADLINE_ERROR)return 0;
    }
    return 1;
}
/* The producer publishes its predicate before os_wake. Registration and the
 * second predicate check in application_wait_until_unless close the race. */
#if defined(SUNSTONE_A733_OS_GPU) || defined(SUNSTONE_A733_OS_USB_CLASSES) || defined(SUNSTONE_A733_USB_FAILURE_TEST) || \
    defined(SUNSTONE_A733_OS_SD_WRITE)
static void application_wait_for(int (*done)(void),uint32_t failure)
{
    uint64_t until=board.session.deadline_us-10000;
    const uint64_t finish=atomic_load_explicit(&finish_by,memory_order_acquire);
    if(finish&&finish<until)until=finish;
    while(!SS_STACK_CALL(app_wait_done,done)()){
        if(ss_live()<0||a733_smp_counter()/24>=until)ss_fail(failure);
        ss_progress();
        if(application_wait_until_unless(until,done)==SUNSTONE_DEADLINE_ERROR)ss_fail(failure);
    }
}
#define application_wait_for(callback, failure) do { \
    SS_STACK_TARGET(app_wait_unless, callback); \
    application_wait_for(SS_STACK_BIND(app_wait_done, callback), failure); \
} while (0)
#endif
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
    uint64_t before[5],after[5],limit=board.session.deadline_us-10000;
    const uint64_t finish=atomic_load_explicit(&finish_by,memory_order_acquire);
    if(finish&&finish<limit)limit=finish;
    os_usb_empty_observe(before);
    const uint64_t end=a733_smp_counter()/24+1000000;
    if(end>=limit)ss_fail(0x750);
    while(a733_smp_counter()/24<end){
        if(ss_live()<0)ss_fail(0x750);
        ss_progress();
        if(application_wait_until_unless(end,SS_STACK_BIND(app_wait_unless,usb_empty_never))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x750);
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
    uint64_t limit=board.session.deadline_us-10000;
    const uint64_t finish=atomic_load_explicit(&finish_by,memory_order_acquire);
    if(finish&&finish<limit)limit=finish;
    const uint64_t now=a733_smp_counter()/24;
    if(now+3000000<limit)limit=now+3000000;
    while(!usb_port_mounted()){
        if(ss_live()<0||a733_smp_counter()/24>=limit)
            ss_fail_value(0x792|(uint32_t)board.typec.provider.device_id<<16,os_usb_host_state());
        ss_progress();
        if(application_wait_until_unless(limit,SS_STACK_BIND(app_wait_unless,usb_port_mounted))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x792);
    }
    uint8_t report[256];const size_t bytes=os_usb_port_report(report,sizeof(report));
    if(!bytes)ss_fail(0x793);
    ss_finish(report,bytes);
}

static _Noreturn void usb_inventory(uint32_t observation_us)
{
    const uint64_t now=a733_smp_counter()/24;
    const uint64_t end=now+observation_us;
    const uint64_t finish=atomic_load_explicit(&finish_by,memory_order_acquire);
    if(!observation_us||end>=board.session.deadline_us-10000||(finish&&end>=finish))ss_fail(0x795);
    while(a733_smp_counter()/24<end){
        if(ss_live()<0)ss_fail(0x795);
        ss_progress();
        if(application_wait_until_unless(end,SS_STACK_BIND(app_wait_unless,usb_empty_never))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x795);
    }
    os_usb_inventory_request();
    application_wait_for(os_usb_inventory_ready,0x795);
    size_t bytes;
    const void *report=os_usb_inventory_result(&bytes);
    ss_finish(report,bytes);
}
#endif
/* The OS wait with a condition test after registration (see application_wait_until_unless). */
int os_application_wait_unless(uint64_t until,int (*unless)(void)){return application_wait_until_unless(until,unless);}
static int application_entry_ready(void)
{
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    /* The empty-port diagnostic waits for the two owner checkpoints before
     * application entry. An attachment is neither expected nor synthesized. The
     * USB0 readiness dependency applies only when that service is granted. */
    if(ss_live()<0)return -1;
    return ss_grant()&&(!(grant.devices&SS_DEVICE_USB_DEVICE)||
        atomic_load_explicit(&usb_ready,memory_order_acquire));
#else
    return ss_live();
#endif
}
static int live_changed(void){return application_entry_ready()!=0;}
void ss_wait_until(uint64_t until)
{
    const uint64_t limit=atomic_load_explicit(&finish_by,memory_order_acquire);
    if(limit&&a733_smp_counter()/24>=limit)ss_fail(0x757);
    if(limit&&until>limit)until=limit;
    if(application_wait_until(until)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
    if(limit&&a733_smp_counter()/24>=limit)ss_fail(0x757);
}
void ss_usb_wait(uint32_t wait_us)
{
    uint64_t now=a733_smp_counter()/24;
    if(application_wait_until(now+(wait_us?wait_us:1))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
}
int ss_throttled(void){return os_thermal_throttled();}
void os_wifi_credential_poll(void)
{
    if(os_application_finished()||!board_live(NULL)||os_stop_requested()){
        if(!os_wifi_credential_wiped())os_wifi_credential_wipe();
#if defined(SUNSTONE_A733_OS_SD_WRITE) && defined(SUNSTONE_A733_OS_RADIO_SCAN)
        /* This poll runs on the radio owner. A fault handler can wipe the record without entering the scheduler. */
        os_wifi_card_release();
#endif
    }
}
#ifndef SUNSTONE_A733_OS_RADIO_SCAN
void ss_radio_status(struct ss_radio_status *status){*status=(struct ss_radio_status){0};}
int ss_bluetooth_status(struct ss_bluetooth_status *status){(void)status;return 0;}
int ss_ble_scan(const struct ss_ble_scan *scan){(void)scan;return -1;}
int ss_ble_scan_stop(void){return -1;}
int ss_ble_advertise(const struct ss_ble_advertising *advertising){(void)advertising;return -1;}
int ss_ble_advertise_stop(void){return -1;}
int ss_ble_connect(uint8_t address_type,const uint8_t address[6],const struct ss_ble_params *params,uint32_t timeout_ms,
                   unsigned *link)
{(void)address_type;(void)address;(void)params;(void)timeout_ms;(void)link;return -1;}
int ss_ble_disconnect(unsigned link){(void)link;return -1;}
int ss_ble_param_reply(unsigned link,int accept,const struct ss_ble_params *params)
{(void)link;(void)accept;(void)params;return -1;}
int ss_ble_update_params(unsigned link,const struct ss_ble_params *params,uint32_t timeout_ms)
{(void)link;(void)params;(void)timeout_ms;return -1;}
int ss_ble_gatt(unsigned link,const struct ss_ble_gatt_op *op){(void)link;(void)op;return -1;}
int ss_ble_gatt_set(uint16_t handle,const void *data,uint16_t length)
{(void)handle;(void)data;(void)length;return -1;}
int ss_ble_gatt_reply(unsigned link,uint32_t token,uint8_t status,const void *data,uint16_t length)
{(void)link;(void)token;(void)status;(void)data;(void)length;return -1;}
int ss_ble_notify(unsigned link,uint16_t handle,const void *data,uint16_t length)
{(void)link;(void)handle;(void)data;(void)length;return -1;}
int ss_ble_indicate(unsigned link,uint16_t handle,const void *data,uint16_t length)
{(void)link;(void)handle;(void)data;(void)length;return -1;}
int ss_ble_event(struct ss_ble_event *event){(void)event;return 0;}
#endif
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
/* Only the USB2 owner accesses mutable attachment state. */
void os_application_host_observed(int ready)
{
    BOARD_PROGRESS(BOARD_SERVICE_USB2);

    if(!ready)return;
#ifdef SUNSTONE_A733_OS_USB_CLASSES
    if(!(grant.devices&SS_DEVICE_USB_STORAGE)){
        atomic_store_explicit(&board.result,3,memory_order_release);os_wake(main_task);return;
    }
#endif
    enum a733_usb2_device_kind expected=(grant.devices&SS_DEVICE_USB_KEYBOARD)?A733_USB2_DEVICE_DUAL:A733_USB2_DEVICE_MSC;
    if(a733_usb2_device_kind(&board.host)!=expected){board_fail(NULL);return;}
    int live=board.host.core.ops.live?SS_STACK_CALL(a733_xhci.live, board.host.core.ops.live)(board.host.core.context,
        board.host.core.generation,board.host.platform.config.lifetime_deadline):-1;
    if(live<0){atomic_store_explicit(&observed_until,0,memory_order_release);os_wake(main_task);return;}
    if(!live)return;
    attachment=board.host.platform.attachment;
    atomic_store_explicit(&observed_until,attachment.observed_us+A733_TYPEC_FRESH_US,memory_order_release);
    os_wake(main_task);
    os_usb0_lease_renewed();

}
int os_application_export_live(void)
{
    if(!board_live(NULL)||atomic_load_explicit(&board.result,memory_order_acquire)==2)return -1;
    if(!(grant.devices&SS_DEVICE_USB_STORAGE))return atomic_load_explicit(&usb_ready,memory_order_acquire)?1:0;
    if(a733_smp_counter()/24>=atomic_load_explicit(&observed_until,memory_order_acquire))return 0;
    struct a733_typec_token fresh;
    int r=a733_typec_snapshot(&board.typec.provider,&fresh,board.session.deadline_us-10000);
    if(r!=1)return r;
    return fresh.provider==attachment.provider&&fresh.owner==attachment.owner&&fresh.generation==attachment.generation&&
        fresh.polarity==attachment.polarity?1:-1;
}
/* The interconnect studies (apps/dram-nsi and apps/dram-qos) access the NSI registers and the Arm counters from
 * their worker tasks, which therefore run at EL1. The symbol is weak so that no other image links the application. */
extern void dram_nsi_worker(void *) __attribute__((weak));
extern void dram_qos_worker(void *) __attribute__((weak));
/* The task of the control-interrupt measurement (runtime/control_irq.c, SUNSTONE_CONTROL_TASK_EL1) runs at EL1 to separate the
 * cost of the supervisor calls that an EL0 task makes to mask interrupts. The symbol is weak. */
extern int ulSunstoneControlTaskPrivileged(void (*)(void *),void *) __attribute__((weak));
int os_application_task_privileged(void (*entry)(void *),void *context)
{return (dram_nsi_worker&&entry==dram_nsi_worker)||(dram_qos_worker&&entry==dram_qos_worker)||
        (ulSunstoneControlTaskPrivileged&&ulSunstoneControlTaskPrivileged(entry,context));}
int os_application_pins(struct a733_pin_handoff *pins)
{
    if(!pins||!os_session_admitted())return 0;
    if(!ss_application.main)return 1;
    const struct a733_mapping_rule read={A733_MAPPING_READ,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},1,1};
    const struct a733_mapping_rule write={A733_MAPPING_READ_WRITE,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},1,1};
    unsigned inputs=0,outputs=0;
    const struct ss_input_fact *in=os_session_inputs(&inputs);const struct ss_output_fact *out=os_session_outputs(&outputs);
    for(unsigned i=0;i<inputs;++i)
        if(in[i].bytes&&!a733_mapping_check_pages(aarch64_device_translate,in[i].address,in[i].address,in[i].bytes,&read))return 0;
    for(unsigned i=0;i<outputs;++i)
        if(!a733_mapping_check_pages(aarch64_device_translate,out[i].address,out[i].address,out[i].bytes,&write))return 0;
    /* Memory the application takes while it runs is checked when it is mapped (app_space_set_access). */
    return 1;
}
#ifdef SUNSTONE_A733_OS_GPU
static int peer_within_session(void)
{
    uint64_t limit=atomic_load_explicit(&finish_by,memory_order_acquire);
    if (!limit || board.session.deadline_us<limit) limit=board.session.deadline_us;
    return ss_live()>=0 && limit && a733_smp_counter()/24<limit;
}
static void peer_entry(void *context)
{
    struct gpu_peer *peer = context;
    while (!atomic_load_explicit(&peer_ready,memory_order_acquire)) {
        if (!peer_within_session()) ss_fail(0x759);
        if(sunstone_deadline_task_wait_until(board.session.deadline_us,SS_NOTIFY_DEADLINE)==SUNSTONE_DEADLINE_ERROR)
            ss_fail(0x758);
    }
    SS_STACK_CALL(app_gpu_peer.main,peer->declaration->main)(&peer->grant);
    /* Returning from the entry does not release a GPU-owned buffer. */
    if (!peer_queue || !peer->client) ss_fail(0x75a);
    while (atomic_load(&peer_queue->clients[peer->client].client_owed)) {
        if (!peer_within_session()) ss_fail(0x75b);
        struct gpu_queue_context c={peer_queue->generation,peer->client};
        struct gpu_queue_record record;
        int r=gpu_queue_wait(c,&record,1);
        if (r!=GPU_QUEUE_OK && r!=GPU_QUEUE_TIMEOUT && r!=GPU_QUEUE_FAULT && r!=GPU_QUEUE_REFUSED)
            ss_fail(0x75c);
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
    if(!board_service_deadline_register(OS_SERVICE_APPLICATION))ss_fail(0x756);
    int live;
    while(!(live=application_entry_ready())){
        ss_progress();
        if(application_wait_until_unless(board.session.deadline_us-10000,SS_STACK_BIND(app_wait_unless,live_changed))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
        if(a733_smp_counter()/24>=board.session.deadline_us-10000&&application_entry_ready()!=1)ss_fail(0x750);
    }
    if(live<0)ss_fail(0x750);
    /* The inputs are the grant's first spans, in run-description order. */
    unsigned count=0;
    const struct ss_input_fact *facts=os_session_inputs(&count);
    const struct ss_run_fact *run=os_session_run();
    if(!run||count>grant.region_count)ss_fail(0x751);
    for(unsigned input=0;input<count;++input){
        sunstone_crumb(SUNSTONE_CRUMB_ASSET_START,input);
        struct storage_digest h;storage_digest_init(&h);
        const uint8_t *p=grant.regions[input].base;size_t left=grant.regions[input].bytes;
        while(left){size_t n=left>4096?4096:left;
            if(application_entry_ready()!=1||!storage_digest_add(&h,p,n))ss_fail(0x752);
            p+=n;left-=n;ss_progress();}
        uint8_t hash[32];storage_digest_end(&h,hash);
        sunstone_crumb(SUNSTONE_CRUMB_ASSET_DONE,input);
        if(memcmp(hash,facts[input].sha256,32))ss_fail(0x753);
    }
    uint64_t now=a733_smp_counter()/24;
    if(run->run_us){
        if(now>UINT64_MAX-run->run_us)ss_fail(0x754);
        uint64_t limit=now+run->run_us;
        if(!grant.finish_by_us||limit<grant.finish_by_us)grant.finish_by_us=limit;
    }
    atomic_store_explicit(&finish_by,grant.finish_by_us,memory_order_release);
    /* Opted-in constructors run with the same task, TLS and grant as main. */
    for (void (*const *entry)(void) = __app_task_init_start; entry != __app_task_init_end; ++entry)
        SS_STACK_CALL(app_task_init.call,*entry)();
#ifdef SUNSTONE_A733_OS_GPU
    for (unsigned i = 0; i < gpu_peer_count; ++i) gpu_peers[i].grant.finish_by_us = grant.finish_by_us;
    atomic_store_explicit(&peer_ready, 1, memory_order_release);
    for (unsigned i = 0; i < gpu_peer_count; ++i)
        xTaskNotifyGiveIndexed(gpu_peers[i].task, SS_NOTIFY_DEADLINE);
#endif
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    /* Only this diagnostic waits for empty-port service startup. Keep the
     * private owner predicate out of the application's public ABI. */
    extern int os_usb_failure_ready(void);
    application_wait_for(os_usb_failure_ready,0x750);
    /* The application checks its grant and returns. The launcher then takes the requested observation. */
    ss_application.main(&grant);
    if(count){
        uint32_t observation_us;
        if(count!=1||grant.regions[0].bytes!=sizeof(observation_us))ss_fail(0x795);
        memcpy(&observation_us,grant.regions[0].base,sizeof(observation_us));
        usb_inventory(observation_us);
    }
    if(os_usb_failure_state()&4u)usb_port_report();
    usb_empty_measure();
#else
    atomic_store_explicit(&main_ticks,a733_smp_counter(),memory_order_release);
    ss_application.main(&grant);ss_fail(0x755);
#endif
}
#ifdef SUNSTONE_SYSINFO_LOG
/* The main task runs at EL0 and cannot write the log: it dates its entry, after the input hashes, and the USB0 owner
 * logs the date once it sees it. */
void os_application_log_main(void)
{
    static bool logged;
    uint64_t ticks=atomic_load_explicit(&main_ticks,memory_order_acquire);
    if(logged||!ticks)return;
    logged=true;
    os_log_milestone_at("application main",ticks);
}
#endif
int os_application_start(void)
{return !ss_application.main||atomic_load_explicit(&prepared,memory_order_acquire);}
uint64_t os_application_finish_by_us(void)
{return atomic_load_explicit(&finish_by,memory_order_acquire);}
int os_application_deadline(void)
{
    uint64_t limit=os_application_finish_by_us();
    /* Once a stop runs, its own bounds end the session (apps/os/cpu-return.c), not the finish time. */
    return !limit||os_application_finished()||os_stop_requested()||a733_smp_counter()/24<limit;
}
int os_large_prepare(void);
const uint64_t *os_large_tag(void);
const void *os_large_task_tag(void);
/* Without a placement call, the main task uses the linked stack bound when
 * available, priority 2 alongside the storage tasks, and the application
 * affinity shared by tasks without an explicit placement. */
static struct { unsigned priority; uint32_t stack_bytes, affinity; } placement={
    2,0,A733_SMP_APPLICATION_MASK};
static uint32_t main_affinity;
static StaticTask_t main_task_state;
SS_LINKED_TASKS(application_main, main_task_state);
/* Set before the scheduler starts when the main task or a task of the init hook may run on a Cortex-A76 core: the thermal
 * start then checks the A76 boot point (os_cpu_boot_point_needed). */
static unsigned a76_placed;
int os_application_on_a76(void){return a76_placed;}
/* The grant's cores from the placement. One core: the main task runs there, and the worker cores are every other core the
 * application may use (os_worker_cores). Several cores: the main task runs on any of them, with no worker cores. With an NPU
 * queue the EL0 ring's producer runs on the NPU interrupt's core, a Cortex-A55 (os_npu_queue_core): a main task on A55 cores
 * runs there and submits itself; one on an A76 core keeps it, and the queue's core must be a worker core, where the
 * application creates its producer task in its init hook. */
static int place(void)
{
    uint32_t affinity=placement.affinity;
    grant.npu_core=SS_NPU_CORE_NONE;
    if(os_npu_queued()){
        grant.npu_core=os_npu_queue_core();
        if(!(affinity&SS_CORES_A76))affinity=SS_CORE(grant.npu_core);
    }
    const int one=!(affinity&(affinity-1u));
    grant.main_core=one?(uint32_t)__builtin_ctz(affinity):SS_MAIN_CORE_ANY;
    grant.worker_cores=one?os_worker_cores(grant.main_core):0;
    if(grant.npu_core!=SS_NPU_CORE_NONE&&!os_npu_core_granted(grant.main_core,grant.worker_cores,grant.npu_core))return 0;
    main_affinity=affinity;
    if(affinity&SS_CORES_A76)a76_placed=1;
    return 1;
}
/* Set when the init hook makes a placement call that is refused: the application then does not start, so a hook that
 * ignores the return still cannot run its main task where it did not ask. */
static int hook_refused;
int ss_main_task(unsigned priority,uint32_t stack_bytes,uint32_t affinity)
{
    if(!os_space_app_init_active)return -1;
    if(!priority||priority>=configMAX_PRIORITIES||stack_bytes<configMINIMAL_STACK_SIZE*sizeof(StackType_t)||
       stack_bytes%sizeof(StackType_t)||!affinity||(affinity&~0xffu)){hook_refused=1;return -1;}
    const __typeof__(placement) before=placement;
    placement.priority=priority;placement.stack_bytes=stack_bytes;placement.affinity=affinity;
    if(!place()){placement=before;(void)place();hook_refused=1;return -1;}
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
    const struct os_session *s=os_session_admitted();
    if(!s||atomic_load_explicit(&prepared,memory_order_acquire))return 0;
    struct a733_rt_plan rt_plan;
    if(a733_rt_plan_image(&rt_plan)!=A733_RT_PLAN_OK)return 0;
    if(rt_plan.active){
        placement.affinity=rt_plan.effective_app_mask;
        if(rt_plan.rt_mask&SS_CORES_A76)a76_placed=1;
    }
    if(!ss_application.main){
        if(!os_host_memory())return 0;
#ifdef SUNSTONE_NEWLIB
        runtime_init();
#endif
        return 1;
    }
    grant.devices=os_session_devices();
    if(!place())return 0;
    const struct ss_run_fact *run=os_session_run();
    if(!run)return 0;
    if(grant.devices&SS_DEVICE_AUDIO_I2S)grant.capture_frames=s->audio.capture_samples;
    if(grant.devices&SS_DEVICE_AUDIO_HEADSET){
        if(!os_headset_capture_frames||!os_headset_capture_frames(&grant.capture_frames))return 0;
    }
    /* Large regions come from the ledger before any task exists; a refusal stops the application. */
    if(!os_large_prepare())return 0;
    /* board.session holds the contract-derived absolute deadline. The
     * sealed session returned by os_session_admitted retains zero times. A
     * resident session has no end, so its application has no finish time. */
    if(os_lifetime()!=A733_LIFETIME_RESIDENT){
        if(board.session.deadline_us<=run->return_reserve_us)return 0;
        grant.finish_by_us=board.session.deadline_us-run->return_reserve_us;
    }
    atomic_store_explicit(&prepared,1,memory_order_release);
#ifdef SUNSTONE_NEWLIB
    /* The static constructors run only here, after os_large_prepare attached the ledger's region as the C library's
     * heap: a constructor that allocates takes its memory from that heap (checks/qemu-os-boot.py,
     * heap-constructor-allocates). Calling runtime_init earlier would take the block from the linked heap and refuse the
     * region. */
    runtime_init();
#endif
    if(ss_application.init){
        /* The hook runs before the scheduler starts and before the main task exists: it may place the main task
         * (ss_main_task), set the supervision window (ss_progress_window) and create tasks through the kit's
         * ss_task_create_static_affinity_set, which names the application's space; a direct FreeRTOS creation there is
         * refused (include/os_space.h). */
        os_space_app_init_active=1;
        ss_application.init();
        os_space_app_init_active=0;
        if(hook_refused)return 0;
    }
    uint32_t stack_bytes[configNUMBER_OF_CORES] = {placement.stack_bytes};
#ifdef SUNSTONE_NATIVE_PASSIVE_IDLE_STACK
    extern const volatile uint32_t os_main_app_stack_bytes, os_gpu_peer_stack_bytes;
    uint32_t main_measured=os_main_app_stack_bytes;
    if(main_measured>stack_bytes[0])stack_bytes[0]=main_measured;
#endif
    if(!stack_bytes[0])stack_bytes[0]=configMINIMAL_STACK_SIZE*sizeof(StackType_t);
    void *stacks[sizeof stack_bytes/sizeof stack_bytes[0]];
    unsigned stack_count=1;
#ifdef SUNSTONE_A733_OS_GPU
    const struct ss_gpu_share *declarations;
    unsigned count;
    if (!peer_declarations(&declarations, &count) || count != gpu_peer_count) return 0;
#ifdef SUNSTONE_NATIVE_PASSIVE_IDLE_STACK
    const uint32_t peer_measured = os_gpu_peer_stack_bytes;
#endif
    for (unsigned i = 0; i < count; ++i) {
        struct gpu_peer *peer = &gpu_peers[i];
        const struct ss_gpu_share *declaration = peer->declaration;
        if (declaration->program != declarations[0].program ||
            !os_gpu_share_admit(declaration, ss_application.name, placement.priority, &grant, &peer->grant)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (!strcmp(declaration->name, declarations[j].name)) return 0;
        grant.worker_cores &= ~(1u << peer->grant.main_core);
        uint32_t bytes = declaration->stack_bytes;
#ifdef SUNSTONE_NATIVE_PASSIVE_IDLE_STACK
        if (peer_measured > bytes) bytes = peer_measured;
#endif
        stack_bytes[stack_count++] = bytes;
    }
#endif
    if (!os_large_application_stacks(stack_bytes, stacks, stack_count)) return 0;
#ifdef SUNSTONE_A733_OS_GPU
    for (unsigned i = 0; i < count; ++i) {
        struct gpu_peer *peer = &gpu_peers[i];
        const struct ss_gpu_share *declaration = peer->declaration;
        /* Created in the application's space, so the kernel places it as an application task (os_space_placed_priority). */
        peer->task = os_task_create_static_affinity_set(os_large_task_tag(), peer_entry, declaration->name,
            stack_bytes[i + 1] / sizeof(StackType_t), peer, declaration->priority,
            stacks[i + 1], &peer->task_state, (UBaseType_t)1 << peer->grant.main_core);
        if (!peer->task) return 0;
    }
#endif
    SS_STACK_TARGET(os_quiesce.step, application_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, application_quiesce_expired);
    if(!os_quiesce_register(&application_quiesce))return 0;
    /* The main task runs in the application's address space. Its tag at creation lets the kernel place it below the service
     * tasks when its affinity includes a service core (os_space_placed_priority). */
    main_task=os_task_create_static_affinity_set(os_large_task_tag(),main_entry,ss_application.name,
        stack_bytes[0]/sizeof(StackType_t),NULL,placement.priority,stacks[0],&main_task_state,(UBaseType_t)main_affinity);
    if(!main_task)return 0;
    return 1;
}
/* The kit's task creation (include/sunstone_app.h): the new task runs in the application's space, whichever task or hook calls.
 * The space is the tag of the caller when a task calls, and the application's own in the init hook, where nothing runs yet.
 * A caller that carries no tag is not an application's task, and the creation is refused (null). A task on a Cortex-A76 core
 * needs the A76 boot point: the hook's creation asks the thermal start to check it, and a later one is refused unless the
 * check ran. */
void *ss_task_create_static_affinity_set(void (*entry)(void *),const char *name,uint32_t stack_words,void *arg,
    unsigned long priority,void *stack,void *tcb,unsigned long affinity)
{
    const int hook=xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED;
    const void *space=hook?(os_space_app_init_active?(const void *)os_large_tag():NULL):(const void *)xTaskGetApplicationTaskTag(NULL);
    if(!space)return NULL;
    if(affinity&SS_CORES_A76){
        if(hook)a76_placed=1;
        else if(!os_cpu_boot_point_ok())return NULL;
    }
    return os_task_create_static_affinity_set(space,entry,name,stack_words,arg,(UBaseType_t)priority,
        (StackType_t *)stack,(StaticTask_t *)tcb,(UBaseType_t)affinity);
}
/* The first-failure record names the detail and the caller of ss_fail. */
/* The application fails at EL0: board_fail must not run the credential wipe (dc civac traps at EL0). The radio owner
 * wipes at EL1 once the board is no longer live (os_wifi_credential_poll). */
extern _Atomic unsigned board_fail_from_el0;
#define OS_FAIL_FROM_EL0() atomic_store_explicit(&board_fail_from_el0,1,memory_order_release)
__attribute__((noinline)) _Noreturn void ss_fail_value(uint32_t detail,uint32_t value)
{
    OS_FAIL_FROM_EL0();
#ifdef SUNSTONE_A733_OS_USB_CLASSES
    /* A USB application's failure that names no aux carries the host's state there. */
    uint32_t os_usb_host_snapshot(void);
    if(!(detail&UINT32_C(0x7fff0000)))detail|=(os_usb_host_snapshot()&0x7fffu)<<16;
#endif
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|
        (detail&UINT32_C(0x7fff0fff)),value,__builtin_return_address(0));
    for(;;)vTaskSuspend(NULL);
}
__attribute__((noinline)) _Noreturn void ss_fail(uint32_t detail)
{
    OS_FAIL_FROM_EL0();
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|(detail&0xfff),detail,
        __builtin_return_address(0));
    for(;;)vTaskSuspend(NULL);
}
static int npu_retired(void){return os_npu_complete();}
#ifdef SUNSTONE_A733_OS_SD_WRITE
/* The storage service, in an image that links it (apps/os/storage.c). */
extern void os_storage_retire(void) __attribute__((weak));
extern int os_storage_retired(void) __attribute__((weak));
/* The wait's callback is linked in every write-capable image, so that its binding exists where the service is not. */
static int storage_retired(void){return os_storage_retired&&os_storage_retired();}
#endif
_Noreturn void ss_finish(const void *data,size_t bytes)
{
    if(xTaskGetCurrentTaskHandle()!=main_task || (!data&&bytes)||!published||bytes>published_capacity||os_application_finished()||
       (grant.finish_by_us&&a733_smp_counter()/24>=grant.finish_by_us))ss_fail(0x756);
#ifdef SUNSTONE_A733_OS_GPU
    application_wait_for(peer_finished,0x75d);
    if(!os_gpu_queue_quiesce())ss_fail(0x75e);
#endif
    /* Every lifetime retires the GPU and the NPU here: they stop only through the application's own close, which the
     * returning lifetime's ROM return and a resident stop's device classes (apps/os/cpu-return.c) both need, also when
     * the stop comes long after the finish. A resident session bounds the NPU's wait by the application's declared
     * window (ss_progress_window), as its own finish has no supervisor cutoff. */
    const int returning=os_returning();
    const uint64_t window_end=a733_smp_counter()/24+os_application_window_us;
#ifdef SUNSTONE_A733_OS_GPU
    if(!os_gpu_retire())ss_fail(0x757);
#endif
#ifdef SUNSTONE_A733_OS_USB_CLASSES
    os_usb_service_retire();
    application_wait_for(os_usb_service_idle,0x758);
#endif
#ifdef SUNSTONE_A733_OS_SD_WRITE
    /* The storage service drains the accepted requests, closes every descriptor and unmounts the volume, so that the
     * card holds a clean volume whatever the lifetime. */
    if(os_storage_retire){
        os_storage_retire();
        application_wait_for(storage_retired,0x764);
    }
#endif
    /* The closed NPU mailbox takes no further run, and its owner publishes its report. */
    (void)ss_npu_service_retire();
    /* SDK CLOSE transfers no bootstrap/local-stop authority. Wait for its
     * immutable client report and revalidate the live IRQ/runtime state. */
    while(!os_npu_retirement_check()){
        /* Give up one second before the supervisor's cutoff, so that this failure, which names the unmet conditions,
         * is the first one recorded rather than the supervisor's. The stop takes milliseconds. */
        if(ss_live()<0||a733_smp_counter()+OS_NPU_RETIREMENT_MARGIN_TICKS>=os_cpu_return_cutoff()||
           (!returning&&a733_smp_counter()/24>=window_end)||
           (grant.finish_by_us&&a733_smp_counter()/24+OS_NPU_RETIREMENT_MARGIN_TICKS/24>=grant.finish_by_us))
            ss_fail_value(0x75f,os_npu_retirement_state());
        ss_progress();
        /* The client's report and the bootstrap's local stop wake the main task (os_application_wake_main); the wait
         * ends one second before the supervisor's cutoff, where the check above names the unmet conditions. */
        uint64_t giveup=os_cpu_return_cutoff()/24-OS_NPU_RETIREMENT_MARGIN_TICKS/24;
        if(grant.finish_by_us&&grant.finish_by_us-OS_NPU_RETIREMENT_MARGIN_TICKS/24<giveup)giveup=grant.finish_by_us-OS_NPU_RETIREMENT_MARGIN_TICKS/24;
        if(!returning&&window_end<giveup)giveup=window_end;
        if(application_wait_until_unless(giveup,SS_STACK_BIND(app_wait_unless,npu_retired))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x757);
    }
    /* The Wi-Fi credential does not leave RAM here: the wipe's cache maintenance (dc civac) traps at EL0, where
     * this task runs. The radio owner and the return supervisor, both EL1, wipe once os_application_finished()
     * holds (os_wifi_credential_poll); board_fail wipes directly only from EL1. */
#ifdef SUNSTONE_SYSINFO
    os_obs_app_end();
#endif
    /* Admission wrote the record's header (os_result_memory). */
    struct ss_result *r=published;
    r->payload_bytes=bytes;if(bytes)memcpy(r+1,data,bytes);
    /* The result's first word beside the stop reason, before the supervisor can see the finish and stop: a reset loses
     * this record, and the RTC words survive it (include/sunstone_crumb.h, SUNSTONE_CRUMB_RESULT_MAGIC). */
    uint32_t first=0;if(bytes)memcpy(&first,data,bytes<sizeof(first)?bytes:sizeof(first));
    sunstone_crumb_result(first,(uint32_t)bytes);
    r->status=SS_RESULT_FINISHED;
    atomic_store_explicit(&finished,1,memory_order_release);

    if(os_returning())os_cpu_return_begin(data,bytes);
    for(;;)vTaskSuspend(NULL);
}
/* Two reply pages. The OS's own replies (the result record, thermal reports, the console and refusals) use os_frame,
 * which only the USB0 owner writes. An application's reply uses mailbox.frame, which its task writes at EL0, so a pending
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
    if(!os_granted(OS_GRANT_USB0))return 1;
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
    if(os_granted(OS_GRANT_CPU_CLOCK)){
        size_t thermal=os_thermal_report_capacity();
        if(page<thermal)page=thermal;
    }
    if(page<OS_HOST_CONSOLE_PAGE)page=OS_HOST_CONSOLE_PAGE;
    /* The OS paginates records using the request's uint16_t count. */
    if(page>UINT16_MAX)page=UINT16_MAX;
    os_frame=os_owner_memory(sizeof(*os_frame)+page,0,OS_MEMORY_CACHED);
    if(!os_frame)return 0;
    os_frame_bytes=page;
    if(!ss_application.main)return 1;
    mailbox.frame=os_owner_memory(sizeof(*mailbox.frame)+app,0,OS_MEMORY_EL0_WRITE);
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
    /* Sleep until a request arrives, the session ends or wait_us has passed; a wake-up for another reason, such as
     * a USB event the OS reports, does not end the call. */
    for(uint64_t until=a733_smp_counter()/24+wait_us;state==HOST_EMPTY&&wait_us&&a733_smp_counter()/24<until&&board_live(NULL);){
        /* The offer wakes only a registered waiter: test the mailbox again once registered. */
        if(application_wait_until_unless(until,SS_STACK_BIND(app_wait_unless,host_request_pending))==SUNSTONE_DEADLINE_ERROR)return -1;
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
        .epoch=board.session.epoch,.generation=board.session.generation};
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
