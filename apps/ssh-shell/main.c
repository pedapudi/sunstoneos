/* ssh-shell: the application of the SSH server's board stages (docs/designs/ssh.md 11). It starts the SSH service
 * with the session's first input as authorized_keys and its one command, relay, then waits, as radio-scan does, until
 * the radio station has finished its serve stage (apps/board/radio.h BOARD_RADIO_STAGE_SERVE) or failed, and finishes
 * with the radio's summary and the relay's counts. A host logs in over the board's Wi-Fi while the serve stage keeps
 * the network up. DNS-SD publishes the service (tools/ssh_board.py).
 * It requires the radio device, which grants it the OS radio station.
 *
 * relay [STATUS] copies its input to its output in the application's relay task, on its own core, through the run's
 * rings (include/sunstone_ssh.h ss_ssh_accept), and exits with STATUS (0 without one) once its input has ended and its
 * output has left; at an interrupt it exits with 130, as a shell's command does at SIGINT.
 *
 * Built with SUNSTONE_A733_OS_SD_WRITE (SSH_SHELL_FILES), it also gives the service the card's FAT32 data partition for
 * SFTP and the shell's file commands: the session's first input is then the card's write bounds, which it enables
 * (ss_storage_enable) before ss_ssh_serve. If there is a second input it provides authorized_keys for the test;
 * with only the write bounds the service reads its host key and authorized_keys from the card. After the serve stage
 * the application stops the service, which unmounts the volume, and closes the card. */
#include "a733_counter_time.h"
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "sunstone_ssh.h"
#ifdef SUNSTONE_SYSINFO
#include "sunstone_obs.h"
#endif
#ifdef SSH_SHELL_FILES
#include "sunstone_storage.h"
#include "sunstone_board_name.h"
#include "wifi-settings.h"
#ifdef SSH_SHELL_BLUETOOTH
#include "bluetooth-settings.h"
#endif
#endif
#include "FreeRTOS.h"
#include "task.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* The network stack's 300 Mbit/s target at the 5 ms round trip measured on the SSH test link. */
#define TCP_BUFFER_BYTES (UINT64_C(300000000) * 5000u / (8u * 1000000u))
/* The board harness opens one TCP connection at a time. */
#define PENDING_OPENS 1u
/* The run's rings: the input ring bounds the input to 256 KiB per round trip, 420 Mbit/s at the 5 ms round trip
 * measured on the board's Wi-Fi; the output ring is the same size. */
#define RELAY_RING_BYTES (256u << 10)
#define RELAY_CORE 3u
#define RELAY_STACK_WORDS 2048u
/* The card's files: an upload that replaces a file holds two at once (the new file and, at its close, the original), and
 * a download beside it a third. Each buffer holds the card's 4 MiB allocation unit while the card writes the one before
 * it, plus 12 MiB that a client fills in the card's slowest unit write (0.75 s) at up to 16 MB/s, beyond this link's
 * rate (include/sunstone_fs.h ss_fs_init_files). */
#define FILES 3u
#define FILE_BUFFER_BYTES (16u << 20)

void ssh_shell_main(const struct ss_grant *grant);
void ssh_shell_init(void);

struct ssh_shell_result {
    uint32_t stage, failed, done, serving;
    uint32_t runs;          /* relay runs taken */
    uint32_t ended;         /* runs whose input ended and whose output left: the exit status the argument named */
    uint32_t interrupted;   /* runs ended by an interrupt, with 130 */
    uint32_t gone;          /* runs whose channel closed first; ss_ssh_exit freed each */
    int32_t answer;         /* ss_ssh_serve's: 1, 0, or the files step and status that failed (include/sunstone_ssh.h) */
    uint32_t enabled;       /* ss_storage_enable's result; 2 in an image without the card's files */
    uint32_t stopped;       /* ss_ssh_stop's: 1 when the service ended and its volume was unmounted clean */
    uint32_t closed;        /* ss_storage_close's result; 2 in an image without the card's files */
};
_Static_assert(sizeof(struct ssh_shell_result) == 48, "ssh-shell result size is the --result-bytes of its session");

enum shell_command { RELAY,
#ifdef SSH_SHELL_FILES
    WIFI, HOSTNAME,
#ifdef SSH_SHELL_BLUETOOTH
    BLUETOOTH,
#endif
#endif
};
static const struct ss_ssh_command commands[] = {
    [RELAY] = {.name="relay", .help="copy input to output in the application; exit with STATUS"},
#ifdef SSH_SHELL_FILES
    [WIFI] = {.name="wifi", .help="scan, join, forget or list Wi-Fi networks",
              .private_input_subcommand="join"},
    [HOSTNAME] = {.name="hostname", .help="show or change the board name"},
#ifdef SSH_SHELL_BLUETOOTH
    [BLUETOOTH] = {.name="bt", .help="scan, pair, forget or list Bluetooth devices"},
#endif
#endif
};
static struct ssh_shell_result result;
static uint64_t relay_until;
static StackType_t relay_stack[RELAY_STACK_WORDS];
static StaticTask_t relay_tcb;
SS_LINKED_TASKS(workers, relay_tcb);
static uint8_t buffer[16u << 10];

#ifdef SUNSTONE_SYSINFO
static struct ss_obs_writer fixture;

static void publish_fixture(void)
{
    static const struct ss_obs_field fields[] = {
        {.name = "payload_bytes", .type = SS_OBS_U64, .unit = "bytes", .meaning = "relay copy buffer size"},
        {.name = "relay_core", .type = SS_OBS_U64, .meaning = "core assigned to the relay task"}
    };
    const struct ss_obs_schema schema = {fields, sizeof fields / sizeof fields[0]};
    const struct ss_obs_value values[] = {
        {.present = true, .as.u64 = sizeof buffer},
        {.present = true, .as.u64 = RELAY_CORE}
    };
    const struct ss_obs_sample sample = {
        .ticks = ss_counter_ticks(), .frequency = a733_counter_time_frequency(),
        .values = values, .count = sizeof values / sizeof values[0]
    };
    if (ss_app_obs_register("fixture", &schema, &fixture) || ss_obs_publish(&fixture, &sample))
        ss_fail(5);
    struct {
        struct ss_obs_row row;
        struct ss_obs_cell cells[sizeof values / sizeof values[0]];
    } snapshot;
    struct ss_obs_buf copy = {.data = &snapshot, .capacity = sizeof snapshot};
    struct ss_obs_reader reader = {0};
    if (ss_obs_open(fixture.id, &reader)) ss_fail(6);
    int read_error = ss_obs_read(&reader, &copy);
    ss_obs_close(&reader);
    if (read_error || snapshot.row.id != fixture.id || snapshot.row.count != sample.count ||
        snapshot.row.ticks != sample.ticks || snapshot.row.frequency != sample.frequency) ss_fail(6);
    for (size_t i = 0; i < sample.count; ++i)
        if (!snapshot.cells[i].present || snapshot.cells[i].value != values[i].as.u64) ss_fail(6);
}
#endif

/* One run: moves bytes until the input ends with every byte written, an interrupt, or the channel's end. */
static int relay(struct ss_ssh_run *run, int status)
{
    size_t have = 0, sent = 0;
    for (;;) {
        int moved = 0;
        if (sent < have) {
            const size_t n = ss_ssh_write(run, buffer + sent, have - sent);
            sent += n;
            moved |= n != 0;
        }
        if (sent == have) {
            have = ss_ssh_read(run, buffer, sizeof buffer);
            sent = 0;
            moved |= have != 0;
        }
        const unsigned state = ss_ssh_state(run);
        if (state & SS_SSH_GONE) { ++result.gone; return 1; }
        if (state & SS_SSH_INTERRUPTED) { ++result.interrupted; return 130; }
        if (sent == have && (state & SS_SSH_INPUT_ENDED)) { ++result.ended; return status; }
        if (!moved && !ss_ssh_wait(run, sent < have ? SS_SSH_ROOM : SS_SSH_INPUT, relay_until)) {
            ++result.gone;  /* the session's work has ended */
            return 1;
        }
    }
}

static void relay_task(void *unused)
{
    (void)unused;
    void *memory = NULL;
    if (ss_memory_acquire(SS_SSH_RUN_BYTES(RELAY_RING_BYTES, RELAY_RING_BYTES), SS_MEMORY_READ | SS_MEMORY_WRITE,
                          &memory) != SS_MEMORY_OK)
        ss_fail(3);
    for (;;) {
        unsigned command;
        int argc;
        const char *const *argv;
        struct ss_ssh_run *run = ss_ssh_accept(memory, RELAY_RING_BYTES, RELAY_RING_BYTES, relay_until, &command,
                                               &argc, &argv);
        if (!run) break;  /* the session's work has ended */
        int status = 1;
        switch (command) {
        case RELAY:
            ++result.runs;
            status = relay(run, argc > 1 ? atoi(argv[1]) & 255 : 0);
            break;
#ifdef SSH_SHELL_FILES
        case WIFI:
            status = shell_wifi(run, argc, argv, relay_until);
            break;
        case HOSTNAME:
            if (argc > 2) shell_write(run, "usage: hostname [NAME]\n", relay_until);
            else {
                char name[64];
                if (os_ssh_hostname(name, argc == 2 ? argv[1] : NULL))
                    shell_write(run, "Hostname operation failed.\n", relay_until);
                else status = shell_write(run, name, relay_until) &&
                              shell_write(run, "\n", relay_until) ? 0 : 1;
            }
            break;
#ifdef SSH_SHELL_BLUETOOTH
        case BLUETOOTH:
            status = shell_bluetooth(run, argc, argv, relay_until);
            break;
#endif
#endif
        }
        ss_ssh_exit(run, status);
    }
    for (;;) vTaskSuspend(NULL);
}

void ssh_shell_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
static void wait_station(uint64_t until, struct ss_radio_status *status, bool allow_finish)
{
    for (;;) {
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_radio_status(status);
        if (a733_counter_time_us(ss_counter_ticks()) >= until) ss_fail(2);
        if (status->done) return;
        if (allow_finish && ss_ssh_finish_requested()) return;
        /* The main task keeps a service wake received before it registers this wait. */
        ss_wait_until(until);
    }
}

void ssh_shell_main(const struct ss_grant *grant)
{
    if (!grant || !grant->finish_by_us || !grant->region_count) ss_fail(2);
#ifdef SSH_SHELL_FILES
    const unsigned keys = 1;
#else
    const unsigned keys = 0;
#endif
    struct ss_ssh ssh = {.pending_opens = PENDING_OPENS,
                         .tcp_buffer_bytes = TCP_BUFFER_BYTES,
                         .commands = commands,
                         .command_count = sizeof commands / sizeof commands[0]};
    if (grant->region_count > keys) {
        ssh.authorized_keys = grant->regions[keys].base;
        ssh.authorized_keys_bytes = grant->regions[keys].bytes;
    } else {
        ssh.card_identity = true;
    }
    static const char bench[] = "bench-v1";
    ssh.finish_on_logout = grant->region_count > keys + 1 &&
        grant->regions[keys + 1].bytes == sizeof bench - 1 &&
        !memcmp(grant->regions[keys + 1].base, bench, sizeof bench - 1);
#ifdef SUNSTONE_MICROPYTHON
    /* The script retains 16 KiB of objects across GC. The rest of the heap holds the compiler,
     * module dictionaries, registry snapshots and collection temporaries. */
    ssh.python_heap_bytes = 256u << 10;
    ssh.python_stack_bytes = 32u << 10;
    ssh.python_ring_bytes = RELAY_RING_BYTES;
#endif
#ifdef SUNSTONE_SYSINFO
    ssh.allow_restart = 1;  /* The service admits this only in a returning session. */
    ssh.history_bytes = 512;  /* keep the fixture's editor commands and its partially typed line */
    ssh.refresh_us = 250000;  /* the shell's requested four samples per second */
    publish_fixture();
#endif
    result.enabled = result.closed = 2;
#ifdef SSH_SHELL_FILES
    result.enabled = (uint32_t)ss_storage_enable(grant->regions[0].base, grant->regions[0].bytes);
    if (result.enabled) {
        ssh.files = FILES;
        ssh.file_buffer_bytes = FILE_BUFFER_BYTES;
    }
#endif
    const uint64_t until = grant->finish_by_us;
    relay_until = until;
    if (result.enabled || !ssh.card_identity) result.answer = ss_ssh_serve(&ssh);
    result.serving = result.answer == 1;
    if (result.serving && !ss_task_create_static_affinity_set(relay_task, "relay", RELAY_STACK_WORDS, NULL, 2,
                                                              relay_stack, &relay_tcb, SS_CORE(RELAY_CORE)))
        ss_fail(4);
    struct ss_radio_status status;
    wait_station(until, &status, true);
    result.stopped = (uint32_t)ss_ssh_stop();
#ifdef SSH_SHELL_FILES
    result.closed = (uint32_t)ss_storage_close();   /* enabling opened the card even when it then refused */
#endif
    if (ss_ssh_finish_requested()) {
        if (!result.stopped || !result.closed) ss_fail(7);
        /* The drained service asked the network owner to fence this serve stage. */
        wait_station(until, &status, false);
    }
#ifdef SUNSTONE_SYSINFO
    ss_obs_retire(&fixture);
#endif
    result.stage = status.stage;
    result.failed = status.failed;
    result.done = status.done;
    ss_finish(&result, sizeof(result));
}
