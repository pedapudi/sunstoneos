/* The USB0 console (SS_HOST_CONSOLE_OP, include/sunstone_session.h): one shell command line at a time from the host,
 * run by the shell on a local channel (network/ssh/ssh.h ssh_local_*, network/ssh/ssh_session.c), with the output
 * passed to the USB0 owner through a ring. Every image links it and the shell; the SSH service, when linked, is the
 * shell's other transport and runs the same table.
 *
 * The commands run on this task, never on the USB0 owner's stack: the owner only copies the line in and the output
 * out. The task's stack is the build's proven bound for its entry (OS_TASK_STACK_WORDS, tools/task-stack-depth.py).
 * The table is the registry and log commands (apps/os/ssh-info.c), which read OS state and change nothing. A command
 * that streams (top, watch, log -i) runs while its host keeps asking (CONSOLE_HOST_GONE_US); log -f, whose follower
 * belongs to the SSH service,
 * refuses on a local channel.
 *
 * Ownership. usb0 is the USB0 owner task, console this task.
 *   state: usb0 moves IDLE to STARTING and FINISHED to IDLE; console moves STARTING to RUNNING and RUNNING to
 *   FINISHED. Each move publishes with release what its side wrote before it.
 *   line: written by usb0 in IDLE only, read by console in STARTING.
 *   ring: console writes at tail in RUNNING; usb0 reads at head; usb0 zeroes both in IDLE before STARTING.
 *   status: written by console before FINISHED.
 *   cancel: set by usb0 in any state; read by console in STARTING and RUNNING; cleared by console when it ends the
 *   command and by usb0 in IDLE before STARTING. */
#include "os.h"
#include "os-task.h"
#include "console.h"
#include "a733_rt_partition.h"
#include "ssh.h"
#include "ssh-info.h"
#include "sunstone_session.h"
#include "sunstone_net_memory.h"
#include "sunstone_deadline.h"
#include <sunstone_stack_callbacks.h>
#include <stdatomic.h>
#include <string.h>

/* Below the stop chain on the service core (USB0 and the supervisor at 4, the PMIC at 3, apps/os/main.patch); level
 * with the SD owner (2), which time slicing shares; above application tasks there (at most 1, apps/os/application.c). */
#define CONSOLE_PRIORITY 2u
/* One TinyUSB TX FIFO (CFG_TUD_VENDOR_TX_BUFSIZE): a reply page never waits on the ring for less than a FIFO. */
#define CONSOLE_RING 4096u
/* The engine's queue between a command and the ring. */
#define CONSOLE_OUT 1024u
/* A command still running when its host has not asked for one bulk wait and one transfer (SS_HOST_CONSOLE_WAIT_MS each,
 * include/sunstone_session.h) ends with status 124, as timeout(1) reports: its host has gone, and a streaming command
 * holds nothing past it. The run, RUN request or not, counts as an ask. */
#define CONSOLE_HOST_GONE_US (2u * 1000u * SS_HOST_CONSOLE_WAIT_MS)
#define CONSOLE_TIMED_OUT 124
/* The longest sleep between passes of a running command with no deadline of its own: how late CONSOLE_HOST_GONE_US
 * ends. */
#define CONSOLE_IDLE_POLL_US 1000000u

enum { IDLE, STARTING, RUNNING, FINISHED };
static struct {
    _Atomic unsigned state;
    _Atomic bool cancel;
    _Atomic int status;
    _Atomic size_t head, tail;
    size_t line_bytes;
    char line[SS_HOST_CONSOLE_LINE_MAX];
    uint8_t ring[CONSOLE_RING];
    struct ssh_server *server;
    struct ssh_conn *conn;
    /* When the host last asked for output (sunstone_deadline_now_us); written by usb0, read by console. */
    _Atomic uint64_t asked_us;
    /* The line's exit status once the engine has given it (ssh_local_poll frees the channel then); its last output may
     * still wait for room in the ring. SSH_CMD_MORE while the line runs. */
    int ended;
} console;
static TaskHandle_t console_task;
static StaticTask_t console_tcb;

static void *zalloc(void *ctx, size_t bytes)
{
    (void)ctx;
    void *p = sunstone_net_memory(bytes);
    if (p) memset(p, 0, bytes);
    return p;
}
static void release(void *ctx, void *p, size_t bytes)
{
    (void)ctx;
    (void)bytes;
    if (p) sunstone_net_memory_release(p);
}
static const struct ssh_env console_environment = { .alloc = zalloc, .release = release };

/* --- the USB0 owner's side ---------------------------------------------------------------------------------------- */

int os_console_begin(const char *line, size_t bytes)
{
    if (!console_task || !bytes || bytes > sizeof console.line) return -1;
    unsigned state = atomic_load_explicit(&console.state, memory_order_acquire);
    if (state == STARTING || state == RUNNING) {
        atomic_store_explicit(&console.cancel, true, memory_order_release);
        xTaskNotifyGive(console_task);
        return 0;
    }
    /* IDLE, or FINISHED: the console no longer touches the ring, the line or the flag. */
    memcpy(console.line, line, bytes);
    console.line_bytes = bytes;
    atomic_store_explicit(&console.head, 0, memory_order_relaxed);
    atomic_store_explicit(&console.tail, 0, memory_order_relaxed);
    atomic_store_explicit(&console.cancel, false, memory_order_relaxed);
    atomic_store_explicit(&console.asked_us, sunstone_deadline_now_us(), memory_order_relaxed);
    atomic_store_explicit(&console.state, STARTING, memory_order_release);
    xTaskNotifyGive(console_task);
    return 1;
}

void os_console_asked(void)
{
    atomic_store_explicit(&console.asked_us, sunstone_deadline_now_us(), memory_order_relaxed);
}

int os_console_output(uint8_t *out, size_t cap, size_t *taken)
{
    unsigned state = atomic_load_explicit(&console.state, memory_order_acquire);
    size_t head = atomic_load_explicit(&console.head, memory_order_relaxed);
    size_t tail = atomic_load_explicit(&console.tail, memory_order_acquire);
    size_t n = tail - head < cap ? tail - head : cap;
    for (size_t i = 0; i < n; ++i) out[i] = console.ring[(head + i) % CONSOLE_RING];
    atomic_store_explicit(&console.head, head + n, memory_order_release);
    *taken = n;
    if (n && console_task) xTaskNotifyGive(console_task);
    if (state != FINISHED || head + n != tail) return -1;
    atomic_store_explicit(&console.state, IDLE, memory_order_release);
    return atomic_load_explicit(&console.status, memory_order_relaxed);
}

void os_console_end(void)
{
    if (!console_task) return;
    unsigned state = atomic_load_explicit(&console.state, memory_order_acquire);
    if (state == FINISHED) atomic_store_explicit(&console.state, IDLE, memory_order_release);
    else if (state != IDLE) {
        atomic_store_explicit(&console.cancel, true, memory_order_release);
        xTaskNotifyGive(console_task);
    }
}

/* --- the console task --------------------------------------------------------------------------------------------- */

static void finish(int status)
{
    ssh_local_end(console.conn);
    atomic_store_explicit(&console.status, status, memory_order_relaxed);
    atomic_store_explicit(&console.cancel, false, memory_order_relaxed);
    atomic_store_explicit(&console.state, FINISHED, memory_order_release);
    os_usb0_notify();
}

/* Moves the engine's queued output into the ring; true when anything moved. */
static bool drain(void)
{
    const uint8_t *data;
    size_t queued = ssh_conn_output(console.conn, &data);
    size_t head = atomic_load_explicit(&console.head, memory_order_acquire);
    size_t tail = atomic_load_explicit(&console.tail, memory_order_relaxed);
    size_t n = CONSOLE_RING - (tail - head);
    if (n > queued) n = queued;
    for (size_t i = 0; i < n; ++i) console.ring[(tail + i) % CONSOLE_RING] = data[i];
    ssh_conn_sent(console.conn, n);
    atomic_store_explicit(&console.tail, tail + n, memory_order_release);
    if (n) os_usb0_notify();
    return n != 0;
}

static void step(void)
{
    unsigned state = atomic_load_explicit(&console.state, memory_order_acquire);
    uint64_t now = sunstone_deadline_now_us();
    if (state == STARTING) {
        console.ended = SSH_CMD_MORE;
        if (ssh_local_start(console.conn, console.line, console.line_bytes, now)) { finish(1); return; }
        atomic_store_explicit(&console.state, RUNNING, memory_order_release);
    } else if (state != RUNNING) return;
    if (atomic_load_explicit(&console.cancel, memory_order_acquire)) { finish(130); return; }
    /* The bound is on running the line; output of a line that has ended waits only for the host. An ask after now (from
     * the other core) is no silence. */
    uint64_t asked = atomic_load_explicit(&console.asked_us, memory_order_relaxed);
    if (console.ended == SSH_CMD_MORE && now > asked && now - asked >= CONSOLE_HOST_GONE_US) {
        finish(CONSOLE_TIMED_OUT);
        return;
    }
    for (;;) {
        uint64_t deadline = UINT64_MAX;
        if (console.ended == SSH_CMD_MORE) console.ended = ssh_local_poll(console.conn, now, &deadline);
        bool moved = drain();
        const uint8_t *rest;
        if (console.ended != SSH_CMD_MORE && !ssh_conn_output(console.conn, &rest)) { finish(console.ended); return; }
        if (!moved && deadline > now) {
            uint64_t until = atomic_load_explicit(&console.asked_us, memory_order_relaxed) + CONSOLE_HOST_GONE_US;
            if (deadline > until) deadline = until;
            if (deadline > now + CONSOLE_IDLE_POLL_US) deadline = now + CONSOLE_IDLE_POLL_US;
            TickType_t ticks = (TickType_t)((deadline - now + 999u) / 1000u * configTICK_RATE_HZ / 1000u);
            (void)ulTaskNotifyTake(pdTRUE, ticks ? ticks : 1);
            return;
        }
        now = sunstone_deadline_now_us();
        if (atomic_load_explicit(&console.cancel, memory_order_acquire)) { finish(130); return; }
    }
}

static void task(void *unused)
{
    (void)unused;
    for (;;) {
        unsigned state = atomic_load_explicit(&console.state, memory_order_acquire);
        if (state != STARTING && state != RUNNING) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        step();
    }
}

int os_console_task_privileged(void (*entry)(void *), void *context) { return !context && entry == task; }
int os_console_server(const struct ssh_server *server) { return server && server == console.server; }
int os_console_idle(void) { return atomic_load_explicit(&console.state, memory_order_acquire) == IDLE; }
int os_console_pins(struct a733_pin_handoff *pins) { return pins != NULL; }

/* A session without the USB0 grant has no host to serve: nothing starts. */
int os_console_start(void)
{
    if (!os_session_admitted()) return 0;
    if (!os_granted(OS_GRANT_USB0)) return 1;
    SS_STACK_TABLE(ssh_env.alloc, console_environment, alloc);
    SS_STACK_TABLE(ssh_env.release, console_environment, release);
    SS_STACK_TABLE(ssh_pipe.alloc, console_environment, alloc);
    SS_STACK_TABLE(ssh_pipe.release, console_environment, release);
    SS_STACK_ARRAY(ssh_command.step, os_ssh_info_commands, step);
    SS_STACK_ARRAY(ssh_command.stop, os_ssh_info_commands, stop);
    /* The console's server binds none of the shell's other callbacks: no pipeline admission or binding, no shell wake
     * (it polls on its own task), and no application pipe ends with their own wake or release. Only the SSH service binds
     * them (apps/os/ssh.c). */
    SS_STACK_TARGET(ssh_config.admit_pipeline, 0);
    SS_STACK_TARGET(ssh_config.bind_pipeline, 0);
    SS_STACK_TARGET(ssh_config.wake_shell, 0);
    SS_STACK_TARGET(ssh_pipe.wake, 0);
    SS_STACK_TARGET(ssh_pipe.release_ctx, 0);
    const struct ssh_config config = { .commands = os_ssh_info_commands, .command_count = os_ssh_info_command_count,
        .out_bytes = CONSOLE_OUT, .refresh_us = 1000000u };
    console.server = ssh_server_create_local(&console_environment, &config);
    console.conn = console.server ? ssh_local_open(console.server) : NULL;
    if (!console.conn) return 0;
    console_task = os_guarded_task_create_affinity(task, "os-console", 16u * 1024u / sizeof(StackType_t), NULL,
        CONSOLE_PRIORITY, &console_tcb, a733_rt_effective_service_mask());
    return console_task != NULL;
}
