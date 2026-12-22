#include "python-service.h"
#include "os-services.h"
#include "../../runtime/micropython/port.h"
#include "FreeRTOS.h"
#include "task.h"
#include "os-task.h"
#include "os_priority_order.h"
#include "sunstone_deadline.h"
#include "sunstone_task_capacity.h"
#include "owner-memory.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* One VM and two endpoints. Only SSH mutates the job until it publishes RUNNING.
 * Only the interpreter touches Python state. DONE transfers the job back to SSH. */
enum phase { IDLE, RESERVED, RUNNING, ORPHAN, DONE };
static struct {
    TaskHandle_t worker;
    StaticTask_t tcb;
    StackType_t *stack;
    size_t stack_bytes, heap_bytes, ring_bytes;
    void (*wake_ssh)(void);
    const struct os_file_system *fs;
    atomic_uint phase;
    atomic_bool cancel, signal;
    _Atomic uint64_t signal_input_end;
    bool enabled;
} service;
SS_LINKED_TASKS(python, service.tcb);
static struct {
    struct ssh_pipe *in,*out;
    bool in_outer,out_outer,raw;
    char *cwd,*script;
    void *heap;
    int result;
} job;
void sunstone_net_memory_release(void *);

#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
uint32_t os_python_stack_used_bytes(void)
{
    if (!service.worker) return 0;
    /* With stack overflow checking enabled, FreeRTOS fills a newly
     * constructed stack with tskSTACK_FILL_BYTE. The terminal calls this
     * on the VM's core with interrupts masked. */
    const volatile uint8_t *stack = (const void *)service.stack;
    size_t free_bytes = 0;
    while (free_bytes < service.stack_bytes && stack[free_bytes] == 0xa5)
        ++free_bytes;
    return (uint32_t)(service.stack_bytes - free_bytes);
}
#endif

static void wake_python(void *unused)
{
    (void)unused;
    xTaskNotifyGive(service.worker);
}
static bool cancelled(void)
{
    return atomic_load_explicit(&service.cancel,memory_order_acquire) || ssh_pipe_broken(job.out);
}
static void wait_until(uint64_t time)
{
    /* Never jump out of wait. Its caller may have an armed log subscription. */
    if (cancelled()) return;
    /* The counter cannot represent a later time, so the wait for it would return at once. */
    if (time>=OS_NO_DEADLINE_US) (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    else (void)sunstone_deadline_wait_until(time);
}
/* Terminal INT clears typeahead entered before the signal. Only the reader
 * advances the read index; data arriving after the producer's snapshot survives. */
static bool take_signal(void)
{
    if (!atomic_exchange_explicit(&service.signal,false,memory_order_acquire)) return false;
    uint64_t end=atomic_load_explicit(&service.signal_input_end,memory_order_acquire);
    uint64_t read=ssh_pipe_index(job.in,false);
    if (end>read) ssh_pipe_consume(job.in,(size_t)(end-read));
    return true;
}
static int get_byte(void)
{
    const uint8_t *bytes;
    for (;;) {
        ss_python_io_events();
        if (take_signal()) return 3; /* INT at the idle prompt */
        if (ssh_pipe_peek(job.in,&bytes)) {
            if (atomic_load_explicit(&service.signal,memory_order_acquire)) continue;
            int c=*bytes;
            ssh_pipe_consume(job.in,1);
            return c;
        }
        if (ssh_pipe_eof(job.in)) return -1;
        if (ssh_pipe_arm(job.in,false)) wait_until(UINT64_MAX);
        ssh_pipe_disarm(job.in,false);
    }
}
static size_t put_bytes(const char *data,size_t n)
{
    for (;;) {
        ss_python_io_events();
        uint8_t *p;
        size_t cap=ssh_pipe_reserve(job.out,&p);
        if (cap) {
            if (n>cap) n=cap;
            memcpy(p,data,n);
            ssh_pipe_commit(job.out,n);
            return n;
        }
        if (ssh_pipe_arm(job.out,true)) wait_until(UINT64_MAX);
        ssh_pipe_disarm(job.out,true);
    }
}
static bool interrupt(int ch)
{
    if (take_signal()) return true;
    const uint8_t *p;
    if (ssh_pipe_peek(job.in,&p) && *p==(uint8_t)ch) {
        ssh_pipe_consume(job.in,1);
        return true;
    }
    return false;
}
static unsigned poll_io(unsigned flags)
{
    unsigned result=0;
    if (ssh_pipe_available(job.in,false) || ssh_pipe_eof(job.in)) result|=1;
    if (ssh_pipe_available(job.out,true) && !ssh_pipe_broken(job.out)) result|=4;
    return flags & result;
}
static void release_job(void);
static void interpreter(void *unused)
{
    (void)unused;
    for (;;) {
        unsigned phase;
        while ((phase=atomic_load_explicit(&service.phase,memory_order_acquire))!=RUNNING && phase!=ORPHAN)
            (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        const struct ss_python_io io={.fs=service.fs,.cwd=job.cwd,.input=get_byte,.output=put_bytes,
            .poll=poll_io,.interrupt=interrupt,.cancelled=cancelled,.now_us=sunstone_deadline_now_us,.wait=wait_until};
        if (phase==ORPHAN || !sunstone_deadline_register()) job.result=1;
        /* Leave the FreeRTOS minimum task stack for native calls, exception delivery
         * and the scheduler frame below the last bytecode recursion check. */
        else job.result=ss_python_run(&io,job.heap,service.heap_bytes,(uint8_t *)service.stack+service.stack_bytes,
                                      service.stack_bytes-configMINIMAL_STACK_SIZE*sizeof(StackType_t),job.script,job.raw);
        if (job.in_outer) ssh_pipe_end(job.in,false);
        if (job.out_outer) ssh_pipe_end(job.out,true);
        void (*wake_ssh)(void)=service.wake_ssh;
        unsigned running=RUNNING;
        if (!atomic_compare_exchange_strong(&service.phase,&running,DONE)) release_job();
        wake_ssh();
    }
}
int os_python_configure(size_t heap,size_t stack,size_t ring,const struct os_file_system *fs,void (*wake)(void))
{
    if (!heap || !stack || !ring || !wake || service.enabled) return 0;
    if (stack <= configMINIMAL_STACK_SIZE * sizeof(StackType_t) || stack%sizeof(StackType_t) || stack/sizeof(StackType_t)>UINT32_MAX) return 0;
    if (service.worker && stack!=service.stack_bytes) return 0;
    if (!service.worker) {
        service.stack_bytes=stack;
        service.worker=os_guarded_task_create_runtime(interpreter,"os-python",stack/sizeof(StackType_t),NULL,
                                                      OS_PRIORITY_PYTHON,&service.tcb,os_elastic_affinity(),&service.stack);
        if (!service.worker) return 0;
        os_elastic_track(service.worker);
    }
    service.heap_bytes=heap;
    service.ring_bytes=ring;
    service.fs=fs;
    service.wake_ssh=wake;
    service.enabled=true;
    return 1;
}

/* SSH owns these allocations until the worker has published DONE. */
static void release_job(void)
{
    if (job.heap) sunstone_net_memory_release(job.heap);
    ssh_pipe_release(job.in);
    ssh_pipe_release(job.out);
    free(job.cwd);
    free(job.script);
    memset(&job,0,sizeof job);
    atomic_store(&service.phase,IDLE);
}
static char *copy(const char *s)
{
    size_t n=strlen(s)+1;
    char *p=malloc(n);
    if (p) memcpy(p,s,n);
    return p;
}
static bool bind_endpoint(struct ssh_cmd *cmd,bool output,struct ssh_pipe **owned,bool *outer)
{
    struct ssh_pipe *edge=ssh_cmd_pipe(cmd,output);
    *outer=edge==NULL;
    if (edge) {
        ssh_pipe_retain(edge);
        ssh_pipe_release(*owned);
        *owned=edge;
    }
    if (!*owned) return false;
    return ssh_pipe_wake_ctx(*owned,output)==service.worker ||
           ssh_pipe_bind_wake(*owned,output,wake_python,service.worker,NULL)==0;
}
bool os_python_bind(struct ssh_cmd *cmd)
{
    if (!ssh_cmd_state(cmd)[0]) return false;
    if (!bind_endpoint(cmd,false,&job.in,&job.in_outer) || !bind_endpoint(cmd,true,&job.out,&job.out_outer))
        return false;
    ssh_cmd_state(cmd)[0]=2;
    return true;
}
bool os_python_reserve(struct ssh_cmd *cmd,bool in_outer,bool out_outer)
{
    if (!service.enabled || atomic_load(&service.phase)!=IDLE || ssh_cmd_argc(cmd)>2) return false;
    const char *arg=ssh_cmd_argc(cmd)==2 ? ssh_cmd_arg(cmd,1) : NULL;
    job.raw=arg && !strcmp(arg,"--raw");
    job.cwd=copy(ssh_cmd_cwd(cmd));
    if (arg && !job.raw) job.script=copy(arg);
    job.heap=os_owner_memory(service.heap_bytes,0,OS_MEMORY_CACHED);
    if (in_outer) job.in=ssh_pipe_open(ssh_cmd_server(cmd),service.ring_bytes);
    if (out_outer) job.out=ssh_pipe_open(ssh_cmd_server(cmd),service.ring_bytes);
    if (!job.cwd || (arg && !job.raw && !job.script) || !job.heap || (in_outer && !job.in) || (out_outer && !job.out)) {
        release_job();
        return false;
    }
    atomic_store(&service.cancel,false);
    atomic_store(&service.signal,false);
    atomic_store(&service.phase,RESERVED);
    ssh_cmd_state(cmd)[0]=1;
    return true;
}
static void pump(struct ssh_cmd *cmd)
{
    bool progress=false;
    if (job.in_outer) {
        while (ssh_cmd_readable(cmd) && !ssh_pipe_broken(job.in)) {
            uint8_t *p;
            size_t room=ssh_pipe_reserve(job.in,&p);
            if (!room) {
                if (ssh_pipe_arm(job.in,true)) break;
                continue;
            }
            size_t n=ssh_cmd_read(cmd,p,room);
            if (!n) break;
            ssh_pipe_commit(job.in,n);
            progress=true;
        }
        if (ssh_cmd_input_ended(cmd)) ssh_pipe_end(job.in,true);
    }
    if (job.out_outer) {
        while (ssh_cmd_room(cmd)) {
            const uint8_t *p;
            size_t n=ssh_pipe_peek(job.out,&p);
            if (!n) {
                if (ssh_pipe_eof(job.out) || ssh_pipe_arm(job.out,false)) break;
                continue;
            }
            size_t sent=ssh_cmd_write(cmd,p,n);
            if (!sent) break;
            ssh_pipe_consume(job.out,sent);
            progress=true;
        }
    }
    if (progress) wake_python(NULL);
}
static int step(struct ssh_cmd *cmd)
{
    if (!ssh_cmd_state(cmd)[0] && !os_python_reserve(cmd,!ssh_cmd_pipe(cmd,false),!ssh_cmd_pipe(cmd,true))) {
        const char msg[]="python: unavailable or busy\n";
        ssh_cmd_write_err(cmd,msg,sizeof msg-1);
        return 1;
    }
    if (ssh_cmd_state(cmd)[0]==1 && !os_python_bind(cmd)) {
        ssh_cmd_state(cmd)[0]=0;
        release_job();
        return 1;
    }
    if (atomic_load(&service.phase)==RESERVED) {
        atomic_store_explicit(&service.phase,RUNNING,memory_order_release);
        wake_python(NULL);
    }
    if (ssh_cmd_take_interrupt(cmd)) {
        atomic_store(&service.signal_input_end,ssh_pipe_index(job.in,true));
        atomic_store_explicit(&service.signal,true,memory_order_release);
        wake_python(NULL);
    }
    pump(cmd);
    if (atomic_load_explicit(&service.phase,memory_order_acquire)!=DONE ||
        (job.out_outer && !ssh_pipe_eof(job.out))) return SSH_CMD_MORE;
    int rc=job.result;
    ssh_cmd_state(cmd)[0]=0;
    release_job();
    return rc;
}
static void stop(struct ssh_cmd *cmd)
{
    if (!ssh_cmd_state(cmd)[0]) return;
    ssh_cmd_state(cmd)[0]=0;
    unsigned running=RUNNING;
    if (!atomic_compare_exchange_strong(&service.phase,&running,ORPHAN)) { release_job(); return; }
    atomic_store(&service.cancel,true);
    wake_python(NULL);
}
void os_python_stop(void)
{
    service.enabled=false;
    atomic_store(&service.cancel,true);
    /* The SSH task, which an application may have lent a priority above the worker's, lends it on until the worker has
     * stopped (include/os_priority_order.h). */
    const int lent = os_owner_lend(service.worker, OS_PRIORITY_PYTHON);
    if (service.worker) wake_python(NULL);
    unsigned phase;
    while ((phase=atomic_load(&service.phase))==RUNNING || phase==ORPHAN)
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    os_owner_lend_end(lent);
    if (atomic_load(&service.phase)!=IDLE) release_job();
    service.fs=NULL;
}
const struct ssh_command os_python_command={"python","python [path.py | --raw]",step,NULL,stop, NULL, NULL};
