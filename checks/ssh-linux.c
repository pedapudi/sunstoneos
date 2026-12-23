/* Host driver of the SSH engine (network/ssh) for checks/ssh.py: serves it on a TCP socket of the loopback interface
 * so that the host's OpenSSH client can connect. One thread, poll(2), no blocking call but poll.
 *
 *   ssh-linux --port-file FILE --authorized-keys FILE [--grace-ms N] [--window BYTES] [--sftp-root DIR] [--card IMAGE]
 *
 * With --sftp-root, SFTP serves DIR through POSIX calls with the board's file service's rules: a file open for writing
 * refuses holes, and a rename may replace its target.
 *
 * With --card, SFTP and the shell's file commands serve the one FAT32 partition of the disk image IMAGE through the
 * board's own code: the FAT32 service (drivers/storage/fat32_rw.c), the SDK's file calls (sunstone_fs.c) and the
 * volume adapter (apps/os/volume.c), with the card's 4 MiB allocation unit. At SIGTERM the server ends every
 * connection, unmounts the volume and writes "card unmounted" to standard error.
 *
 * The listening port is written to FILE once the socket listens. The authorized keys file is read at each
 * authentication. The engine's log lines go to standard error. */
#include "../network/ssh/ssh.h"
#include "../network/ssh/ssh_identity.h"
#include "volume.h"
#include "../network/ssh/ssh_internal.h"
#include "fat32_rw.h"
#include "monocypher.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void *zalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void release(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static int entropy(void *ctx, uint8_t out[32]) { (void)ctx; return getrandom(out, 32, 0) == 32; }

static const char *keys_path;
static bool card_identity;
static struct os_volume card_files;
static enum ssh_keys authorized_keys(void *ctx, uint8_t **data, size_t *n)
{
    (void)ctx;
    if (card_identity) return ssh_files_login_keys(&card_files, data, n) ? SSH_KEYS_OWNED : SSH_KEYS_NONE;
    FILE *f = fopen(keys_path, "rb");
    if (!f) return SSH_KEYS_NONE;
    *data = malloc(1 << 20);
    *n = *data ? fread(*data, 1, 1 << 20, f) : 0;
    fclose(f);
    return *data ? SSH_KEYS_OWNED : SSH_KEYS_NONE;
}
static void log_line(void *ctx, const char *line) { (void)ctx; fprintf(stderr, "ssh: %s\n", line); }


static const char *root;
static DIR *dirs[64];

static void host_path(const char *path, char out[PATH_MAX])
{
    snprintf(out, PATH_MAX, "%s%s", root, path);
}

static void to_stat(const struct stat *s, struct os_file_stat *st)
{
    *st = (struct os_file_stat){ .size = (uint64_t)s->st_size, .mtime = (uint64_t)s->st_mtime,
                                .directory = S_ISDIR(s->st_mode), .has_mtime = true };
}

static int fs_open(void *ctx, const char *path, unsigned flags)
{
    (void)ctx;
    char p[PATH_MAX];
    host_path(path, p);
    int o = (flags & SS_FILE_WRITE) ? ((flags & SS_FILE_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (flags & SS_FILE_CREATE) o |= O_CREAT;
    if (flags & SS_FILE_APPEND) o |= O_APPEND;
    if (flags & SS_FILE_TRUNCATE) o |= O_TRUNC;
    if (flags & SS_FILE_EXCLUSIVE) o |= O_EXCL;
    int fd = open(p, o, 0644);
    return fd < 0 ? -errno : fd;
}

static long fs_read(void *ctx, int fd, uint64_t off, void *data, size_t n)
{
    (void)ctx;
    ssize_t r = pread(fd, data, n, (off_t)off);
    return r < 0 ? -errno : r;
}

static long fs_write(void *ctx, int fd, uint64_t off, const void *data, size_t n)
{
    (void)ctx;
    struct stat s;
    if (fstat(fd, &s)) return -errno;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return -errno;
    if (off > (uint64_t)s.st_size || ((flags & O_APPEND) && off != (uint64_t)s.st_size)) return -ENOTSUP;
    ssize_t r = pwrite(fd, data, n, (off_t)off);
    return r < 0 ? -errno : r;
}

static int fs_close(void *ctx, int fd) { (void)ctx; return close(fd) ? -errno : 0; }

static int fs_stat(void *ctx, const char *path, struct os_file_stat *st)
{
    (void)ctx;
    char p[PATH_MAX];
    struct stat s;
    host_path(path, p);
    if (stat(p, &s)) return -errno;
    to_stat(&s, st);
    return 0;
}

static int fs_fstat(void *ctx, int fd, struct os_file_stat *st)
{
    (void)ctx;
    struct stat s;
    if (fstat(fd, &s)) return -errno;
    to_stat(&s, st);
    return 0;
}

static int fs_opendir(void *ctx, const char *path)
{
    (void)ctx;
    char p[PATH_MAX];
    host_path(path, p);
    unsigned i = 0;
    while (i < 64 && dirs[i]) i++;
    if (i == 64) return -EMFILE;
    dirs[i] = opendir(p);
    return dirs[i] ? (int)i : -errno;
}

static int fs_readdir(void *ctx, int dir, char *name, size_t cap, struct os_file_stat *st)
{
    (void)ctx;
    struct dirent *e;
    while ((e = readdir(dirs[dir]))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(name, cap, "%s", e->d_name);
        struct stat s;
        if (fstatat(dirfd(dirs[dir]), e->d_name, &s, 0)) return -errno;
        to_stat(&s, st);
        return 1;
    }
    return 0;
}

static int fs_closedir(void *ctx, int dir) { (void)ctx; closedir(dirs[dir]); dirs[dir] = NULL; return 0; }

static int fs_path_op(const char *path, int (*op)(const char *))
{
    char p[PATH_MAX];
    host_path(path, p);
    return op(p) ? -errno : 0;
}
static int mkdir_755(const char *p) { return mkdir(p, 0755); }
static int fs_remove(void *ctx, const char *path) { (void)ctx; return fs_path_op(path, unlink); }
static int fs_mkdir(void *ctx, const char *path) { (void)ctx; return fs_path_op(path, mkdir_755); }
static int fs_rmdir(void *ctx, const char *path) { (void)ctx; return fs_path_op(path, rmdir); }
static int fs_rename(void *ctx, const char *from, const char *to)
{
    (void)ctx;
    char a[PATH_MAX], b[PATH_MAX];
    host_path(from, a);
    host_path(to, b);
    return rename(a, b) ? -errno : 0;
}

static const struct os_file_system host_fs = { fs_open, fs_read, fs_write, fs_close, fs_stat, fs_fstat, fs_opendir,
                                       fs_readdir, fs_closedir, fs_remove, fs_mkdir, fs_rmdir, fs_rename, NULL };

/* --card: the image as the card, with the board's allocation unit and largest write. */
static int card_fd = -1;
static uint64_t card_sectors;
static int card_read(void *c, uint64_t s, uint32_t n, uint8_t *buf)
{
    (void)c;
    return pread(card_fd, buf, (size_t)n * 512, (off_t)(s * 512)) == (ssize_t)n * 512;
}
static int card_write(void *c, uint64_t s, uint32_t n, const uint8_t *buf)
{
    (void)c;
    return pwrite(card_fd, buf, (size_t)n * 512, (off_t)(s * 512)) == (ssize_t)n * 512;
}
#define CARD_FILES 4u
#define CARD_BUFFER_BYTES (16u << 20)
static struct fwr_volume card_volume;
static struct ss_fs card_fs;

static int card_mount(const char *image, const struct ssh_env *env)
{
    card_fd = open(image, O_RDWR);
    if (card_fd < 0) return -errno;
    card_sectors = (uint64_t)lseek(card_fd, 0, SEEK_END) / 512;
    struct fwr_device d = { .read = card_read, .write = card_write, .sectors = card_sectors, .au_sectors = 8192,
                            .max_write_sectors = 256 };
    static uint8_t sector[512];
    uint64_t base, sectors;
    size_t cluster_bytes, bitmap_bytes;
    int r = fwr_probe(&d, sector, &base, &sectors, &cluster_bytes, &bitmap_bytes);
    if (r) return r;
    struct fwr_config c = { .device = d, .base = base, .sectors = sectors, .cluster_buffer = aligned_alloc(64, cluster_bytes),
                            .cluster_buffer_bytes = cluster_bytes,
                            .fat_window = aligned_alloc(64, 2 * FWR_FAT_WINDOW_SECTORS * 512),
                            .recovery_bitmap = malloc(bitmap_bytes), .recovery_bitmap_bytes = bitmap_bytes };
    uint8_t *pool = aligned_alloc(64, (size_t)CARD_FILES * CARD_BUFFER_BYTES);
    if ((r = fwr_mount(&card_volume, &c))) return r;
    if ((r = ss_fs_init_files(&card_fs, &card_volume, pool, CARD_BUFFER_BYTES, CARD_FILES))) return r;
    return os_volume_init(&card_files, &card_fs, env->alloc, env->release);
}

static volatile sig_atomic_t stopping;

/* The file queue over either file system, as the board's storage worker serves it (apps/os/storage.c): one operation
 * runs per pass of the server's loop, so every operation is pending when it is submitted. */
struct job {
    struct job *next;
    struct os_file_request q;
    char *path, *path2;
    bool done, canceled;
    long result;
};
struct replacement { struct replacement *next; int fd; char *path, *path2; };
static const struct os_file_system *volume;
static struct job *jobs;
static struct replacement *replacements;
static char *copy(const char *s) { return s ? strdup(s) : NULL; }
static void free_job(struct job *j) { free(j->path); free(j->path2); free(j->q.data); free(j); }

static long close_file(int fd, bool keep)
{
    long rc = volume->close(volume->ctx, fd);
    struct replacement **p = &replacements;
    while (*p && (*p)->fd != fd) p = &(*p)->next;
    struct replacement *r = *p;
    if (!r) return rc;
    *p = r->next;
    if (!rc && keep) rc = volume->rename(volume->ctx, r->path, r->path2);
    if (rc || !keep) volume->remove(volume->ctx, r->path);
    free(r->path); free(r->path2); free(r);
    return rc;
}

static long run_job(struct os_file_request *q)
{
    const struct os_file_system *f = volume;
    switch (q->op) {
    case OS_FILE_OPEN: {
        int fd = f->open(f->ctx, q->path, q->flags);
        if (fd >= 0 && q->path2) {
            struct replacement *r = malloc(sizeof *r);
            *r = (struct replacement){ replacements, fd, copy(q->path), copy(q->path2) };
            replacements = r;
        }
        return fd;
    }
    case OS_FILE_READ: return f->read(f->ctx, q->fd, q->offset, q->data, q->bytes);
    case OS_FILE_WRITE: return f->write(f->ctx, q->fd, q->offset, q->data, q->bytes);
    case OS_FILE_CLOSE: return close_file(q->fd, true);
    case OS_FILE_STAT: return f->stat(f->ctx, q->path, &q->st);
    case OS_FILE_FSTAT: return f->fstat(f->ctx, q->fd, &q->st);
    case OS_FILE_OPENDIR: return f->opendir(f->ctx, q->path);
    case OS_FILE_READDIR: return f->readdir(f->ctx, q->fd, q->data, q->bytes, &q->st);
    case OS_FILE_CLOSEDIR: return f->closedir(f->ctx, q->fd);
    case OS_FILE_REMOVE: return f->remove(f->ctx, q->path);
    case OS_FILE_MKDIR: return f->mkdir(f->ctx, q->path);
    case OS_FILE_RMDIR: return f->rmdir(f->ctx, q->path);
    case OS_FILE_RENAME: return f->rename(f->ctx, q->path, q->path2);
    case OS_FILE_SPACE: case OS_FILE_SYNC: break;
    }
    return -ENOSYS;
}

static void files_abandon(void *ctx, int fd, bool directory)
{
    (void)ctx;
    if (directory) volume->closedir(volume->ctx, fd);
    else (void)close_file(fd, false);
}

static void drop_job(struct job *j)
{
    struct job **p = &jobs;
    while (*p != j) p = &(*p)->next;
    *p = j->next;
    free_job(j);
}

/* --file-ms: the time each operation takes, as a card's busy time does. */
static uint64_t file_us;
/* Runs the oldest operation that has not run. Returns the milliseconds until the loop must look again: 0 after one ran,
 * -1 when none is queued. */
static int files_step(void)
{
    static uint64_t due;
    struct job *j = jobs;
    while (j && j->done) j = j->next;
    if (!j) return -1;
    if (file_us && !due) due = now_us() + file_us;
    if (due && now_us() < due && !stopping) return (int)((due - now_us()) / 1000) + 1;
    due = 0;
    const bool closes = j->q.op == OS_FILE_CLOSE || j->q.op == OS_FILE_CLOSEDIR;
    j->result = j->canceled && !closes ? -ECANCELED : run_job(&j->q);
    j->done = true;
    if (j->canceled) drop_job(j);
    return 0;
}

static int files_submit(void *ctx, const struct os_file_request *q, void **ticket)
{
    (void)ctx;
    struct job *j = calloc(1, sizeof *j);
    j->q = *q;
    j->q.path = j->path = copy(q->path);
    j->q.path2 = j->path2 = copy(q->path2);
    j->q.data = malloc(q->bytes + 1);
    if (q->op == OS_FILE_WRITE) memcpy(j->q.data, q->data, q->bytes);
    struct job **p = &jobs;
    while (*p) p = &(*p)->next;
    *p = j;
    *ticket = j;
    return 0;
}

static int files_poll(void *ctx, void *ticket, struct os_file_request *out, long *result)
{
    (void)ctx;
    struct job *j = ticket;
    if (!j->done) return 0;
    *result = j->result;
    if (j->result > 0 && j->q.op == OS_FILE_READ) memcpy(out->data, j->q.data, (size_t)j->result);
    if (j->result == 1 && j->q.op == OS_FILE_READDIR) strcpy(out->data, j->q.data);
    out->st = j->q.st;
    drop_job(j);
    return 1;
}

static void files_cancel(void *ctx, void *ticket)
{
    struct job *j = ticket;
    const bool opens = j->q.op == OS_FILE_OPEN || j->q.op == OS_FILE_OPENDIR;
    j->canceled = true;
    if (!j->done) return;
    if (opens && j->result >= 0) files_abandon(ctx, (int)j->result, j->q.op == OS_FILE_OPENDIR);
    drop_job(j);
}
static const struct os_file_ops file_queue = { NULL, files_submit, files_poll, files_cancel, files_abandon };

static void on_term(int sig) { (void)sig; stopping = 1; }

struct client {
    int fd;
    struct ssh_conn *conn;
    uint8_t pending[65536];     /* Bytes read and not yet taken by the engine. */
    size_t pending_off, pending_len;
    bool eof;
};

/* Moves bytes until nothing more moves; returns the connection's next deadline. */
static uint64_t service(struct client *k)
{
    for (;;) {
        bool moved = false;
        uint64_t t = now_us();
        if (k->pending_len) {
            size_t used = ssh_conn_input(k->conn, k->pending + k->pending_off, k->pending_len, t);
            k->pending_off += used;
            k->pending_len -= used;
            moved |= used > 0;
        }
        if (k->eof && !k->pending_len && !ssh_conn_done(k->conn)) ssh_conn_eof(k->conn, t);
        uint64_t next = ssh_conn_poll(k->conn, t);
        const uint8_t *out;
        size_t n = ssh_conn_output(k->conn, &out);
        if (n) {
            ssize_t sent = send(k->fd, out, n, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (sent > 0) { ssh_conn_sent(k->conn, (size_t)sent); moved = true; }
            else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { ssh_conn_eof(k->conn, t); k->eof = true; }
        }
        if (!moved) return next;
    }
}

/* hold: discards its input until it ends (status 0) or an interrupt (130). Its stop hook logs the channel's end while
 * it runs, as the OS's application commands free their run there (apps/os/ssh.c app_stop). */
static int hold(struct ssh_cmd *cmd)
{
    uint8_t sink[4096];
    while (ssh_cmd_readable(cmd)) (void)ssh_cmd_read(cmd, sink, sizeof sink);
    if (ssh_cmd_interrupted(cmd)) return 130;
    return ssh_cmd_input_ended(cmd) ? 0 : SSH_CMD_MORE;
}
static void hold_stop(struct ssh_cmd *cmd) { (void)cmd; fprintf(stderr, "ssh: hold stopped\n"); }
/* A foreground worker catches two distinct interrupts and returns its own status. */
static int trap_int(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    if (ssh_cmd_take_interrupt(cmd)) ++st[0];
    while (st[1] <= st[0]) {
        const char *msg = st[1] ? "caught\n" : "ready\n";
        st[2] += ssh_cmd_write(cmd, msg + st[2], strlen(msg) - st[2]);
        if (msg[st[2]]) return SSH_CMD_MORE;
        st[2] = 0;
        ++st[1];
    }
    return st[0] == 2 ? 42 : SSH_CMD_MORE;
}
/* Complete after one line, leaving any queued input to the shell's privacy handling. */
static int private_receive(struct ssh_cmd *cmd)
{
    static const char sample[] = "synthetic private line";
    static const char prompt[] = "Passphrase: ";
    uint64_t *st = ssh_cmd_state(cmd);
    if (ssh_cmd_terminal(cmd) && st[0] < sizeof prompt - 1) {
        st[0] += ssh_cmd_write(cmd, prompt + st[0], sizeof prompt - 1 - st[0]);
        if (st[0] < sizeof prompt - 1) return SSH_CMD_MORE;
    }
    uint8_t byte;
    while (ssh_cmd_read(cmd, &byte, 1)) {
        if (byte == '\r' || byte == '\n') return st[1] == sizeof sample - 1 ? 0 : 1;
        if (st[1] == sizeof sample - 1 || byte != (uint8_t)sample[st[1]++]) return 1;
    }
    return ssh_cmd_input_ended(cmd) ? 1 : SSH_CMD_MORE;
}

static const struct ssh_command commands[] = {
    { .name = "private", .step = private_receive, .private_input_subcommand = "receive" },
    { "hold", "discard input until it ends", hold, NULL, hold_stop, NULL, NULL },
    { "trap-int", "handle foreground interrupts", trap_int, NULL, NULL, NULL, NULL },
};

static void *limited_alloc(void *ctx, size_t n)
{
    return n <= *(const size_t *)ctx ? calloc(1, n) : NULL;
}

static int packet_budget(void)
{
    size_t allocation_limit = 65536u + 4096u;
    const struct ssh_env env = {
        .alloc = limited_alloc, .release = release, .entropy = entropy, .ctx = &allocation_limit
    };
    struct ssh_config config = {.packet_bytes = 35000u - 1u};
    struct ssh_server *server = ssh_server_create(&env, &config);
    if (server) {
        ssh_server_destroy(server);
        return 1;
    }
    config.packet_bytes = 65536u;
    server = ssh_server_create(&env, &config);
    if (!server) return 1;

    /* A valid plaintext SSH_MSG_IGNORE fills the declared wire packet. */
    uint8_t *ignore = calloc(1, config.packet_bytes);
    if (!ignore) { ssh_server_destroy(server); return 1; }
    const uint32_t packet_length = htonl(config.packet_bytes - 4u);
    const uint32_t string_length = htonl(config.packet_bytes - 14u);
    memcpy(ignore, &packet_length, sizeof packet_length);
    ignore[4] = 4;
    ignore[5] = 2;
    memcpy(ignore + 6, &string_length, sizeof string_length);
    const uint8_t version[] = "SSH-2.0-packet-budget\r\n";
    struct ssh_conn *conn = ssh_conn_open(server, 0);
    uint32_t received = 0, sent = 0;
    int ok = conn && ssh_conn_input(conn, version, sizeof version - 1u, 0) == sizeof version - 1u &&
             ssh_conn_input(conn, ignore, config.packet_bytes, 0) == config.packet_bytes;
    if (conn) {
        ssh_conn_packets(conn, &received, &sent);
        ok = ok && received == 1u && !ssh_conn_done(conn);
        ssh_conn_free(conn);
    }
    allocation_limit = 65536u - 1u;
    conn = ssh_conn_open(server, 0);
    ok = ok && !conn;
    if (conn) ssh_conn_free(conn);
    free(ignore);
    ssh_server_destroy(server);
    return ok ? 0 : 1;
}

static size_t counted;
static void *counting_alloc(void *ctx, size_t n) { (void)ctx; ++counted; return calloc(1, n); }

/* One plaintext packet (RFC 4253 section 6), as before a cipher is in use. */
static bool plain(struct ssh_conn *conn, const uint8_t *payload, size_t n)
{
    uint8_t b[512] = {0};
    size_t pad = 8 - (5 + n) % 8;
    if (pad < 4) pad += 8;
    ssh_put_be32(b, (uint32_t)(1 + n + pad));
    b[4] = (uint8_t)pad;
    memcpy(b + 5, payload, n);
    return ssh_conn_input(conn, b, 5 + n + pad, 0) == 5 + n + pad;
}

/* A client that has not authenticated sends service requests in place of its key exchange message in a later key
 * exchange. RFC 4253 section 7.1 forbids them, and their replies could not leave before the exchange ends: the
 * first one ends the connection, and no reply takes memory. */
static int requests_during_exchange(void)
{
    const struct ssh_env env = {.alloc = counting_alloc, .release = release, .entropy = entropy};
    const struct ssh_config config = {0};
    struct ssh_server *server = ssh_server_create(&env, &config);
    struct ssh_conn *conn = server ? ssh_conn_open(server, 0) : NULL;
    if (!conn) return 1;
    const uint8_t version[] = "SSH-2.0-exchange\r\n";
    bool ok = ssh_conn_input(conn, version, sizeof version - 1u, 0) == sizeof version - 1u;
    conn->first_kex_done = true;   /* The server's KEXINIT now starts a later exchange, without the first one's ciphers. */
    uint8_t b[400];
    struct ssh_wr w = {b, 0, sizeof b, false};
    ssh_put_u8(&w, SSH_MSG_KEXINIT);
    ssh_put_bytes(&w, (const uint8_t[16]){0}, 16);
    static const char *const lists[10] = {"curve25519-sha256", "ssh-ed25519", "chacha20-poly1305@openssh.com",
        "chacha20-poly1305@openssh.com", "hmac-sha2-256", "hmac-sha2-256", "none", "none", "", ""};
    for (unsigned i = 0; i < 10; ++i) ssh_put_cstring(&w, lists[i]);
    ssh_put_u8(&w, 0);
    ssh_put_u32(&w, 0);
    ok = ok && !w.bad && plain(conn, b, w.n) && !ssh_conn_done(conn) && conn->kexinit_received;
    const size_t before = counted;
    w = (struct ssh_wr){b, 0, sizeof b, false};
    ssh_put_u8(&w, SSH_MSG_SERVICE_REQUEST);
    ssh_put_cstring(&w, "ssh-userauth");
    for (unsigned i = 0; ok && i < 1000; ++i) {
        (void)plain(conn, b, w.n);
        const uint8_t *out;
        ssh_conn_sent(conn, ssh_conn_output(conn, &out));
    }
    if (counted != before || !ssh_conn_done(conn) || conn->reason != SSH_DISCONNECT_PROTOCOL_ERROR) {
        fprintf(stderr, "1000 requests during a key exchange took %zu allocations; connection ended: %d\n",
                counted - before, ssh_conn_done(conn));
        ok = false;
    }
    ssh_conn_free(conn);
    ssh_server_destroy(server);
    return ok ? 0 : 1;
}

/* A command that ends with the output nearly full: its status, EOF and CLOSE leave together, or none does and the
 * channel ends once there is room. */
static int end_without_room(void)
{
    const struct ssh_env env = {.alloc = zalloc, .release = release, .entropy = entropy};
    const struct ssh_config config = {0};
    struct ssh_server *server = ssh_server_create(&env, &config);
    unsigned late = 0, lost = 0;
    for (size_t room = 0; server && room < 400; ++room) {
        struct ssh_conn *conn = ssh_conn_open(server, 0);
        if (!conn) return 1;
        struct ssh_chan ch = {.conn = conn, .mode = CHAN_EXEC, .finished = true};
        conn->phase = PH_PACKETS;
        conn->first_kex_done = conn->authenticated = true;
        conn->chans = &ch;
        conn->tx.cipher.on = true;   /* A sealed packet is longer than a plaintext one by its tag. */
        conn->out_len = conn->out_cap - room;
        uint64_t deadline = UINT64_MAX;
        ssh_channels_poll(conn, &deadline);
        late += !conn->tx.seq && !ch.close_sent;
        lost += conn->tx.seq != (ch.close_sent ? 3u : 0u);
        conn->chans = NULL;
        ssh_conn_free(conn);
    }
    if (server) ssh_server_destroy(server);
    if (lost || !late) fprintf(stderr, "%u of 400 ends lost a message, %u waited for room\n", lost, late);
    return !server || lost || !late;
}

/* print-local: 300 bytes of a counted pattern, then whether the line runs on a local channel (status 0 when it does). */
static int print_local(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    while (st[0] < 300) {
        char c = (char)('a' + st[0] % 26);
        if (!ssh_cmd_write(cmd, &c, 1)) return SSH_CMD_MORE;
        ++st[0];
    }
    return ssh_cmd_local(cmd) ? 0 : 1;
}
/* A command that takes [-n COUNT] [NAME] and refuses a name that begins with x. */
static int pick(struct ssh_cmd *cmd)
{
    const char *a = ssh_cmd_arg(cmd, 1);
    return a && *a == 'x' ? ssh_cmd_usage(cmd) : 0;
}
static const struct ssh_command local_commands[] = {
    { "hold", "discard input until it ends", hold, NULL, hold_stop, NULL, NULL },
    { "trap-int", "handle foreground interrupts", trap_int, NULL, NULL, NULL, NULL },
    { "print-local", "300 bytes, then whether the channel is local", print_local, NULL, NULL, NULL, NULL },
    { "pick", "pick a name", pick, NULL, NULL, NULL, "[-n COUNT] [NAME]" },
};
/* Runs LINE on CONN to its end, taking output STEP bytes at a time; returns the status, the output in OUT. */
static int local_run(struct ssh_conn *conn, const char *line, size_t step, char *out, size_t cap)
{
    if (ssh_local_start(conn, line, strlen(line), 0)) return -1;
    if (!ssh_local_start(conn, "echo again", 10, 0)) return -2;   /* one line at a time */
    size_t used = 0;
    int rc = SSH_CMD_MORE;
    for (unsigned pass = 0; pass < 10000; ++pass) {
        uint64_t deadline = UINT64_MAX;
        /* The status comes once the line has ended and all its output is queued; the channel is then free. */
        if (rc == SSH_CMD_MORE) rc = ssh_local_poll(conn, pass, &deadline);
        const uint8_t *data;
        size_t n = ssh_conn_output(conn, &data);
        if (n > step) n = step;
        if (used + n >= cap) return -3;
        memcpy(out + used, data, n);
        used += n;
        ssh_conn_sent(conn, n);
        out[used] = 0;
        if (rc != SSH_CMD_MORE && !ssh_conn_output(conn, &data)) return rc;
    }
    return -5;
}
/* The local channel (apps/os/console.c): the command table with no client, no input and no terminal, its output
 * plain bytes bounded by out_bytes. */
static int local_channel(void)
{
    const struct ssh_env env = { .alloc = zalloc, .release = release };
    struct ssh_config config = { .commands = local_commands, .command_count = 4, .out_bytes = 64 };
    struct ssh_server *server = ssh_server_create_local(&env, &config);
    if (!server || ssh_conn_open(server, 0)) { fprintf(stderr, "local server\n"); return 1; }
    struct ssh_conn *conn = ssh_local_open(server);
    if (!conn) { fprintf(stderr, "local open\n"); return 1; }
    static char out[4096];
    int rc = local_run(conn, "echo one two", 3, out, sizeof out);
    if (rc != 0 || strcmp(out, "one two\n")) { fprintf(stderr, "echo: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "print-local", 7, out, sizeof out);
    if (rc != 0 || strlen(out) != 300 || out[26] != 'a' || out[299] != 'a' + 299 % 26) {
        fprintf(stderr, "print-local: %d %zu\n", rc, strlen(out)); return 1;
    }
    rc = local_run(conn, "hold", 64, out, sizeof out);       /* input has ended at the start */
    if (rc != 0 || *out) { fprintf(stderr, "hold: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "no-such-command", 64, out, sizeof out);
    if (rc <= 0 || !*out) { fprintf(stderr, "unknown: %d [%s]\n", rc, out); return 1; }
    /* One answer to a request for help and to refused arguments, from the command's own usage line. */
    static const char described[] = "usage: pick [-n COUNT] [NAME]\npick a name\n";
    static const char *const asked[] = {"pick help", "pick -h", "pick --help", "help pick"};
    for (size_t i = 0; i < sizeof asked / sizeof *asked; ++i) {
        rc = local_run(conn, asked[i], 5, out, sizeof out);
        if (rc != 0 || strcmp(out, described)) { fprintf(stderr, "%s: %d [%s]\n", asked[i], rc, out); return 1; }
    }
    rc = local_run(conn, "pick x", 64, out, sizeof out);
    if (rc != 2 || strcmp(out, "usage: pick [-n COUNT] [NAME]\n")) { fprintf(stderr, "pick x: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "uptime -h", 64, out, sizeof out);
    if (rc != 0 || strcmp(out, "usage: uptime\ntime since the board started\n")) { fprintf(stderr, "uptime -h: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "help echo", 64, out, sizeof out);
    if (rc != 0 || strcmp(out, "echo: write the arguments\n")) { fprintf(stderr, "help echo: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "help nosuch", 64, out, sizeof out);
    if (rc != 2 || strcmp(out, "usage: help [COMMAND]\n")) { fprintf(stderr, "help nosuch: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "echo help", 64, out, sizeof out);   /* a command that takes any words is not asked for help */
    if (rc != 0 || strcmp(out, "help\n")) { fprintf(stderr, "echo help: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "help", 64, out, sizeof out);
    if (rc != 0 || !strstr(out, "pick       pick a name\n")) { fprintf(stderr, "help: %d [%s]\n", rc, out); return 1; }
    rc = local_run(conn, "echo 'open", 64, out, sizeof out);
    if (rc != 2 || !strstr(out, "syntax")) { fprintf(stderr, "syntax: %d [%s]\n", rc, out); return 1; }
    /* Ending a running line stops it and drops its output; the next line runs. */
    if (ssh_local_start(conn, "trap-int", 8, 0)) return 1;
    uint64_t deadline = UINT64_MAX;
    if (ssh_local_poll(conn, 0, &deadline) != SSH_CMD_MORE) { fprintf(stderr, "trap-int ended\n"); return 1; }
    const uint8_t *data;
    if (!ssh_conn_output(conn, &data)) { fprintf(stderr, "trap-int printed nothing\n"); return 1; }
    ssh_local_end(conn);
    if (ssh_conn_output(conn, &data)) { fprintf(stderr, "output kept after the end\n"); return 1; }
    rc = local_run(conn, "echo after", 64, out, sizeof out);
    if (rc != 0 || strcmp(out, "after\n")) { fprintf(stderr, "after: %d [%s]\n", rc, out); return 1; }
    ssh_local_end(conn);
    ssh_conn_free(conn);
    ssh_server_destroy(server);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--local")) return local_channel();
    if (argc == 2 && !strcmp(argv[1], "--packet-budget")) return packet_budget();
    if (argc == 2 && !strcmp(argv[1], "--exchange")) return requests_during_exchange();
    if (argc == 2 && !strcmp(argv[1], "--end")) return end_without_room();
    const char *port_file = NULL, *card_image = NULL;
    struct ssh_config config = { .commands = commands, .command_count = sizeof commands / sizeof commands[0], .history_bytes = 4096, .pipe_bytes = 17 };
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--port-file")) port_file = argv[i + 1];
        else if (!strcmp(argv[i], "--authorized-keys")) keys_path = argv[i + 1];
        else if (!strcmp(argv[i], "--grace-ms")) config.login_grace_us = strtoull(argv[i + 1], NULL, 10) * 1000;
        else if (!strcmp(argv[i], "--window")) config.channel_window = (uint32_t)strtoul(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--sftp-root")) { root = argv[i + 1]; volume = &host_fs; config.files = &file_queue; }
        else if (!strcmp(argv[i], "--file-ms")) file_us = strtoull(argv[i + 1], NULL, 10) * 1000;
        else if (!strcmp(argv[i], "--card")) card_image = argv[i + 1];
        else if (!strcmp(argv[i], "--card-identity")) card_identity = !strcmp(argv[i + 1], "on");
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    if (!port_file || (card_identity ? !card_image || keys_path : !keys_path)) {
        fprintf(stderr, "usage: see the file's comment\n");
        return 2;
    }
    static struct ssh_env env = { zalloc, release, entropy, authorized_keys, log_line, NULL };
    uint8_t seed[32] = {0};
    if (card_image) {
        int r = card_mount(card_image, &env);
        if (r) { fprintf(stderr, "card mount failed: %d\n", r); return 1; }
        volume = &card_files.fs;
        config.files = &file_queue;
        if (card_identity) {
            /* The candidate a card without a seed publishes, as the board's service draws it from its generator. */
            if (!entropy(NULL, seed)) { fprintf(stderr, "no entropy\n"); return 1; }
            r = ssh_files_identity(&card_files, seed, true);
            if (r) { fprintf(stderr, "card identity refused: %d\n", r); return 1; }
            config.host_seed = seed;
        }
    }
    struct sigaction term = { .sa_handler = on_term };   /* no SA_RESTART: poll returns at the signal */
    sigaction(SIGTERM, &term, NULL);
    struct ssh_server *server = ssh_server_create(&env, &config);
    crypto_wipe(seed, sizeof seed);
    if (!server) { fprintf(stderr, "server create failed\n"); return 1; }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t alen = sizeof a;
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) || listen(lfd, 8) || getsockname(lfd, (struct sockaddr *)&a, &alen)) {
        perror("listen");
        return 1;
    }
    FILE *pf = fopen(port_file, "w");
    if (!pf) { perror(port_file); return 1; }
    fprintf(pf, "%u\n", ntohs(a.sin_port));
    fclose(pf);

    struct client *clients[64] = { 0 };   /* The host check opens a few connections at a time. */
    for (;;) {
        struct pollfd fds[65];
        unsigned nfds = 0;
        uint64_t next = UINT64_MAX;
        fds[nfds++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        for (unsigned i = 0; i < 64; i++) {
            struct client *k = clients[i];
            if (!k) continue;
            uint64_t d = service(k);
            const uint8_t *out;
            size_t pending_out = ssh_conn_output(k->conn, &out);
            if ((ssh_conn_done(k->conn) && !pending_out) || (k->eof && ssh_conn_done(k->conn))) {
                close(k->fd);
                ssh_conn_free(k->conn);
                free(k);
                clients[i] = NULL;
                continue;
            }
            if (d < next) next = d;
            short ev = 0;
            if (!k->pending_len && !k->eof) ev |= POLLIN;
            if (pending_out) ev |= POLLOUT;
            fds[nfds++] = (struct pollfd){ .fd = k->fd, .events = ev };
        }
        int timeout = -1;
        if (next != UINT64_MAX) {
            uint64_t t = now_us();
            timeout = next <= t ? 0 : (int)((next - t + 999) / 1000);
        }
        if (stopping) break;
        const int files = files_step();
        if (files >= 0 && (timeout < 0 || files < timeout)) timeout = files;
        if (poll(fds, nfds, timeout) < 0 && errno != EINTR) { perror("poll"); return 1; }
        if (stopping) break;
        if (fds[0].revents & POLLIN) {
            int fd = accept(lfd, NULL, NULL);
            unsigned slot = 0;
            while (slot < 64 && clients[slot]) slot++;
            if (fd >= 0 && slot < 64) {
                int one = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                fcntl(fd, F_SETFL, O_NONBLOCK);
                struct client *k = calloc(1, sizeof *k);
                k->fd = fd;
                k->conn = ssh_conn_open(server, now_us());
                clients[slot] = k;
            } else if (fd >= 0) close(fd);
        }
        for (unsigned i = 0, f = 1; i < 64; i++) {
            struct client *k = clients[i];
            if (!k || f >= nfds || fds[f].fd != k->fd) continue;
            short re = fds[f++].revents;
            if ((re & (POLLIN | POLLHUP | POLLERR)) && !k->pending_len && !k->eof) {
                ssize_t n = recv(k->fd, k->pending, sizeof k->pending, MSG_DONTWAIT);
                if (n > 0) { k->pending_off = 0; k->pending_len = (size_t)n; }
                else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) k->eof = true;
            }
        }
    }
    /* SIGTERM: the connections end, which closes their files and removes unfinished replacements, then the volume is
     * unmounted. */
    for (unsigned i = 0; i < 64; i++)
        if (clients[i]) { close(clients[i]->fd); ssh_conn_free(clients[i]->conn); free(clients[i]); }
    ssh_server_destroy(server);
    while (files_step() >= 0) {}
    if (card_image) {
        int r = fwr_unmount(&card_volume);
        fprintf(stderr, r ? "card unmount failed: %d\n" : "card unmounted\n", r);
        return r != 0;
    }
    return 0;
}
