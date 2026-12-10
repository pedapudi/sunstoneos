/* The SSH service (include/sunstone_ssh.h, docs/designs/ssh.md). One task on the service cores runs the OS-free engine
 * (network/ssh) for every connection. The radio owner performs its socket calls on the network task
 * (include/sunstone_net.h struct sunstone_net_call); the task moves bytes on the sockets' rings itself and sleeps until
 * the network task, the radio owner or the application wakes it, or until the engine's next deadline. */
#include "os.h"
#include "application.h"
#include "sunstone_ssh.h"
#include "sunstone_net.h"
#include "sunstone_deadline.h"
#include "a733_smp_placement.h"
#include "sockring.h"
#ifdef SUNSTONE_SSH_PROFILE
#include "boot.h"
#endif
#include "ssh.h"
#include "ssh_drbg.h"
#include <stdatomic.h>
#include <string.h>

uint64_t a733_smp_counter(void);
void *sunstone_net_memory(size_t bytes);
void sunstone_net_memory_release(void *memory);

/* Each connection's socket rings, each way: the bandwidth-delay product of 100 Mbit/s at a 40 ms round trip, 500 kB,
 * rounded up. The connection's own output queue is the engine's (struct ssh_config out_bytes). */
#define SSH_RING_BYTES (512u << 10)
/* Connections TCP holds before the service accepts them: OpenSSH's MaxStartups starts refusing unauthenticated
 * connections at 10. */
#define SSH_BACKLOG 10u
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

    uint8_t *keys;
    size_t keys_bytes;
    struct ssh_drbg drbg;
    uint8_t seed[SSH_SEED_BYTES];
    struct sunstone_net_call entropy, listen, accept, udp;
    bool entropy_busy, accept_busy;
    struct ss_sock listener;
    struct ss_sock announcer;       /* attached once the UDP call is done */
    bool announcing;
    uint64_t announce_at;
    uint8_t announce[SS_SSH_ANNOUNCE_BYTES];
    struct ssh_server *server;
    struct conn *conns;
#ifdef SUNSTONE_SSH_PROFILE
    struct conn_stats last;         /* the previous connection's, for the stats command */
#endif
} ssh;

static TaskHandle_t owner;
static StaticTask_t owner_tcb;
/* The deepest call chain, the hybrid key exchange's ML-KEM-768 encapsulation (process_one, ssh_mlkem768_encapsulate,
 * libcrux's ind_cpa_encrypt and SHAKE-256), takes 36,272 bytes by the frames clang -fstack-usage reports for this
 * image's flags; a preemption saves about 800 bytes of registers (Q0 to Q31, FPSR, FPCR, X0 to X30, SPSR, ELR) on the
 * task's stack. 48 KiB leaves about 11 KiB for the C library and FreeRTOS leaves that the measurement does not count
 * and for a compiler's different inlining. */
static StackType_t owner_stack[48u * 1024u / sizeof(StackType_t)];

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
    *data=ssh.keys;*bytes=ssh.keys_bytes;
    return 1;
}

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
static uint64_t ticks_us(uint64_t t){return t/(A733_SMP_COUNTER_HZ/1000000u);}
static int stats_cmd(struct ssh_cmd *cmd)
{
    static const char *const names[ST_STAGES]={"input","poll","copy","wait-input","wait-room"};
    const struct conn_stats *st=&ssh.last;
    char text[640],*p=text;
    p=put_text(p,"us ");p=put_u64(p,ticks_us(st->last-st->first));
    p=put_text(p," bytes-in ");p=put_u64(p,st->in_bytes);p=put_text(p," bytes-out ");p=put_u64(p,st->out_bytes);
    p=put_text(p," packets-in ");p=put_u64(p,st->packets_in);p=put_text(p," packets-out ");p=put_u64(p,st->packets_out);
    p=put_text(p," passes ");p=put_u64(p,st->passes);p=put_text(p,"\n");
    for(unsigned i=0;i<ST_STAGES;++i){
        p=put_text(p,names[i]);p=put_text(p," us ");p=put_u64(p,ticks_us(st->ticks[i]));
        if(i>=ST_WAIT_INPUT){
            p=put_text(p," waits ");p=put_u64(p,st->waits[i]);p=put_text(p," over-10ms ");p=put_u64(p,st->long_waits[i]);
            p=put_text(p," longest-us ");p=put_u64(p,ticks_us(st->longest[i]));
        }
        p=put_text(p,"\n");
    }
    const size_t n=(size_t)(p-text);
    if(ssh_cmd_room(cmd)<n)return SSH_CMD_MORE;
    return ssh_cmd_write(cmd,text,n)==n?0:1;
}
static const struct ssh_command commands[]={
    {"stats","where the previous connection's time went",stats_cmd,NULL},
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
#define SSH_COMMANDS NULL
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
        /* No memory for the connection: the socket closes at once and the peer sees the close. */
        static struct sunstone_net_call refuse;
        if(done(&refuse)||!atomic_load(&refuse.state)){refuse=(struct sunstone_net_call){.sock=s};post(&refuse,SUNSTONE_NET_CALL_CLOSE);}
        return;
    }
    k->ssh=c;k->sock=s;
    ss_sock_attach(&k->ring,ssh.accept.shared,ssh.accept.tx,ssh.accept.rx,kernel_call,s);
    k->next=ssh.conns;ssh.conns=k;
    if(!ssh.entropy_busy)ask_entropy();
}

/* While no connection is open, one announce datagram each SSH_ANNOUNCE_US. Returns the next announce's time. */
static uint64_t announce(void)
{
    if(!ssh.request.announce)return UINT64_MAX;
    if(!ssh.announcing){
        if(!done(&ssh.udp)||ssh.udp.result!=1)return UINT64_MAX;
        ss_sock_attach(&ssh.announcer,ssh.udp.shared,ssh.udp.tx,ssh.udp.rx,kernel_call,ssh.udp.sock);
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

static void task(void *unused)
{
    (void)unused;
    /* The application's call (ss_ssh_serve). */
    while(atomic_load_explicit(&ssh.requested,memory_order_acquire)!=1)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    ssh.keys_bytes=ssh.request.authorized_keys_bytes;
    ssh.keys=ssh.keys_bytes?zalloc(NULL,ssh.keys_bytes):NULL;
    ssh.answer=ssh.keys||!ssh.keys_bytes;
    if(ssh.keys)memcpy(ssh.keys,ssh.request.authorized_keys,ssh.keys_bytes);
    atomic_store_explicit(&ssh.requested,2,memory_order_release);
    os_application_wake_task(ssh.waiter);
    if(!ssh.answer)for(;;)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);

    /* The generator's first seed, then the server and its host key, then the listener. */
    ask_entropy();
    while(!done(&ssh.entropy))(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    ssh.entropy_busy=false;
    if(ssh.entropy.result!=1||!seed_first())for(;;)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    const struct ssh_env env={.alloc=zalloc,.release=release,.entropy=entropy,.authorized_keys=authorized_keys};
    const struct ssh_config config={.commands=SSH_COMMANDS,.command_count=SSH_COMMAND_COUNT};
    ssh.server=ssh_server_create(&env,&config);
    ssh.listen=(struct sunstone_net_call){.port=ssh.request.port?ssh.request.port:22u,.backlog=SSH_BACKLOG,
        .ring_bytes=SSH_RING_BYTES};
    if(ssh.server)post(&ssh.listen,SUNSTONE_NET_CALL_LISTEN);
    while(!ssh.server||!done(&ssh.listen))(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    if(ssh.listen.result!=1)for(;;)(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    ss_sock_attach(&ssh.listener,ssh.listen.shared,ssh.listen.tx,ssh.listen.rx,kernel_call,ssh.listen.sock);
    if(ssh.request.announce){
        ssh.udp=(struct sunstone_net_call){.ring_bytes=SSH_ANNOUNCE_RING};
        post(&ssh.udp,SUNSTONE_NET_CALL_UDP);
    }

    for(;;){
        if(ssh.entropy_busy&&done(&ssh.entropy)){ssh.entropy_busy=false;if(ssh.entropy.result==1)reseed();}
        if(ssh.accept_busy&&done(&ssh.accept)){
            ssh.accept_busy=false;
            if(ssh.accept.result==1){ss_sock_rx_consume(&ssh.listener,1);accept_one();}
        }
        const uint8_t *p1,*p2;size_t n1,n2;
        if(!ssh.accept_busy&&ss_sock_rx_peek(&ssh.listener,&p1,&n1,&p2,&n2)){
            ssh.accept=(struct sunstone_net_call){.sock=ssh.listen.sock};
            post(&ssh.accept,SUNSTONE_NET_CALL_ACCEPT);ssh.accept_busy=true;
        }
        uint64_t next=announce();
        bool again=false;
        for(struct conn **pk=&ssh.conns,*k;(k=*pk);){
            if(k->closing){
                if(!done(&k->close)){pk=&k->next;continue;}
                *pk=k->next;ssh_conn_free(k->ssh);release(NULL,k,sizeof *k);continue;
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
        if(!ssh.accept_busy&&!ss_sock_wait_prepare(&ssh.listener,SS_WAIT_RX))again=true;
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
        for(struct conn *k=ssh.conns;k;k=k->next)if(!k->closing)ss_sock_wait_done(&k->ring);
    }
}

int os_ssh_task_privileged(void (*entry)(void *),void *context){return !context&&entry==task;}
int os_ssh_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
int os_ssh_start(void)
{
    if(!os_session_admitted())return 0;
    owner=xTaskCreateStaticAffinitySet(task,"os-ssh",sizeof(owner_stack)/sizeof(owner_stack[0]),NULL,SSH_PRIORITY,
        owner_stack,&owner_tcb,A733_SMP_SERVICE_MASK);
    return owner!=NULL;
}

/* --- application call --------------------------------------------------------------------------------------------- */
static int answered(void){return atomic_load_explicit(&ssh.requested,memory_order_acquire)==2;}
int ss_ssh_serve(const struct ss_ssh *config)
{
    unsigned idle=0;
    if(!owner||!ss_grant()||!config||(config->authorized_keys_bytes&&!config->authorized_keys)||
       !atomic_compare_exchange_strong(&ssh.requested,&idle,3u))return 0;
    ssh.request=*config;ssh.waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&ssh.requested,1,memory_order_release);
    xTaskNotifyGive(owner);
    while(!answered())
        if(os_application_wait_unless(now_us()+1000000u,answered)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x75a);
    return ssh.answer;
}
