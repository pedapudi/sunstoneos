/* The USB0 console (apps/os/console.c) on the host: its task's step against the real SSH engine's local channel, with
 * a modeled clock, notifications and command table. The USB0 owner's side (os_console_begin, os_console_output,
 * os_console_end) is called as apps/os/usb0.c calls it; the task's loop is step() called after each notification. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The OS headers console.c includes, as far as it uses them. */
#define SUNSTONE_OS_H
#define SUNSTONE_OS_TASK_H
#define SUNSTONE_A733_RT_PARTITION_H
#define SUNSTONE_DEADLINE_H
#define SUNSTONE_OS_OBS_VIEW_H
#include "../apps/os/os-services.h"
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef struct { int unused; } StaticTask_t;
typedef uint64_t StackType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define portMAX_DELAY UINT32_MAX
#define configTICK_RATE_HZ 1000u
static unsigned gives, usb0_wakes, created;
static uint64_t clock_us;
static TickType_t slept;
static void xTaskNotifyGive(TaskHandle_t task) { assert(task); ++gives; }
static uint32_t ulTaskNotifyTake(int clear, TickType_t ticks) { (void)clear; slept = ticks; return 0; }
static void os_usb0_notify(void) { ++usb0_wakes; }
/* Each reading costs read_us, so a pass can start before a bound and end after it. */
static unsigned read_us;
static uint64_t sunstone_deadline_now_us(void) { uint64_t now = clock_us; clock_us += read_us; return now; }
static uint32_t a733_rt_effective_service_mask(void) { return 1; }
#define os_guarded_task_create_affinity(entry, name, words, arg, priority, tcb, affinity) \
    ((void)(entry), (void)(name), (void)(words), (void)(arg), (void)(priority), (void)(tcb), (void)(affinity), \
     ++created, (TaskHandle_t)(tcb))
#include "../apps/os/owner-memory.h"
void *os_owner_memory(uint64_t bytes, uint64_t align, unsigned attributes)
{
    assert(!align && attributes == OS_MEMORY_CACHED);
    return calloc(1, bytes);
}
int os_owner_private_memory_release(void *memory) { free(memory); return 1; }

/* The command table: "big" prints more than the engine queue and the ring hold, then exits 3; "stream" prints one
 * line per second until stopped. */
struct ssh_cmd;
static int big(struct ssh_cmd *cmd);
static int stream(struct ssh_cmd *cmd);
#include "../apps/os/console.c"
enum { BIG = 3 * CONSOLE_RING + 777 };
static int big(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    while (st[0] < BIG) {
        char c = (char)('A' + st[0] % 23);
        if (!ssh_cmd_write(cmd, &c, 1)) return SSH_CMD_MORE;
        ++st[0];
    }
    return 3;
}
static int stream(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    if (ssh_cmd_now(cmd) >= st[1]) {
        if (!ssh_cmd_write(cmd, "tick\n", 5)) return SSH_CMD_MORE;
        st[1] = ssh_cmd_now(cmd) + 1000000u;
    }
    ssh_cmd_wake_at(cmd, st[1]);
    return SSH_CMD_MORE;
}
const struct ssh_command os_ssh_info_commands[] = {
    { "big", "more output than the ring", big, NULL, NULL, NULL, NULL },
    { "stream", "a line a second", stream, NULL, NULL, NULL, NULL },
};
size_t os_console_command_count(void) { return sizeof os_ssh_info_commands / sizeof *os_ssh_info_commands; }

static uint8_t got[BIG + 64];
/* Runs LINE: the console steps and the USB0 owner takes PAGE bytes at a time, until the status. */
static int run(const char *line, size_t page, size_t *bytes)
{
    assert(os_console_begin(line, strlen(line)) == 1);
    size_t used = 0;
    for (unsigned pass = 0; pass < 100000; ++pass) {
        step();
        size_t n = 0;
        int status = os_console_output(got + used, page, &n);
        used += n;
        assert(used < sizeof got);
        if (status >= 0) { *bytes = used; return status; }
        clock_us += 1000;
    }
    abort();
}

int main(void)
{
    /* The console starts in every boot, as USB0 does. */
    assert(os_console_start() && created == 1);
    size_t n;
    /* All output reaches the owner before the status, though the line ends while the ring is full. */
    assert(run("big", 512, &n) == 3 && n == BIG);
    for (size_t i = 0; i < n; ++i) assert(got[i] == 'A' + i % 23);
    /* A shell error and an unknown command end with a status and a message. */
    assert(run("big 'open", 512, &n) == 2 && n);
    assert(run("nothing-here", 512, &n) > 0 && n);
    /* A streaming line runs while its host asks once a bulk wait (SS_HOST_CONSOLE_WAIT_MS); the sleeps between its
     * lines follow its own deadline. */
    uint64_t start = clock_us, asked = clock_us;
    assert(os_console_begin("stream", 6) == 1);
    size_t lines = 0;
    int status = -1;
    for (; clock_us - start < 10000000u; clock_us += 250000) {
        step();
        n = 0;
        status = os_console_output(got, sizeof got, &n);
        lines += n / 5;
        assert(status < 0 && slept <= CONSOLE_IDLE_POLL_US / 1000u);
        if ((clock_us - start) % (1000u * SS_HOST_CONSOLE_WAIT_MS) == 0) {
            os_console_asked();
            asked = clock_us;
        }
    }
    assert(lines >= 9);
    /* A host that stops asking has gone: the line ends with 124 once a wait and a transfer pass, at most one idle poll
     * late. */
    while (status < 0) {
        step();
        n = 0;
        status = os_console_output(got, sizeof got, &n);
        clock_us += 250000;
    }
    assert(status == CONSOLE_TIMED_OUT && clock_us - asked >= CONSOLE_HOST_GONE_US &&
           clock_us - asked <= CONSOLE_HOST_GONE_US + CONSOLE_IDLE_POLL_US + 250000u);
    /* The host's bound passes within one pass that has output to move: the line ends there, and no sleep is longer than
     * the idle poll. */
    assert(os_console_begin("stream", 6) == 1);
    step();
    clock_us = atomic_load(&console.asked_us) + CONSOLE_HOST_GONE_US - 1;
    read_us = 2;
    slept = 0;
    step();
    read_us = 0;
    assert(slept <= CONSOLE_IDLE_POLL_US / 1000u && atomic_load(&console.state) == FINISHED);
    while ((status = os_console_output(got, sizeof got, &n)) < 0) step();
    assert(status == CONSOLE_TIMED_OUT);
    /* A begin while a line runs cancels it (0, call again); the next begin starts the new line. */
    assert(os_console_begin("stream", 6) == 1);
    step();
    assert(os_console_begin("big", 3) == 0);
    step();
    n = 0;
    while ((status = os_console_output(got, sizeof got, &n)) < 0) step();
    assert(status == 130);
    assert(run("big", 4096, &n) == 3 && n == BIG);
    /* The owner's end cancels a running line and the console goes idle without a status. */
    assert(os_console_begin("stream", 6) == 1);
    step();
    os_console_end();
    step();
    assert(atomic_load(&console.state) == FINISHED);
    os_console_end();
    assert(atomic_load(&console.state) == IDLE && usb0_wakes);
    puts("PASS console: output before status, shell errors, the host-silence bound, cancel by begin and by end");
    return 0;
}
