/* Exercise the board's application-command adapter using the real SDK entry
 * points. The fake clock dispatches a chosen action each time a task blocks. */
#include "a733_smp_placement.h"
#include "os.h"
#include "application.h"
#include "ssh_internal.h"
#include "sunstone_notify.h"
#include "wifi-status.h"
#include <assert.h>
/* os_memory_held_acquire serves whole 4 KiB pages (apps/os/memory.c). */
#define HELD_BLOCK UINT64_C(0x1000)
#include <stdio.h>
#include <stdlib.h>

/* The host FreeRTOS port has one core. The fixture schedules the SSH task and
 * two acceptors itself. It never starts the board or the radio. */
#define xTaskCreateStaticAffinitySet(fn, name, depth, ctx, pri, stack, tcb, mask) \
    xTaskCreateStatic(fn, name, depth, ctx, pri, stack, tcb)
#undef taskENTER_CRITICAL
#undef taskEXIT_CRITICAL
static int critical;
#define taskENTER_CRITICAL() (++critical)
#define taskEXIT_CRITICAL() do { assert(critical > 0); --critical; } while (0)
#define SUNSTONE_SSH_AUTOSTART 1
#include "ssh.c"

enum { READER = 1, WRITER };
/* The ssh-shell board fixture declares 256 KiB per relay or interpreter ring. */
#define BOARD_RING_BYTES (256u << 10)
enum pool { SHARED_HEAP, OWNER_LEDGER, APP_LEDGER, POOLS };
struct allocation { _Alignas(max_align_t) size_t bytes; enum pool pool; };
static size_t charged[POOLS];
static unsigned live[POOLS];
static bool refuse_mapping;
static uint64_t clock_us;
static uintptr_t current_task;
static unsigned wake_count[WRITER+1];
static void (*on_wait)(void);
static bool interrupted,python_busy;

static void *take(enum pool pool,size_t n,size_t unit)
{
    assert(!critical&&n&&!(unit&(unit-1)));
    size_t bytes=(n+unit-1)&~(unit-1);
    struct allocation *header=malloc(sizeof *header+bytes);
    assert(header);
    header->pool=pool;
    header->bytes=bytes;
    charged[pool]+=bytes;
    ++live[pool];
    return header+1;
}
static void give(enum pool pool,void *base)
{
    if(!base)return;
    assert(!critical);
    struct allocation *header=(struct allocation *)base-1;
    assert(header->pool==pool&&live[pool]&&charged[pool]>=header->bytes);
    charged[pool]-=header->bytes;
    --live[pool];
    free(header);
}
void *pvPortMalloc(size_t n){return take(SHARED_HEAP,n,_Alignof(max_align_t));}
void vPortFree(void *p){give(SHARED_HEAP,p);}
void *os_owner_memory(uint64_t n, uint64_t align, unsigned attributes)
{
    assert(!align && attributes == OS_MEMORY_CACHED);
    void *p = take(OWNER_LEDGER, n, UMEM_PAGE);
    return memset(p, 0, ((struct allocation *)p - 1)->bytes);
}
int os_owner_private_memory_release(void *p)
{
    size_t bytes = ((struct allocation *)p - 1)->bytes;
    for (size_t i = 0; i < bytes; ++i) assert(!((uint8_t *)p)[i]);
    give(OWNER_LEDGER, p);
    return 1;
}
int os_memory_held_acquire(uint64_t n,unsigned access,void **base)
{
    assert(access==(SS_MEMORY_READ|SS_MEMORY_WRITE));
    if(refuse_mapping)return SS_MEMORY_NO_SPACE;
    *base=take(APP_LEDGER,n,HELD_BLOCK);
    return SS_MEMORY_OK;
}
int os_memory_held_release(void *p){give(APP_LEDGER,p);return SS_MEMORY_OK;}
uint64_t sunstone_deadline_now_us(void){return clock_us;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)current_task;}
BaseType_t xTaskGetSchedulerState(void){return taskSCHEDULER_RUNNING;}
UBaseType_t uxTaskBasePriorityGet(const TaskHandle_t t){return t==owner?OS_PRIORITY_SSH:OS_PRIORITY_APPLICATION;}
/* The application's tasks run above the SSH owner here, so every call that waits for it lends it their priority
 * (include/os_priority_order.h); each loan ends before its call returns. */
UBaseType_t uxTaskPriorityGet(const TaskHandle_t t){return t==owner?OS_PRIORITY_SSH:configMAX_PRIORITIES-1;}
static unsigned lending,loans;
void ss_kernel_lend(TaskHandle_t server){assert(!lending&&server);lending=1;++loans;}
void ss_kernel_lend_end(void){assert(lending);lending=0;}
void host_assert_failed(const char *file,unsigned line){fprintf(stderr,"FAIL assert %s:%u\n",file,line);abort();}
void os_application_wake_task(TaskHandle_t t){assert((uintptr_t)t<=WRITER);++wake_count[(uintptr_t)t];}
BaseType_t xTaskGenericNotify(TaskHandle_t t,UBaseType_t i,uint32_t value,eNotifyAction act,uint32_t *prev)
{return pdPASS;}
int os_application_wait_ready(uint64_t until,int (*ready)(void *),void *ctx)
{
    assert(!critical);
    if(ready(ctx))return SUNSTONE_DEADLINE_NOTIFIED;
    if(on_wait){
        void (*action)(void)=on_wait;
        on_wait=NULL;
        action();
        return SUNSTONE_DEADLINE_NOTIFIED;
    }
    clock_us=until;
    return SUNSTONE_DEADLINE_EXPIRED;
}

/* An SSH channel with no pending input or output. Any attempted payload relay
 * fails here; a direct SDK transfer touches only the edge. */
const struct ssh_command *ssh_cmd_definition(const struct ssh_cmd *c){return c->def;}
bool ssh_cmd_terminal(const struct ssh_cmd *c){return c->chan&&c->chan->pty;}
uint64_t *ssh_cmd_state(struct ssh_cmd *c){return c->state;}
struct ssh_pipe *ssh_cmd_pipe(const struct ssh_cmd *c,bool output){return output?c->output:c->input;}
int ssh_cmd_argc(const struct ssh_cmd *c){return c->argc;}
const char *ssh_cmd_arg(const struct ssh_cmd *c,int i){return c->argv[i];}
void *ssh_cmd_ctx(const struct ssh_cmd *c){return c->def->ctx;}
size_t ssh_cmd_write_err(struct ssh_cmd *c,const void *p,size_t n){return n;}
size_t ssh_cmd_readable(const struct ssh_cmd *c){return 0;}
size_t ssh_cmd_read(struct ssh_cmd *c,void *p,size_t n){abort();}
/* Output of a board command, which the service's step relays; any other command writes nothing here. */
static struct ssh_cmd *settings_cmd;
static char settings_out[256];
static size_t settings_len;
size_t ssh_cmd_write(struct ssh_cmd *c,const void *p,size_t n)
{
    if(c!=settings_cmd||settings_len+n>sizeof settings_out)abort();
    memcpy(settings_out+settings_len,p,n);settings_len+=n;
    return n;
}
bool ssh_cmd_input_ended(const struct ssh_cmd *c){return false;}
bool ssh_cmd_interrupted(const struct ssh_cmd *c){return interrupted;}

bool os_python_reserve(struct ssh_cmd *cmd,bool in_outer,bool out_outer)
{
    if(python_busy)return false;
    python_busy=true;
    return true;
}
bool os_python_bind(struct ssh_cmd *cmd){assert(python_busy);return true;}
static int python_step(struct ssh_cmd *cmd){abort();}
static void python_cancel(struct ssh_cmd *cmd){assert(python_busy);python_busy=false;}
const struct ssh_command os_python_command={.step=python_step,.stop=python_cancel};

static const struct ssh_command relay={.name="relay",.step=app_step,.stop=app_stop};
static struct ssh_cmd first,second,*stages[]={&first,&second};
static struct ssh_server server;
static struct ssh_pipe *edge;
static struct ss_ssh_run *reader,*writer;
static char *words[]={"relay","literal word",NULL};
static _Alignas(64) uint8_t worker_memory[2][SS_SSH_RUN_BYTES(BOARD_RING_BYTES,BOARD_RING_BYTES)];
static bool timeout_during_setup,internal_stages;
static struct ssh_pipe *source_edge,*sink_edge;

static void clean(void)
{
    assert(!ssh.acceptors&&!ssh.runs&&!critical&&!python_busy);
    for(unsigned p=0;p<POOLS;++p)assert(!live[p]&&!charged[p]);
}

static struct ss_ssh_run *accept_as(unsigned task,uint64_t deadline)
{
    unsigned id;
    int argc;
    const char *const *argv;
    uintptr_t previous=current_task;
    current_task=task;
    /* Different input and output capacities expose reversed endpoint bindings. */
    uint32_t in=internal_stages?BOARD_RING_BYTES:task+5,out=internal_stages?BOARD_RING_BYTES:task+7;
    struct ss_ssh_run *r=ss_ssh_accept(worker_memory[task-1],in,out,deadline,&id,&argc,&argv);
    if(r)assert(id==0&&argc==2&&argv[2]==NULL&&!strcmp(argv[1],words[1]));
    current_task=previous;
    return r;
}

static void admit_both(void)
{
    assert(admit_pipeline(NULL,stages,2)==0);
    assert(first.output_bytes==(internal_stages?BOARD_RING_BYTES:9)&&second.input_bytes==(internal_stages?BOARD_RING_BYTES:6));
    assert(!ssh.acceptors->bound&&!ssh.acceptors->next->bound);
    assert(first.application_io&&second.application_io);
    edge=ssh_pipe_connect(&server,&first,&second,BOARD_RING_BYTES);
    /* An edge's memory (its record and the ring, when it has one) is charged to the application's ledger, in whole pages, and to nothing else. */
    const size_t one=charged[APP_LEDGER];
    assert(edge&&one&&one%HELD_BLOCK==0&&one<=BOARD_RING_BYTES+HELD_BLOCK&&!live[OWNER_LEDGER]);
    if(internal_stages){
        struct ssh_cmd source={0},sink={0};
        source_edge=ssh_pipe_connect(&server,&source,&first,BOARD_RING_BYTES);
        sink_edge=ssh_pipe_connect(&server,&second,&sink,BOARD_RING_BYTES);
        assert(source_edge&&sink_edge&&charged[APP_LEDGER]==3*one);
    }
    if(!timeout_during_setup)assert(bind_pipeline(NULL,stages,2)==0);
}

static void register_writer(void)
{
    /* One waiting worker cannot execute a pair of app commands. */
    assert(admit_pipeline(NULL,stages,2)==-EBUSY&&!ssh.runs&&!first.state[0]);
    on_wait=admit_both;
    writer=accept_as(WRITER,110);
    if(timeout_during_setup){
        /* The writer's stack-local offer is already gone. No other worker
         * receives a run even though its own deadline is still in the future. */
        assert(!writer&&clock_us==110&&bind_pipeline(NULL,stages,2)==-EBUSY);
        assert(!ssh.acceptors->bound);
        app_stop(&first);app_stop(&second);ssh_pipe_release(edge);
    }
}

static void start_pair(bool expire)
{
    clock_us=100;
    interrupted=false;
    timeout_during_setup=expire;
    first=(struct ssh_cmd){.argc=2,.argv=words,.def=&relay};
    second=first;
    on_wait=register_writer;
    reader=accept_as(READER,120);
    if(expire){assert(!reader&&!writer);clean();return;}
    assert(reader&&writer&&reader->input==writer->output&&reader->input==edge);
}

static void write_until_full(void)
{
    wake_count[READER]=0;
    assert(ss_ssh_write(writer,"abcdefghijk",11)==9&&wake_count[READER]==1);
    assert(ss_ssh_write(writer,"Z",1)==0);
}
static void reap_writer(void){assert(app_step(&first)==23);}
static void finish_writer(void){reap_writer();ssh_pipe_end(edge,true);}
static void test_transfer(void)
{
    start_pair(false);
    current_task=READER;
    on_wait=write_until_full;
    assert(ss_ssh_wait(reader,SS_SSH_INPUT,115)==1);
    char out[12];
    assert(ss_ssh_read(reader,out,6)==6&&!memcmp(out,"abcdef",6));
    assert(ss_ssh_write(writer,"jklmno",6)==6);
    assert(ss_ssh_read(reader,out,sizeof out)==9&&!memcmp(out,"ghijklmno",9));
    assert(ss_ssh_write(writer,"z",1)==1);
    assert(!writer->app.tx_prod&&!reader->app.rx_cons); /* No relay through the application's socket page. */
    current_task=WRITER;
    on_wait=finish_writer;
    ss_ssh_exit(writer,23);runs_sweep();
    assert(!(ss_ssh_state(reader)&SS_SSH_INPUT_ENDED)&&ss_ssh_read(reader,out,1)==1);
    assert((ss_ssh_state(reader)&SS_SSH_INPUT_ENDED)&&out[0]=='z');
    app_stop(&second);ssh_pipe_end(edge,false);ssh_pipe_release(edge);
    current_task=READER;
    assert(ss_ssh_state(reader)&SS_SSH_GONE);
    ss_ssh_exit(reader,0);runs_sweep();
    clean();
}

static void repeat_first(void){assert(app_step(&first)==SSH_CMD_MORE);}
static void test_watch(void)
{
    start_pair(false);
    current_task=WRITER;
    on_wait=reap_writer; /* watch retains the edge across iterations */
    ss_ssh_exit(writer,23);runs_sweep();
    void *wake=ssh_pipe_wake_ctx(edge,true);
    on_wait=repeat_first;
    writer=accept_as(WRITER,140);
    assert(writer&&writer->output==edge&&ssh_pipe_wake_ctx(edge,true)==wake);
    char byte;
    assert(ss_ssh_write(writer,"b",1)==1&&ss_ssh_read(reader,&byte,1)==1&&byte=='b');
    app_stop(&second);ssh_pipe_end(edge,false);
    assert((ss_ssh_state(writer)&SS_SSH_GONE)&&!ss_ssh_write(writer,"b",1));
    app_stop(&first);ssh_pipe_end(edge,true);
    current_task=READER;ss_ssh_exit(reader,0);
    current_task=WRITER;ss_ssh_exit(writer,0);
    ssh_pipe_release(edge);runs_sweep();clean();
}

static void test_cancel(void)
{
    first=(struct ssh_cmd){.argc=2,.argv=words,.def=&relay};
    assert(app_step(&first)==SSH_CMD_MORE&&ssh.pending);
    app_stop(&first);assert(!ssh.pending);clean();
    start_pair(false);
    interrupted=true;
    app_stop(&first);app_stop(&second);ssh_pipe_end(edge,false);ssh_pipe_end(edge,true);
    assert((ss_ssh_state(writer)&(SS_SSH_GONE|SS_SSH_INTERRUPTED))==SS_SSH_INTERRUPTED);
    char b;
    assert(!ss_ssh_write(writer,"a",1)&&!ss_ssh_read(reader,&b,1));
    current_task=READER;ss_ssh_exit(reader,130);
    current_task=WRITER;ss_ssh_exit(writer,130);
    ssh_pipe_release(edge);runs_sweep();clean();
}

/* Both sides of each application command have a direct edge. Even the SDK
 * wait and exit paths must work without an outer channel's ss_shared page. */
static void test_internal_stages(void)
{
    internal_stages=true;
    start_pair(false);
    assert(!writer->app.sh&&!reader->app.sh&&!run_live(writer)&&!run_live(reader));
    char b;
    assert(ssh_pipe_write(source_edge,"r",1)==1);
    assert(ss_ssh_wait(writer,SS_SSH_INPUT,120)&&ss_ssh_read(writer,&b,1)==1);
    assert(ss_ssh_write(writer,&b,1)==1&&ss_ssh_read(reader,&b,1)==1);
    assert(ss_ssh_write(reader,&b,1)==1&&ssh_pipe_read(sink_edge,&b,1)==1&&b=='r');
    app_stop(&first);app_stop(&second);
    ssh_pipe_release(source_edge);ssh_pipe_release(edge);ssh_pipe_release(sink_edge);
    current_task=READER;ss_ssh_exit(reader,0);
    current_task=WRITER;ss_ssh_exit(writer,0);
    runs_sweep();
    source_edge=sink_edge=NULL;
    internal_stages=false;
    clean();
}

const struct os_file_ops *os_storage_file_queue(void){return NULL;}
const struct os_file_system *os_storage_file_system(void){return NULL;}
_Noreturn void ss_fail(uint32_t detail){abort();}
/* The board's handlers, which the dispatch of apps/os/ssh-settings.c reaches; each notes that it was called. */
static const char *reached;
int shell_wifi(struct ss_ssh_run *run,int argc,const char *const *argv,uint64_t until){reached="wifi";return 0;}
int shell_bluetooth(struct ss_ssh_run *run,int argc,const char *const *argv,uint64_t until){reached="bt";return 0;}
int shell_write(struct ss_ssh_run *run,const char *s,uint64_t until){return 1;}
int os_ssh_hostname(char *name,const char *requested){reached="hostname";strcpy(name,"board");return 0;}
int os_locale_get(char text[7]){reached="locale";return 0;}
int os_locale_set(const char *text){reached="locale";return 0;}
int os_locale_clear(void){reached="locale";return 0;}
int os_locale_region_listed(const char *text){return 0;}
/* The settings worker's task, which the board creates when the service starts serving. */
static unsigned board_tasks;
void *os_guarded_task_stack(uint32_t words){static StackType_t stack[1];return stack;}
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t stack_words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb,UBaseType_t affinity)
{assert(entry==board_task&&!strcmp(name,"ssh-settings"));++board_tasks;return (TaskHandle_t)(uintptr_t)1;}
#include "ssh-settings.c"
int os_application_wait_unless(uint64_t until,int (*ready)(void))
{
    assert(!critical&&!ready()&&atomic_load(&ssh.requested)==1u);
    ssh.answer=1;
    atomic_store(&ssh.requested,2u);
    assert(ready());
    return SUNSTONE_DEADLINE_NOTIFIED;
}

/* The volume is served with nothing declared: files only switches it on. */
/* ss_ssh_serve's copy of the declared commands, which the fixture frees between tests. */
static void free_declared(void)
{
    vPortFree(ssh.app);
    ssh.app=NULL;ssh.app_count=ssh.board_first=0;
}
/* The boot request is ready for the owner before any application task runs. */
static void test_management(void)
{
    owner=(TaskHandle_t)(uintptr_t)READER;
    assert(request_management());
    assert(atomic_load(&ssh.requested)==1&&!ssh.waiter&&!board_tasks);
    assert(ssh.request.card_identity&&ssh.request.files&&!ssh.request.authorized_keys_bytes);
    assert(ssh.request.tcp_buffer_bytes==187500&&ssh.request.pending_opens==1);
    assert(!ssh.request.python_heap_bytes&&!ssh.board_first&&ssh.app_count==os_ssh_board_command_count());
    assert(!ss_ssh_serve(NULL)&&atomic_load(&ssh.requested)==1);
    free_declared();clean();
    atomic_store(&ssh.requested,0u);
    owner=NULL;
}

static void test_file_declaration(void)
{
    struct ss_ssh config={.tcp_buffer_bytes=4096,.pending_opens=1,.files=1};
    owner=(TaskHandle_t)(uintptr_t)READER;
    assert(ss_ssh_serve(NULL)==0&&os_ssh_status_read().phase==OS_SSH_BAD_CONFIG);
    assert(ss_ssh_serve(&config)==1&&ssh.request.files==1);
    assert(os_ssh_status_read().phase==OS_SSH_CONFIGURING&&os_ssh_status_read().port==22);
    assert(ss_ssh_serve(NULL)==0&&os_ssh_status_read().phase==OS_SSH_CONFIGURING);
    free_declared();
    atomic_store(&ssh.requested,0u);
    owner=NULL;
}

/* Each board setting command reaches ss_ssh_board_setting, and so its own handler, from a run of the SSH service on an
 * application that declares only `relay` and takes no board command: the settings worker takes the run, not the
 * application's acceptor. The handlers are the stubs above; the dispatch is apps/os/ssh-settings.c's own. */
/* The service's step that ends a run: ss_ssh_exit waits for it, here from the wait. */
static int settings_status=-1;
static void step_settings(void){settings_status=app_step(settings_cmd);}
static void test_board_settings(void)
{
    static const struct ss_ssh_command relay_declared={.name="relay",.help=""};
    struct ss_ssh config={.tcp_buffer_bytes=4096,.pending_opens=1,.commands=&relay_declared,.command_count=1};
    owner=(TaskHandle_t)(uintptr_t)READER;
    board_tasks=0;
    assert(ss_ssh_serve(&config)==1&&ssh.board_first==1&&ssh.app_count==1+os_ssh_board_command_count());
    assert(board_tasks==1);
    static const char *const expected[]={"wifi","hostname","locale","bt"};
    assert(os_ssh_board_command_count()==sizeof expected/sizeof *expected);
    for(size_t i=0;i<os_ssh_board_command_count();++i){
        assert(!strcmp(ssh.app[ssh.board_first+i].name,expected[i])&&!strcmp(os_ssh_board_commands[i].name,expected[i]));
        char *argv[]={(char *)expected[i],NULL};
        struct ssh_command def={.name=expected[i],.step=app_step,.stop=app_stop,.ctx=(void *)(uintptr_t)(ssh.board_first+i)};
        struct ssh_cmd cmd={.argc=1,.argv=argv,.def=&def};
        assert(app_step(&cmd)==SSH_CMD_MORE&&ssh.pending);
        /* The application's acceptor leaves the run. */
        unsigned id;int argc;const char *const *argv_out;
        assert(!ss_ssh_accept(worker_memory[0],8,8,clock_us,&id,&argc,&argv_out)&&ssh.pending);
        reached=NULL;
        current_task=WRITER;
        settings_cmd=&cmd;on_wait=step_settings;
        assert(board_once(clock_us+1)&&!ssh.pending);
        current_task=0;
        assert(reached&&!strcmp(reached,expected[i])&&settings_status==0);
        runs_sweep();
        assert(!ssh.runs&&!ssh.pending);
    }
    /* Arguments a command refuses end the run with status 2. */
    char *bad[]={"hostname","a","b",NULL};
    struct ssh_command def={.name="hostname",.step=app_step,.stop=app_stop,.ctx=(void *)(uintptr_t)(ssh.board_first+1)};
    struct ssh_cmd cmd={.argc=3,.argv=bad,.def=&def};
    reached=NULL;
    assert(app_step(&cmd)==SSH_CMD_MORE);
    current_task=WRITER;settings_cmd=&cmd;on_wait=step_settings;
    assert(board_once(clock_us+1));current_task=0;
    assert(!reached&&settings_status==2);
    assert(settings_len==strlen("usage: hostname [NAME]\n")&&!memcmp(settings_out,"usage: hostname [NAME]\n",settings_len));
    runs_sweep();assert(!ssh.runs&&!ssh.pending);
    free_declared();clean();
    atomic_store(&ssh.requested,0u);
    owner=NULL;
}

static unsigned restart_wakes;
void os_application_wake_main(void){++restart_wakes;}
static unsigned stops[OS_STOP_HALT+1];
int os_stop_request(enum os_stop_target t){++stops[t];return 1;}

static void test_restart(void)
{
    struct ss_shared shared={0};
    struct conn k={.ring={.sh=&shared,.tx_prod=100}};
    atomic_store(&ssh.requested,2);
    /* The stop commands need only a serving SSH service. */
    ssh.answer=0;
    assert(!os_ssh_restart_allowed());
    ssh.answer=1;
    assert(os_ssh_restart_allowed());
    os_ssh_restart_reply(OS_STOP_NONE);
    assert(restart_progress(&k,20,false)==UINT64_MAX);
    assert(!ss_ssh_finish_requested());
    /* The reply taken: the wait for its acknowledgment ends at the connection's RTO as read then. */
    atomic_store(&shared.rto_us,300000);
    const uint64_t taken=clock_us;
    assert(restart_progress(&k,0,false)==taken+300000);
    atomic_store(&shared.rto_us,60000000);
    atomic_store(&shared.tx_cons,99);
    assert(restart_progress(&k,0,false)==taken+300000);
    assert(!ss_ssh_finish_requested()&&!restart_wakes);
    atomic_store(&shared.tx_cons,100);
    assert(restart_progress(&k,0,false)==UINT64_MAX);
    assert(ss_ssh_finish_requested()&&restart_wakes==1);
    /* A stop goes on without the acknowledgment once the RTO has passed. */
    k.ring.tx_prod=200;
    os_ssh_restart_reply(OS_STOP_REBOOT_USB);
    atomic_store(&shared.rto_us,200000);
    assert(restart_progress(&k,0,false)==clock_us+200000);
    clock_us+=199999;
    assert(restart_progress(&k,0,false)==clock_us+1&&!stops[OS_STOP_REBOOT_USB]);
    clock_us+=1;
    assert(restart_progress(&k,0,false)==UINT64_MAX&&stops[OS_STOP_REBOOT_USB]==1&&!k.restart);
    /* An acknowledged halt stops at once; a closed connection does not wait. */
    k.ring.tx_prod=300;
    os_ssh_restart_reply(OS_STOP_HALT);
    (void)restart_progress(&k,0,false);
    atomic_store(&shared.tx_cons,300);
    assert(restart_progress(&k,0,false)==UINT64_MAX&&stops[OS_STOP_HALT]==1);
    os_ssh_restart_reply(OS_STOP_REBOOT);
    assert(restart_progress(&k,5,true)==UINT64_MAX&&stops[OS_STOP_REBOOT]==1);
    atomic_store(&ssh.stop,1);
    assert(!os_ssh_restart_allowed());
    atomic_store(&ssh.stop,0);
}

/* The command table supplies the native allocation callbacks. The host channel
 * uses the board's regular SSH allocator for service-private storage as well. */
const struct ssh_command os_ssh_info_commands[]={{.name="ps"}};
const struct ssh_command os_ssh_control_commands[]={{.name="ping"}};
const size_t os_ssh_info_command_count=1,os_ssh_control_command_count=1;
bool os_ssh_info_complete(void *ctx,const char *command,const char *prefix,
                          void (*emit)(void *,const char *),void *emit_ctx){return false;}

static void test_ring_memory(void)
{
    server.env=(struct ssh_env){.alloc=os_owner_zalloc,.release=os_owner_wipe_release};
    assert(configure_commands(&server.config));
    os_owner_wipe_release(NULL,ssh.table,server.config.command_count*sizeof *ssh.table);
    ssh.table=NULL;server.config.commands=NULL;server.config.command_count=0;
    struct ssh_pipe *in=ssh_pipe_open(&server,BOARD_RING_BYTES),*out=ssh_pipe_open(&server,BOARD_RING_BYTES);
    assert(in&&out&&live[OWNER_LEDGER]==2&&!live[APP_LEDGER]&&!live[SHARED_HEAP]);
    assert(charged[OWNER_LEDGER]==2*(BOARD_RING_BYTES+UMEM_PAGE));
    ssh_pipe_retain(in);
    ssh_pipe_release(in);assert(live[OWNER_LEDGER]==2);
    ssh_pipe_release(out);ssh_pipe_release(in);clean();
    struct ssh_cmd from={0},to={0};
    assert(ssh_pipe_connect(&server,&from,&to,BOARD_RING_BYTES)&&live[OWNER_LEDGER]==1);
    ssh_pipe_release(from.output);from.output=to.input=NULL;
    ssh_cmd_application_io(&from,BOARD_RING_BYTES,BOARD_RING_BYTES);
    refuse_mapping=true;
    assert(!ssh_pipe_connect(&server,&from,&to,BOARD_RING_BYTES)&&!from.output&&!to.input);
    refuse_mapping=false;
    clean();
}

/* ss_ssh_stop closes the listening socket, at once when the network has answered the listen, or when it answers. */
static struct sunstone_net_call *posted;
static bool wifi_built;
static unsigned probe_waits;
static uint64_t other_probe;
int os_wifi_station_built(void){return wifi_built;}
int sunstone_deadline_task_wait_until(uint64_t until,unsigned index)
{
    assert(index==SS_NOTIFY_OWN&&until==posted->deadline);
    if(++probe_waits==1){
        /* Complete, then let another command take the shared call before the waiter runs. */
        clock_us+=25000;
        atomic_store(&posted->state,SUNSTONE_NET_CALL_DONE);
        current_task=READER;
        assert(os_wifi_status_probe_start(300000,&other_probe)==clock_us+300000);
        current_task=WRITER;
        return SUNSTONE_DEADLINE_NOTIFIED;
    }
    clock_us=until;
    return SUNSTONE_DEADLINE_EXPIRED;
}
int sunstone_net_call_lend(void){return 0;}
void sunstone_net_call_lend_end(int lent){assert(!lent);}
int sunstone_net_call_post(struct sunstone_net_call *c)
{
    if(c->op==SUNSTONE_NET_CALL_WIFI_STATUS)assert(os_wifi_status_probe_start(1000,&other_probe)==0);
    posted=c;
    atomic_store(&c->state,SUNSTONE_NET_CALL_POSTED);
    return 1;
}
static void test_wifi_probe(void)
{
    uint64_t gen;
    posted=NULL;
    assert(os_wifi_status_probe_start(1000,&gen)==0&&!posted);
    wifi_built=true;
    current_task=READER;
    assert(os_wifi_status_probe_start(1000,&gen)==clock_us+1000);
    assert(posted&&posted->task==(TaskHandle_t)(uintptr_t)READER&&!os_wifi_status_probe_done(gen));
    current_task=WRITER;
    assert(os_wifi_status_probe_start(2000,&other_probe)==0&&posted->task==(TaskHandle_t)(uintptr_t)READER);
    atomic_store(&posted->state,SUNSTONE_NET_CALL_DONE);
    assert(os_wifi_status_probe_done(gen));
    uint64_t began=clock_us;
    os_wifi_status_probe(300000);
    assert(probe_waits==1&&clock_us==began+25000&&!os_wifi_status_probe_done(other_probe));
    atomic_store(&posted->state,SUNSTONE_NET_CALL_DONE);
    began=clock_us;
    os_wifi_status_probe(5000);
    assert(probe_waits==2&&clock_us==began+5000&&atomic_load(&posted->state)==SUNSTONE_NET_CALL_POSTED);
    assert(posted->task==(TaskHandle_t)(uintptr_t)WRITER&&posted->deadline==began+5000);
    atomic_store(&posted->state,SUNSTONE_NET_CALL_DONE);
    wifi_built=false;
    current_task=0;
}
/* The engine cannot consume more input until its pending output leaves.
 * The socket rings and service loop are the ones used on the board. */
size_t ssh_conn_input(struct ssh_conn *c,const uint8_t *p,size_t n,uint64_t now)
{
    assert(c->phase!=PH_DONE);
    return c->out_len?0:n;
}
uint64_t ssh_conn_poll(struct ssh_conn *c,uint64_t now){return UINT64_MAX;}
size_t ssh_conn_output(struct ssh_conn *c,const uint8_t **p){*p=c->out;return c->out_len;}
void ssh_conn_sent(struct ssh_conn *c,size_t n){assert(n<=c->out_len);c->out_len-=n;}
void ssh_conn_eof(struct ssh_conn *c,uint64_t now){assert(c->phase!=PH_DONE);c->phase=PH_DONE;}

static void test_connection_end(void)
{
    const unsigned ends[]={SS_ST_EOF,SS_ST_ERROR};
    for(unsigned i=0;i<2;++i){
        struct ss_shared shared={0};
        struct ss_kernel net;
        uint8_t tx[8]={0},rx[8]={0},pending=1;
        struct ssh_conn engine={.phase=PH_PACKETS,.out=&pending,.out_len=1};
        struct conn k={.ssh=&engine};
        ss_kernel_init(&net,&shared,tx,sizeof tx,rx,sizeof rx);
        ss_sock_attach(&k.ring,&shared,tx,rx,NULL,NULL);
        assert(ss_sock_send(&k.ring,rx,sizeof rx)==sizeof tx);
        assert(ss_kernel_read(&net));
        net.rx_prod=1;
        ss_kernel_publish(&net);
        service(&k);
        assert(k.held&&!k.eof&&ss_sock_wait_prepare(&k.ring,SS_WAIT_TX));
        net.status=ends[i];
        assert(ss_kernel_publish(&net));
        ss_sock_wait_done(&k.ring);
        service(&k);
        if(ends[i]==SS_ST_ERROR){
            assert(k.eof&&engine.phase==PH_DONE&&!k.held);
            assert(!k.ring.rx_cons&&engine.out_len==1);
        }else{
            /* FIN preserves outstanding input until the peer takes output. */
            assert(!k.eof&&k.held);
            net.tx_cons=sizeof tx;
            ss_kernel_publish(&net);
            service(&k);
            assert(k.eof&&engine.phase==PH_DONE&&k.ring.rx_cons==1&&!engine.out_len);
        }
    }
}

static void test_listener_close(void)
{
    struct net_sock *const sock=(struct net_sock *)&posted;
    for(int result=1;result>=0;--result){
        ssh.listen=(struct sunstone_net_call){0};
        ssh.unlisten=(struct sunstone_net_call){0};
        ssh.listen_posted=ssh.listener_closed=false;
        posted=NULL;
        close_listener();
        assert(!posted&&!ssh.listener_closed);           /* no listen was posted */
        post(&ssh.listen,SUNSTONE_NET_CALL_LISTEN);ssh.listen_posted=true;
        posted=NULL;
        close_listener();
        assert(!posted&&!ssh.listener_closed);           /* the listen is still the network's */
        ssh.listen.sock=sock;ssh.listen.result=result;
        atomic_store(&ssh.listen.state,SUNSTONE_NET_CALL_DONE);
        close_listener();
        assert(ssh.listener_closed);
        if(result)assert(posted==&ssh.unlisten&&ssh.unlisten.op==SUNSTONE_NET_CALL_CLOSE&&ssh.unlisten.sock==sock);
        else assert(!posted);                            /* a refused listen holds no socket */
        posted=NULL;
        close_listener();
        assert(!posted);                                 /* once */
    }
}

static void test_board_name(void)
{
    char name[SS_BOARD_NAME_MAX + 1];
    const uint32_t sid[] = {0x03020100, 0x07060504, 0x0b0a0908, 0x0f0e0d0c};
    os_board_name_default(name, sid);
    assert(!strcmp(name, "sunstone-d876b0"));
    const uint8_t valid[] = "Bench-22\r\n";
    assert(os_board_name_parse(name, valid, sizeof valid - 1) && !strcmp(name, "Bench-22"));
    const char *invalid[] = {"", "-bench", "bench-", "bench.local", "bench\nroom", "two names", "bench\r"};
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i)
        assert(!os_board_name_parse(name, (const uint8_t *)invalid[i], strlen(invalid[i])));
    uint8_t boundary[SS_BOARD_NAME_READ_BYTES];
    memset(boundary, 'x', sizeof boundary);
    boundary[SS_BOARD_NAME_MAX] = '\r';
    boundary[SS_BOARD_NAME_MAX + 1] = '\n';
    assert(os_board_name_parse(name, boundary, sizeof boundary - 1));
    assert(strlen(name) == SS_BOARD_NAME_MAX);
    assert(!os_board_name_parse(name, boundary, sizeof boundary));
}

int main(void)
{
    test_management();
    test_file_declaration();
    test_board_settings();
    test_restart();
    test_board_name();
    test_listener_close();
    test_connection_end();
    test_wifi_probe();
    test_ring_memory();
    ssh.app_count=ssh.board_first=1;ssh.answer=1;ssh.requested=2;
    first.def=second.def=&os_python_command;
    assert(admit_pipeline(NULL,stages,2)==-EBUSY);clean();
    second=(struct ssh_cmd){.argc=2,.argv=words,.def=&relay};
    assert(admit_pipeline(NULL,stages,2)==-EBUSY);clean();
    start_pair(true);
    test_transfer();
    test_watch();
    test_cancel();
    test_internal_stages();
    assert(loans&&!lending);
    puts("SSH app pipeline admission, timeout, direct transfer, watch, EOF, stop commands, board name, listener close, link loss, cancellation and the board settings commands pass");
    return 0;
}
