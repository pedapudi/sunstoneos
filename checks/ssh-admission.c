/* Exercise the board's application-command adapter using the real SDK entry
 * points. The fake clock dispatches a chosen action each time a task blocks. */
#include "a733_smp_placement.h"
#include "os.h"
#include "application.h"
#include "ssh_internal.h"
#include <assert.h>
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
#include "ssh.c"

enum { READER = 1, WRITER };
static uint64_t clock_us;
static uintptr_t current_task;
static unsigned wake_count[WRITER+1],live_allocations;
static void (*on_wait)(void);
static bool interrupted,python_busy;

void *pvPortMalloc(size_t n)
{
    void *p=malloc(n);
    if(p)++live_allocations;
    return p;
}
void vPortFree(void *p)
{
    if(p){assert(live_allocations);--live_allocations;free(p);}
}
uint64_t sunstone_deadline_now_us(void){return clock_us;}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)current_task;}
void os_application_wake_task(TaskHandle_t t){assert((uintptr_t)t<=WRITER);++wake_count[(uintptr_t)t];}
BaseType_t xTaskGenericNotify(TaskHandle_t t,UBaseType_t i,uint32_t value,eNotifyAction act,uint32_t *prev)
{return pdPASS;}
const struct ss_grant *ss_grant(void)
{
    static const struct ss_grant grant={.finish_by_us=200};
    return &grant;
}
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
uint64_t *ssh_cmd_state(struct ssh_cmd *c){return c->state;}
void ssh_cmd_require_pipe(struct ssh_cmd *c,bool output,size_t n)
{
    size_t *bytes=output?&c->output_bytes:&c->input_bytes;
    if(n>*bytes)*bytes=n;
}
struct ssh_pipe *ssh_cmd_pipe(const struct ssh_cmd *c,bool output){return output?c->output:c->input;}
int ssh_cmd_argc(const struct ssh_cmd *c){return c->argc;}
const char *ssh_cmd_arg(const struct ssh_cmd *c,int i){return c->argv[i];}
void *ssh_cmd_ctx(const struct ssh_cmd *c){return c->def->ctx;}
size_t ssh_cmd_write_err(struct ssh_cmd *c,const void *p,size_t n){return n;}
size_t ssh_cmd_readable(const struct ssh_cmd *c){return 0;}
size_t ssh_cmd_read(struct ssh_cmd *c,void *p,size_t n){abort();}
size_t ssh_cmd_write(struct ssh_cmd *c,const void *p,size_t n){abort();}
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
static _Alignas(64) uint8_t worker_memory[2][192];
static bool timeout_during_setup;
static struct ssh_pipe *source_edge,*sink_edge;

static void clean(void)
{
    assert(!ssh.acceptors&&!ssh.runs&&!live_allocations&&!critical&&!python_busy);
}

static struct ss_ssh_run *accept_as(unsigned task,uint64_t deadline)
{
    unsigned id;
    int argc;
    const char *const *argv;
    uintptr_t previous=current_task;
    current_task=task;
    /* Different input and output capacities expose reversed endpoint bindings. */
    struct ss_ssh_run *r=ss_ssh_accept(worker_memory[task-1],task+5,task+7,deadline,&id,&argc,&argv);
    if(r)assert(id==0&&argc==2&&argv[2]==NULL&&!strcmp(argv[1],words[1]));
    current_task=previous;
    return r;
}

static void admit_both(void)
{
    assert(admit_pipeline(NULL,stages,2)==0);
    assert(first.output_bytes==9&&second.input_bytes==6);
    assert(!ssh.acceptors->bound&&!ssh.acceptors->next->bound);
    edge=ssh_pipe_open(&server,first.output_bytes);
    assert(edge);
    first.output=second.input=edge;
    first.input=source_edge;second.output=sink_edge;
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
    source_edge=ssh_pipe_open(&server,16);
    sink_edge=ssh_pipe_open(&server,16);
    assert(source_edge&&sink_edge);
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
    clean();
}

static unsigned restart_wakes, lifetime;
void os_application_wake_main(void){++restart_wakes;}
unsigned board_session_lifetime(void){return lifetime;}

static void test_restart(void)
{
    struct ss_shared shared={0};
    struct conn k={.ring={.sh=&shared,.tx_prod=100}};
    atomic_store(&ssh.requested,2);
    ssh.answer=1;
    lifetime=A733_LIFETIME_RETURN;
    assert(!os_ssh_restart_allowed());
    ssh.request.allow_restart=1;
    lifetime=A733_LIFETIME_RESIDENT;
    assert(!os_ssh_restart_allowed());
    lifetime=A733_LIFETIME_RETURN;
    assert(os_ssh_restart_allowed());
    os_ssh_restart_reply();
    restart_progress(&k,20,false);
    assert(!ss_ssh_restart_requested());
    restart_progress(&k,0,false);
    atomic_store(&shared.tx_cons,99);
    restart_progress(&k,0,false);
    assert(!ss_ssh_restart_requested()&&!restart_wakes);
    atomic_store(&shared.tx_cons,100);
    restart_progress(&k,0,false);
    assert(ss_ssh_restart_requested()&&restart_wakes==1);
    atomic_store(&ssh.stop,1);
    assert(!os_ssh_restart_allowed());
    atomic_store(&ssh.stop,0);
}

int main(void)
{
    test_restart();
    server.config.pipe_alloc=pvPortMalloc;server.config.pipe_free=vPortFree;
    ssh.app_count=1;ssh.answer=1;ssh.requested=2;
    first.def=second.def=&os_python_command;
    assert(admit_pipeline(NULL,stages,2)==-EBUSY);clean();
    second=(struct ssh_cmd){.argc=2,.argv=words,.def=&relay};
    assert(admit_pipeline(NULL,stages,2)==-EBUSY);clean();
    start_pair(true);
    test_transfer();
    test_watch();
    test_cancel();
    test_internal_stages();
    puts("SSH app pipeline admission, timeout, direct transfer, watch, EOF and cancellation pass");
    return 0;
}
