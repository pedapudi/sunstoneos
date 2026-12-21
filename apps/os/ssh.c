/* The SSH service (include/sunstone_ssh.h, docs/designs/ssh.md). One task on the service cores runs the OS-free engine
 * (network/ssh) for every connection. The radio owner performs its socket calls on the network task
 * (include/sunstone_net.h struct sunstone_net_call); the task moves bytes on the sockets' rings itself and sleeps until
 * the network task, the radio owner or the application wakes it, or until the engine's next deadline. */
#include "os.h"
#include "os-task.h"
#include "os_priority_order.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "sunstone_ssh.h"
#include "sunstone_net.h"
#include "sunstone_net_memory.h"
#include "sunstone_deadline.h"
#include "a733_smp_placement.h"
#include "a733_rt_partition.h"
#include "sockring.h"
#include "net.h"
#ifdef SUNSTONE_SSH_PROFILE
#include "a733_counter_time.h"
#include "boot.h"
#endif
#include "ssh.h"
#include "ssh_drbg.h"
#include "ssh-control.h"
#include "ssh-settings.h"
#include "settings-lock.h"
/* Absent from a build without apps/os/ssh-settings.c, which has no board commands. */
extern const struct ss_ssh_command os_ssh_board_commands[] __attribute__((weak));
extern size_t os_ssh_board_command_count(void) __attribute__((weak));
extern int ss_ssh_board_setting(struct ss_ssh_run *run,int argc,const char *const *argv,uint64_t until_us)
    __attribute__((weak));
#include "ssh-info.h"
#include "ssh-status.h"
#include "console.h"
#include "sunstone_log_owner.h"
#include "sunstone_board_name.h"
#include "identity.h"
#include "cpu-return.h"
#ifdef SUNSTONE_MICROPYTHON
#include "python-service.h"
#endif
#include <errno.h>
#include "monocypher.h"
#include "storage.h"
#include "ssh_files.h"
#include "sunstone_fs.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

uint64_t a733_smp_counter(void);

/* Priority from apps/os/os-services.h: strictly below the radio owner and at or below storage and CE. */
#define SSH_PRIORITY OS_PRIORITY_SSH
/* The generator is reseeded from the TRNG at each accepted connection, so a key exchange's secrets come from bytes the
 * TRNG produced after the previous connection's. */
#define SSH_SEED_BYTES 32u
/* Where a connection's time goes, built with SUNSTONE_SSH_PROFILE only (CMake option of that name), in counter ticks
 * (A733_SMP_COUNTER_HZ): the engine's input (decryption and the messages), its poll (the commands, with encryption of
 * their output), the copy of its output to the socket, and the service's waits, split by what it waited for. The stats
 * command prints them for the previous connection; tools/ssh_board.py --profile reads them. */
enum { ST_INPUT, ST_POLL, ST_COPY, ST_WAIT_INPUT, ST_WAIT_ROOM, ST_STAGES };
#ifdef SUNSTONE_SSH_PROFILE
#define SSH_LONG_WAIT_TICKS (A733_SMP_COUNTER_HZ/100u) /* 10 ms: a wait this long is a stall at a Wi-Fi round trip */
struct conn_stats {
    uint64_t ticks[ST_STAGES],waits[ST_STAGES],long_waits[ST_STAGES],longest[ST_STAGES];
    uint64_t first,last;            /* the first received byte taken and the last byte sent */
    uint64_t in_bytes,out_bytes,passes;
    uint32_t packets_in,packets_out;
    unsigned waiting;               /* the stage the service's next wait counts in: ST_WAIT_INPUT, ST_WAIT_ROOM, or 0 */
};
#endif

struct conn {
    struct conn *next;
    struct ssh_conn *ssh;
    struct net_sock *sock;
    struct ss_sock ring;
    struct sunstone_net_call close;
    bool eof, closing;
    unsigned restart; /* 1 while the reply is queued, 2 while TCP awaits its acknowledgment */
    uint64_t restart_ack;
    uint64_t restart_until; /* The acknowledgment's wait ends here: the connection's RTO when the reply was taken. */
    bool held;      /* Received bytes wait that the engine cannot take until its output leaves. */
#ifdef SUNSTONE_SSH_PROFILE
    struct conn_stats stats;
#endif
};

static struct {
    _Atomic unsigned requested;     /* 1 once the application asked, 2 once the service took the request */
    struct ss_ssh request;
    TaskHandle_t waiter;
    int answer;
    _Atomic unsigned stop;          /* ss_ssh_stop: 1 once asked, 2 once done */
    TaskHandle_t stop_waiter;
    int stop_answer;
    _Atomic unsigned finish_requested;
    char name[SS_BOARD_NAME_MAX + 1];
    bool restart_reply; /* SSH task only, consumed after it steps the requesting connection */
    unsigned restart_target; /* enum os_stop_target: NONE asks the application to finish, any other stops the OS */
    struct sunstone_net_call end_serve;

    uint8_t *keys;
    size_t keys_bytes;
    struct ssh_drbg drbg;
    uint8_t seed[SSH_SEED_BYTES];
    uint8_t host_seed[32];
    struct sunstone_net_call listen, unlisten, accept, refuse, discover, withdraw;
    bool listen_posted, listener_closed;
    bool reseed_wanted, accept_busy, admission_full, no_login_keys;
    uint64_t seeds; /* TRNG seeds taken, for the nonce */
    struct ss_sock listener;
    struct ssh_server *server;
    struct conn *conns;
    struct app_command *app;            /* the application's commands, then the board's, copied by ss_ssh_serve */
    size_t app_count;                   /* both */
    size_t board_first;                 /* the index of the board's first command: the application declared fewer */
    struct ssh_command *table;          /* the engine's: the application's commands, then the service's */
    struct ss_ssh_run *runs;            /* service only */
    struct ss_ssh_run *pending, *pending_tail; /* under the critical section */
    struct acceptor *acceptors;         /* under the critical section */
#ifdef SUNSTONE_SSH_PROFILE
    struct conn_stats last;         /* the previous connection's, for the stats command */
#endif
} ssh;

static TaskHandle_t owner;
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(ssh, owner_tcb);
static _Atomic(struct os_ssh_status) service_status;

struct os_ssh_status os_ssh_status_read(void)
{
    return atomic_load_explicit(&service_status, memory_order_relaxed);
}

static void publish_ssh_status(enum os_ssh_phase phase, uint16_t port, int detail)
{
    atomic_store_explicit(&service_status, ((struct os_ssh_status){phase, port, detail}), memory_order_relaxed);
}

/* A run and its words live in the EL0-readable C heap. For an outer SSH
 * channel the acceptor supplies the shared page and rings; EL1 validates their
 * indices. On an internal edge the application accesses the pipeline's ring
 * directly. A canceled run stays alive until an accepted task releases it. */
struct ss_ssh_run {
    struct ss_ssh_run *next_pending;    /* the queue for ss_ssh_accept, under the critical section */
    struct ss_ssh_run *next_run;        /* the service's runs */
    unsigned command;
    int argc;
    char **argv;                        /* argc + 1 pointers, then the words */
    struct acceptor *offer;             /* reserved ss_ssh_accept, under the critical section */
    struct ssh_pipe *input, *output;    /* used directly by the application's task */
    struct ss_ssh_run *next_bind;       /* the stages binding on the SSH task */
    bool accepted;                      /* under the critical section; the rings are attached with it */
    bool terminal;                      /* the outer SSH channel has a PTY */
    struct ss_kernel kernel;            /* the service's side */
    struct ss_sock app;                 /* the application's side */
    _Atomic(TaskHandle_t) waiter;       /* the application's task in ss_ssh_wait or ss_ssh_exit */
    _Atomic unsigned state;             /* SS_SSH_INTERRUPTED, SS_SSH_GONE */
    int status;
    _Atomic unsigned exited, done, released;
};
_Static_assert(sizeof(struct ss_shared)<=128u,"SS_SSH_RUN_BYTES counts a 128-byte shared page");
struct app_command { const char *name, *help, *private_input_subcommand, *usage; };
struct pipe_waiter { TaskHandle_t task; }; /* shared across iterations of watch */
struct acceptor {
    struct acceptor *next;
    TaskHandle_t task;
    uint64_t until;
    uint32_t input_bytes, output_bytes;
    struct ss_ssh_run *reserved;
    bool bound;
    bool board;                         /* the board's settings worker: takes the runs of the board's commands only */
};
/* The deepest call chain, the hybrid key exchange's ML-KEM-768 encapsulation (process_one, ssh_mlkem768_encapsulate,
 * libcrux's ind_cpa_encrypt and SHAKE-256), takes 36,272 bytes by the frames clang -fstack-usage reports for this
 * image's flags; a preemption saves about 800 bytes of registers (Q0 to Q31, FPSR, FPCR, X0 to X30, SPSR, ELR) on the
 * task's stack. 48 KiB leaves about 11 KiB for the C library and FreeRTOS leaves that the measurement does not count
 * and for a compiler's different inlining. */

static uint64_t now_us(void){return sunstone_deadline_now_us();}

static void *zalloc(void *ctx,size_t bytes)
{
    (void)ctx;
    void *p=sunstone_net_memory(bytes);
    if(p)memset(p,0,bytes);
    return p;
}
static void release(void *ctx,void *p,size_t bytes)
{
    (void)ctx;
    if(!p)return;
    volatile uint8_t *v=p;for(size_t i=0;i<bytes;++i)v[i]=0; /* keys and session state leave nothing behind */
    sunstone_net_memory_release(p);
}

static int entropy(void *ctx,uint8_t out[32])
{
    (void)ctx;
    ssh_drbg_generate(&ssh.drbg,out,32,NULL,0);
    return 1;
}
/* The card's login keys and host identity are read and written on the storage worker, between its other requests. */
struct login_request { const uint8_t **data; size_t *bytes; };
static int login_run(struct ssh_files *f,void *context)
{
    struct login_request *l=context;
    return ssh_files_login_keys(f,l->data,l->bytes);
}
static int login_keys(const uint8_t **data,size_t *bytes)
{
    struct login_request login={data,bytes};
    return os_storage_exclusive(login_run,&login)==1;
}
struct identity_request { uint8_t *seed; bool writable; };
static int identity_run(struct ssh_files *f,void *context)
{
    struct identity_request *r=context;
    return ssh_files_identity(f,r->seed,r->writable);
}
static int authorized_keys(void *ctx,const uint8_t **data,size_t *bytes)
{
    (void)ctx;
    int loaded=1;
    if(ssh.request.card_identity)loaded=login_keys(data,bytes);
    else {*data=ssh.keys;*bytes=ssh.keys_bytes;}
    const bool unavailable=!loaded||!*data||!*bytes;
    if(unavailable&&!ssh.no_login_keys){
        os_log_ssh(NULL,ssh.request.card_identity?
            "SSH login keys unavailable. Check /sunstone/ssh/authorized_keys or install a key over USB":
            "The application configured SSH without login keys");
    }
    ssh.no_login_keys=unavailable;
    return loaded;
}

static const struct ssh_env os_ssh_environment = {
    .alloc = zalloc, .release = release, .entropy = entropy, .authorized_keys = authorized_keys,
    .log = os_log_ssh,
};

/* Timer jitter: the counter's increments across a fixed memory walk, 512 times, hashed. Its entropy is not assessed
 * (SP 800-90B), so the design credits it with none; it is mixed in so that a TRNG fault alone does not make the
 * generator's state predictable. */
static void jitter(uint8_t out[32])
{
    static volatile uint32_t walk[256];
    struct storage_digest h;storage_digest_init(&h);
    uint64_t last=a733_smp_counter();
    for(unsigned i=0;i<512u;++i){
        for(unsigned j=0;j<256u;j+=1u+(unsigned)(last&3u))walk[j]+=(uint32_t)last;
        const uint64_t t=a733_smp_counter();
        const uint32_t delta=(uint32_t)(t-last);
        storage_digest_add(&h,&delta,sizeof delta);
        last=t;
    }
    storage_digest_end(&h,out);
}

static void post(struct sunstone_net_call *c,enum sunstone_net_call_op op)
{
    c->op=op;c->task=owner;c->result=0;
    if(!sunstone_net_call_post(c))atomic_store_explicit(&c->state,SUNSTONE_NET_CALL_DONE,memory_order_relaxed);
}
static bool done(struct sunstone_net_call *c)
{return atomic_load_explicit(&c->state,memory_order_acquire)==SUNSTONE_NET_CALL_DONE;}

static bool listener_accept_ready(void)
{
    return !ssh.accept_busy &&
        (!atomic_load_explicit(&ssh.refuse.state,memory_order_relaxed)||done(&ssh.refuse));
}

/* The seed's TRNG bytes, from the CE owner's reservoir (apps/os/ce.c), all or nothing; the owner notifies this task
 * after each refill, so a short reservoir is retried at the next wake. */
static bool take_seed(void)
{
    if(!os_ce_entropy_bytes(NULL,ssh.seed,sizeof ssh.seed))return false;
    ++ssh.seeds;return true;
}
/* The counter and the seed count: neither secret nor assessed, carried as the nonce and the additional input so that
 * two seeds with the same TRNG bytes still differ. */
static void statistics(uint8_t out[24])
{
    const uint64_t t=a733_smp_counter();
    memset(out,0,24);memcpy(out,&t,8);memcpy(out+8,&ssh.seeds,8);
}

static void kernel_call(void *ctx){sunstone_net_call_notify(ctx);}

/* The application's side wakes the service through its rings' kernel call (network/sockring.h rule 3). */
static void wake_service(void *ctx){(void)ctx;xTaskNotifyGive(owner);}
static void wake_waiter(struct ss_ssh_run *r)
{
    taskENTER_CRITICAL();
    TaskHandle_t t=atomic_load_explicit(&r->waiter,memory_order_acquire);
    if(t)os_application_wake_task(t);
    taskEXIT_CRITICAL();
}

/* This slot belongs to the edge. A wake racing cancellation or a new iteration
 * of watch never dereferences a completed run or a retired SSH channel. */
static void wake_pipe(void *ctx)
{
    const struct pipe_waiter *w=ctx;
    taskENTER_CRITICAL();
    if(w->task)os_application_wake_task(w->task);
    taskEXIT_CRITICAL();
}
static void run_free(struct ss_ssh_run *r)
{
    for(struct ss_ssh_run **p=&ssh.runs;*p;p=&(*p)->next_run)if(*p==r){*p=r->next_run;break;}
    ssh_pipe_release(r->input);
    ssh_pipe_release(r->output);
    vPortFree(r->argv);
    vPortFree(r);
}
/* The task sees an interrupt distinctly from disconnect or invalid indices.
 * In both cases the run stops consuming bytes and releases its waiter. */
static void run_stop(struct ss_ssh_run *r,unsigned reason)
{
    if(reason==SS_SSH_GONE&&r->kernel.sh){
        r->kernel.status|=SS_ST_ERROR;
        (void)ss_kernel_publish(&r->kernel);
    }
    atomic_fetch_or_explicit(&r->state,reason,memory_order_release);
    atomic_store_explicit(&r->done,1,memory_order_release);
    wake_waiter(r);
}
static struct ss_ssh_run *run_new(struct ssh_cmd *cmd)
{
    const int argc=ssh_cmd_argc(cmd);
    if(argc<1||(size_t)argc>=SIZE_MAX/sizeof(char *))return NULL;
    size_t bytes=((size_t)argc+1u)*sizeof(char *);
    for(int i=0;i<argc;++i){
        size_t n=strlen(ssh_cmd_arg(cmd,i))+1;
        if(n>SIZE_MAX-bytes)return NULL;
        bytes+=n;
    }
    struct ss_ssh_run *r=pvPortMalloc(sizeof *r);
    char **argv=pvPortMalloc(bytes);
    if(!r||!argv){vPortFree(r);vPortFree(argv);return NULL;}
    char *w=(char *)(argv+argc+1);
    for(int i=0;i<argc;++i){const size_t n=strlen(ssh_cmd_arg(cmd,i))+1u;memcpy(w,ssh_cmd_arg(cmd,i),n);argv[i]=w;w+=n;}
    argv[argc]=NULL;
    *r=(struct ss_ssh_run){.command=(unsigned)(uintptr_t)ssh_cmd_ctx(cmd),.argc=argc,.argv=argv,
        .next_run=ssh.runs,.terminal=ssh_cmd_terminal(cmd)};
    ssh.runs=r;
    return r;
}

/* A run of the board's commands (apps/os/ssh-settings.c) goes to the OS's settings worker, and a run of the
 * application's to the application's tasks: those commands wait on the card and the radio, as a step in the SSH task
 * must not, and a task of the OS runs them so that every image has them whatever its application. */
static bool takes(const struct acceptor *a,const struct ss_ssh_run *r){return a->board==(r->command>=ssh.board_first);}
/* The first pending run the acceptor takes, under the critical section. */
static struct ss_ssh_run *pending_for(const struct acceptor *a)
{
    struct ss_ssh_run *r=ssh.pending;
    while(r&&!takes(a,r))r=r->next_pending;
    return r;
}
/* Takes the run off the pending queue if it is there, under the critical section. */
static void pending_unlink(struct ss_ssh_run *r)
{
    struct ss_ssh_run **p=&ssh.pending,*prev=NULL;
    for(;*p&&*p!=r;prev=*p,p=&(*p)->next_pending){}
    if(*p){*p=r->next_pending;if(ssh.pending_tail==r)ssh.pending_tail=prev;}
}
static void queue_run(struct ss_ssh_run *r)
{
    taskENTER_CRITICAL();
    if(ssh.pending_tail)ssh.pending_tail->next_pending=r;else ssh.pending=r;
    ssh.pending_tail=r;
    for(struct acceptor *a=ssh.acceptors;a;a=a->next)if(!a->reserved&&takes(a,r))os_application_wake_task(a->task);
    taskEXIT_CRITICAL();
}

static int reserve_app(struct ssh_cmd *cmd);
static int bind_pipeline(void *ctx,struct ssh_cmd *const *stages,size_t count);
static void app_stop(struct ssh_cmd *cmd);

/* An application command's step: input from the channel into the input ring, output from the output ring into the
 * channel, the interrupt and the end. */
static int app_step(struct ssh_cmd *cmd)
{
    uint64_t *state=ssh_cmd_state(cmd);
    struct ss_ssh_run *r=(struct ss_ssh_run *)(uintptr_t)state[0];
    if(!r&&(ssh_cmd_pipe(cmd,false)||ssh_cmd_pipe(cmd,true))){
        /* watch starts a new worker for each repetition on the existing edges. */
        if(reserve_app(cmd)||bind_pipeline(NULL,&cmd,1)){
            app_stop(cmd);
            (void)ssh_cmd_write_err(cmd,"pipeline busy\n",14);
            return 1;
        }
        r=(void *)(uintptr_t)state[0];
    }
    if(!r){
        if(!(r=run_new(cmd))){(void)ssh_cmd_write_err(cmd,"out of memory\n",14);return 1;}
        state[0]=(uintptr_t)r;
        queue_run(r);
        return SSH_CMD_MORE;
    }
    taskENTER_CRITICAL();
    const bool accepted=r->accepted;
    taskEXIT_CRITICAL();
    if(!accepted)return SSH_CMD_MORE;
    if(atomic_load_explicit(&r->done,memory_order_acquire))return SSH_CMD_MORE; /* gone: stop comes next */
    const unsigned exited=atomic_load_explicit(&r->exited,memory_order_acquire);
    struct ss_kernel *k=&r->kernel;
    if(k->sh&&!ss_kernel_read(k)){run_stop(r,SS_SSH_GONE);state[0]=0;return 1;}
    for(size_t room,have;!r->input&&(room=k->rx_size-(size_t)(k->rx_prod-k->rx_seen))&&(have=ssh_cmd_readable(cmd));){
        const size_t at=(size_t)(k->rx_prod%k->rx_size),wrap=k->rx_size-at;
        size_t n=room<have?room:have;if(n>wrap)n=wrap;
        k->rx_prod+=ssh_cmd_read(cmd,k->rx+at,n);
    }
    if(!r->input&&ssh_cmd_input_ended(cmd))k->status|=SS_ST_EOF;
    for(size_t have;!r->output&&(have=(size_t)(k->tx_seen-k->tx_cons));){
        const size_t at=(size_t)(k->tx_cons%k->tx_size),wrap=k->tx_size-at;
        const size_t taken=ssh_cmd_write(cmd,k->tx+at,have<wrap?have:wrap);
        if(!taken)break;
        k->tx_cons+=taken;
    }
    bool wake=false;
    if(ssh_cmd_interrupted(cmd)&&!(atomic_load_explicit(&r->state,memory_order_relaxed)&SS_SSH_INTERRUPTED)){
        atomic_fetch_or_explicit(&r->state,SS_SSH_INTERRUPTED,memory_order_release);wake=true;}
    const bool end=exited&&(r->output||k->tx_cons==k->tx_seen);
    if(k->sh&&ss_kernel_publish(k))wake=true;
    if(end){atomic_store_explicit(&r->done,1,memory_order_release);wake=true;}
    if(wake)wake_waiter(r);
    if(!end)return SSH_CMD_MORE;
    state[0]=0;
    return r->status&255;
}
static void app_stop(struct ssh_cmd *cmd)
{
    struct ss_ssh_run *r=(struct ss_ssh_run *)(uintptr_t)ssh_cmd_state(cmd)[0];
    if(!r)return;
    bool taken;
    taskENTER_CRITICAL();
    taken=r->accepted;
    if(r->offer){
        r->offer->reserved=NULL;
        r->offer->bound=false;
        os_application_wake_task(r->offer->task);
        r->offer=NULL;
    }else if(!taken){
        pending_unlink(r);
    }
    taskEXIT_CRITICAL();
    ssh_cmd_state(cmd)[0]=0;
    if(taken)run_stop(r,ssh_cmd_interrupted(cmd)?SS_SSH_INTERRUPTED:SS_SSH_GONE);
    else run_free(r);
}
/* Reserve the application tasks before opening any redirections. An acceptor can
 * time out while an open is outstanding. Binding below checks the whole set before
 * publishing any run. Single commands retain their ordinary pending queue. */
static int reserve_app(struct ssh_cmd *cmd)
{
    struct ss_ssh_run *r=run_new(cmd);
    if(!r)return -ENOMEM;
    struct ssh_pipe *input=ssh_cmd_pipe(cmd,false),*output=ssh_cmd_pipe(cmd,true);
    size_t max_in=input?ssh_pipe_capacity(input):SIZE_MAX;
    size_t max_out=output?ssh_pipe_capacity(output):SIZE_MAX;
    uint32_t in=0,out=0;
    uint64_t now=now_us();
    taskENTER_CRITICAL();
    for(struct acceptor *a=ssh.acceptors;a;a=a->next){
        if(a->reserved||!takes(a,r)||a->until<=now||a->input_bytes>max_in||a->output_bytes>max_out)continue;
        r->offer=a;
        a->reserved=r;
        in=a->input_bytes;
        out=a->output_bytes;
        break;
    }
    taskEXIT_CRITICAL();
    if(!in){run_free(r);return -EBUSY;}
    ssh_cmd_state(cmd)[0]=(uintptr_t)r;
    ssh_cmd_application_io(cmd,in,out);
    return 0;
}

static int admit_pipeline(void *ctx,struct ssh_cmd *const *stages,size_t count)
{
    (void)ctx;
    if(count<=1)return 0;
    for(size_t i=0;i<count;++i){
        struct ssh_cmd *cmd=stages[i];
        const struct ssh_command *def=ssh_cmd_definition(cmd);
        int error=0;
        if(def&&def->step==app_step)error=reserve_app(cmd);
#ifdef SUNSTONE_MICROPYTHON
        else if(def&&def->step==os_python_command.step&&!os_python_reserve(cmd,i==0,i+1==count))error=-EBUSY;
#endif
        if(error){
            while(i){
                cmd=stages[--i];
                def=ssh_cmd_definition(cmd);
                if(def&&def->step==app_step)app_stop(cmd);
#ifdef SUNSTONE_MICROPYTHON
                else if(def&&def->step==os_python_command.step)
                    os_python_command.stop(cmd);
#endif
            }
            return error;
        }
    }
    return 0;
}

static int bind_run_pipe(struct ss_ssh_run *r,struct ssh_pipe *pipe,bool output)
{
    if(!pipe)return 0;
    if(!ssh_pipe_wake_ctx(pipe,output)){
        struct pipe_waiter *w=pvPortMalloc(sizeof *w);
        if(!w)return -ENOMEM;
        w->task=NULL;
        int error=ssh_pipe_bind_wake(pipe,output,wake_pipe,w,
                                    vPortFree);
        if(error){vPortFree(w);return error;}
    }
    ssh_pipe_retain(pipe);
    if(output)r->output=pipe;else r->input=pipe;
    return 0;
}

static struct ss_ssh_run *reserved_run(struct ssh_cmd *cmd)
{
    const struct ssh_command *def=ssh_cmd_definition(cmd);
    return def&&def->step==app_step?(void *)(uintptr_t)ssh_cmd_state(cmd)[0]:NULL;
}

static int bind_pipeline(void *ctx,struct ssh_cmd *const *stages,size_t count)
{
    (void)ctx;
    struct ss_ssh_run *runs=NULL;
    for(size_t i=0;i<count;++i){
        struct ssh_cmd *cmd=stages[i];
#ifdef SUNSTONE_MICROPYTHON
        const struct ssh_command *def=ssh_cmd_definition(cmd);
        if(def&&def->step==os_python_command.step&&!os_python_bind(cmd))return -EBUSY;
#endif
        struct ss_ssh_run *r=reserved_run(cmd);
        if(!r)continue;
        int error=bind_run_pipe(r,ssh_cmd_pipe(cmd,false),false);
        if(!error)error=bind_run_pipe(r,ssh_cmd_pipe(cmd,true),true);
        if(error)return error;
        r->next_bind=runs;
        runs=r;
    }
    if(!runs)return 0;
    int error=0;
    taskENTER_CRITICAL();
    uint64_t now=now_us();
    for(struct ss_ssh_run *r=runs;r;r=r->next_bind)
        if(!r->offer||r->offer->until<=now){error=-EBUSY;break;}
    if(!error)for(struct ss_ssh_run *r=runs;r;r=r->next_bind){
        r->offer->bound=true;
        os_application_wake_task(r->offer->task);
    }
    taskEXIT_CRITICAL();
    return error;
}
/* The service's loop: frees runs the application released. */
static void runs_sweep(void)
{
    for(struct ss_ssh_run *r=ssh.runs,*next;r;r=next){
        next=r->next_run;
        if(atomic_load_explicit(&r->released,memory_order_acquire))run_free(r);
    }
}
/* Runs whose rings the service reads: taken and not done. */
static bool run_live(struct ss_ssh_run *r)
{
    taskENTER_CRITICAL();
    const bool accepted=r->accepted;
    taskEXIT_CRITICAL();
    return accepted&&r->kernel.sh&&!atomic_load_explicit(&r->done,memory_order_acquire);
}

#ifdef SUNSTONE_SSH_PROFILE
static uint64_t profile_now(void){return a733_smp_counter();}
/* Adds the time since *since to the stage and moves *since to now. */
static void profile_stage(struct conn *k,unsigned stage,uint64_t *since)
{const uint64_t t=a733_smp_counter();k->stats.ticks[stage]+=t-*since;*since=t;}
static void profile_pass(struct conn *k){++k->stats.passes;}
static void profile_in(struct conn *k,size_t bytes,uint64_t at)
{if(!k->stats.in_bytes)k->stats.first=at;k->stats.in_bytes+=bytes;}
static void profile_out(struct conn *k,size_t bytes){k->stats.out_bytes+=bytes;}
static void profile_moved(struct conn *k,uint64_t at){if(k->stats.out_bytes)k->stats.last=at;}
static void profile_closed(struct conn *k)
{ssh_conn_packets(k->ssh,&k->stats.packets_in,&k->stats.packets_out);ssh.last=k->stats;}
static void profile_waiting(struct conn *k,size_t output,unsigned what)
{k->stats.waiting=output?ST_WAIT_ROOM:what?ST_WAIT_INPUT:0u;}
/* The service's wait since `since` counts for each connection in the stage it waited in. */
static void profile_waited(uint64_t since)
{
    const uint64_t waited=a733_smp_counter()-since;
    for(struct conn *k=ssh.conns;k;k=k->next){
        struct conn_stats *st=&k->stats;
        if(k->closing||!st->waiting||!st->in_bytes)continue;
        st->ticks[st->waiting]+=waited;++st->waits[st->waiting];
        if(waited>=SSH_LONG_WAIT_TICKS)++st->long_waits[st->waiting];
        if(waited>st->longest[st->waiting])st->longest[st->waiting]=waited;
    }
}

/* The stats command: the previous connection's struct conn_stats, one stage per line, times in microseconds. */
static char *put_text(char *p,const char *s){while(*s)*p++=*s++;return p;}
static char *put_u64(char *p,uint64_t v)
{
    char d[20];unsigned n=0;
    do{d[n++]=(char)('0'+v%10u);v/=10u;}while(v);
    while(n)*p++=d[--n];
    return p;
}
static int stats_cmd(struct ssh_cmd *cmd)
{
    static const char *const names[ST_STAGES]={"input","poll","copy","wait-input","wait-room"};
    const struct conn_stats *st=&ssh.last;
    char text[640],*p=text;
    p=put_text(p,"us ");p=put_u64(p,a733_counter_time_us(st->last-st->first));
    p=put_text(p," bytes-in ");p=put_u64(p,st->in_bytes);p=put_text(p," bytes-out ");p=put_u64(p,st->out_bytes);
    p=put_text(p," packets-in ");p=put_u64(p,st->packets_in);p=put_text(p," packets-out ");p=put_u64(p,st->packets_out);
    p=put_text(p," passes ");p=put_u64(p,st->passes);p=put_text(p,"\n");
    for(unsigned i=0;i<ST_STAGES;++i){
        p=put_text(p,names[i]);p=put_text(p," us ");p=put_u64(p,a733_counter_time_us(st->ticks[i]));
        if(i>=ST_WAIT_INPUT){
            p=put_text(p," waits ");p=put_u64(p,st->waits[i]);p=put_text(p," over-10ms ");p=put_u64(p,st->long_waits[i]);
            p=put_text(p," longest-us ");p=put_u64(p,a733_counter_time_us(st->longest[i]));
        }
        p=put_text(p,"\n");
    }
    const size_t n=(size_t)(p-text);
    if(ssh_cmd_room(cmd)<n)return SSH_CMD_MORE;
    return ssh_cmd_write(cmd,text,n)==n?0:1;
}
static const struct ssh_command commands[]={
    {"stats","where the previous connection's time went",stats_cmd,NULL,NULL, NULL, ""},
};
#define SSH_COMMANDS commands
#define SSH_COMMAND_COUNT (sizeof commands/sizeof commands[0])
#else
static uint64_t profile_now(void){return 0;}
static void profile_stage(struct conn *k,unsigned stage,uint64_t *since){(void)k;(void)stage;(void)since;}
static void profile_pass(struct conn *k){(void)k;}
static void profile_in(struct conn *k,size_t bytes,uint64_t at){(void)k;(void)bytes;(void)at;}
static void profile_out(struct conn *k,size_t bytes){(void)k;(void)bytes;}
static void profile_moved(struct conn *k,uint64_t at){(void)k;(void)at;}
static void profile_closed(struct conn *k){(void)k;}
static void profile_waiting(struct conn *k,size_t output,unsigned what){(void)k;(void)output;(void)what;}
static void profile_waited(uint64_t since){(void)since;}
#define SSH_COMMANDS ((const struct ssh_command *)0)
#define SSH_COMMAND_COUNT 0u
#endif

/* The first seed: the TRNG's bytes with the jitter digest as entropy input, the statistics as the nonce. */
static bool seed_first(void)
{
    uint8_t input[SSH_SEED_BYTES+32],nonce[24];
    static const char personal[]="SunstoneOS SSH service";
    memcpy(input,ssh.seed,SSH_SEED_BYTES);jitter(input+SSH_SEED_BYTES);statistics(nonce);
    ssh_drbg_instantiate(&ssh.drbg,input,sizeof input,nonce,sizeof nonce,(const uint8_t *)personal,sizeof personal-1u);
    crypto_wipe(input,sizeof input);crypto_wipe(ssh.seed,sizeof ssh.seed);
    return true;
}
static void reseed(void)
{
    uint8_t add[24];statistics(add);
    ssh_drbg_reseed(&ssh.drbg,ssh.seed,sizeof ssh.seed,add,sizeof add);
    crypto_wipe(ssh.seed,sizeof ssh.seed);
}

/* Moves one connection's bytes and runs its engine until nothing changes. Returns its next deadline. */
static uint64_t service(struct conn *k)
{
    uint64_t next=UINT64_MAX;
    for(bool moved=true;moved;){
        moved=false;profile_pass(k);
        const uint64_t t=now_us();
        const uint8_t *p1,*p2;size_t n1,n2;
        k->held=false;
        uint64_t since=profile_now();
        if(ss_sock_rx_peek(&k->ring,&p1,&n1,&p2,&n2)){
            size_t used=ssh_conn_input(k->ssh,p1,n1,t);
            if(used==n1&&n2)used+=ssh_conn_input(k->ssh,p2,n2,t);
            if(used){ss_sock_rx_consume(&k->ring,used);moved=true;profile_in(k,used,since);}
            else k->held=true;
        }else if(!k->eof&&(ss_sock_status(&k->ring)&(SS_ST_EOF|SS_ST_ERROR))){
            k->eof=true;ssh_conn_eof(k->ssh,t);moved=true;
        }
        profile_stage(k,ST_INPUT,&since);
        next=ssh_conn_poll(k->ssh,t);
        profile_stage(k,ST_POLL,&since);
        const uint8_t *out;
        size_t n=ssh_conn_output(k->ssh,&out);
        if(n){
            uint8_t *q1,*q2;size_t m1,m2;
            size_t room=ss_sock_tx_reserve(&k->ring,&q1,&m1,&q2,&m2);
            if(room){
                size_t a=n<m1?n:m1,b=n-a<m2?n-a:m2;
                memcpy(q1,out,a);memcpy(q2,out+a,b);
                ss_sock_tx_commit(&k->ring,a+b);ssh_conn_sent(k->ssh,a+b);moved=true;
                profile_out(k,a+b);
            }
        }
        profile_stage(k,ST_COPY,&since);
        if(moved)profile_moved(k,since);
    }
    return next;
}

static void accept_one(void)
{
    struct net_sock *s=ssh.accept.sock;
    struct conn *k=zalloc(NULL,sizeof *k);
    struct ssh_conn *c=k?ssh_conn_open(ssh.server,now_us()):NULL;
    if(!c){
        if(!ssh.admission_full)os_log_ssh(NULL,"SSH connection refused: insufficient network memory");
        ssh.admission_full=true;
        if(k)release(NULL,k,sizeof *k);
        /* Keep the socket's close request until the network task takes it. */
        ssh.refuse=(struct sunstone_net_call){.sock=s};
        post(&ssh.refuse,SUNSTONE_NET_CALL_CLOSE);
        return;
    }
    ssh.admission_full=false;
    k->ssh=c;k->sock=s;
    ss_sock_attach(&k->ring,ssh.accept.shared,ssh.accept.tx,ssh.accept.rx,kernel_call,s);
    k->next=ssh.conns;ssh.conns=k;
    ssh.reseed_wanted=true;
}

/* The memory owner maps these extents into the application's ASID. Its hold
 * survives the accepting task until the last endpoint releases the edge. */
static void *app_pipe_alloc(void *ctx,size_t bytes)
{
    (void)ctx;
    void *base=NULL;
    return os_memory_held_acquire(bytes,SS_MEMORY_READ|SS_MEMORY_WRITE,&base)==SS_MEMORY_OK?base:NULL;
}
static void app_pipe_release(void *ctx,void *base,size_t bytes)
{
    (void)ctx;(void)bytes;
    (void)os_memory_held_release(base);
}

static int configure_commands(struct ssh_config *config)
{
    size_t count = ssh.app_count;
    if (__builtin_add_overflow(count, SSH_COMMAND_COUNT, &count) ||
        __builtin_add_overflow(count, os_ssh_info_command_count, &count) ||
        __builtin_add_overflow(count, os_ssh_control_command_count, &count)) return 0;
#ifdef SUNSTONE_MICROPYTHON
    if (ssh.request.python_heap_bytes && __builtin_add_overflow(count, 1u, &count)) return 0;
#endif
    if (count > SIZE_MAX / sizeof *ssh.table) return 0;
    ssh.table = zalloc(NULL, count * sizeof *ssh.table);
    if (!ssh.table) return 0;
    size_t used = 0;
    for (size_t i = 0; i < ssh.app_count; ++i)
        ssh.table[used++] = (struct ssh_command){ssh.app[i].name, ssh.app[i].help,
            app_step, (void *)(uintptr_t)i, app_stop,
            ssh.app[i].private_input_subcommand, ssh.app[i].usage};
#ifdef SUNSTONE_SSH_PROFILE
    memcpy(ssh.table + used, commands, sizeof commands);
    used += SSH_COMMAND_COUNT;
#endif
    memcpy(ssh.table + used, os_ssh_info_commands, os_ssh_info_command_count * sizeof *ssh.table);
    used += os_ssh_info_command_count;
    memcpy(ssh.table + used, os_ssh_control_commands, os_ssh_control_command_count * sizeof *ssh.table);
    used += os_ssh_control_command_count;
#ifdef SUNSTONE_MICROPYTHON
    if (ssh.request.python_heap_bytes) {
        ssh.table[used++] = os_python_command;
    }
#endif
    *config = (struct ssh_config){.commands=ssh.table, .command_count=used,
        .packet_bytes=ssh.request.packet_bytes, .channel_window=ssh.request.tcp_buffer_bytes,
        .out_bytes=ssh.request.tcp_buffer_bytes, .host_seed=ssh.request.card_identity?ssh.host_seed:NULL,
        .history_bytes=ssh.request.history_bytes, .refresh_us=ssh.request.refresh_us,
        .complete_object=os_ssh_info_complete,
        .admit_pipeline=admit_pipeline,
        .bind_pipeline=bind_pipeline,
        .app_pipe_alloc=app_pipe_alloc,
        .app_pipe_release=app_pipe_release,
        .wake_shell=wake_service};
    if (ssh.request.files) config->files = os_storage_file_queue();
    return 1;
}

#ifdef SUNSTONE_MICROPYTHON
static void python_wake_ssh(void) { wake_service(NULL); }
#endif

static void request_finish(void)
{
    if (!atomic_exchange_explicit(&ssh.finish_requested, 1, memory_order_release))
        os_application_wake_main();
}

/* Once the engine has copied the reply and channel status into the socket,
 * wait for the peer's cumulative acknowledgment. A disconnected caller can
 * leave immediately. Only the SSH task owns the connection and these states.
 * The wait is bounded by the connection's retransmission timeout as the reply is
 * taken (power-plan D9): an acknowledgment later than that means a lost segment,
 * and the stop goes on without it. Returns when to step again, or UINT64_MAX. */
static uint64_t restart_progress(struct conn *k,size_t waiting,bool ended)
{
    if(ssh.restart_reply){k->restart=1;ssh.restart_reply=false;}
    if(!k->restart)return UINT64_MAX;
    const uint64_t now=now_us();
    if(k->restart==1&&!waiting){
        k->restart=2;k->restart_ack=k->ring.tx_prod;
        const uint32_t rto=atomic_load_explicit(&k->ring.sh->rto_us,memory_order_relaxed);
        k->restart_until=now+(rto?rto:1000000u);   /* 0: no connection yet; RFC 6298's initial 1 s */
    }
    if(!ended&&(k->restart!=2||((int64_t)(atomic_load_explicit(&k->ring.sh->tx_cons,memory_order_acquire)-k->restart_ack)<0&&
       now<k->restart_until)))return k->restart==2?k->restart_until:UINT64_MAX;
    k->restart=0;
    if(ssh.restart_target==OS_STOP_NONE)request_finish();
    else (void)os_stop_request((enum os_stop_target)ssh.restart_target);
    return UINT64_MAX;
}

static void discover_ssh(void)
{
    /* Read now, when the network has started: a name set over the cable before that is announced at once. */
    uint8_t line[SS_BOARD_NAME_READ_BYTES];
    const size_t n = ssh.request.files ? os_storage_board_name(line) : 0;
    const struct board_radio_chip_id *id = board_radio_chip_id();
    if (!os_board_name_choose(ssh.name, line, n, id ? id->words : NULL)) return;
    /* RFC 4253 section 6.6. OpenSSH fingerprints the complete public-key blob. */
    uint8_t key[] = {0, 0, 0, 11, 's', 's', 'h', '-', 'e', 'd', '2', '5', '5', '1', '9',
                     0, 0, 0, 32, [19 + 31] = 0};
    ssh_server_host_key(ssh.server, key + 19);
    ssh.discover = (struct sunstone_net_call){.name = ssh.name, .port = ssh.listen.port};
    storage_digest_bytes(key, sizeof key, ssh.discover.fingerprint);
    post(&ssh.discover, SUNSTONE_NET_CALL_DISCOVER_SSH);
}

static int hostname_locked(char name[SS_BOARD_NAME_MAX + 1], const char *requested)
{
    _Static_assert(SS_BOARD_NAME_MAX == NET_SSH_NAME_MAX, "SSH discovery returns one DNS label");
    if (!name) return -EINVAL;
    char label[SS_BOARD_NAME_MAX + 1];
    if (requested) {
        size_t bytes = strlen(requested);
        if (!bytes || bytes > SS_BOARD_NAME_MAX || requested[bytes - 1] == '\n' ||
            !os_board_name_parse(label, (const uint8_t *)requested, bytes)) return -EINVAL;
        struct ssh_file_request dir = { .op = SSH_FILE_STAT, .path = "/sunstone" };
        int rc = (int)os_storage_file_call(&dir);
        if (rc == -ENOENT) {
            dir.op = SSH_FILE_MKDIR;
            rc = (int)os_storage_file_call(&dir);
            if (rc == -EEXIST) rc = 0;
        }
        if (rc < 0) return rc;
        label[bytes] = '\n';
        rc = os_storage_file_replace(SS_BOARD_NAME_PATH, "/sunstone/.name.tmp", label, bytes + 1);
        if (rc < 0) return rc;
        label[bytes] = 0;
    }
    struct sunstone_net_call call = { .op = SUNSTONE_NET_CALL_SSH_HOSTNAME,
        .task = xTaskGetCurrentTaskHandle(), .name = requested ? label : NULL, .hostname = name };
    if (!sunstone_net_call_post(&call)) return -ENETDOWN;
    const int lent = sunstone_net_call_lend();  /* on, when an application lent this task more than the radio owner's */
    while (!done(&call)) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    sunstone_net_call_lend_end(lent);
    return call.result == 1 ? 0 : -ENETDOWN;
}
/* A change takes the settings lock from the write to the network owner's answer, so the name the network announces is the
 * one last written to the card (apps/os/settings-lock.h). */
int os_ssh_hostname(char name[SS_BOARD_NAME_MAX + 1], const char *requested)
{
    if (!requested) return hostname_locked(name, NULL);
    os_settings_lock();
    const int rc = hostname_locked(name, requested);
    os_settings_unlock();
    return rc;
}

/* ss_ssh_stop: ends every connection, whose channels close their files and remove unfinished replacements, closes the
 * listener, answers, and serves no more. The volume stays mounted: it belongs to the storage service. A socket whose close
 * the network does not perform (its serve stage has ended) keeps its connection's record. A listen still in the network's
 * hands is closed when it completes. */
/* Close the listening socket once the network has answered the listen (a stopped service cannot cancel it). */
static void close_listener(void)
{
    if(!ssh.listen_posted||ssh.listener_closed||!done(&ssh.listen))return;
    ssh.listener_closed=true;
    if(ssh.listen.result!=1)return;
    ssh.unlisten=(struct sunstone_net_call){.sock=ssh.listen.sock};
    post(&ssh.unlisten,SUNSTONE_NET_CALL_CLOSE);
}
static void stop_service(void)
{
    /* No more SSH sessions are admitted. The radio may still own the TCP listener. */
    publish_ssh_status(OS_SSH_STOPPED,ssh.listen.port,0);
    /* The radio owns the listener until it fences the network. */
    post(&ssh.withdraw, SUNSTONE_NET_CALL_UNDISCOVER_SSH);
    for(struct conn *k=ssh.conns;k;k=k->next){
        if(k->ssh){ssh_conn_free(k->ssh);k->ssh=NULL;}
        if(!k->closing){
            ss_sock_shutdown(&k->ring);
            k->close=(struct sunstone_net_call){.sock=k->sock};post(&k->close,SUNSTONE_NET_CALL_CLOSE);
            k->closing=true;
        }
    }
    runs_sweep();
    taskENTER_CRITICAL();
    for(struct acceptor *a=ssh.acceptors;a;a=a->next)os_application_wake_task(a->task);
    taskEXIT_CRITICAL();
#ifdef SUNSTONE_MICROPYTHON
    os_python_stop();
#endif
    ssh_server_destroy(ssh.server);ssh.server=NULL;
    crypto_wipe(ssh.host_seed,sizeof ssh.host_seed);
    release(NULL,ssh.keys,ssh.keys_bytes);ssh.keys=NULL;
    close_listener();
    if(atomic_load_explicit(&ssh.finish_requested,memory_order_acquire))
        post(&ssh.end_serve,SUNSTONE_NET_CALL_END_SERVE);
    ssh.stop_answer=1;
    atomic_store_explicit(&ssh.stop,2,memory_order_release);
    os_application_wake_task(ssh.stop_waiter);
    for(;;){
        runs_sweep();
        close_listener();
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    }
}

/* The service's waits before it serves: each wake also looks for ss_ssh_stop, so that a service that never served answers it. */
static void sleep_or_stop(void)
{
    if(atomic_load_explicit(&ssh.stop,memory_order_acquire)==1)stop_service();
    (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
}
static _Noreturn void park(void){for(;;)sleep_or_stop();}

static _Noreturn void startup_failed(enum os_ssh_phase phase,uint16_t port,int detail)
{
    publish_ssh_status(phase,port,detail);
    os_log_ssh(NULL,os_ssh_status_reason(phase));
    park();
}

static int start_generator(void)
{
    if(!os_ce_entropy_want(owner))return false;
    while(!take_seed()){
        if(os_ce_entropy_failed())return false;
        sleep_or_stop();
    }
    return seed_first();
}

static void task(void *unused)
{
    (void)unused;
    /* The application's call (ss_ssh_serve). */
    while(atomic_load_explicit(&ssh.requested,memory_order_acquire)!=1)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    const uint16_t port=ssh.request.port?ssh.request.port:22u;
    enum os_ssh_phase failure=OS_SSH_CONFIG_MEMORY;
    ssh.keys_bytes=ssh.request.authorized_keys_bytes;
    ssh.keys=ssh.keys_bytes?zalloc(NULL,ssh.keys_bytes):NULL;
    ssh.answer=ssh.keys||!ssh.keys_bytes;
    if(ssh.keys)memcpy(ssh.keys,ssh.request.authorized_keys,ssh.keys_bytes);
    /* The storage service mounted the card when the OS started; SSH uses the volume and does not own it. Without a
     * volume the service serves no files, unless its identity lives on the card. */
    const int storage=ssh.answer&&ssh.request.files?os_storage_mounted():0;
    if(storage<=0)ssh.request.files=0;
    if(ssh.answer==1&&ssh.request.card_identity){
        if(storage<=0){failure=OS_SSH_CARD_UNAVAILABLE;ssh.answer=storage<0?storage:-ENODEV;}
        else if(!start_generator()){failure=OS_SSH_ENTROPY_FAILED;ssh.answer=0;}
        else{
            /* A card without a seed takes a fresh one from the seeded generator. */
            ssh_drbg_generate(&ssh.drbg,ssh.host_seed,sizeof ssh.host_seed,NULL,0);
            struct identity_request identity={ssh.host_seed,storage==2};
            const int rc=os_storage_exclusive(identity_run,&identity);
            if(rc<0){failure=OS_SSH_IDENTITY_FAILED;ssh.answer=-(int)(7u<<8|((unsigned)-rc&255u));}
        }
    }
    struct ssh_config config;
    if(ssh.answer==1)ssh.answer=configure_commands(&config);
#ifdef SUNSTONE_MICROPYTHON
    if(ssh.answer==1&&ssh.request.python_heap_bytes){
        ssh.answer=os_python_configure(ssh.request.python_heap_bytes,ssh.request.python_stack_bytes,
                                     ssh.request.python_ring_bytes,ssh.request.files?os_storage_file_system():NULL,python_wake_ssh);
        if(ssh.answer!=1)failure=OS_SSH_PYTHON_FAILED;
    }
#endif
    if(ssh.answer!=1)crypto_wipe(ssh.host_seed,sizeof ssh.host_seed);
    publish_ssh_status(ssh.answer==1?OS_SSH_STARTING_SERVER:failure,port,ssh.answer==1?0:ssh.answer);
    atomic_store_explicit(&ssh.requested,2,memory_order_release);
    os_application_wake_task(ssh.waiter);
    if(ssh.answer!=1){
        /* The answer's meaning: include/sunstone_ssh.h ss_ssh_serve. */
        char text[OS_LOG_MILESTONE_BYTES];
        (void)snprintf(text,sizeof text,"SSH refused %d",ssh.answer);
        os_log_milestone(text);
        startup_failed(failure,port,ssh.answer);
    }

    if(!ssh.request.card_identity&&!start_generator())startup_failed(OS_SSH_ENTROPY_FAILED,port,0);
    ssh.server=ssh_server_create(&os_ssh_environment,&config);
    crypto_wipe(ssh.host_seed,sizeof ssh.host_seed);
    if(!ssh.server)startup_failed(OS_SSH_SERVER_FAILED,port,0);
    ssh.listen=(struct sunstone_net_call){.port=port,
        .backlog=ssh.request.pending_opens,.ring_bytes=ssh.request.tcp_buffer_bytes};
    publish_ssh_status(OS_SSH_OPENING_LISTENER,port,0);
    post(&ssh.listen,SUNSTONE_NET_CALL_LISTEN);ssh.listen_posted=true;
    while(!done(&ssh.listen))sleep_or_stop();
    if(ssh.listen.result!=1)startup_failed(ssh.listen.handle?OS_SSH_LISTEN_FAILED:OS_SSH_NETWORK_FAILED,port,0);
    ss_sock_attach(&ssh.listener,ssh.listen.shared,ssh.listen.tx,ssh.listen.rx,kernel_call,ssh.listen.sock);
    publish_ssh_status(OS_SSH_LISTENING,port,0);
    os_log_milestone("SSH listening");
    discover_ssh();

    for(;;){
        if(atomic_load_explicit(&ssh.stop,memory_order_acquire)==1)stop_service();
        runs_sweep();
        if(ssh.reseed_wanted&&take_seed()){ssh.reseed_wanted=false;reseed();}
        if(ssh.accept_busy&&done(&ssh.accept)){
            ssh.accept_busy=false;
            /* One connection of the listener's count, also when the loss of the network took it away before this call. */
            ss_sock_rx_consume(&ssh.listener,1);
            if(ssh.accept.result==1)accept_one();
        }
        const uint8_t *p1,*p2;size_t n1,n2;
        if(listener_accept_ready()&&ss_sock_rx_peek(&ssh.listener,&p1,&n1,&p2,&n2)){
            ssh.accept=(struct sunstone_net_call){.sock=ssh.listen.sock};
            post(&ssh.accept,SUNSTONE_NET_CALL_ACCEPT);ssh.accept_busy=true;
        }
        uint64_t next=UINT64_MAX;
        bool again=false;
        for(struct conn **pk=&ssh.conns,*k;(k=*pk);){
            if(k->closing){
                if(!done(&k->close)){pk=&k->next;continue;}
                *pk=k->next;if(k->ssh)ssh_conn_free(k->ssh);release(NULL,k,sizeof *k);continue;
            }
            const uint64_t d=service(k);
            const uint8_t *out;
            const size_t waiting=ssh_conn_output(k->ssh,&out);
            if(ssh_conn_done(k->ssh)&&(!waiting||(ss_sock_status(&k->ring)&SS_ST_ERROR))){
                (void)restart_progress(k,waiting,true);
                profile_closed(k);
                ss_sock_shutdown(&k->ring);
                k->close=(struct sunstone_net_call){.sock=k->sock};post(&k->close,SUNSTONE_NET_CALL_CLOSE);
                k->closing=true;pk=&k->next;continue;
            }
            if(d<next)next=d;
            /* Received bytes the engine refused wait for its output to leave, so the wait is then for TX room alone. */
            const unsigned what=(k->held?0u:SS_WAIT_RX)|(waiting?SS_WAIT_TX:0u);
            profile_waiting(k,waiting,what);
            if(what&&!ss_sock_wait_prepare(&k->ring,what))again=true;
            /* The kernel publishes acknowledged stream bytes and wakes a registered
             * socket waiter. Test after registration to cover an ACK during this pass. */
            const uint64_t r=restart_progress(k,waiting,false);
            if(r<next)next=r;
            pk=&k->next;
        }
        if(listener_accept_ready()&&!ss_sock_wait_prepare(&ssh.listener,SS_WAIT_RX))again=true;
        for(struct ss_ssh_run *r=ssh.runs;r;r=r->next_run)if(run_live(r)&&!ss_kernel_sleep(&r->kernel))again=true;
        if(!again){
            const uint64_t t=now_us();
            TickType_t ticks=portMAX_DELAY;
            if(next!=UINT64_MAX)ticks=next<=t?0:(TickType_t)((next-t+999u)/1000u*configTICK_RATE_HZ/1000u)+1u;
            if(ticks){
                const uint64_t since=profile_now();
                (void)ulTaskNotifyTake(pdTRUE,ticks);
                profile_waited(since);
            }
        }
        ss_sock_wait_done(&ssh.listener);
        for(struct ss_ssh_run *r=ssh.runs;r;r=r->next_run)if(run_live(r))ss_kernel_awake(&r->kernel);
        for(struct conn *k=ssh.conns;k;k=k->next)if(!k->closing)ss_sock_wait_done(&k->ring);
    }
}

int os_ssh_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
int os_ssh_start(void)
{
    owner=os_guarded_task_create_affinity(task,"os-ssh",128u * 1024u / sizeof(StackType_t),NULL,SSH_PRIORITY, &owner_tcb,os_elastic_affinity());
    if(!owner)publish_ssh_status(OS_SSH_OWNER_FAILED,0,0);
    os_elastic_track(owner);
    return owner!=NULL;
}

/* --- application call --------------------------------------------------------------------------------------------- */
static int answered(void){return atomic_load_explicit(&ssh.requested,memory_order_acquire)==2;}
static size_t board_count(void){return os_ssh_board_command_count?os_ssh_board_command_count():0;}
/* The service's i-th command as the application declared it, then the board's. */
static const struct ss_ssh_command *declared(const struct ss_ssh *config,size_t i)
{return i<config->command_count?&config->commands[i]:&os_ssh_board_commands[i-config->command_count];}
static void board_start(void);
static int refuse_config(enum os_ssh_phase phase,uint16_t port)
{
    publish_ssh_status(phase,port,0);
    atomic_store_explicit(&ssh.requested,0,memory_order_release);
    return 0;
}

int ss_ssh_serve(const struct ss_ssh *config)
{
    unsigned idle=0;
    if(!owner||!atomic_compare_exchange_strong(&ssh.requested,&idle,3u))return 0;
    const uint16_t port=config&&config->port?config->port:22u;
    if(!config||!config->pending_opens||!config->tcp_buffer_bytes||
       (config->packet_bytes&&config->packet_bytes<SSH_MIN_PACKET_BYTES)||
       (config->card_identity&&(!config->files||config->authorized_keys_bytes))||
       (config->authorized_keys_bytes&&!config->authorized_keys)||
       (config->command_count&&!config->commands)||config->command_count>SIZE_MAX/sizeof(struct app_command)||
#ifndef SUNSTONE_MICROPYTHON
       config->python_heap_bytes||
#endif
       (!!config->python_heap_bytes!=!!config->python_stack_bytes)||
       (!!config->python_heap_bytes!=!!config->python_ring_bytes))return refuse_config(OS_SSH_BAD_CONFIG,port);
    publish_ssh_status(OS_SSH_CONFIGURING,port,0);
    /* The application's commands, copied here, where its memory is mapped: the service's task does not see it. */
    size_t total,bytes;
    if(__builtin_add_overflow(config->command_count,board_count(),&total)||
       __builtin_mul_overflow(total,sizeof(struct app_command),&bytes))return refuse_config(OS_SSH_BAD_CONFIG,port);
    for(size_t i=0;i<total;++i){
        const struct ss_ssh_command *c=declared(config,i);
        if(!c->name||!*c->name)return refuse_config(OS_SSH_BAD_CONFIG,port);
        if(__builtin_add_overflow(bytes,strlen(c->name)+1u,&bytes)||
           __builtin_add_overflow(bytes,(c->help?strlen(c->help):0u)+1u,&bytes)||
           (c->private_input_subcommand&&
            __builtin_add_overflow(bytes,strlen(c->private_input_subcommand)+1u,&bytes))||
           (c->usage&&__builtin_add_overflow(bytes,strlen(c->usage)+1u,&bytes))){
            return refuse_config(OS_SSH_BAD_CONFIG,port);
        }
    }
    if(total){
        struct app_command *app=pvPortMalloc(bytes);
        if(!app)return refuse_config(OS_SSH_CONFIG_MEMORY,port);
        char *w=(char *)(app+total);
        for(size_t i=0;i<total;++i){
            const struct ss_ssh_command *c=declared(config,i);
            size_t n=strlen(c->name)+1u;memcpy(w,c->name,n);app[i].name=w;w+=n;
            n=c->help?strlen(c->help):0u;memcpy(w,c->help?c->help:"",n);w[n]=0;app[i].help=w;w+=n+1u;
            app[i].private_input_subcommand=NULL;
            if(c->private_input_subcommand){
                n=strlen(c->private_input_subcommand)+1u;
                memcpy(w,c->private_input_subcommand,n);
                app[i].private_input_subcommand=w;
                w+=n;
            }
            app[i].usage=NULL;
            if(c->usage){
                n=strlen(c->usage)+1u;
                memcpy(w,c->usage,n);
                app[i].usage=w;
                w+=n;
            }
        }
        ssh.app=app;ssh.app_count=total;ssh.board_first=config->command_count;
    }
    const int lent=os_owner_lend(owner,OS_PRIORITY_SSH);
    ssh.request=*config;ssh.waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&ssh.requested,1,memory_order_release);
    xTaskNotifyGive(owner);
    while(!answered())
        if(os_application_wait_unless(now_us()+1000000u,answered)==SUNSTONE_DEADLINE_ERROR){
            os_owner_lend_end(lent);ss_fail(0x75a);
        }
    os_owner_lend_end(lent);
    if(ssh.answer==1)board_start();
    return ssh.answer;
}

/* --- the application's side of its commands' runs -------------------------------------------------------------------- */
static int serving(void){return answered()&&ssh.answer==1;}
static int stopped(void){return atomic_load_explicit(&ssh.stop,memory_order_acquire)==2;}
/* The stop commands (apps/os/ssh-info.c) need only a serving SSH service. */
int os_ssh_restart_allowed(void)
{
    if(!serving()||atomic_load(&ssh.stop))return 0;
    return 1;
}
void os_ssh_restart_reply(unsigned target){ssh.restart_target=target;ssh.restart_reply=true;}
int ss_ssh_finish_requested(void)
{return atomic_load_explicit(&ssh.finish_requested,memory_order_acquire)!=0;}
int ss_ssh_stop(void)
{
    unsigned idle=0;
    if(!owner||!serving()||!atomic_compare_exchange_strong(&ssh.stop,&idle,3u))return 0;
    const int lent=os_owner_lend(owner,OS_PRIORITY_SSH);
    ssh.stop_waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&ssh.stop,1,memory_order_release);
    xTaskNotifyGive(owner);
    while(!stopped())
        if(os_application_wait_unless(now_us()+1000000u,stopped)==SUNSTONE_DEADLINE_ERROR){
            os_owner_lend_end(lent);ss_fail(0x75d);
        }
    os_owner_lend_end(lent);
    return ssh.stop_answer;
}
static int accept_ready(void *ctx)
{
    struct acceptor *a=ctx;
    taskENTER_CRITICAL();
    bool ready=a->bound||(!a->reserved&&pending_for(a))||atomic_load_explicit(&ssh.stop,memory_order_acquire);
    taskEXIT_CRITICAL();
    return ready;
}

static struct ss_ssh_run *accept_run(bool board,void *memory,uint32_t input_bytes,uint32_t output_bytes,
                                     uint64_t until_us,unsigned *command,int *argc,const char *const **argv)
{
    if(!serving()||!(board?ssh.app_count>ssh.board_first:ssh.board_first)||!memory||((uintptr_t)memory&63u)||
       !input_bytes||!output_bytes||!command||!argc||!argv)
        return NULL;
    struct acceptor self={.task=xTaskGetCurrentTaskHandle(),.until=until_us,
                          .input_bytes=input_bytes,.output_bytes=output_bytes,.board=board};
    taskENTER_CRITICAL();
    self.next=ssh.acceptors;ssh.acceptors=&self;
    struct ss_ssh_run *r=NULL;
    for(;;){
        if(atomic_load_explicit(&ssh.stop,memory_order_acquire))break;
        if(self.bound){
            r=self.reserved;
            break;
        }
        if(!self.reserved&&(r=pending_for(&self))){
            pending_unlink(r);
            break;
        }
        if(now_us()>=until_us)break;
        taskEXIT_CRITICAL();
        int result=os_application_wait_ready(until_us,accept_ready,&self);
        taskENTER_CRITICAL();
        if(result==SUNSTONE_DEADLINE_ERROR&&!self.bound)break;
    }
    if(self.reserved)self.reserved->offer=NULL;
    for(struct acceptor **p=&ssh.acceptors;*p;p=&(*p)->next)if(*p==&self){*p=self.next;break;}
    if(r&&(!r->input||!r->output)){
        struct ss_shared *sh=memory;
        uint8_t *input=(uint8_t *)memory+128u,*output=input+input_bytes;
        memset(sh,0,sizeof *sh);
        ss_kernel_init(&r->kernel,sh,output,output_bytes,input,input_bytes);
        ss_sock_attach(&r->app,sh,output,input,wake_service,NULL);
    }
    if(r)r->accepted=true;
    taskEXIT_CRITICAL();
    if(!r)return NULL;
    *command=r->command;*argc=r->argc;*argv=(const char *const *)r->argv;
    xTaskNotifyGive(owner);
    return r;
}
struct ss_ssh_run *ss_ssh_accept(void *memory,uint32_t input_bytes,uint32_t output_bytes,uint64_t until_us,
                                 unsigned *command,int *argc,const char *const **argv)
{return accept_run(false,memory,input_bytes,output_bytes,until_us,command,argc,argv);}

/* The board's settings worker: one run at a time, in a task of the OS, whatever the application is. Its rings are small:
 * the commands write lines and read a line or a secret. */
#define SETTINGS_RING_BYTES 4096u
/* The deepest chain, board_task to the Bluetooth pairing command to snprintf's _svfprintf_r, takes about 3.5 to 5 KiB by
 * the frames clang -fstack-usage reports; a preemption saves about 800 bytes of registers on the task's stack. 16 KiB is
 * the stack these commands ran on in the ssh-shell application's relay task, and leaves the C library's and FreeRTOS's
 * frames that the measurement does not count, and a compiler's different inlining. */
#define SETTINGS_STACK_WORDS (16u * 1024u / sizeof(StackType_t))
static _Alignas(64) uint8_t board_memory[SS_SSH_RUN_BYTES(SETTINGS_RING_BYTES,SETTINGS_RING_BYTES)];
static StaticTask_t board_tcb;
/* Takes one run of a board command, runs it and ends it; false when none came before until_us or the service stops. */
static bool board_once(uint64_t until_us)
{
    unsigned command;int argc;const char *const *argv;
    struct ss_ssh_run *r=accept_run(true,board_memory,SETTINGS_RING_BYTES,SETTINGS_RING_BYTES,until_us,&command,&argc,&argv);
    if(!r)return false;
    int status=ss_ssh_board_setting(r,argc,argv,UINT64_MAX);
    if(status==2){
        /* Arguments the command does not take: the usage line, as the shell answers `NAME -h`. */
        const struct ss_ssh_command *c=&os_ssh_board_commands[command-ssh.board_first];
        char line[160];
        const size_t name=strlen(c->name),usage=c->usage?strlen(c->usage):0;
        if(name+usage+9<=sizeof line){
            char *p=memcpy(line,"usage: ",7);p+=7;
            memcpy(p,c->name,name);p+=name;
            *p++=' ';
            memcpy(p,c->usage?c->usage:"",usage);p+=usage;
            *p++='\n';
            (void)ss_ssh_write(r,line,(size_t)(p-line));
        }
    }
    ss_ssh_exit(r,status);
    return true;
}
static void board_task(void *unused)
{
    (void)unused;
    while(board_once(UINT64_MAX)){}
    for(;;)vTaskSuspend(NULL);
}
static void board_start(void)
{
    if(!board_count())return;
    /* An elastic task like os-ssh: its affinity follows the pool when the NPU takes core 1 (apps/os/services.c). */
    TaskHandle_t t=os_guarded_task_create_affinity(board_task,"ssh-settings",SETTINGS_STACK_WORDS,NULL,SSH_PRIORITY,&board_tcb,
                                                   os_elastic_affinity());
    if(!t)ss_fail(0x761);
    os_elastic_track(t);
}

static bool gone(const struct ss_ssh_run *r)
{
    return atomic_load_explicit(&r->done,memory_order_acquire)||
           (atomic_load_explicit(&r->state,memory_order_acquire)&SS_SSH_GONE)||
           (r->output&&ssh_pipe_broken(r->output));
}

size_t ss_ssh_read(struct ss_ssh_run *r,void *data,size_t n)
{
    if(!r||!n||gone(r))return 0;
    return r->input?ssh_pipe_read(r->input,data,n):ss_sock_recv(&r->app,data,n);
}

bool ss_ssh_terminal(const struct ss_ssh_run *r)
{
    return r&&r->terminal&&!r->input&&!r->output;
}

size_t ss_ssh_write(struct ss_ssh_run *r,const void *data,size_t n)
{
    if(!r||!n||gone(r)||atomic_load_explicit(&r->exited,memory_order_relaxed))return 0;
    return r->output?ssh_pipe_write(r->output,data,n):ss_sock_send(&r->app,data,n);
}

unsigned ss_ssh_state(const struct ss_ssh_run *r)
{
    if(!r)return SS_SSH_GONE;
    unsigned st=atomic_load_explicit(&r->state,memory_order_acquire);
    const uint32_t status=r->app.sh?ss_sock_status(&r->app):0;
    if((status&SS_ST_ERROR)||(!(st&SS_SSH_INTERRUPTED)&&r->output&&ssh_pipe_broken(r->output)))st|=SS_SSH_GONE;
    if(r->input?ssh_pipe_eof(r->input):
       ((status&SS_ST_EOF)&&atomic_load_explicit(&r->app.sh->rx_prod,memory_order_acquire)==r->app.rx_cons))
        st|=SS_SSH_INPUT_ENDED;
    return st;
}

struct run_wait { struct ss_ssh_run *run; unsigned what; };
static int run_ready(void *ctx)
{
    const struct run_wait *w=ctx;
    struct ss_ssh_run *r=w->run;
    if(ss_ssh_state(r)&(SS_SSH_INTERRUPTED|SS_SSH_GONE))return 1;
    unsigned sock=0;
    bool ready=false;
    if(w->what&SS_SSH_INPUT){
        if(r->input)ready=!ssh_pipe_arm(r->input,false);else sock|=SS_WAIT_RX;
    }
    if(w->what&SS_SSH_ROOM){
        if(r->output)ready|=!ssh_pipe_arm(r->output,true);else sock|=SS_WAIT_TX;
    }
    if(sock)ready|=!ss_sock_wait_prepare(&r->app,sock);
    return ready;
}

/* Synchronize waiter removal with outstanding wakes before the task can retire.
 * Pipe slots stay installed across watch iterations and belong only to active waits. */
static void set_waiter(struct ss_ssh_run *r,TaskHandle_t task,bool pipes)
{
    taskENTER_CRITICAL();
    atomic_store_explicit(&r->waiter,task,memory_order_release);
    if(pipes&&r->input){
        struct pipe_waiter *w=ssh_pipe_wake_ctx(r->input,false);
        w->task=task;
    }
    if(pipes&&r->output){
        struct pipe_waiter *w=ssh_pipe_wake_ctx(r->output,true);
        w->task=task;
    }
    taskEXIT_CRITICAL();
}

void os_ssh_watch(struct ss_ssh_run *r,int on){set_waiter(r,on?xTaskGetCurrentTaskHandle():NULL,false);}

int ss_ssh_wait(struct ss_ssh_run *r,unsigned what,uint64_t until_us)
{
    if(!r||!(what&(SS_SSH_INPUT|SS_SSH_ROOM)))return 0;
    set_waiter(r,xTaskGetCurrentTaskHandle(),true);
    struct run_wait w={r,what};
    int ready;
    while(!(ready=run_ready(&w))&&now_us()<until_us&&
          os_application_wait_ready(until_us,run_ready,&w)!=SUNSTONE_DEADLINE_ERROR){}
    if(r->input)ssh_pipe_disarm(r->input,false);
    if(r->output)ssh_pipe_disarm(r->output,true);
    if(r->app.sh)ss_sock_wait_done(&r->app);
    set_waiter(r,NULL,true);
    return ready;
}
static int run_done(void *ctx){return atomic_load_explicit(&((struct ss_ssh_run *)ctx)->done,memory_order_acquire)!=0;}
void ss_ssh_exit(struct ss_ssh_run *r,int status)
{
    if(!r)return;
    set_waiter(r,xTaskGetCurrentTaskHandle(),false);
    r->status=status&255;
    if(r->app.sh)ss_sock_shutdown(&r->app);
    const int lent=os_owner_lend(owner,OS_PRIORITY_SSH);
    atomic_store_explicit(&r->exited,1,memory_order_release);
    xTaskNotifyGive(owner);
    /* The service ends the run within its next passes, or the channel's end does; only a failed wait stops this one,
     * and the run then stays the service's. UINT64_MAX: no deadline of the caller's own. */
    const uint64_t until=UINT64_MAX;
    while(!run_done(r)){
        if(os_application_wait_ready(until,run_done,r)==SUNSTONE_DEADLINE_ERROR){
            set_waiter(r,NULL,false);
            os_owner_lend_end(lent);
            return;
        }
    }
    os_owner_lend_end(lent);
    set_waiter(r,NULL,false);
    /* The last access: the service frees the run once it sees this. */
    atomic_store_explicit(&r->released,1,memory_order_release);
    xTaskNotifyGive(owner);
}
