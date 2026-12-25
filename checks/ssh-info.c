/* Exercise the production registry, log batch and shell step against a client
 * window one byte wide. Time advances only when the fixture allows it. */
#include "ssh-info.h"
#include "storage.h"
#include "ssh-status.h"
#include "wifi-status.h"
#include "usb-net.h"
#include "cpu-return.h"
#include "console.h"
#include "sunstone_obs_owner.h"
#include "sunstone_log_owner.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Fail only the allocation under test. The production command can retry the
 * next scan with its last successful baseline. */
void *__real_realloc(void *,size_t);
static bool fail_realloc;
static size_t realloc_calls, last_request;
static pthread_mutex_t wifi_lock = PTHREAD_MUTEX_INITIALIZER;
void deadline_host_enter(void) { assert(!pthread_mutex_lock(&wifi_lock)); }
void deadline_host_exit(void) { assert(!pthread_mutex_unlock(&wifi_lock)); }

static int wired;
static uint32_t lease;
int os_usb_net_address(uint32_t *ipv4) { *ipv4 = lease; return wired; }
static struct os_ssh_status ssh_status;
struct os_ssh_status os_ssh_status_read(void) { return ssh_status; }
void *__wrap_realloc(void *p, size_t n)
{
    ++realloc_calls;
    last_request = n;
    if (fail_realloc) { fail_realloc = false; return NULL; }
    return __real_realloc(p,n);
}

/* Count actual scanner visits and SDK schema copies across complete passes. */
static size_t path_visits, schema_copies;
const char *__real_os_obs_reader_path(const struct ss_obs_reader *, ss_obs_id *);
const char *__wrap_os_obs_reader_path(const struct ss_obs_reader *reader, ss_obs_id *id)
{
    ++path_visits;
    return __real_os_obs_reader_path(reader, id);
}
int __real_ss_obs_schema(struct ss_obs_reader *, struct ss_obs_buf *);
int __wrap_ss_obs_schema(struct ss_obs_reader *reader, struct ss_obs_buf *buf)
{
    ++schema_copies;
    return __real_ss_obs_schema(reader, buf);
}

#define COUNT(a) (sizeof(a) / sizeof(*(a)))
struct ssh_cmd {
    uint64_t state[4], now, wake;
    bool interrupted, local;
    void *ctx;
    struct ssh_server *server;
    unsigned argc;
    const char **argv;
    size_t used;
    char output[32768];
};
uint64_t *ssh_cmd_state(struct ssh_cmd *cmd) { return cmd->state; }
uint64_t ssh_cmd_now(const struct ssh_cmd *cmd) { return cmd->now; }
uint64_t ssh_cmd_refresh_us(const struct ssh_cmd *cmd) { (void)cmd; return 10; }
void ssh_cmd_wake_at(struct ssh_cmd *cmd, uint64_t deadline) { cmd->wake = deadline; }
bool ssh_cmd_interrupted(const struct ssh_cmd *cmd) { return cmd->interrupted; }
int ssh_cmd_argc(const struct ssh_cmd *cmd) { return (int)cmd->argc; }
bool ssh_cmd_local(const struct ssh_cmd *cmd) { return cmd->local; }
const char *ssh_cmd_arg(const struct ssh_cmd *cmd, int i)
{
    return (unsigned)i < cmd->argc ? cmd->argv[i] : NULL;
}
size_t ssh_cmd_write(struct ssh_cmd *cmd, const void *s, size_t n)
{
    assert(n && cmd->used + 1 < sizeof cmd->output);
    cmd->output[cmd->used++] = *(const char *)s;
    cmd->output[cmd->used] = 0;
    return 1;
}
size_t ssh_cmd_write_err(struct ssh_cmd *cmd, const void *s, size_t n) { return ssh_cmd_write(cmd, s, n); }
void *ssh_cmd_ctx(const struct ssh_cmd *cmd) { return cmd->ctx; }
/* The engine's (network/ssh/ssh_commands.c), for the production table's entry named by argv[0]. */
static const struct ssh_command *command(const char *name);
int ssh_cmd_usage(struct ssh_cmd *cmd)
{
    const struct ssh_command *def = command(cmd->argv[0]);
    const char *parts[] = {"usage: ", def->name, *def->usage ? " " : "", def->usage, "\n"};
    for (size_t i = 0; i < COUNT(parts); ++i)
        for (const char *p = parts[i]; *p; ++p) ssh_cmd_write(cmd, p, 1);
    return 2;
}
struct ssh_server *ssh_cmd_server(const struct ssh_cmd *cmd) { return cmd->server; }
/* The stop commands' collaborators: the console's server, the stop routine and SSH. */
static struct ssh_server *const console_server = (struct ssh_server *)&console_server;
int os_console_server(const struct ssh_server *s) { return s == console_server; }
static unsigned current = OS_STOP_NONE, requested, ssh_target = ~0u;
static bool serving;
int os_stop_acceptable(enum os_stop_target t) { return current == OS_STOP_NONE || (current == OS_STOP_HALT && t != OS_STOP_HALT); }
int os_stop_request(enum os_stop_target t) { assert(os_stop_acceptable(t)); requested = current = t; return 1; }
int os_ssh_restart_allowed(void) { return serving; }
void os_ssh_restart_reply(unsigned t) { ssh_target = t; }
static unsigned directory_locks;
void os_obs_directory_lock(void) { ++directory_locks; }
void os_obs_directory_unlock(void) {}
const char *os_obs_app_name(void) { return "robot"; }
bool os_obs_app_lifetime_ended(void) { return false; }
static uint64_t tick;
uint64_t os_log_ticks(void) { return ++tick; }
static unsigned armed, wakes;
void os_log_wake_local(void) { if (armed) ++wakes; }
int os_log_arm(struct ss_log_waiter *w, const struct ss_log_cursor *c)
{
    assert(!w->armed);
    if (os_log_local_changed(c)) return 0;
    w->armed = 1;
    ++armed;
    return 1;
}
void os_log_disarm(struct ss_log_waiter *w)
{
    assert(w->armed && armed);
    w->armed = 0;
    --armed;
}

static const struct ssh_command *command(const char *name)
{
    for (size_t i=0; i<os_ssh_info_command_count; ++i)
        if (!strcmp(name,os_ssh_info_commands[i].name)) return os_ssh_info_commands+i;
    abort();
}

static void run(struct ssh_cmd *cmd, int expected)
{
    const struct ssh_command *def = command(cmd->argv[0]);
    int rc;
    do {
        cmd->wake = UINT64_MAX;
        rc = def->step(cmd);
        if (rc == SSH_CMD_MORE && cmd->wake != UINT64_MAX) cmd->now = cmd->wake;
    } while (rc == SSH_CMD_MORE);
    assert(rc == expected && !cmd->state[0]);
}

#define ARGS(...) (const char *[]){__VA_ARGS__}
#define COMMAND(...) (struct ssh_cmd){.argv=ARGS(__VA_ARGS__), .argc=COUNT(ARGS(__VA_ARGS__))}
#define VALUE(n) (struct ss_obs_value){.present=true, .as.u64=(n)}

static void declare(struct ss_obs_writer *w, const char *path, const struct ss_obs_field *f, size_t count)
{
    struct ss_obs_def def = {.path=path, .schema={f,count}};
    assert(os_obs_register(&def,w) == 0);
}

static void set(struct ss_obs_writer *w, uint64_t t, const struct ss_obs_value *v, size_t count)
{
    struct ss_obs_sample sample = {.ticks=t, .frequency=1000, .values=v, .count=count};
    assert(ss_obs_publish(w,&sample) == 0);
}

struct completion { unsigned count; const char *want; };
static void complete(void *ctx, const char *name)
{
    struct completion *c = ctx;
    assert(!strcmp(c->want,name));
    ++c->count;
}

static void status(void)
{
    static const char *const levels[] = {"normal","critical"};
    static const struct ss_obs_field fields[] = {
        {.name="temperature",.type=SS_OBS_I64,.unit="m°C"},
        {.name="policy",.type=SS_OBS_ENUM,.labels=levels,.label_count=COUNT(levels)},
        {.name="fresh_until_us",.type=SS_OBS_U64,.unit="us"},
        {.name="stale",.type=SS_OBS_BOOL},
        {.name="extra",.type=SS_OBS_U64}
    };
    struct ss_obs_value reading[] = {
        {.present=true,.as.i64=INT64_MIN}, VALUE(1), VALUE(213), {.present=true,.as.boolean=false}, {0}
    };
    struct ss_obs_writer sensor={0}, app={0};
    declare(&sensor,"thermal/cpub",fields,COUNT(fields));
    set(&sensor,123,reading,COUNT(reading));
    struct ssh_cmd cmd = COMMAND("sensors");
    cmd.now = 213;
    run(&cmd,0);
    assert(strstr(cmd.output,"thermal/cpub temperature=-9223372036854775808 m°C policy=critical"));
    assert(strstr(cmd.output,"stale=false extra=unavailable expired=false sample_ticks=123\n"));
    cmd = COMMAND("sensors", "thermal");
    cmd.now = 214;
    run(&cmd,0);
    assert(strstr(cmd.output,"expired=true"));

    char payload[911];
    memset(payload,'x',sizeof payload);
    memcpy(payload,"\n\033\"\\",4);
    struct ss_obs_field field = {.name="value",.type=SS_OBS_STRING,.max_bytes=sizeof payload};
    struct ss_obs_schema schema = {&field,1};
    assert(!ss_app_obs_register("flight",&schema,&app));
    struct ss_obs_value value = {.present=true,.as.string={payload,sizeof payload}};
    set(&app,456,&value,1);
    cmd = COMMAND("info","app/robot/flight");
    run(&cmd,0);
    assert(strstr(cmd.output,"app/robot/flight value=\"\\x0a\\x1b\\\"\\\\xx"));
    assert(strlen(cmd.output)>sizeof payload && strstr(cmd.output,"\" sample_ticks=456\n"));
    struct completion c = {.want="app/robot/flight"};
    assert(os_ssh_info_complete(NULL,"info","app/ro",complete,&c) && c.count==1);
    assert(os_ssh_info_complete(NULL,"sensors","app",complete,&c) && c.count==1);
    assert(!os_ssh_info_complete(NULL,"echo","",complete,&c));
    ss_obs_retire(&app);
    cmd = COMMAND("info","app/robot/flight");
    run(&cmd,1);
    assert(!strcmp(cmd.output,"object not found\n"));
    ss_obs_retire(&sensor);

    const char *empty[] = {"ps","free","lsdev","lsusb","sensors","clocks","rails","rt","irqs","bt","accel"};
    for (size_t i=0; i<COUNT(empty); ++i) {
        cmd = COMMAND(empty[i]); run(&cmd,0);
        assert(!strcmp(cmd.output,"no objects\n"));
    }
    cmd = COMMAND("top","-i","1.0000001"); run(&cmd,2);
    assert(strstr(cmd.output,"usage:"));
}

static void drain(struct os_obs_view *v, char *out, size_t capacity)
{
    out[0] = 0;
    const char *line;
    size_t len, used=0;
    int rc;
    while ((rc=os_obs_view_next(v,&line,&len)) == 1) {
        assert(len < capacity-used);
        if (len) memcpy(out+used,line,len);
        used += len;
        out[used] = 0;
    }
    assert(rc==0);
}

static void sample(struct os_obs_view *v, char *out, size_t capacity)
{
    os_obs_view_begin(v);
    drain(v,out,capacity);
}

static void rates(void)
{
    struct ss_obs_field idle = {.name="idle_ticks",.type=SS_OBS_U64,.kind=SS_OBS_COUNTER,.unit="ticks"};
    struct ss_obs_field running = {.name="run_ticks",.type=SS_OBS_U64,.kind=SS_OBS_COUNTER,.unit="ticks"};
    struct ss_obs_field irq_fields[] = {
        {.name="outer_ticks",.type=SS_OBS_U64,.kind=SS_OBS_COUNTER,.unit="ticks"},
        {.name="count",.type=SS_OBS_U64,.kind=SS_OBS_COUNTER}
    };
    struct ss_obs_writer cpu={0}, task={0}, irq={0};
    declare(&cpu,"cpu/0",&idle,1);
    declare(&task,"task/4",&running,1);
    declare(&irq,"irq/1/27",irq_fields,COUNT(irq_fields));
    set(&cpu,100,&VALUE(30),1);
    set(&task,100,&VALUE(10),1);
    set(&irq,100,(struct ss_obs_value[]){VALUE(5),VALUE(8)},2);

    struct os_obs_view *slow=os_obs_view_open("top",NULL), *fast=os_obs_view_open("top",NULL);
    struct os_obs_view *stream=os_obs_view_open("top",NULL);
    assert(slow && fast && stream);
    os_obs_view_use_cursor(stream);
    char a[4096], b[4096], streamed[4096];
    sample(stream,streamed,sizeof streamed);
    sample(slow,a,sizeof a);
    assert(!*a && !*streamed);
    set(&cpu,150,&VALUE(55),1);
    set(&task,150,&VALUE(15),1);
    sample(fast,b,sizeof b);
    assert(!*b);
    set(&cpu,200,&VALUE(55),1);
    set(&task,200,&VALUE(30),1);
    set(&irq,200,(struct ss_obs_value[]){VALUE(7),VALUE(9)},2);
    unsigned before=directory_locks;
    size_t visits=path_visits, copies=schema_copies;
    sample(slow,a,sizeof a);
    sample(fast,b,sizeof b);
    assert(directory_locks==before);
    assert(path_visits-visits==6 && schema_copies==copies); /* Each viewer visits its three objects once. */
    sample(stream,streamed,sizeof streamed);
    /* Each streamed object requires an enumeration lock and a pin, plus one
     * end-of-class scan for each of the three classes. */
    assert(directory_locks-before==9 && !strcmp(a,streamed));
    assert(strstr(a,"cpu/0 busy=75.0%") && strstr(a,"task/4 cpu=20.0%"));
    assert(strstr(b,"cpu/0 busy=100.0%") && strstr(b,"task/4 cpu=30.0%"));
    assert(strstr(a,"irq/1/27 interval_count=1 cpu=2.0%"));
    const struct os_obs_scan *s=os_obs_view_scan(fast);
    assert(s->cpu_mask==1 && s->cpu_rows==1 && s->cpu0_idle_valid && s->cpu0_idle_ticks==55);
    assert(s->cpu0_sample_ticks==200);
    assert(s->task_rows==1 && s->irq_rows==1 && s->first_ticks==200 && s->last_ticks==200);
    set(&task,300,&VALUE(0),1);
    set(&irq,300,(struct ss_obs_value[]){VALUE(7),VALUE(9)},2);
    sample(slow,a,sizeof a);
    assert(strstr(a,"task/4 cpu=unavailable") && !strstr(a,"irq/1/27"));
    os_obs_view_begin(fast);
    ss_obs_retire(&task);
    declare(&task,"task/4",&running,1);
    set(&task,500,&VALUE(110),1);
    drain(fast,b,sizeof b);
    assert(!strstr(b,"task/4"));
    sample(fast,b,sizeof b);
    assert(strstr(b,"task/4 cpu=unavailable"));
    set(&task,UINT64_MAX,&VALUE(UINT64_MAX/2),1);
    sample(fast,b,sizeof b);
    assert(strstr(b,"task/4 cpu=50.0%"));
    os_obs_view_close(slow); os_obs_view_close(fast); os_obs_view_close(stream);
    struct ssh_cmd cmd=COMMAND("top","-i","0.000015","-n","3","task/4");
    run(&cmd,0);
    assert(cmd.now==45);
    ss_obs_retire(&cpu); ss_obs_retire(&irq); ss_obs_retire(&task);
}

static void rate_storage(void)
{
    const struct ss_obs_field ticks = {.name="run_ticks", .type=SS_OBS_U64, .kind=SS_OBS_COUNTER};
    struct ss_obs_writer rows[8] = {0};
    declare(rows,"task/0",&ticks,1);
    set(rows,100,&VALUE(10),1);
    struct os_obs_view *full = os_obs_view_open("top",NULL);
    assert(full);
    size_t calls = realloc_calls;
    os_obs_view_begin(full);
    assert(realloc_calls == calls + 1);
    size_t one = last_request;
    char out[4096]; drain(full,out,sizeof out);
    assert(!*out);
    for (size_t i=1; i<COUNT(rows); ++i) {
        char path[sizeof "task/7"];
        snprintf(path,sizeof path,"task/%zu",i);
        declare(&rows[i],path,&ticks,1);
    }
    set(rows,200,&VALUE(35),1);
    fail_realloc = true; os_obs_view_begin(full);
    const char *line; size_t n;
    assert(os_obs_view_next(full,&line,&n) == -ENOMEM && !fail_realloc);
    os_obs_view_begin(full);
    assert(last_request == COUNT(rows)*one);
    /* With the inventory and both sample buffers ready, the first visible
     * task grows the output text for its path. The retry uses the t=100
     * baseline even though the failed pass already sampled task/0 at t=200. */
    fail_realloc = true;
    int rc;
    do { rc=os_obs_view_next(full,&line,&n); } while (rc>0);
    assert(rc==-ENOMEM && !fail_realloc && last_request==sizeof "task/0");
    os_obs_view_begin(full);
    drain(full,out,sizeof out);
    assert(strstr(out,"task/0 cpu=25.0%") && strstr(out,"task/7 cpu=unavailable"));

    struct os_obs_view *one_task = os_obs_view_open("top","task/0");
    assert(one_task);
    calls = realloc_calls;
    os_obs_view_begin(one_task);
    assert(realloc_calls == calls); /* Other tasks need no space in this scan. */
    drain(one_task,out,sizeof out);
    set(rows,300,&VALUE(45),1);
    calls = realloc_calls;
    os_obs_view_begin(one_task);
    assert(realloc_calls == calls+1 && last_request == one);
    drain(one_task,out,sizeof out);
    assert(strstr(out,"task/0 cpu=10.0%") && !strstr(out,"task/1"));
    for (size_t i=1; i<COUNT(rows); ++i) ss_obs_retire(&rows[i]);
    calls = realloc_calls;
    os_obs_view_begin(full);
    assert(realloc_calls == calls); /* One row fits in the first baseline's buffer. */
    /* Stop the scan at its first completed task row. A retry measures from
     * the completed t=200 sample even though this pass had reached t=300. */
    do { assert(os_obs_view_next(full,&line,&n)==1); } while (!n);
    assert(strstr(line,"task/0 cpu=10.0%"));
    sample(full,out,sizeof out);
    assert(strstr(out,"task/0 cpu=10.0%") && !strstr(out,"task/1"));
    os_obs_view_close(one_task); os_obs_view_close(full);
    ss_obs_retire(rows);
}

static void until_asleep(struct ssh_cmd *cmd)
{
    const struct ssh_command *def = command("log");
    do {
        cmd->wake = UINT64_MAX;
        assert(def->step(cmd) == SSH_CMD_MORE);
    } while (cmd->wake <= cmd->now || cmd->wake==UINT64_MAX);
    assert(armed && cmd->wake==10);
}
static void logging(void)
{
    /* The fixture declares a live ring holding one long record. */
    char payload[514];
    memset(payload,'Z',sizeof payload);
    payload[0]='\n';
    static uint64_t live[SS_LOG_CORES][SS_LOG_RECORD_WORDS(sizeof payload)];
    static uint64_t prefix[SS_LOG_RECORD_WORDS(sizeof "before readers")];
    struct ss_log_storage storage = {live[0], COUNT(live[0]), COUNT(live[0])};
    os_log_storage_init(&storage,prefix,COUNT(prefix));
    os_log_boot_append(SS_LOG_INFO,"before readers"); os_log_boot_seal();
    assert(os_log_append(7,SS_LOG_INFO,SS_LOG_RADIO,"old",3)==1);
    assert(os_log_append(7,SS_LOG_INFO,SS_LOG_RADIO,payload,sizeof payload)==1);
    struct ssh_cmd cmd=COMMAND("dmesg");
    run(&cmd,0);
    assert(strstr(cmd.output,"before readers\n") && strstr(cmd.output,"core=7 seq=0 overwritten=1\n"));
    assert(strstr(cmd.output,"\\x0aZZ") && strlen(cmd.output)>sizeof payload);
    /* The follower belongs to the SSH service: the USB0 console's local channel is refused it. */
    cmd=COMMAND("log","-f");
    cmd.local=true;
    run(&cmd,2);
    assert(strstr(cmd.output,"log -f follows over SSH only\n") && !armed);
    cmd=COMMAND("log","-f");
    until_asleep(&cmd);
    size_t start=cmd.used;
    assert(os_log_append(7,SS_LOG_INFO,SS_LOG_RADIO,"remote",6)==1);
    assert(!wakes);
    until_asleep(&cmd);
    assert(cmd.used==start);
    cmd.now=cmd.wake;
    const struct ssh_command *def=command("log");
    while (!strstr(cmd.output+start,"remote\n") || !armed) assert(def->step(&cmd)==SSH_CMD_MORE);
    assert(os_log_append(0,SS_LOG_INFO,SS_LOG_SSH,"local",5)==1 && wakes==1);
    while (!strstr(cmd.output+start,"local\n") || !armed) assert(def->step(&cmd)==SSH_CMD_MORE);
    cmd.interrupted=true;
    assert(def->step(&cmd)==130 && !armed && !cmd.state[0]);
}
/* reboot, reboot usb and halt: the reply first, then the stop (console) or the reply's acknowledgment (SSH). */
static void stops(void)
{
    struct ssh_cmd cmd = COMMAND("reboot", "usb");
    cmd.server = console_server;
    const struct ssh_command *def = command("reboot");
    while ((cmd.wake = UINT64_MAX, def->step(&cmd)) == SSH_CMD_MORE) assert(!requested);
    assert(!strcmp(cmd.output, "rebooting to the USB loader\n") && requested == OS_STOP_REBOOT_USB);
    cmd = COMMAND("halt");
    cmd.server = console_server;
    cmd.ctx = (void *)1;
    current = requested = OS_STOP_NONE;
    while (command("halt")->step(&cmd) == SSH_CMD_MORE) {}
    assert(!strcmp(cmd.output, "halting\n") && requested == OS_STOP_HALT);
    cmd = COMMAND("halt");
    cmd.server = console_server;
    cmd.ctx = (void *)1;
    requested = 0;
    while (command("halt")->step(&cmd) == SSH_CMD_MORE) {}
    assert(!strcmp(cmd.output, "a stop is already running\n") && !requested);
    cmd = COMMAND("reboot", "now");
    while (def->step(&cmd) == SSH_CMD_MORE) {}
    assert(!strcmp(cmd.output, "usage: reboot [usb]\n"));
    /* Over SSH the stop waits for the reply's acknowledgment: the SSH service takes the target. */
    current = OS_STOP_NONE;
    cmd = COMMAND("reboot");
    while (def->step(&cmd) == SSH_CMD_MORE) {}
    assert(!strcmp(cmd.output, "unavailable in this session\n") && ssh_target == ~0u);
    serving = true;
    cmd = COMMAND("reboot");
    while (def->step(&cmd) == SSH_CMD_MORE) assert(ssh_target == ~0u);
    assert(!strcmp(cmd.output, "rebooting\n") && ssh_target == OS_STOP_REBOOT && !requested);
    cmd = COMMAND("reboot", "usb");
    cmd.server = console_server;
    current = requested = OS_STOP_NONE;
    while (def->step(&cmd) == SSH_CMD_MORE) {}
    assert(!strcmp(cmd.output, "rebooting to the USB loader\n") && requested == OS_STOP_REBOOT_USB);
}
/* Every command declares its usage, and refuses an argument it does not take with that usage on the error stream and
 * status 2 (the engine answers help, -h and --help from the same text: checks/ssh.py). */
static void usages(void)
{
    assert(os_console_command_count() == os_ssh_info_command_count);
    for (size_t i = 0; i < os_ssh_info_command_count; ++i) {
        const struct ssh_command *def = os_ssh_info_commands + i;
        assert(def->name && def->help && *def->help && def->usage);
        assert(strcmp(def->name, "setup"));
        struct ssh_cmd cmd = COMMAND(def->name, "bogus", "extra", "words");
        cmd.server = console_server;
        run(&cmd, 2);
        char expected[256];
        snprintf(expected, sizeof expected, "usage: %s%s%s\n", def->name, *def->usage ? " " : "", def->usage);
        assert(!strcmp(cmd.output, expected));
    }
}

/* A delayed owner reply, followed by a one-byte output window. */
static struct ss_volume_space space;
static bool pending, ready, mounted;
int os_storage_settled(void) { return 1; }
static int submit(void *ctx, const struct os_file_request *r, void **ticket)
{
    assert(!ctx && !pending && r->op == OS_FILE_SPACE);
    pending = true;
    *ticket = &space;
    return 0;
}
static int poll(void *ctx, void *ticket, struct os_file_request *out, long *result)
{
    assert(!ctx && pending && ticket == &space);
    if (!ready) return 0;
    pending = false;
    out->space = space;
    *result = 0;
    return 1;
}
static void cancel(void *ctx, void *ticket)
{
    assert(!ctx && pending && ticket == &space);
    pending = false;
}
const struct os_file_ops *os_storage_file_queue(void)
{
    static const struct os_file_ops ops = {.submit=submit, .poll=poll, .cancel=cancel};
    return mounted ? &ops : NULL;
}
static void df(void)
{
    struct ssh_cmd cmd = COMMAND("df");
    run(&cmd, 1);
    assert(!strcmp(cmd.output, "volume unavailable\n"));
    mounted = true;
    const struct ssh_command *def = command("df");
    cmd = COMMAND("df");
    assert(def->step(&cmd) == SSH_CMD_MORE && pending && !cmd.used);
    def->stop(&cmd);
    assert(!pending);
    cmd = COMMAND("df");
    cmd.local = true;
    assert(def->step(&cmd) == SSH_CMD_MORE && pending);
    ready = true;
    space = (struct ss_volume_space){.capacity_bytes=1ull<<36, .cluster_bytes=16384};
    run(&cmd, 0);
    assert(!strcmp(cmd.output, "/ capacity 68719476736 bytes\n  cluster 16384 bytes\n  available (estimate) unknown\n"));
    space.available_known = 1;
    space.available_bytes = 1ull<<34;
    cmd = COMMAND("df");
    run(&cmd, 0);
    assert(strstr(cmd.output, "available (estimate) 17179869184 bytes\n") && !pending);
}

static uint64_t probe_end;
uint64_t os_wifi_status_probe_start(uint64_t timeout_us, uint64_t *gen)
{
    *gen = 19;
    assert(timeout_us == 300000);
    return probe_end;
}
int os_wifi_status_probe_done(uint64_t gen) { assert(gen == 19); return !probe_end; }

/* The wifi command prints the radio owner's latest record. */
static void wifi(void)
{
    struct os_wifi_status s = {.phase = OS_WIFI_ONLINE, .ssid = "example-net", .ssid_bytes = 11, .has_signal = 1,
        .signal_dbm = -52, .frequency_mhz = 5180, .width_mhz = 80, .has_rate = 1, .rate_kbit = 866700,
        .address = 0xc0000214, .gateway = 0xc0000201, .online_since_us = 1000000, .saved_networks = 1};
    os_wifi_status_publish(&s);
    struct ssh_cmd cmd = COMMAND("wifi");
    cmd.now = 3661000000u;
    run(&cmd, 0);
    assert(strstr(cmd.output, "wifi0  online\n") && strstr(cmd.output, "example-net\n") && strstr(cmd.output, "-52 dBm"));
    assert(strstr(cmd.output, "192.0.2.20, gateway 192.0.2.1") && strstr(cmd.output, "1 h 1 min 0 s"));
    assert(strstr(cmd.output, "channel    36 (5 GHz, 80 MHz wide, 5180 MHz)\n") &&
           strstr(cmd.output, "866.7 Mbit/s expected") && strstr(cmd.output, "-52 dBm when it joined"));
    cmd = COMMAND("wifi", "status");
    probe_end = 300000;
    assert(command("wifi")->step(&cmd) == SSH_CMD_MORE && cmd.wake == probe_end);
    cmd.now = 15000; /* A completion notification runs the command ahead of the deadline. */
    probe_end = 0;
    run(&cmd, 0);
    assert(cmd.now == 15000);
    assert(strstr(cmd.output, "example-net"));
    cmd = COMMAND("wifi");
    probe_end = 300000;
    run(&cmd, 0);
    assert(cmd.now == probe_end);
    probe_end = 0;
    /* A probe's answer replaces the scan's values and says how old it is. */
    s.measured_us = 3660000000u; s.signal_dbm = -61; s.rate_measured = 1; s.rate_kbit = 600490;
    os_wifi_status_publish(&s);
    cmd = COMMAND("wifi"); cmd.now = 3661000000u; run(&cmd, 0);
    assert(strstr(cmd.output, "-61 dBm\n") && strstr(cmd.output, "600.4 Mbit/s, the last transmission's rate"));
    cmd = COMMAND("wifi"); cmd.now = 3700000000u; run(&cmd, 0);
    assert(strstr(cmd.output, "-61 dBm, measured 40 s ago"));
    /* Why the board is not online, and what to run, for each cause. */
    static const struct { struct os_wifi_status s; const char *text[3]; } offline[] = {
        {{.phase = OS_WIFI_NOT_STARTED}, {"wifi0  not started\n", "starts at the first network use", NULL}},
        {{.phase = OS_WIFI_WAITING, .cause = OS_WIFI_NO_SAVED_NETWORK}, {"no saved network\n", "check the Wi-Fi profile on the card", NULL}},
        {{.phase = OS_WIFI_WAITING, .cause = OS_WIFI_OUT_OF_RANGE, .ssid = "example-net", .ssid_bytes = 11, .saved_networks = 1},
         {"no saved network in range", "example-net\n", "move closer"}},
        {{.phase = OS_WIFI_WAITING, .cause = OS_WIFI_AUTH_FAILED, .auth_failed = 3, .saved_networks = 1},
         {"authentication failed", "authentication failed 3", "check the Wi-Fi profile"}},
        {{.phase = OS_WIFI_ONLINE, .reconnects = 2, .address = 0xc0000214, .online_since_us = 5, .disconnect_reason = 3,
          .received_bytes = 1234, .sent_bytes = 99}, {"2 reconnects", "reason code 3", "1234 bytes received, 99 bytes sent"}},
    };
    for (size_t i = 0; i < COUNT(offline); ++i) {
        os_wifi_status_publish(&offline[i].s);
        cmd = COMMAND("wifi");
        run(&cmd, 0);
        for (size_t j = 0; j < 3; ++j) assert(!offline[i].text[j] || strstr(cmd.output, offline[i].text[j]));
        assert(!strstr(cmd.output, "gateway") || offline[i].s.gateway);
    }
    struct text advice = {0};
    os_wifi_status_text(&advice, &offline[1].s, 0, OS_WIFI_USB_SETUP);
    assert(strstr(advice.s, "usb setup --ssid") && !strstr(advice.s, "wifi join"));
    free(advice.s);
    advice = (struct text){0};
    os_wifi_status_text(&advice, &offline[1].s, 0, OS_WIFI_SSH_SETTINGS);
    assert(strstr(advice.s, "wifi join") && !strstr(advice.s, "usb setup"));
    free(advice.s);
    cmd = COMMAND("wifi", "scan");  /* the settings verbs run over SSH (apps/os/ssh-wifi-settings.c) */
    run(&cmd, 2);
}

/* net prints the interface and counts the sockets by state with the listening ports; -a lists the sockets. */
static void net(void)
{
    static const char *const protocols[] = {"tcp", "udp"};
    static const char *const states[] = {"closed", "listen", "time-wait"};
    const struct ss_obs_field fields[] = {
        {"protocol", SS_OBS_ENUM, "", SS_OBS_GAUGE, "Transport protocol", 0, protocols, COUNT(protocols)},
        {"state", SS_OBS_ENUM, "", SS_OBS_GAUGE, "TCP connection state", 0, states, COUNT(states)},
        {"port", SS_OBS_U64, "", SS_OBS_GAUGE, "Local port", 0, NULL, 0},
    };
    struct ss_obs_writer sockets[4] = {{0}};
    const char *const paths[] = {"socket/1", "socket/2", "socket/3", "socket/4"};
    const struct ss_obs_value rows[4][3] = {
        {VALUE(0), VALUE(1), VALUE(22)}, {VALUE(0), VALUE(2), VALUE(0)}, {VALUE(0), VALUE(2), VALUE(0)},
        {VALUE(1), {0}, VALUE(5353)},
    };
    for (size_t i = 0; i < COUNT(sockets); ++i) {
        declare(&sockets[i], paths[i], fields, COUNT(fields));
        set(&sockets[i], 10, rows[i], COUNT(fields));
    }
    struct os_wifi_status s = {.phase = OS_WIFI_ONLINE, .address = 0xc0000214, .gateway = 0xc0000201, .dns = 0xc0000201,
        .received_bytes = 5, .sent_bytes = 7};
    os_wifi_status_publish(&s);
    ssh_status = (struct os_ssh_status){OS_SSH_LISTENING, 22, 0};
    struct ssh_cmd cmd = COMMAND("net");
    run(&cmd, 0);
    assert(strstr(cmd.output, "wifi0  online\n") && strstr(cmd.output, "192.0.2.20, gateway 192.0.2.1, dns 192.0.2.1"));
    assert(strstr(cmd.output, "sockets    4: 1 listen, 2 time-wait, 1 udp\n") && strstr(cmd.output, "listening  tcp 22\n"));
    assert(!strstr(cmd.output, "socket/"));
    assert(strstr(cmd.output, "ssh    listening on TCP port 22\n"));
    cmd = COMMAND("net", "-a");
    run(&cmd, 0);
    assert(strstr(cmd.output, "socket/2 protocol=tcp state=time-wait") && !strstr(cmd.output, "sockets    "));
    os_wifi_status_publish(&(struct os_wifi_status){.phase = OS_WIFI_ADDRESSING});
    cmd = COMMAND("net"); run(&cmd, 0);
    assert(strstr(cmd.output, "listening on TCP port 22, waiting for a Wi-Fi address\n"));
    os_wifi_status_publish(&(struct os_wifi_status){.phase = OS_WIFI_STOPPED, .cause = OS_WIFI_RADIO_FAILED});
    cmd = COMMAND("net"); run(&cmd, 0);
    assert(strstr(cmd.output, "unreachable while the radio is stopped\n"));
    wired = true;
    lease = 0xc0000203;
    cmd = COMMAND("net"); run(&cmd, 0);
    assert(strstr(cmd.output, "eth0   online\n") && strstr(cmd.output, "192.0.2.3") && !strstr(cmd.output, "wifi0"));
    lease = 0;
    cmd = COMMAND("net"); run(&cmd, 0);
    assert(strstr(cmd.output, "eth0   no address\n") && strstr(cmd.output, "waiting for an Ethernet address"));
    wired = -1;
    cmd = COMMAND("net"); run(&cmd, 0);
    assert(strstr(cmd.output, "eth0   stopped\n") && !strstr(cmd.output, "waiting for"));
    wired = 0;
    ssh_status = (struct os_ssh_status){OS_SSH_IDENTITY_FAILED, 2222, -1797};
    cmd = COMMAND("net"); run(&cmd, 0);
    assert(strstr(cmd.output, "startup failed: could not load or create /sunstone/ssh/host_key (port 2222) (error -1797)\n"));
    ssh_status = (struct os_ssh_status){OS_SSH_STOPPED, 22, 0};
    cmd = COMMAND("net"); run(&cmd, 0);
    assert(strstr(cmd.output, "the SSH service has stopped admitting sessions\n"));
    for (size_t i = 0; i < COUNT(sockets); ++i) ss_obs_retire(&sockets[i]);
}

static void *publish_wifi(void *arg)
{
    const struct os_wifi_status *states = arg;
    for (unsigned i = 0; i < 10000; ++i) os_wifi_status_publish(&states[i % 2]);
    return NULL;
}

static void wifi_snapshot(void)
{
    struct os_wifi_status states[2];
    memset(&states, 0, sizeof states);
    states[0].phase = OS_WIFI_ONLINE;
    states[0].address = 0xc0000214;
    states[0].online_since_us = 1000000;
    states[0].reconnects = 4;
    states[1].phase = OS_WIFI_WAITING;
    states[1].cause = OS_WIFI_LINK_LOST;
    states[1].reconnects = 3;
    os_wifi_status_publish(&states[0]);
    pthread_t writer;
    assert(!pthread_create(&writer, NULL, publish_wifi, states));
    for (unsigned i = 0; i < 10000; ++i) {
        struct os_wifi_status s;
        os_wifi_status_read(&s);
        assert(!memcmp(&s, &states[0], sizeof s) || !memcmp(&s, &states[1], sizeof s));
    }
    assert(!pthread_join(writer, NULL));
}

int main(void)
{
    df();
    net();
    usages();
    wifi();
    wifi_snapshot();
    stops();
    status();
    rates();
    rate_storage();
    logging();
    puts("PASS stop commands reply before they stop; registry status, private load samples, partial writes, boot log and follow deadlines");
    return 0;
}
