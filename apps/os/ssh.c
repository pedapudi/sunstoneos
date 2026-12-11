/* The SSH service (include/sunstone_ssh.h, docs/designs/ssh.md). One task on the service cores runs the OS-free engine
 * (network/ssh) for every connection. The radio owner performs its socket calls on the network task
 * (include/sunstone_net.h struct sunstone_net_call); the task moves bytes on the sockets' rings itself and sleeps until
 * the network task, the radio owner or the application wakes it, or until the engine's next deadline. */
#include "os.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "sunstone_ssh.h"
#include "sunstone_net.h"
#include "sunstone_net_memory.h"
#include "sunstone_deadline.h"
#include "a733_smp_placement.h"
#include "sockring.h"
#ifdef SUNSTONE_SSH_PROFILE
#include "a733_counter_time.h"
#include "boot.h"
#endif
#include "ssh.h"
#include <sunstone_stack_callbacks.h>
#include "ssh_drbg.h"
#include "monocypher.h"
#ifdef SSH_FILES
#include "ssh_files.h"
#include "sunstone_storage.h"
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

uint64_t a733_smp_counter(void);

/* The service runs below the radio owner (priority 4, apps/board/main.c), so the network task's passes come first. */
#define SSH_PRIORITY 3u
/* The generator is reseeded from the TRNG at each accepted connection, so a key exchange's secrets come from bytes the
 * TRNG produced after the previous connection's. */
#define SSH_SEED_BYTES 32u
/* The announce's period (struct ss_ssh announce): a host that starts listening finds the board within a second. */
#define SSH_ANNOUNCE_US 1000000u
/* The announce socket's rings: one datagram and its record header fit many times over. */
#define SSH_ANNOUNCE_RING 4096u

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
#ifdef SSH_FILES
    struct fwr_volume *volume;      /* mounted while the service serves files */
    struct ss_fs *fs;
    struct ssh_files files;
#endif

    uint8_t *keys;
    size_t keys_bytes;
    struct ssh_drbg drbg;
    uint8_t seed[SSH_SEED_BYTES];
    uint8_t host_seed[32];
    struct sunstone_net_call entropy, listen, accept, refuse, udp;
    bool entropy_busy, accept_busy;
    struct ss_sock listener;
    struct ss_sock announcer;       /* attached once the UDP call is done */
    bool announcing;
    uint64_t announce_at;
    uint8_t announce[SS_SSH_ANNOUNCE_BYTES];
    struct ssh_server *server;
    struct conn *conns;
    struct app_command *app;            /* the application's commands, copied by ss_ssh_serve */
    size_t app_count;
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

/* --- application commands (include/sunstone_ssh.h struct ss_ssh_command) ----------------------------------------------
 * A run's bookkeeping and its words live in the C heap, which EL0 may write (docs/memory-protection.md), so the
 * application's calls reach them; its shared page and rings live in the memory the accepting task gives, which EL1 maps
 * at the same address. The service treats the application's indices as untrusted (ss_kernel_read). Lifetime: the
 * service makes the run at the command's first step and queues it; a task takes it with ss_ssh_accept; after
 * ss_ssh_exit the service sends the remaining output and the status, sets done, and the application, woken, sets
 * released; the service then frees it. A channel that ends first sets the run gone and done, or frees it at once if
 * no task has taken it. */
struct ss_ssh_run {
    struct ss_ssh_run *next_pending;    /* the queue for ss_ssh_accept, under the critical section */
    struct ss_ssh_run *next_run;        /* the service's runs */
    unsigned command;
    int argc;
    char **argv;                        /* argc + 1 pointers, then the words */
    size_t argv_bytes;
    bool accepted;                      /* under the critical section; the rings are attached with it */
    struct ss_kernel kernel;            /* the service's side */
    struct ss_sock app;                 /* the application's side */
    _Atomic(TaskHandle_t) waiter;       /* the application's task in ss_ssh_wait or ss_ssh_exit */
    _Atomic unsigned state;             /* SS_SSH_INTERRUPTED, SS_SSH_GONE */
    int status;
    _Atomic unsigned exited, done, released;
};
_Static_assert(sizeof(struct ss_shared)<=128u,"SS_SSH_RUN_BYTES counts a 128-byte shared page");
struct app_command { char *name, *help; };
struct acceptor { struct acceptor *next; TaskHandle_t task; };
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
static int authorized_keys(void *ctx,const uint8_t **data,size_t *bytes)
{
    (void)ctx;
#ifdef SSH_FILES
    if(ssh.request.card_identity)return ssh_files_login_keys(&ssh.files,data,bytes);
#endif
    *data=ssh.keys;*bytes=ssh.keys_bytes;
    return 1;
}

static const struct ssh_env os_ssh_environment = {
    .alloc = zalloc, .release = release, .entropy = entropy, .authorized_keys = authorized_keys,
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

static bool accept_ready(void)
{
    return !ssh.accept_busy &&
        (!atomic_load_explicit(&ssh.refuse.state,memory_order_relaxed)||done(&ssh.refuse));
}

static void ask_entropy(void)
{
    ssh.entropy=(struct sunstone_net_call){.entropy=ssh.seed,.entropy_bytes=sizeof ssh.seed};
    post(&ssh.entropy,SUNSTONE_NET_CALL_ENTROPY);
    ssh.entropy_busy=true;
}
/* The radio's receive statistics and the counter: neither secret nor assessed, carried as the nonce and the
 * additional input so that two seeds with the same TRNG bytes still differ. */
static void statistics(uint8_t out[24])
{
    const uint64_t t=a733_smp_counter();
    memcpy(out,&ssh.entropy.rx_frames,8);memcpy(out+8,&ssh.entropy.rx_rssi_sum,8);memcpy(out+16,&t,8);
}

static void kernel_call(void *ctx){sunstone_net_call_notify(ctx);}

/* The application's side wakes the service through its rings' kernel call (network/sockring.h rule 3). */
static void wake_service(void *ctx){(void)ctx;xTaskNotifyGive(owner);}
static void wake_waiter(struct ss_ssh_run *r)
{
    TaskHandle_t t=atomic_load_explicit(&r->waiter,memory_order_acquire);
    if(t)os_application_wake_task(t);
}
static void run_free(struct ss_ssh_run *r)
{
    for(struct ss_ssh_run **p=&ssh.runs;*p;p=&(*p)->next_run)if(*p==r){*p=r->next_run;break;}
    free(r->argv);free(r);
}
/* The channel is gone or the application broke the ring protocol: reads and writes end, and a task in ss_ssh_exit or
 * ss_ssh_wait returns. */
static void run_gone(struct ss_ssh_run *r)
{
    r->kernel.status|=SS_ST_ERROR;(void)ss_kernel_publish(&r->kernel);
    atomic_fetch_or_explicit(&r->state,SS_SSH_GONE,memory_order_release);
    atomic_store_explicit(&r->done,1,memory_order_release);
    wake_waiter(r);
}
static struct ss_ssh_run *run_new(struct ssh_cmd *cmd)
{
    const int argc=ssh_cmd_argc(cmd);
    size_t words=0;
    for(int i=0;i<argc;++i)words+=strlen(ssh_cmd_arg(cmd,i))+1u;
    struct ss_ssh_run *r=malloc(sizeof *r);
    const size_t bytes=((size_t)argc+1u)*sizeof(char *)+words;
    char **argv=malloc(bytes);
    if(!r||!argv){free(r);free(argv);return NULL;}
    memset(r,0,sizeof *r);
    char *w=(char *)(argv+argc+1);
    for(int i=0;i<argc;++i){const size_t n=strlen(ssh_cmd_arg(cmd,i))+1u;memcpy(w,ssh_cmd_arg(cmd,i),n);argv[i]=w;w+=n;}
    argv[argc]=NULL;
    *r=(struct ss_ssh_run){.command=(unsigned)(uintptr_t)ssh_cmd_ctx(cmd),.argc=argc,.argv=argv,.argv_bytes=bytes,
        .next_run=ssh.runs};
    ssh.runs=r;
    taskENTER_CRITICAL();
    if(ssh.pending_tail)ssh.pending_tail->next_pending=r;else ssh.pending=r;
    ssh.pending_tail=r;
    for(struct acceptor *a=ssh.acceptors;a;a=a->next)os_application_wake_task(a->task);
    taskEXIT_CRITICAL();
    return r;
}
/* An application command's step: input from the channel into the input ring, output from the output ring into the
 * channel, the interrupt and the end. */
static int app_step(struct ssh_cmd *cmd)
{
    uint64_t *state=ssh_cmd_state(cmd);
    struct ss_ssh_run *r=(struct ss_ssh_run *)(uintptr_t)state[0];
    if(!r){
        if(!(r=run_new(cmd))){(void)ssh_cmd_write_err(cmd,"out of memory\n",14);return 1;}
        state[0]=(uintptr_t)r;
        return SSH_CMD_MORE;
    }
    taskENTER_CRITICAL();
    const bool accepted=r->accepted;
    taskEXIT_CRITICAL();
    if(!accepted)return SSH_CMD_MORE;
    if(atomic_load_explicit(&r->done,memory_order_acquire))return SSH_CMD_MORE; /* gone: stop comes next */
    const unsigned exited=atomic_load_explicit(&r->exited,memory_order_acquire);
    struct ss_kernel *k=&r->kernel;
    if(!ss_kernel_read(k)){run_gone(r);state[0]=0;return 1;}
    for(size_t room,have;(room=k->rx_size-(size_t)(k->rx_prod-k->rx_seen))&&(have=ssh_cmd_readable(cmd));){
        const size_t at=(size_t)(k->rx_prod%k->rx_size),wrap=k->rx_size-at;
        size_t n=room<have?room:have;if(n>wrap)n=wrap;
        k->rx_prod+=ssh_cmd_read(cmd,k->rx+at,n);
    }
    if(ssh_cmd_input_ended(cmd))k->status|=SS_ST_EOF;
    for(size_t have;(have=(size_t)(k->tx_seen-k->tx_cons));){
        const size_t at=(size_t)(k->tx_cons%k->tx_size),wrap=k->tx_size-at;
        const size_t taken=ssh_cmd_write(cmd,k->tx+at,have<wrap?have:wrap);
        if(!taken)break;
        k->tx_cons+=taken;
    }
    bool wake=false;
    if(ssh_cmd_interrupted(cmd)&&!(atomic_load_explicit(&r->state,memory_order_relaxed)&SS_SSH_INTERRUPTED)){
        atomic_fetch_or_explicit(&r->state,SS_SSH_INTERRUPTED,memory_order_release);wake=true;}
    const bool end=exited&&k->tx_cons==k->tx_seen;
    if(ss_kernel_publish(k))wake=true;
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
    if(!(taken=r->accepted)){
        struct ss_ssh_run **p=&ssh.pending,*prev=NULL;
        for(;*p&&*p!=r;prev=*p,p=&(*p)->next_pending){}
        if(*p){*p=r->next_pending;if(ssh.pending_tail==r)ssh.pending_tail=prev;}
    }
    taskEXIT_CRITICAL();
    if(taken)run_gone(r);else run_free(r);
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
    return accepted&&!atomic_load_explicit(&r->done,memory_order_acquire);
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
    {"stats","where the previous connection's time went",stats_cmd,NULL,NULL},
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
    memset(input,0,sizeof input);memset(ssh.seed,0,sizeof ssh.seed);
    return true;
}
static void reseed(void)
{
    uint8_t add[24];statistics(add);
    ssh_drbg_reseed(&ssh.drbg,ssh.seed,sizeof ssh.seed,add,sizeof add);
    memset(ssh.seed,0,sizeof ssh.seed);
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
        if(k)release(NULL,k,sizeof *k);
        /* Keep the socket's close request until the network task takes it. */
        ssh.refuse=(struct sunstone_net_call){.sock=s};
        post(&ssh.refuse,SUNSTONE_NET_CALL_CLOSE);
        return;
    }
    k->ssh=c;k->sock=s;
    ss_sock_attach(&k->ring,ssh.accept.shared,ssh.accept.tx,ssh.accept.rx,SS_STACK_BIND(ss_sock.kernel_call, kernel_call),s);
    k->next=ssh.conns;ssh.conns=k;
    if(!ssh.entropy_busy)ask_entropy();
}

/* While no connection is open, one announce datagram each SSH_ANNOUNCE_US. Returns the next announce's time. */
static uint64_t announce(void)
{
    if(!ssh.request.announce)return UINT64_MAX;
    if(!ssh.announcing){
        if(!done(&ssh.udp)||ssh.udp.result!=1)return UINT64_MAX;
        ss_sock_attach(&ssh.announcer,ssh.udp.shared,ssh.udp.tx,ssh.udp.rx,SS_STACK_BIND(ss_sock.kernel_call, kernel_call),ssh.udp.sock);
        const size_t magic=sizeof(SS_SSH_ANNOUNCE_MAGIC)-1u;
        const uint16_t port=ssh.listen.port;
        memcpy(ssh.announce,SS_SSH_ANNOUNCE_MAGIC,magic);memcpy(ssh.announce+magic,&ssh.udp.run,8);
        ssh.announce[magic+8]=(uint8_t)port;ssh.announce[magic+9]=(uint8_t)(port>>8);
        ssh_server_host_key(ssh.server,ssh.announce+magic+10);
        ssh.announcing=true;
    }
    if(ssh.conns)return UINT64_MAX;
    const uint64_t t=now_us();
    if(t<ssh.announce_at)return ssh.announce_at;
    /* Whatever the ring holds was sent or dropped by the next pass; the datagram is repeated each period anyway. */
    const uint8_t *p1,*p2;size_t n1,n2;
    if(ss_sock_rx_peek(&ssh.announcer,&p1,&n1,&p2,&n2))ss_sock_rx_consume(&ssh.announcer,n1+n2);
    (void)ss_sock_sendto(&ssh.announcer,0xffffffffu,ssh.request.announce,ssh.announce,sizeof ssh.announce);
    ssh.announce_at=t+SSH_ANNOUNCE_US;
    return ssh.announce_at;
}

/* The engine's environment; the file adapter keeps a pointer to it. */

#ifdef SSH_FILES
/* The answer of a files step that failed (include/sunstone_ssh.h ss_ssh_serve). */
static int files_failed(unsigned step,int status){return -(int)(step<<8|((unsigned)-status&0xffu));}
/* Mounts the card's FAT32 partition for SFTP and the file commands (struct ss_ssh files): the flush buffers, registered with the
 * SD owner so that it writes from them without a copy, then the volume's own memory, sized from its boot sector. Every card
 * request goes to the SD owner task (apps/os/sd_owner.c), the card's one writer, and this task sleeps until it is done. */
static int files_mount(void)
{
    const unsigned files=ssh.request.files;
    const size_t each=ssh.request.file_buffer_bytes;
    uint8_t *pool=sunstone_net_memory((size_t)files*each);
    uint8_t *sector=zalloc(NULL,FWR_SECTOR);
    if(!pool||!sector)return files_failed(1,0);
    if(!ss_storage_region(pool,(size_t)files*each))return files_failed(2,0);
    struct fwr_device device;
    if(!ss_storage_device(&device))return files_failed(3,0);
    uint64_t base,sectors;size_t cluster_bytes,bitmap_bytes;
    int r=fwr_probe(&device,sector,&base,&sectors,&cluster_bytes,&bitmap_bytes);
    release(NULL,sector,FWR_SECTOR);
    if(r)return files_failed(4,r);
    const struct fwr_config c={.device=device,.base=base,.sectors=sectors,.cluster_buffer=zalloc(NULL,cluster_bytes),
        .cluster_buffer_bytes=cluster_bytes,.fat_window=zalloc(NULL,2u*FWR_FAT_WINDOW_SECTORS*FWR_SECTOR),
        .recovery_bitmap=zalloc(NULL,bitmap_bytes),.recovery_bitmap_bytes=bitmap_bytes};
    ssh.volume=zalloc(NULL,sizeof *ssh.volume);
    ssh.fs=zalloc(NULL,sizeof *ssh.fs);
    if(!c.cluster_buffer||!c.fat_window||!c.recovery_bitmap||!ssh.volume||!ssh.fs)return files_failed(1,0);
    SS_STACK_TARGET(fwr_config.now, 0);
    if((r=fwr_mount(ssh.volume,&c))){ssh.fs=NULL;return files_failed(5,r);}
    if((r=ss_fs_init_files(ssh.fs,ssh.volume,pool,each,files))){ssh.fs=NULL;return files_failed(6,FWR_INVALID);}
    ssh_files_init(&ssh.files,ssh.fs,&os_ssh_environment);
    return 1;
}
#else
static int files_mount(void){return 0;}
#endif

/* ss_ssh_stop: ends every connection, whose channels close their files and remove unfinished replacements, unmounts the
 * volume, answers, and serves no more. A socket whose close the network does not perform (its serve stage has ended) keeps
 * its connection's record. */
static void stop_service(void)
{
    for(struct conn *k=ssh.conns;k;k=k->next){
        if(k->ssh){ssh_conn_free(k->ssh);k->ssh=NULL;}
        if(!k->closing){
            ss_sock_shutdown(&k->ring);
            k->close=(struct sunstone_net_call){.sock=k->sock};post(&k->close,SUNSTONE_NET_CALL_CLOSE);
            k->closing=true;
        }
    }
    runs_sweep();
    ssh_server_destroy(ssh.server);ssh.server=NULL;
    crypto_wipe(ssh.host_seed,sizeof ssh.host_seed);
    release(NULL,ssh.keys,ssh.keys_bytes);ssh.keys=NULL;
    int clean=1;
#ifdef SSH_FILES
    ssh_files_forget_keys(&ssh.files);
    if(ssh.fs){clean=fwr_unmount(ssh.volume)==FWR_OK;ssh.fs=NULL;}
#endif
    ssh.stop_answer=clean;
    atomic_store_explicit(&ssh.stop,2,memory_order_release);
    os_application_wake_task(ssh.stop_waiter);
    for(;;)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
}

/* The service's waits before it serves: each wake also looks for ss_ssh_stop, so that a service that never served answers it. */
static void sleep_or_stop(void)
{
    if(atomic_load_explicit(&ssh.stop,memory_order_acquire)==1)stop_service();
    (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
}
static void park(void){for(;;)sleep_or_stop();}

static void task(void *unused)
{
    (void)unused;
    /* The application's call (ss_ssh_serve). */
    while(atomic_load_explicit(&ssh.requested,memory_order_acquire)!=1)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    ssh.keys_bytes=ssh.request.authorized_keys_bytes;
    ssh.keys=ssh.keys_bytes?zalloc(NULL,ssh.keys_bytes):NULL;
    ssh.answer=ssh.keys||!ssh.keys_bytes;
    if(ssh.keys)memcpy(ssh.keys,ssh.request.authorized_keys,ssh.keys_bytes);
    if(ssh.answer&&ssh.request.files)ssh.answer=files_mount();
#ifdef SSH_FILES
    if(ssh.answer==1&&ssh.request.card_identity){
        int r=ssh_files_identity(&ssh.files,ssh.host_seed);
        if(r<0){
            (void)fwr_unmount(ssh.volume);
            ssh.fs=NULL;
            ssh.answer=files_failed(7,r);
        }
    }
#endif
    atomic_store_explicit(&ssh.requested,2,memory_order_release);
    os_application_wake_task(ssh.waiter);
    if(ssh.answer!=1)park();

    /* The generator's first seed, then the server and its host key, then the listener. */
    ask_entropy();
    while(!done(&ssh.entropy))sleep_or_stop();
    ssh.entropy_busy=false;
    if(ssh.entropy.result!=1||!seed_first()){crypto_wipe(ssh.host_seed,sizeof ssh.host_seed);park();}
    /* The engine's table: the application's commands first, so a name there replaces any other, then the service's. */
    const size_t count=ssh.app_count+SSH_COMMAND_COUNT;
    ssh.table=count?zalloc(NULL,count*sizeof *ssh.table):NULL;
    if(count&&!ssh.table){crypto_wipe(ssh.host_seed,sizeof ssh.host_seed);park();}
    for(size_t i=0;i<ssh.app_count;++i)
        ssh.table[i]=(struct ssh_command){ssh.app[i].name,ssh.app[i].help,
            SS_STACK_BIND(ssh_command.step, app_step), (void *)(uintptr_t)i, SS_STACK_BIND(ssh_command.stop, app_stop)};
    for(size_t i=0;i<SSH_COMMAND_COUNT;++i)ssh.table[ssh.app_count+i]=SSH_COMMANDS[i];
    struct ssh_config config={.commands=ssh.table,.command_count=count,.packet_bytes=ssh.request.packet_bytes,
        .channel_window=ssh.request.tcp_buffer_bytes,.out_bytes=ssh.request.tcp_buffer_bytes,
        .host_seed=ssh.request.card_identity?ssh.host_seed:NULL};
#ifdef SSH_FILES
    if(ssh.fs)config.fs=&ssh.files.fs;
#else
    SS_STACK_TARGET(ssh_fs.open, 0);
    SS_STACK_TARGET(ssh_fs.read, 0);
    SS_STACK_TARGET(ssh_fs.write, 0);
    SS_STACK_TARGET(ssh_fs.close, 0);
    SS_STACK_TARGET(ssh_fs.stat, 0);
    SS_STACK_TARGET(ssh_fs.fstat, 0);
    SS_STACK_TARGET(ssh_fs.opendir, 0);
    SS_STACK_TARGET(ssh_fs.readdir, 0);
    SS_STACK_TARGET(ssh_fs.closedir, 0);
    SS_STACK_TARGET(ssh_fs.remove, 0);
    SS_STACK_TARGET(ssh_fs.mkdir, 0);
    SS_STACK_TARGET(ssh_fs.rmdir, 0);
    SS_STACK_TARGET(ssh_fs.rename, 0);
    SS_STACK_TARGET(ssh_fs.path, 0);
#endif
    SS_STACK_TABLE(ssh_env.alloc, os_ssh_environment, alloc);
    SS_STACK_TABLE(ssh_env.release, os_ssh_environment, release);
    SS_STACK_TABLE(ssh_env.entropy, os_ssh_environment, entropy);
    SS_STACK_TABLE(ssh_env.authorized_keys, os_ssh_environment, authorized_keys);
    SS_STACK_TABLE(ssh_env.log, os_ssh_environment, log);
#ifdef SUNSTONE_SSH_PROFILE
    SS_STACK_ARRAY(ssh_command.step, commands, step);
#endif
    ssh.server=ssh_server_create(&os_ssh_environment,&config);
    crypto_wipe(ssh.host_seed,sizeof ssh.host_seed);
    ssh.listen=(struct sunstone_net_call){.port=ssh.request.port?ssh.request.port:22u,
        .backlog=ssh.request.pending_opens,.ring_bytes=ssh.request.tcp_buffer_bytes};
    if(ssh.server)post(&ssh.listen,SUNSTONE_NET_CALL_LISTEN);
    if(!ssh.server)park();
    while(!done(&ssh.listen))sleep_or_stop();
    if(ssh.listen.result!=1)park();
    ss_sock_attach(&ssh.listener,ssh.listen.shared,ssh.listen.tx,ssh.listen.rx,SS_STACK_BIND(ss_sock.kernel_call, kernel_call),ssh.listen.sock);
    if(ssh.request.announce){
        ssh.udp=(struct sunstone_net_call){.ring_bytes=SSH_ANNOUNCE_RING};
        post(&ssh.udp,SUNSTONE_NET_CALL_UDP);
    }

    for(;;){
        if(atomic_load_explicit(&ssh.stop,memory_order_acquire)==1)stop_service();
        runs_sweep();
        if(ssh.entropy_busy&&done(&ssh.entropy)){ssh.entropy_busy=false;if(ssh.entropy.result==1)reseed();}
        if(ssh.accept_busy&&done(&ssh.accept)){
            ssh.accept_busy=false;
            if(ssh.accept.result==1){ss_sock_rx_consume(&ssh.listener,1);accept_one();}
        }
        const uint8_t *p1,*p2;size_t n1,n2;
        if(accept_ready()&&ss_sock_rx_peek(&ssh.listener,&p1,&n1,&p2,&n2)){
            ssh.accept=(struct sunstone_net_call){.sock=ssh.listen.sock};
            post(&ssh.accept,SUNSTONE_NET_CALL_ACCEPT);ssh.accept_busy=true;
        }
        uint64_t next=announce();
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
            pk=&k->next;
        }
        if(accept_ready()&&!ss_sock_wait_prepare(&ssh.listener,SS_WAIT_RX))again=true;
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

int os_ssh_task_privileged(void (*entry)(void *),void *context){return !context&&entry==task;}
int os_ssh_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
int os_ssh_start(void)
{
    if(!os_session_admitted())return 0;
    owner=os_guarded_task_create_affinity(task,"os-ssh",48u * 1024u / sizeof(StackType_t),NULL,SSH_PRIORITY, &owner_tcb,A733_SMP_SERVICE_MASK);
    return owner!=NULL;
}

/* --- application call --------------------------------------------------------------------------------------------- */
static int answered(void){return atomic_load_explicit(&ssh.requested,memory_order_acquire)==2;}
int ss_ssh_serve(const struct ss_ssh *config)
{
    unsigned idle=0;
#ifdef SSH_FILES
    const unsigned file_limit=SS_FS_MAX_FILES;
#else
    const unsigned file_limit=0;
#endif
    if(!owner||!ss_grant()||!config||!config->pending_opens||!config->tcp_buffer_bytes||
       (config->packet_bytes&&config->packet_bytes<SSH_MIN_PACKET_BYTES)||
       (config->card_identity&&(!config->files||config->authorized_keys_bytes))||
       (config->authorized_keys_bytes&&!config->authorized_keys)||
       (config->command_count&&!config->commands)||config->files>file_limit||
       (config->files&&(!config->file_buffer_bytes||config->file_buffer_bytes%512u||
                        config->file_buffer_bytes>SIZE_MAX/config->files))||
       !atomic_compare_exchange_strong(&ssh.requested,&idle,3u))return 0;
    /* The application's commands, copied here, where its memory is mapped: the service's task does not see it. */
    size_t bytes=config->command_count*sizeof(struct app_command);
    for(size_t i=0;i<config->command_count;++i){
        const struct ss_ssh_command *c=&config->commands[i];
        if(!c->name||!*c->name){atomic_store(&ssh.requested,0u);return 0;}
        bytes+=strlen(c->name)+1u+(c->help?strlen(c->help):0u)+1u;
    }
    if(config->command_count){
        struct app_command *app=malloc(bytes);
        if(!app){atomic_store(&ssh.requested,0u);return 0;}
        char *w=(char *)(app+config->command_count);
        for(size_t i=0;i<config->command_count;++i){
            const struct ss_ssh_command *c=&config->commands[i];
            size_t n=strlen(c->name)+1u;memcpy(w,c->name,n);app[i].name=w;w+=n;
            n=c->help?strlen(c->help):0u;memcpy(w,c->help?c->help:"",n);w[n]=0;app[i].help=w;w+=n+1u;
        }
        ssh.app=app;ssh.app_count=config->command_count;
    }
    ssh.request=*config;ssh.waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&ssh.requested,1,memory_order_release);
    xTaskNotifyGive(owner);
    while(!answered())
        if(os_application_wait_unless(now_us()+1000000u,SS_STACK_BIND(app_wait_unless, answered))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x75a);
    return ssh.answer;
}

/* --- the application's side of its commands' runs -------------------------------------------------------------------- */
static int serving(void){return answered()&&ssh.answer==1;}
static int stopped(void){return atomic_load_explicit(&ssh.stop,memory_order_acquire)==2;}
int ss_ssh_stop(void)
{
    unsigned idle=0;
    if(!owner||!serving()||!atomic_compare_exchange_strong(&ssh.stop,&idle,3u))return 0;
    ssh.stop_waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&ssh.stop,1,memory_order_release);
    xTaskNotifyGive(owner);
    while(!stopped())
        if(os_application_wait_unless(now_us()+1000000u,SS_STACK_BIND(app_wait_unless, stopped))==SUNSTONE_DEADLINE_ERROR)ss_fail(0x75d);
    return ssh.stop_answer;
}
static int pending_ready(void *ctx){(void)ctx;return __atomic_load_n(&ssh.pending,__ATOMIC_ACQUIRE)!=NULL;}
struct ss_ssh_run *ss_ssh_accept(void *memory,uint32_t input_bytes,uint32_t output_bytes,uint64_t until_us,
                                 unsigned *command,int *argc,const char *const **argv)
{
    if(!serving()||!ssh.app_count||!memory||((uintptr_t)memory&63u)||!input_bytes||!output_bytes||!command||!argc||!argv)
        return NULL;
    struct acceptor self={NULL,xTaskGetCurrentTaskHandle()};
    taskENTER_CRITICAL();
    self.next=ssh.acceptors;ssh.acceptors=&self;
    taskEXIT_CRITICAL();
    struct ss_ssh_run *r=NULL;
    for(;;){
        taskENTER_CRITICAL();
        if((r=ssh.pending)){
            ssh.pending=r->next_pending;if(!ssh.pending)ssh.pending_tail=NULL;
            struct ss_shared *sh=memory;
            uint8_t *input=(uint8_t *)memory+128u,*output=input+input_bytes;
            memset(sh,0,sizeof *sh);
            ss_kernel_init(&r->kernel,sh,output,output_bytes,input,input_bytes);
            ss_sock_attach(&r->app,sh,output,input,SS_STACK_BIND(ss_sock.kernel_call, wake_service),NULL);
            r->accepted=true;
        }
        taskEXIT_CRITICAL();
        if(r||now_us()>=until_us)break;
        if(os_application_wait_ready(until_us,SS_STACK_BIND(app_wait_ready, pending_ready),NULL)==SUNSTONE_DEADLINE_ERROR)break;
    }
    taskENTER_CRITICAL();
    for(struct acceptor **p=&ssh.acceptors;*p;p=&(*p)->next)if(*p==&self){*p=self.next;break;}
    taskEXIT_CRITICAL();
    if(!r)return NULL;
    *command=r->command;*argc=r->argc;*argv=(const char *const *)r->argv;
    xTaskNotifyGive(owner);
    return r;
}
static bool gone(const struct ss_ssh_run *r)
{return (atomic_load_explicit(&r->state,memory_order_acquire)&SS_SSH_GONE)!=0;}
size_t ss_ssh_read(struct ss_ssh_run *r,void *data,size_t n){return !r||gone(r)?0:ss_sock_recv(&r->app,data,n);}
size_t ss_ssh_write(struct ss_ssh_run *r,const void *data,size_t n)
{return !r||gone(r)||atomic_load_explicit(&r->exited,memory_order_relaxed)?0:ss_sock_send(&r->app,data,n);}
unsigned ss_ssh_state(const struct ss_ssh_run *r)
{
    if(!r)return SS_SSH_GONE;
    unsigned st=atomic_load_explicit(&r->state,memory_order_acquire);
    const uint32_t status=ss_sock_status(&r->app);
    if(status&SS_ST_ERROR)st|=SS_SSH_GONE;
    if((status&SS_ST_EOF)&&atomic_load_explicit(&r->app.sh->rx_prod,memory_order_acquire)==r->app.rx_cons)
        st|=SS_SSH_INPUT_ENDED;
    return st;
}
struct run_wait { struct ss_ssh_run *run; unsigned what; };
static int run_ready(void *ctx)
{
    const struct run_wait *w=ctx;
    if(atomic_load_explicit(&w->run->state,memory_order_acquire)&(SS_SSH_INTERRUPTED|SS_SSH_GONE))return 1;
    return !ss_sock_wait_prepare(&w->run->app,(w->what&SS_SSH_INPUT?SS_WAIT_RX:0u)|(w->what&SS_SSH_ROOM?SS_WAIT_TX:0u));
}
int ss_ssh_wait(struct ss_ssh_run *r,unsigned what,uint64_t until_us)
{
    if(!r||!(what&(SS_SSH_INPUT|SS_SSH_ROOM)))return 0;
    atomic_store_explicit(&r->waiter,xTaskGetCurrentTaskHandle(),memory_order_release);
    struct run_wait w={r,what};
    int ready;
    /* A wake can be stale (given for an earlier wait), so the test, not the wake, ends the wait. */
    while(!(ready=run_ready(&w))&&now_us()<until_us&&
          os_application_wait_ready(until_us,SS_STACK_BIND(app_wait_ready, run_ready),&w)!=SUNSTONE_DEADLINE_ERROR){}
    ss_sock_wait_done(&r->app);
    return ready;
}
static int run_done(void *ctx){return atomic_load_explicit(&((struct ss_ssh_run *)ctx)->done,memory_order_acquire)!=0;}
void ss_ssh_exit(struct ss_ssh_run *r,int status)
{
    if(!r)return;
    atomic_store_explicit(&r->waiter,xTaskGetCurrentTaskHandle(),memory_order_release);
    r->status=status&255;
    ss_sock_shutdown(&r->app);
    atomic_store_explicit(&r->exited,1,memory_order_release);
    xTaskNotifyGive(owner);
    /* The service ends the run within its next passes, or the channel's end does; only the session's end stops the wait,
     * and the run then stays the service's. */
    const uint64_t until=ss_grant()->finish_by_us;
    while(!run_done(r))
        if(now_us()>=until||os_application_wait_ready(until,SS_STACK_BIND(app_wait_ready, run_done),r)==SUNSTONE_DEADLINE_ERROR)return;
    /* The last access: the service frees the run once it sees this. */
    atomic_store_explicit(&r->released,1,memory_order_release);
    xTaskNotifyGive(owner);
}
