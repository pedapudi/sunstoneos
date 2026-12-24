/* Registry commands run as nonblocking SSH steps. A step consumes at most
 * one object or log record; an SSH window can divide a row at any byte. */
#include "ssh-info.h"
#include "storage.h"
#include "obs-text.h"
#include "sunstone_log.h"
#include "cpu-return.h"
#include "console.h"
#include "wifi-status.h"
#include "ssh-status.h"
#include <string.h>

extern struct os_ssh_status os_ssh_status_read(void) __attribute__((weak));

const char *os_ssh_status_reason(unsigned phase)
{
    switch (phase) {
    case OS_SSH_OWNER_FAILED: return "could not start the SSH task";
    case OS_SSH_BAD_CONFIG: return "the application supplied invalid SSH settings";
    case OS_SSH_CONFIG_MEMORY: return "could not allocate the SSH configuration";
    case OS_SSH_CARD_UNAVAILABLE: return "the card volume for the SSH host key is unavailable";
    case OS_SSH_IDENTITY_FAILED: return "could not load or create /sunstone/ssh/host_key";
    case OS_SSH_PYTHON_FAILED: return "could not configure the SSH Python worker";
    case OS_SSH_ENTROPY_FAILED: return "could not initialize SSH entropy. Check the CE log in dmesg";
    case OS_SSH_SERVER_FAILED: return "could not create the SSH server";
    case OS_SSH_NETWORK_FAILED: return "the network stopped before opening the TCP listener. Run net and dmesg";
    case OS_SSH_LISTEN_FAILED: return "could not bind the TCP listener. Check the port and network memory";
    default: return NULL;
    }
}

#ifndef SUNSTONE_OMIT_RADIO
#include "usb-net.h"
static void ssh_status_text(struct text *t, bool wired, uint32_t address, bool stopped)
{
    word(t, "ssh    ");
    if (!os_ssh_status_read) { word(t, "unavailable in this image\n"); return; }
    const struct os_ssh_status ssh = os_ssh_status_read();
    const char *reason = os_ssh_status_reason(ssh.phase);
    if (reason) {
        word(t, "startup failed: "); word(t, reason);
        if (ssh.port) { word(t, " (port "); number(t, ssh.port); word(t, ")"); }
        if (ssh.detail < 0) { word(t, " (error -"); number(t, -(int64_t)ssh.detail); word(t, ")"); }
    } else {
        switch (ssh.phase) {
        case OS_SSH_IDLE: word(t, "disabled until the application calls ss_ssh_serve"); break;
        case OS_SSH_CONFIGURING: word(t, "checking the SSH configuration"); break;
        case OS_SSH_STARTING_SERVER: word(t, "starting the server"); break;
        case OS_SSH_OPENING_LISTENER:
            if (wired && stopped) { word(t, "USB Ethernet stopped before the listener opened"); break; }
            word(t, address ? "opening TCP port " : wired ? "waiting for Ethernet to open TCP port " :
                "waiting for Wi-Fi to open TCP port ");
            number(t, ssh.port);
            break;
        case OS_SSH_LISTENING:
            if (stopped) word(t, wired ? "unreachable while USB Ethernet is stopped" : "unreachable while the radio is stopped");
            else {
                word(t, "listening on TCP port "); number(t, ssh.port);
                if (!address) word(t, wired ? ", waiting for an Ethernet address" : ", waiting for a Wi-Fi address");
            }
            break;
        case OS_SSH_STOPPED: word(t, "the SSH service has stopped admitting sessions"); break;
        default: word(t, "state unavailable"); break;
        }
    }
    word(t, "\n");
}

#endif
struct info_run {
    struct os_obs_view *view;
    struct log_reader {
        struct ss_log_cursor cursor;
        struct ss_log_waiter waiter;
        struct ss_log_record record;
        char *payload;
        size_t capacity;
        struct text output;
        bool following, batch_open, armed;
    } *log;
    const char *pending;
    struct text head;   /* df output or the interface lines before the net socket summary */
    const struct os_file_ops *files;
    void *ticket;
    size_t bytes, sent;
    int status;
    bool error, waiting, rates, baseline, forever, usage, summary;
    uint64_t status_call;
    uint64_t interval_us, deadline_us, remaining;
};

static struct info_run *run_of(struct ssh_cmd *cmd)
{
    return (struct info_run *)(uintptr_t)ssh_cmd_state(cmd)[0];
}

static void stop(struct ssh_cmd *cmd)
{
    struct info_run *r = run_of(cmd);
    if (!r) return;
    if (r->log) {
        if (r->log->armed) os_log_disarm(&r->log->waiter);
        free(r->log->payload);
        free(r->log->output.s);
        free(r->log);
    }
    if (r->ticket) r->files->cancel(r->files->ctx, r->ticket);
    os_obs_view_close(r->view);
    free(r->head.s);
    free(r);
    ssh_cmd_state(cmd)[0] = 0;
}

/* Decimal seconds, down to the microsecond resolution of command deadlines. */
static bool decimal(const char **p, uint64_t *out)
{
    const char *s = *p;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        unsigned d = (unsigned)(*s++ - '0');
        if (v > (UINT64_MAX - d) / 10u) return false;
        v = v * 10u + d;
    }
    if (s == *p) return false;
    *p = s;
    *out = v;
    return true;
}

static bool interval(const char *p, uint64_t *out)
{
    uint64_t sec;
    if (!p || !decimal(&p, &sec) || sec > UINT64_MAX / 1000000u) return false;
    uint64_t fraction = 0;
    if (*p == '.') {
        ++p;
        if (*p < '0' || *p > '9') return false;
        for (unsigned place = 100000; place && *p >= '0' && *p <= '9'; place /= 10)
            fraction += place * (unsigned)(*p++ - '0');
    }
    if (*p || sec * 1000000u > UINT64_MAX - fraction) return false;
    *out = sec * 1000000u + fraction;
    return *out != 0;
}

static uint64_t next_period(uint64_t previous, uint64_t now, uint64_t period)
{
    /* Skip periods missed while output was blocked without accumulating
     * drift. Saturate when the clock cannot represent the next deadline. */
    uint64_t until = period - (now - previous) % period;
    return UINT64_MAX - now < until ? UINT64_MAX : now + until;
}

static void message(struct info_run *r, int status, const char *s)
{
    r->error = true;
    r->status = status;
    r->pending = s;
    r->bytes = strlen(s);
    r->sent = 0;
}

static void start(struct info_run *r, struct ssh_cmd *cmd)
{
    const char *name = ssh_cmd_arg(cmd, 0), *path = NULL;
    if (!strcmp(name, "df")) {
        if (ssh_cmd_argc(cmd) != 1) goto usage;
        /* The console also runs during mount. Never wait for storage in the shell task. */
        if (os_storage_settled()) r->files = os_storage_file_queue();
        struct os_file_request query = { .op = OS_FILE_SPACE };
        if (!r->files || r->files->submit(r->files->ctx, &query, &r->ticket))
            message(r, 1, "volume unavailable\n");
        return;
    }
    bool log = !strcmp(name, "log"), dmesg = !strcmp(name, "dmesg"), follow = false;
    bool timed = !strcmp(name, "top") || !strcmp(name, "accel");
    bool have_interval = false, have_count = false, net = !strcmp(name, "net"), all = false;
    r->forever = !strcmp(name, "top");
    r->remaining = 1;
    r->interval_us = ssh_cmd_refresh_us(cmd);
    for (int i = 1; i < ssh_cmd_argc(cmd); ++i) {
        const char *a = ssh_cmd_arg(cmd, i);
        if (log && !strcmp(a, "-f") && !follow) {
            follow = true;
        } else if (net && !strcmp(a, "-a") && !all) {
            all = true;
        } else if ((timed || log) && !strcmp(a, "-i") && !have_interval &&
                   interval(ssh_cmd_arg(cmd, ++i), &r->interval_us)) {
            have_interval = true;
        } else if (timed && !strcmp(a, "-n") && !have_count) {
            const char *value = ssh_cmd_arg(cmd, ++i);
            if (!value || !decimal(&value, &r->remaining) || *value || !r->remaining) goto usage;
            have_count = true;
            r->forever = false;
        } else if (!log && !dmesg && !path && *a && *a != '-') {
            path = a;
        } else goto usage;
    }
    if (log && have_interval && !follow) goto usage;
    /* The log has one follower per consumer (SS_LOG_FOLLOW_SSH), which belongs to the SSH service's task. */
    if (follow && ssh_cmd_local(cmd)) {
        message(r, 2, "log -f follows over SSH only\n");
        return;
    }
    if ((timed || follow) && !r->interval_us) {
        message(r, 2, "no refresh period declared: supply -i SECONDS\n");
        return;
    }
    r->deadline_us = ssh_cmd_now(cmd);
    if (log || dmesg) {
        r->log = calloc(1, sizeof *r->log);
        if (!r->log) { message(r, 1, "out of memory\n"); return; }
        r->log->following = follow;
    } else {
        r->view = os_obs_view_open(name, path);
        if (!r->view) { message(r, 1, "out of memory\n"); return; }
        r->rates = r->baseline = timed;
        /* net shows the interface and counts the sockets; -a or an object path shows the registry's rows. */
        if (net && !all && !path) {
            r->summary = true;
            os_obs_view_summarize(r->view);
        }
        os_obs_view_begin(r->view);
    }
    return;
usage:
    r->usage = true;
}

/* A quiet socket may never deliver another packet. Schedule continuation
 * explicitly when there is work independent of input or the client's window. */
static void resume(struct ssh_cmd *cmd) { ssh_cmd_wake_at(cmd, ssh_cmd_now(cmd)); }

static int next_view(struct info_run *r, struct ssh_cmd *cmd)
{
    uint64_t now = ssh_cmd_now(cmd);
    if (r->waiting) {
        if (now < r->deadline_us) { ssh_cmd_wake_at(cmd, r->deadline_us); return 1; }
        r->waiting = false;
        os_obs_view_begin(r->view);
    }
    os_obs_view_now(r->view, now);
    int rc = os_obs_view_next(r->view, &r->pending, &r->bytes);
    if (rc < 0) return rc;
    if (rc) { if (!r->bytes) resume(cmd); return 1; }
    if (!r->rates || (!r->baseline && !r->forever && !--r->remaining)) return 0;
    r->baseline = false;
    r->waiting = true;
    r->deadline_us = next_period(r->deadline_us, now, r->interval_us);
    ssh_cmd_wake_at(cmd, r->deadline_us);
    return 1;
}

static void log_line(struct log_reader *l)
{
    const struct ss_log_record *m = &l->record;
    struct text *t = &l->output;
    t->len = 0;
    word(t, "core="); number(t, m->core);
    if (m->kind == SS_LOG_OVERWRITTEN || m->kind == SS_LOG_DROPPED) {
        if (m->kind == SS_LOG_OVERWRITTEN) { word(t, " seq="); number(t, m->sequence); }
        word(t, m->kind == SS_LOG_OVERWRITTEN ? " overwritten=" : " dropped=");
        number(t, m->lost);
    } else {
        word(t, " seq="); number(t, m->sequence);
        word(t, " ticks="); number(t, m->ticks);
        word(t, " level="); number(t, m->level);
        word(t, " ");
        const char *name = ss_log_subsystem_name(m->subsystem);
        if (name) word(t, name);
        else number(t, m->subsystem);
        word(t, " ");
        if (m->length) printable(t, l->payload, m->length, false);
    }
    word(t, "\n");
}

static int next_log(struct info_run *r, struct ssh_cmd *cmd)
{
    struct log_reader *l = r->log;
    uint64_t now = ssh_cmd_now(cmd);
    if (r->waiting && now < r->deadline_us && (!l->armed || !os_log_local_changed(&l->cursor))) {
        ssh_cmd_wake_at(cmd, r->deadline_us);
        return 1;
    }
    r->waiting = false;
    if (l->armed) { os_log_disarm(&l->waiter); l->armed = false; }
    int rc = 0;
    if (!l->batch_open) {
        rc = ss_log_batch(&l->cursor);
        l->batch_open = rc == 0;
    }
    if (!rc) {
        rc = ss_log_next(&l->cursor, &l->record, l->payload, l->capacity);
        if (rc == -ENOSPC && l->record.length > l->capacity) {
            char *p = realloc(l->payload, l->record.length);
            if (!p) return -ENOMEM;
            l->payload = p;
            l->capacity = l->record.length;
            rc = ss_log_next(&l->cursor, &l->record, p, l->capacity);
            if (rc == -ENOSPC && l->record.length > l->capacity) {
                resume(cmd);
                return 1;
            }
        }
    }
    if (rc == 1) {
        log_line(l);
        if (l->output.error) return l->output.error;
        r->pending = l->output.s;
        r->bytes = l->output.len;
        return 1;
    }
    if (rc && rc != -EAGAIN) return rc;
    if (!rc) l->batch_open = false;
    if (!l->following && (!rc || !r->interval_us)) return rc;
    if (!rc) {
        l->armed = os_log_arm(&l->waiter, &l->cursor) == 1;
        if (!l->armed) { resume(cmd); return 1; }
    }
    r->waiting = true;
    if (now >= r->deadline_us) r->deadline_us = next_period(r->deadline_us, now, r->interval_us);
    ssh_cmd_wake_at(cmd, r->deadline_us);
    return 1;
}

#ifndef SUNSTONE_OMIT_RADIO
static int status_wait(struct ssh_cmd *cmd, uint64_t *deadline);
#endif

static void send_head(struct info_run *r)
{
    if (r->head.error) message(r, 1, "out of memory\n");
    else { r->pending = r->head.s; r->bytes = r->head.len; }
}

static int step(struct ssh_cmd *cmd)
{
    if (ssh_cmd_interrupted(cmd)) { stop(cmd); return 130; }
    struct info_run *r = run_of(cmd);
    if (!r) {
        r = calloc(1, sizeof *r);
        if (!r) return 1;
        ssh_cmd_state(cmd)[0] = (uintptr_t)r;
        start(r, cmd);
    }
    if (r->usage) {
        int rc = ssh_cmd_usage(cmd);
        if (rc != SSH_CMD_MORE) stop(cmd);
        return rc;
    }
    if (r->ticket) {
        struct os_file_request reply;
        long result;
        if (!r->files->poll(r->files->ctx, r->ticket, &reply, &result)) return SSH_CMD_MORE;
        r->ticket = NULL;
        if (result) message(r, 1, "volume unavailable\n");
        else {
            word(&r->head, "/ capacity "); number(&r->head, reply.space.capacity_bytes);
            word(&r->head, " bytes\n  cluster "); number(&r->head, reply.space.cluster_bytes);
            word(&r->head, " bytes\n  available (estimate) ");
            if (reply.space.available_known) { number(&r->head, reply.space.available_bytes); word(&r->head, " bytes\n"); }
            else word(&r->head, "unknown\n");
            send_head(r);
        }
    }
#ifndef SUNSTONE_OMIT_RADIO
    if (r->summary) {
        /* Read the interface and listener state before listing sockets. */
        uint32_t address;
        int wired = os_usb_net_address(&address);
        if (wired) {
            if (wired < 0) word(&r->head, "eth0   stopped\n");
            else os_ethernet_status_text(&r->head, address);
            ssh_status_text(&r->head, true, address, wired < 0);
        } else {
            if (status_wait(cmd, &r->status_call)) return SSH_CMD_MORE;
            struct os_wifi_status status;
            os_wifi_status_read(&status);
            os_net_status_text(&r->head, &status);
            ssh_status_text(&r->head, false, status.address, status.phase == OS_WIFI_STOPPED);
        }
        r->summary = false;
        send_head(r);
    }
#endif
    if (!r->bytes) {
        int rc = r->log ? next_log(r, cmd) : next_view(r, cmd);
        if (rc == 0) { stop(cmd); return 0; }
        if (rc < 0) {
            message(r, 1, rc == -ENOENT ? "object not found\n" :
                    rc == -EAGAIN ? "sample temporarily busy\n" :
                    rc == -ENOMEM ? "out of memory\n" : "system information unavailable\n");
        }
    }
    if (r->bytes) {
        size_t n = r->error ? ssh_cmd_write_err(cmd, r->pending + r->sent, r->bytes - r->sent) :
                              ssh_cmd_write(cmd, r->pending + r->sent, r->bytes - r->sent);
        r->sent += n;
        if (r->sent == r->bytes) {
            r->sent = r->bytes = 0;
            if (r->error || r->files) { int status = r->status; stop(cmd); return status; }
            resume(cmd);
        }
    }
    return SSH_CMD_MORE;
}

/* reboot, reboot usb and halt (power-plan D1), from the USB0 console or SSH. The reply goes first: the console's stop
 * is taken once the reply is queued, and the reset waits for USB0 to deliver it (apps/os/cpu-return.c); SSH's once the
 * client has acknowledged it or the connection's RTO has passed (apps/os/ssh.c restart_progress). State: [0] the
 * reply, [1] bytes of it sent, [2] its status plus one. */
extern int os_ssh_restart_allowed(void) __attribute__((weak));
extern void os_ssh_restart_reply(unsigned target) __attribute__((weak));
extern int os_console_setup(struct ssh_cmd *cmd) __attribute__((weak));
static const char *const stop_replies[] = {
    NULL, "unavailable in this session\n", "a stop is already running\n",
    "rebooting\n", "rebooting to the USB loader\n", "halting\n",
};
static int stop_step(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    const bool halt = ssh_cmd_ctx(cmd) != NULL, console = os_console_server(ssh_cmd_server(cmd));
    const int argc = ssh_cmd_argc(cmd);
    const bool usb = !halt && argc == 2 && !strcmp(ssh_cmd_arg(cmd, 1), "usb");
    const enum os_stop_target target = halt ? OS_STOP_HALT : usb ? OS_STOP_REBOOT_USB : OS_STOP_REBOOT;
    if (!st[2]) {
        unsigned reply, status = 1;
        if (argc != 1 && !usb) reply = 0;
        else if (!console && !(os_ssh_restart_allowed && os_ssh_restart_allowed())) reply = 1;
        else if (!os_stop_acceptable(target)) reply = 2;
        else reply = target == OS_STOP_HALT ? 5 : usb ? 4 : 3, status = 0;
        st[0] = reply;
        st[2] = status + 1;
    }
    if (!stop_replies[st[0]]) return ssh_cmd_usage(cmd);
    const char *line = stop_replies[st[0]];
    const size_t length = strlen(line);
    const int status = (int)st[2] - 1;
    st[1] += status ? ssh_cmd_write_err(cmd, line + st[1], length - st[1]) : ssh_cmd_write(cmd, line + st[1], length - st[1]);
    if (st[1] < length) return SSH_CMD_MORE;
    if (!status) {
        if (console) (void)os_stop_request(target);
        else os_ssh_restart_reply(target);
    }
    return status;
}

#ifndef SUNSTONE_OMIT_RADIO
/* The Wi-Fi status over the USB0 console. Over SSH the board's `wifi` (apps/os/ssh-settings.c) replaces it and still answers `status`;
 * this one stays for an image that links the service without the board's commands. The text of
 * apps/os/wifi-status.c from the radio owner's latest record. state[0]: the text, state[1]: bytes written. The
 * settings verbs (scan, list, join, forget) run only over SSH (apps/os/ssh-wifi-settings.c). */
static void wifi_stop(struct ssh_cmd *cmd)
{
    struct text *t = (struct text *)(uintptr_t)ssh_cmd_state(cmd)[0];
    if (!t) return;
    free(t->s);
    free(t);
    ssh_cmd_state(cmd)[0] = 0;
}

/* wifi and net ask the radio owner to publish the record (apps/os/wifi-probe.c); the step polls for the owner's answer and
 * never blocks. *deadline: the call's, 0 before the ask and 1 when there was nothing to ask. The call is absent from the host
 * check's build, which publishes the record itself. */
extern uint64_t os_wifi_status_probe_start(uint64_t) __attribute__((weak));
extern int os_wifi_status_probe_done(void) __attribute__((weak));
#define WIFI_PROBE_US 300000u
#define WIFI_POLL_US 10000u

/* SSH_CMD_MORE while the call is out, else 0. */
static int status_wait(struct ssh_cmd *cmd, uint64_t *deadline)
{
    if (!*deadline) *deadline = os_wifi_status_probe_start ? os_wifi_status_probe_start(WIFI_PROBE_US) : 0;
    if (!*deadline) *deadline = 1;
    if (*deadline == 1 || os_wifi_status_probe_done() || ssh_cmd_now(cmd) >= *deadline) return 0;
    ssh_cmd_wake_at(cmd, ssh_cmd_now(cmd) + WIFI_POLL_US);
    return SSH_CMD_MORE;
}

static int wifi_step(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    if (ssh_cmd_interrupted(cmd)) { wifi_stop(cmd); return 130; }
    struct text *t = (struct text *)(uintptr_t)st[0];
    if (!t) {
        const int argc = ssh_cmd_argc(cmd);
        if (argc > 2 || (argc == 2 && strcmp(ssh_cmd_arg(cmd, 1), "status"))) return ssh_cmd_usage(cmd);
        if (status_wait(cmd, &st[2])) return SSH_CMD_MORE;
        struct os_wifi_status status;
        t = calloc(1, sizeof *t);
        if (!t) return 1;
        st[0] = (uintptr_t)t;
        os_wifi_status_read(&status);
        os_wifi_status_text(t, &status, ssh_cmd_now(cmd), os_console_setup ? OS_WIFI_USB_SETUP : OS_WIFI_READ_ONLY);
        if (t->error) { wifi_stop(cmd); return 1; }
    }
    st[1] += ssh_cmd_write(cmd, t->s + st[1], t->len - st[1]);
    if (st[1] < t->len) return SSH_CMD_MORE;
    wifi_stop(cmd);
    return 0;
}

#endif
#define VIEW "[OBJECT]"
#define CMD(label, description, arguments) {.name=label, .help=description, .step=step, .stop=stop, .usage=arguments}
const struct ssh_command os_ssh_info_commands[] = {
    CMD("info", "show a registry object or every object under a path, including app objects", VIEW),
    CMD("ps", "list tasks and their states", VIEW),
    CMD("top", "follow CPU, task and interrupt load", "[-i SECONDS] [-n SAMPLES] [OBJECT]"),
    CMD("free", "show allocator and heap usage", VIEW),
    CMD("df", "show volume capacity, cluster size and estimated available bytes", ""),
    CMD("lsdev", "list linked devices and accelerators", VIEW),
    CMD("lsusb", "list attached USB devices", VIEW),
    CMD("sensors", "read sensor values and freshness", VIEW),
    CMD("clocks", "read clock rates", VIEW),
    CMD("rails", "read supply settings", VIEW),
    CMD("rt", "show real-time wake, jitter and deadline statistics", VIEW),
    CMD("irqs", "list interrupt counts and handler time by core", VIEW),
    CMD("accel", "sample accelerator utilisation", "[-i SECONDS] [-n SAMPLES] [OBJECT]"),
#ifndef SUNSTONE_OMIT_RADIO
    CMD("net", "show Wi-Fi, SSH service status and socket counts; -a lists every socket", "[-a] [OBJECT]"),
    {.name="wifi", .help="show the Wi-Fi network, signal, channel, address and time online",
     .step=wifi_step, .stop=wifi_stop, .usage="[status]"},
#endif
#ifndef SUNSTONE_OMIT_BLUETOOTH
    CMD("bt", "show Bluetooth controller state", VIEW),
#endif
    CMD("dmesg", "show retained boot and runtime messages", ""),
    CMD("log", "read the log (follow with -f over SSH only)", "[-f [-i SECONDS]]"),
    {.name="reboot", .help="stop the board and boot the card again; reboot usb returns to the USB loader", .step=stop_step, .usage="[usb]"},
    {.name="halt", .help="stop the board's work and wait, the LED flashing slowly", .step=stop_step, .ctx=(void *)1, .usage=""},
    /* Only the local console can include this last command. */
    {.name="setup", .help="over USB only: save a network, a login key, the board name or the locale", .step=os_console_setup,
     .usage="wifi NAME SSID PMK-HEX | key ssh-ed25519 BASE64 | name NAME | locale ll_CC|ll|none"},
};
const size_t os_ssh_info_command_count = sizeof os_ssh_info_commands / sizeof *os_ssh_info_commands - 1;

size_t os_console_command_count(void)
{
    return os_ssh_info_command_count + (os_console_setup != NULL);
}
