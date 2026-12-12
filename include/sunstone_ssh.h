/* The SSH server, an OS service (docs/designs/ssh.md). An image has it when its application lists
 * sunstone-a733-os-ssh in LIBRARIES, and it serves once the application calls ss_ssh_serve: no call, no server. It runs
 * on the service cores and serves on the board's Wi-Fi network while the radio's serve stage keeps the network up
 * (apps/board/radio.h BOARD_RADIO_STAGE_SERVE). */
#ifndef SUNSTONE_SSH_H
#define SUNSTONE_SSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* An application command (docs/designs/ssh.md, "Application commands run on the application's cores"): a client runs
 * it by name, by exec or from the shell, and a task of the application takes each run with ss_ssh_accept. The name
 * replaces a built-in command of the same name. The service copies the name and help line during ss_ssh_serve. */
struct ss_ssh_command {
    const char *name;
    const char *help;                   /* one line for the shell's help command */
    /* For this first argument, discard unread channel input on completion or interrupt.
     * Set for commands that prompt for secrets so queued bytes cannot reach the shell editor. */
    const char *private_input_subcommand;
};

struct ss_ssh {
    uint16_t port;                      /* 0: 22 */
    /* Simultaneous opens the listener must hold while the service accepts them. TCP takes its pending-open limit here. */
    unsigned pending_opens;
    /* Bytes in each TCP ring. Size from the intended byte rate times the path's round-trip time. */
    uint32_t tcp_buffer_bytes;
    /* Largest received SSH wire packet, 0 for RFC 4253 section 6.1's mandatory 35,000 bytes. */
    uint32_t packet_bytes;
    /* The public keys that may log in, in OpenSSH's authorized_keys format; only ssh-ed25519 lines without options
     * grant. The server copies them during the call, so a session input (ss_grant()->regions) serves. */
    const void *authorized_keys;
    size_t authorized_keys_bytes;
    /* Finish the run when its last authenticated connection closes; the session needs a finish time. A resident
     * session with a finish time, a bench card boot, does this without the flag. */
    bool finish_on_logout;
    const struct ss_ssh_command *commands;
    size_t command_count;
    /* The card's files (docs/designs/ssh.md 8). With files > 0 the shell and SFTP serve the card's FAT32 partition
     * and can open up to files regular-file descriptors at once. The service mounts the volume before it answers.
     * A writable mount reserves files * file_buffer_bytes in addition to the volume's own memory. Each flush buffer
     * is a multiple of 512 bytes and holds one allocation unit (4 MiB on the boards' cards) plus what a client sends
     * during the card's slowest unit write, 0.75 s (include/sunstone_fs.h ss_fs_init_files).
     * A read-only mount serves a clean card and needs no flush pool. Writes require SUNSTONE_A733_OS_SD_WRITE
     * and ss_storage_enable. The application leaves the card to the service until ss_ssh_stop returns. */
    unsigned files;
    size_t file_buffer_bytes;
    /* Per-channel editor history and the interval for periodic commands, in bytes and microseconds. */
    size_t history_bytes;
    uint64_t refresh_us;
    /* Interpreter memory reserved when the service starts. Set all three to zero to omit the interpreter. */
    size_t python_heap_bytes, python_stack_bytes, python_ring_bytes;
    /* The application's main task can accept a request to drain the service and finish (reboot), in a returning
     * session or a resident one with a finish time. */
    unsigned allow_restart;
    /* Use /sunstone/ssh/host_key from the card, creating it on first use. Reload its authorized_keys at each
     * authentication. Requires files and an empty in-memory authorized_keys declaration. */
    bool card_identity;
};

/* 1 when the service has taken the configuration; it listens once the radio's network is up and serves until
 * ss_ssh_stop or the session's end. 0 when the image lacks the service, the call repeats, or the arguments are refused.
 * Negative when the card's files could not be served: bits 15:8 name the step (1 memory, 2 the flush buffer's
 * registration, 3 the card's device, 4 the partition, 5 the mount, 6 the file calls, 7 the provisioned host key, 8 the file worker)
 * and bits 7:0 hold the FAT32 status (include/fat32_rw.h FWR_) or errno.
 * The service then serves nothing. */
int ss_ssh_serve(const struct ss_ssh *config);
/* Ends the service: every connection ends, which closes its open files and removes unfinished replacements, and a
 * mounted volume is unmounted, its free-space hint and clean flag written. 1 when that succeeded, 0 when the unmount
 * failed or nothing was served. An application that gave the service the card calls it before ss_storage_close. */
int ss_ssh_stop(void);
/* True once logout or an authenticated reboot command requests the returning application's finish path. */
int ss_ssh_finish_requested(void);

/* One run of an application command. Its bytes move on two rings in the memory the accepting task gives: the input
 * ring holds what the client sent and the command has not read, the output ring what the command wrote and the client
 * has not taken. The input ring bounds the input rate to input_bytes per round trip, beside the channel's own window
 * (struct ssh_config channel_window); the output ring lets the command write while the cipher and the client's window
 * catch up. */
struct ss_ssh_run;
/* The memory a run needs: its shared indices (one 128-byte page header) and its two rings. */
#define SS_SSH_RUN_BYTES(input_bytes, output_bytes) (128u + (uint64_t)(input_bytes) + (uint64_t)(output_bytes))
/* Waits until until_us (sunstone_deadline_now_us) for the next run of one of the application's commands. memory, at
 * least SS_SSH_RUN_BYTES(input_bytes, output_bytes) bytes, 64-byte aligned, readable and writable (ss_memory_acquire),
 * belongs to the run until ss_ssh_exit returns. Returns the run with the index of its command in struct ss_ssh
 * commands and its words (argv[0] the command's name; they stay valid until ss_ssh_exit returns), or NULL at until_us,
 * for refused arguments, or when no server serves. Several tasks may accept; each run goes to one. */
struct ss_ssh_run *ss_ssh_accept(void *memory, uint32_t input_bytes, uint32_t output_bytes, uint64_t until_us,
                                 unsigned *command, int *argc, const char *const **argv);
/* Copies up to n bytes of input; 0 when none waits (see ss_ssh_state for its end). */
size_t ss_ssh_read(struct ss_ssh_run *run, void *data, size_t n);
/* True for direct terminal input and output. The command receives its input without echo. */
bool ss_ssh_terminal(const struct ss_ssh_run *run);
/* Copies up to n bytes of output into the output ring; returns the bytes taken, 0 when the ring is full or the run is
 * gone. On a terminal each line feed reaches the client as CR LF. */
size_t ss_ssh_write(struct ss_ssh_run *run, const void *data, size_t n);
#define SS_SSH_INPUT 1u                 /* wait: input to read, or the input's end */
#define SS_SSH_ROOM 2u                  /* wait: room in the output ring */
/* Waits until what is there, until the run is interrupted or gone, or until until_us. 1 when it returned for the
 * run, 0 at until_us. */
int ss_ssh_wait(struct ss_ssh_run *run, unsigned what, uint64_t until_us);
#define SS_SSH_INPUT_ENDED 1u           /* the client sent EOF and every input byte was read */
#define SS_SSH_INTERRUPTED 2u           /* Ctrl-C on a terminal, or the client's INT signal; it stays set */
#define SS_SSH_GONE 4u                  /* the channel closed or the connection dropped: writes take nothing */
unsigned ss_ssh_state(const struct ss_ssh_run *run);
/* Ends the run with status (0 to 255) after the output written so far: returns once that output has left the ring or
 * the run is gone, and the memory is the application's again. At the grant's finish_by_us it returns without that, and
 * the memory stays the run's to the session's end. The run must not be used afterwards. */
void ss_ssh_exit(struct ss_ssh_run *run, int status);

/* The board shell delegates its settings commands and startup bond restore to the OS service. */
int ss_ssh_board_setting(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until_us);
void ss_ssh_board_settings_restore(uint64_t until_us);

#endif
