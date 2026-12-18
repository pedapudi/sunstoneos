/* SunstoneOS SSH server engine (docs/designs/ssh.md).
 *
 * The engine knows nothing of the operating system or the TCP: the caller passes it the bytes that arrived on a
 * connection with a monotonic clock in microseconds, and takes the bytes it has to send. It implements the transport
 * (RFC 4253) with curve25519-sha256, ssh-ed25519 and chacha20-poly1305@openssh.com, public-key authentication
 * (RFC 4252) and session channels (RFC 4254) that run commands from one table, either from a shell's command line or
 * from an exec request. Every connection's state is in its own object; nothing here keeps global state or a periodic
 * timer. */
#ifndef SUNSTONE_NETWORK_SSH_H
#define SUNSTONE_NETWORK_SSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ssh_server;
struct ssh_conn;
struct ssh_cmd;

/* A command: a name in the server's table, run by a shell line or an exec request. step is called when the command
 * starts and again whenever it may make progress: input arrived or ended, the client's window opened, an interrupt,
 * or its deadline passed. It returns SSH_CMD_MORE to be called again, or the exit status, 0 to 255. A step never
 * blocks. */
#define SSH_CMD_MORE (-1)
struct ssh_command {
    const char *name;
    const char *help;           /* One line for the shell's help command. */
    int (*step)(struct ssh_cmd *cmd);
    void *ctx;                  /* Passed back by ssh_cmd_ctx. */
    /* Called once, or NULL, when the channel ends while the command runs (the client closed it, or the connection
     * ended): step is not called again, and the command's state goes with the channel. */
    void (*stop)(struct ssh_cmd *cmd);
    const char *private_input_subcommand;
    /* The command's arguments as a usage line shows them after its name ("[-i SECONDS] [OBJECT]"; "" for none), or NULL
     * for a command that takes any words (echo). With it the shell answers `NAME help`, `NAME -h` and `NAME --help` itself
     * with the usage and the help line, and `help NAME` the same; a command that rejects its arguments calls
     * ssh_cmd_usage. So a command's one usage text serves all three. A file or host named help is spelled ./help. */
    const char *usage;
};

/* A pipeline edge has one producer and one consumer. A worker retains its borrowed edge
 * before leaving the SSH task, and releases it after its last access. Each span remains
 * valid until its own side advances the index. NULL means the outer SSH channel. */
struct ssh_pipe;
struct ssh_pipe *ssh_cmd_pipe(const struct ssh_cmd *, bool output);
void ssh_cmd_require_pipe(struct ssh_cmd *, bool output, size_t bytes);
/* The application worker uses both command streams from its own address space. */
void ssh_cmd_application_io(struct ssh_cmd *, size_t input_bytes, size_t output_bytes);
struct ssh_pipe *ssh_pipe_open(struct ssh_server *, size_t bytes);
void ssh_pipe_end(struct ssh_pipe *, bool output);
uint64_t ssh_pipe_index(const struct ssh_pipe *, bool output);
size_t ssh_pipe_capacity(const struct ssh_pipe *);
size_t ssh_pipe_available(const struct ssh_pipe *, bool output);
size_t ssh_pipe_read(struct ssh_pipe *, void *data, size_t bytes);
size_t ssh_pipe_write(struct ssh_pipe *, const void *data, size_t bytes);
void ssh_pipe_retain(struct ssh_pipe *);
void ssh_pipe_release(struct ssh_pipe *);
size_t ssh_pipe_peek(struct ssh_pipe *, const uint8_t **);
void ssh_pipe_consume(struct ssh_pipe *, size_t);
size_t ssh_pipe_reserve(struct ssh_pipe *, uint8_t **);
void ssh_pipe_commit(struct ssh_pipe *, size_t);
bool ssh_pipe_eof(const struct ssh_pipe *);
bool ssh_pipe_broken(const struct ssh_pipe *);
/* Bind a worker's wake once before it starts. The context lives until release_ctx is
 * called after both endpoints drain. Arm then recheck immediately before sleeping. */
int ssh_pipe_bind_wake(struct ssh_pipe *, bool output, void (*wake)(void *), void *ctx,
                       void (*release_ctx)(void *));
void *ssh_pipe_wake_ctx(const struct ssh_pipe *, bool output);
bool ssh_pipe_arm(struct ssh_pipe *, bool output);
void ssh_pipe_disarm(struct ssh_pipe *, bool output);
const struct ssh_command *ssh_cmd_definition(const struct ssh_cmd *);
uint64_t ssh_cmd_refresh_us(const struct ssh_cmd *);
const char *ssh_cmd_cwd(const struct ssh_cmd *);
char *ssh_cmd_path(struct ssh_cmd *, const char *path);
void ssh_cmd_free_path(struct ssh_cmd *, char *);
int ssh_cmd_set_cwd(struct ssh_cmd *, const char *normalized);

/* What a running command sees. Output goes to the channel within the client's window; input is the channel's data. */
size_t ssh_cmd_write(struct ssh_cmd *cmd, const void *data, size_t n);     /* Standard output; returns bytes taken. */
size_t ssh_cmd_write_err(struct ssh_cmd *cmd, const void *data, size_t n); /* Standard error (extended data 1). */
size_t ssh_cmd_room(const struct ssh_cmd *cmd);    /* Output bytes the next write takes at least. */
size_t ssh_cmd_read(struct ssh_cmd *cmd, void *data, size_t n);            /* Standard input. */
size_t ssh_cmd_readable(const struct ssh_cmd *cmd);
bool ssh_cmd_terminal(const struct ssh_cmd *cmd);  /* The channel has a PTY. */
bool ssh_cmd_input_ended(const struct ssh_cmd *cmd); /* The client sent EOF and every input byte was read. */
bool ssh_cmd_interrupted(const struct ssh_cmd *cmd); /* Ctrl-C on a terminal, or the client's INT signal. */
/* A running standalone command can handle terminal Ctrl-C or the SSH INT signal itself.
 * Call this from step to opt in and consume a pending interrupt once. Lists, pipes, redirection,
 * watch and disconnect still cancel the run. Raw channels carry literal bytes unchanged. */
bool ssh_cmd_take_interrupt(struct ssh_cmd *cmd);
int ssh_cmd_argc(const struct ssh_cmd *cmd);
/* Writes "usage: NAME ARGUMENTS" to standard error. Returns 2, the status of a command that refuses its arguments, or
 * SSH_CMD_MORE when the line does not fit yet; a step then returns that value and calls again when it is stepped. */
int ssh_cmd_usage(struct ssh_cmd *cmd);
const char *ssh_cmd_arg(const struct ssh_cmd *cmd, int i);
void *ssh_cmd_ctx(const struct ssh_cmd *cmd);
uint64_t ssh_cmd_now(const struct ssh_cmd *cmd);
/* True for a command on a local channel (ssh_local_open), which has no client: no terminal, no input. */
bool ssh_cmd_local(const struct ssh_cmd *cmd);
void ssh_cmd_wake_at(struct ssh_cmd *cmd, uint64_t when_us); /* Step again at this time, or earlier. */
uint64_t *ssh_cmd_state(struct ssh_cmd *cmd);        /* Four words the command owns, zero at its start. */
struct ssh_server *ssh_cmd_server(const struct ssh_cmd *cmd);

/* What a server needs from its environment. alloc returns zeroed memory or NULL. entropy fills 32 bytes from the
 * system's entropy source and returns 1, or returns 0 when none is ready yet; the engine then waits and asks again at
 * its next call. authorized_keys gives the current contents of an OpenSSH authorized_keys file (read at each
 * authentication, so a change takes effect at the next connection); NULL or 0 bytes grants nothing. log, which may be
 * NULL, receives one line per refusal and per login. */
struct ssh_env {
    void *(*alloc)(void *ctx, size_t bytes);
    void (*release)(void *ctx, void *memory, size_t bytes);
    int (*entropy)(void *ctx, uint8_t out[32]);
    int (*authorized_keys)(void *ctx, const uint8_t **data, size_t *bytes);
    void (*log)(void *ctx, const char *line);
    void *ctx;
};

/* The files SFTP serves (docs/designs/ssh.md 8), with POSIX meanings. Paths are absolute and normalized: "/" is the
 * served volume's root, with no "." or ".." component and no repeated or trailing "/". A negative return is a negated
 * errno value. A file opened for writing may accept writes only at its end; write returns -ENOTSUP for any other
 * offset, which SFTP reports as an unsupported operation. The storage task makes these calls (apps/os/storage.c). */
#define SSH_FS_READ 1u
#define SSH_FS_WRITE 2u
#define SSH_FS_CREATE 4u
#define SSH_FS_TRUNCATE 8u
#define SSH_FS_EXCLUSIVE 16u
#define SSH_FS_APPEND 32u
struct ssh_fs_stat {
    uint64_t size;
    uint64_t mtime;             /* Seconds since 1970, when has_mtime. */
    bool directory, has_mtime;
};
struct ssh_fs {
    int (*open)(void *ctx, const char *path, unsigned flags);          /* A descriptor. */
    long (*read)(void *ctx, int fd, uint64_t offset, void *data, size_t n);   /* Bytes read; 0 at the end. */
    long (*write)(void *ctx, int fd, uint64_t offset, const void *data, size_t n);
    int (*close)(void *ctx, int fd);
    int (*stat)(void *ctx, const char *path, struct ssh_fs_stat *st);
    int (*fstat)(void *ctx, int fd, struct ssh_fs_stat *st);
    int (*opendir)(void *ctx, const char *path);                        /* A directory descriptor. */
    /* The next entry other than "." and "..": 1 with its name (at most cap - 1 bytes and a NUL) and status, 0 at
     * the end. */
    int (*readdir)(void *ctx, int dir, char *name, size_t cap, struct ssh_fs_stat *st);
    int (*closedir)(void *ctx, int dir);
    int (*remove)(void *ctx, const char *path);
    int (*mkdir)(void *ctx, const char *path);
    int (*rmdir)(void *ctx, const char *path);
    int (*rename)(void *ctx, const char *from, const char *to);        /* May replace to; SFTP checks first. */
    void *ctx;
};

/* RFC 4253 6.1 requires a receiver to process a 35,000-byte wire packet. */
#define SSH_MIN_PACKET_BYTES 35000u

/* A server's declarations. Zero takes the default given in each comment. */
struct ssh_file_ops;
struct ssh_config {
    const uint8_t *host_seed;   /* The Ed25519 host key's 32-byte seed, or NULL to make one from entropy. */
    const struct ssh_command *commands;  /* Added to the built-in commands; a name here replaces a built-in one. */
    size_t command_count;
    uint32_t packet_bytes;      /* Maximum received wire bytes per packet, including length and tag (0: RFC floor). */
    uint32_t channel_window;    /* Receive bytes per channel (0: one RFC payload). A file channel holds an SFTP request. */
    uint32_t line_bytes;        /* 4 KiB: the longest command line a shell takes; a longer line rings the bell. */
    uint32_t out_bytes;         /* Queued wire bytes per connection, at least two packets of the size we transmit. */
    uint64_t login_grace_us;    /* 120 s, OpenSSH's LoginGraceTime: an unauthenticated connection is closed then. */
    unsigned max_auth_tries;    /* 6, OpenSSH's MaxAuthTries. */
    size_t history_bytes;       /* Bytes retained per shell channel, zero disables history. */
    size_t pipe_bytes;          /* Internal edge capacity, zero uses the declared channel window. */
    uint64_t refresh_us;        /* Refresh period of interactive monitors. */
    const struct ssh_file_ops *files; /* The files of SFTP and the shell (ssh_file_request.h), or NULL for none. */
    bool (*complete_object)(void *ctx, const char *command, const char *prefix,
                            void (*emit)(void *, const char *), void *emit_ctx);
    /* Reserve simultaneous workers before opening redirections. Return zero on success,
     * releasing partial reservations on failure. The engine calls stop on admitted stages
     * that do not finish. ctx is the engine environment context. */
    int (*admit_pipeline)(void *ctx, struct ssh_cmd *const *stages, size_t count);
    int (*bind_pipeline)(void *ctx, struct ssh_cmd *const *stages, size_t count);
    void (*wake_shell)(void *ctx);
    /* Only edges touched by an application worker need its read/write mapping.
     * Shell and interpreter edges use the engine environment's allocation pair. */
    void *(*app_pipe_alloc)(void *ctx, size_t bytes);
    void (*app_pipe_release)(void *ctx, void *memory, size_t bytes);
};

struct ssh_server *ssh_server_create(const struct ssh_env *env, const struct ssh_config *config);
void ssh_server_destroy(struct ssh_server *s);
void ssh_server_host_key(const struct ssh_server *s, uint8_t public_key[32]);

/* A connection, from the first byte to the last. */
struct ssh_conn *ssh_conn_open(struct ssh_server *s, uint64_t now_us);
void ssh_conn_free(struct ssh_conn *c);
/* Input: returns the bytes taken, which may be fewer than n while output waits to be taken. */
size_t ssh_conn_input(struct ssh_conn *c, const uint8_t *data, size_t n, uint64_t now_us);
/* Output: the bytes waiting to be sent, contiguous; then the count the caller sent. */
size_t ssh_conn_output(struct ssh_conn *c, const uint8_t **data);
void ssh_conn_sent(struct ssh_conn *c, size_t n);
/* Runs commands that can make progress and expired deadlines; returns the next deadline, or UINT64_MAX. The caller
 * calls it after input, after output was taken, and at the deadline. */
uint64_t ssh_conn_poll(struct ssh_conn *c, uint64_t now_us);
/* The peer's end of input (TCP FIN). */
void ssh_conn_eof(struct ssh_conn *c, uint64_t now_us);
/* True when the connection has ended: send what ssh_conn_output still gives, then close the socket. */
bool ssh_conn_authenticated(const struct ssh_conn *);
bool ssh_conn_done(const struct ssh_conn *c);
/* Packets received and sent: the sequence numbers, which strict key exchange (OpenSSH PROTOCOL 1.10, which OpenSSH
 * clients negotiate) restarts at each NEWKEYS, so the counts run from the last key exchange. */
void ssh_conn_packets(const struct ssh_conn *c, uint32_t *received, uint32_t *sent);
/* Why it ended: an SSH disconnect reason (RFC 4253 11.1), or 0 for an orderly end. */
unsigned ssh_conn_reason(const struct ssh_conn *c);

/* Local commands: the server's command table run with no client and no transport, for an OS console that carries its
 * own framing (apps/os/console.c). A local server needs neither entropy nor a host key and opens no SSH connection.
 * A local connection runs one command line at a time, as an exec request does, with no input and no terminal; its
 * output is plain bytes, taken with ssh_conn_output and ssh_conn_sent, at most config.out_bytes queued. */
struct ssh_server *ssh_server_create_local(const struct ssh_env *env, const struct ssh_config *config);
struct ssh_conn *ssh_local_open(struct ssh_server *s);
/* Starts LINE. Returns 0, or 1 while a line runs or for no memory. */
int ssh_local_start(struct ssh_conn *c, const char *line, size_t n, uint64_t now_us);
/* Runs the line; returns SSH_CMD_MORE with *deadline lowered to when to call again, or the exit status once the line
 * has finished and its output is queued. */
int ssh_local_poll(struct ssh_conn *c, uint64_t now_us, uint64_t *deadline);
/* Ends the line, stopping its commands, and drops its queued output. */
void ssh_local_end(struct ssh_conn *c);

#endif
