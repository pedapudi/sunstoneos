/* SFTP version 3 (draft-ietf-secsh-filexfer-02), the version OpenSSH speaks, over the server's file queue
 * (docs/designs/ssh.md 8). Requests are served one at a time in arrival order; a reply is written completely before
 * the next request is read, so replies never interleave in the channel's byte stream. A request whose file operation
 * is still queued is served again from its message at the next poll: step says how far it came. */
#include "ssh_internal.h"
#include "ssh_file_commands.h"

#include <errno.h>

enum {
    FXP_INIT = 1, FXP_VERSION = 2, FXP_OPEN = 3, FXP_CLOSE = 4, FXP_READ = 5, FXP_WRITE = 6, FXP_LSTAT = 7,
    FXP_FSTAT = 8, FXP_SETSTAT = 9, FXP_FSETSTAT = 10, FXP_OPENDIR = 11, FXP_READDIR = 12, FXP_REMOVE = 13,
    FXP_MKDIR = 14, FXP_RMDIR = 15, FXP_REALPATH = 16, FXP_STAT = 17, FXP_RENAME = 18, FXP_READLINK = 19,
    FXP_SYMLINK = 20, FXP_STATUS = 101, FXP_HANDLE = 102, FXP_DATA = 103, FXP_NAME = 104, FXP_ATTRS = 105,
    FXP_EXTENDED = 200, FXP_EXTENDED_REPLY = 201,
};
enum { FX_OK, FX_EOF, FX_NO_SUCH_FILE, FX_PERMISSION_DENIED, FX_FAILURE, FX_BAD_MESSAGE, FX_NO_CONNECTION,
       FX_CONNECTION_LOST, FX_OP_UNSUPPORTED };
enum { FXF_READ = 1, FXF_WRITE = 2, FXF_APPEND = 4, FXF_CREAT = 8, FXF_TRUNC = 16, FXF_EXCL = 32 };
enum { ATTR_SIZE = 1, ATTR_UIDGID = 2, ATTR_PERMISSIONS = 4, ATTR_ACMODTIME = 8, ATTR_EXTENDED = 0x80000000u };

/* A file opened for writing without truncation over an existing file is written to a replacement beside it, which takes
 * the original's name when it closes (ssh_file_request.h), because the file service accepts writes only at a file's end.
 * Bytes of the original beyond the new file's end are copied over first, unless the client set the size to the bytes
 * written, which is how OpenSSH ends an upload. A connection that ends first leaves the original intact. */
struct sftp_handle {
    struct sftp_handle *next;
    size_t bytes;                /* of this allocation */
    uint32_t id;
    int fd;                      /* negative before the open and once the close is queued */
    bool dir, replaces, keep_tail;
    uint64_t written;            /* to a replacement */
    char path[];
};

struct ssh_sftp {
    uint8_t request[SFTP_MESSAGE_MAX];
    uint8_t reply[SFTP_MESSAGE_MAX];
    size_t request_len;          /* of the request being served; zero when there is none */
    size_t reply_len, reply_sent;
    void *ticket;                /* the request's file operation in the queue */
    uint32_t step;
    struct sftp_handle *opening; /* the handle of an OPEN or OPENDIR being served */
    int original;                /* CLOSE: the file whose tail is copied, or negative */
    size_t listed, tail;         /* READDIR: reply bytes built; CLOSE: tail bytes read and not yet written */
    struct sftp_handle *handles;
    uint32_t next_handle;
    bool initialized;
    char path[2][SFTP_MESSAGE_MAX];  /* Normalized paths of the current request: no longer than the request. */
};

bool ssh_sftp_start(struct ssh_chan *ch)
{
    const struct ssh_server *server = ch->conn->server;
    if (!server->config.files) return false;
    ch->sftp = SS_STACK_CALL(ssh_env.alloc, server->env.alloc)(server->env.ctx, sizeof *ch->sftp);
    if (ch->sftp) ch->sftp->original = -1;
    return ch->sftp != NULL;
}

/* Ends a handle. A descriptor still open is closed without waiting, and a replacement removed. */
static void free_handle(struct ssh_chan *ch, struct sftp_handle *h)
{
    const struct ssh_env *env = &ch->conn->server->env;
    if (h->fd >= 0) ssh_file_abandon(ch, h->fd, h->dir);
    SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, h, h->bytes);
}

void ssh_sftp_free(struct ssh_chan *ch)
{
    struct ssh_sftp *f = ch->sftp;
    if (!f) return;
    const struct ssh_env *env = &ch->conn->server->env;
    ssh_file_cancel(ch, &f->ticket);
    if (f->original >= 0) ssh_file_abandon(ch, f->original, false);
    if (f->opening) free_handle(ch, f->opening);
    while (f->handles) {
        struct sftp_handle *h = f->handles;
        f->handles = h->next;
        free_handle(ch, h);
    }
    SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, f, sizeof *f);
    ch->sftp = NULL;
}

static unsigned status_of(int err)
{
    switch (-err) {
    case ENOENT: case ENOTDIR: return FX_NO_SUCH_FILE;
    case EACCES: case EPERM: case EROFS: return FX_PERMISSION_DENIED;
    case ENOTSUP: case ESPIPE: case EXDEV: case ENOSYS: return FX_OP_UNSUPPORTED;
    default: return FX_FAILURE;
    }
}

/* Replies, built whole before they are sent. */
static struct ssh_wr begin(struct ssh_sftp *f, uint8_t type, uint32_t id)
{
    struct ssh_wr w = { f->reply, 4, sizeof f->reply, false };
    ssh_put_u8(&w, type);
    ssh_put_u32(&w, id);
    return w;
}

static void end(struct ssh_sftp *f, struct ssh_wr *w)
{
    if (w->bad) return;
    ssh_put_be32(f->reply, (uint32_t)(w->n - 4));
    f->reply_len = w->n;
    f->reply_sent = 0;
}

static void status(struct ssh_sftp *f, uint32_t id, unsigned code)
{
    static const char *const text[] = { "Success", "End of file", "No such file", "Permission denied", "Failure",
                                         "Bad message", "No connection", "Connection lost", "Operation unsupported" };
    struct ssh_wr w = begin(f, FXP_STATUS, id);
    ssh_put_u32(&w, code);
    ssh_put_cstring(&w, text[code]);
    ssh_put_cstring(&w, "en");
    end(f, &w);
}

static void put_attrs(struct ssh_wr *w, const struct ssh_fs_stat *st)
{
    ssh_put_u32(w, ATTR_SIZE | ATTR_PERMISSIONS | (st->has_mtime ? ATTR_ACMODTIME : 0));
    ssh_put_u32(w, (uint32_t)(st->size >> 32));
    ssh_put_u32(w, (uint32_t)st->size);
    /* FAT keeps no permissions; these say what the server allows: everything to the one user. */
    ssh_put_u32(w, st->directory ? 040755u : 0100644u);
    if (st->has_mtime) {
        ssh_put_u32(w, (uint32_t)st->mtime);
        ssh_put_u32(w, (uint32_t)st->mtime);
    }
}

/* The long name that `ls -l` prints in version 3: the mode, link count, owner, group, size and name. */
static void put_longname(struct ssh_wr *w, const char *name, const struct ssh_fs_stat *st)
{
    char line[600];
    struct ssh_text t;
    ssh_text_init(&t, line, sizeof line);
    ssh_text_str(&t, st->directory ? "drwxr-xr-x" : "-rw-r--r--");
    ssh_text_str(&t, "    1 board    board    ");
    ssh_text_u64(&t, st->size, 12);
    ssh_text_str(&t, " ");
    ssh_text_str(&t, name);
    ssh_put_string(w, line, t.n);
}

static struct sftp_handle *handle_of(struct ssh_chan *ch, struct ssh_rd *r)
{
    size_t n;
    const uint8_t *p = ssh_get_string(r, &n);
    if (r->bad || n != 4) return NULL;
    uint32_t id = ssh_be32(p);
    for (struct sftp_handle *h = ch->sftp->handles; h; h = h->next) if (h->id == id) return h;
    return NULL;
}

/* One file operation of the request being served: false while it is queued. */
static bool file(struct ssh_chan *ch, struct ssh_file_request q, struct ssh_fs_stat *st, long *rc)
{
    if (!ssh_file_call(ch, &ch->sftp->ticket, &q, rc)) return false;
    if (st) *st = q.st;
    return true;
}

/* OPEN and OPENDIR make their handle first, so that nothing is left to undo once the file is open. */
static struct sftp_handle *opening(struct ssh_chan *ch, const char *path, bool dir)
{
    struct ssh_sftp *f = ch->sftp;
    const struct ssh_env *env = &ch->conn->server->env;
    if (f->opening) return f->opening;
    const size_t bytes = sizeof *f->opening + strlen(path) + 1;
    struct sftp_handle *h = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, bytes);
    if (!h) return NULL;
    h->bytes = bytes;
    h->fd = -1;
    h->dir = dir;
    memcpy(h->path, path, strlen(path) + 1);
    return f->opening = h;
}

static void opened(struct ssh_chan *ch, uint32_t req, long rc)
{
    struct ssh_sftp *f = ch->sftp;
    struct sftp_handle *h = f->opening;
    f->opening = NULL;
    if (rc < 0) {
        free_handle(ch, h);
        status(f, req, status_of((int)rc));
        return;
    }
    h->id = f->next_handle++;
    h->fd = (int)rc;
    h->next = f->handles;
    f->handles = h;
    uint8_t b[4];
    ssh_put_be32(b, h->id);
    struct ssh_wr w = begin(f, FXP_HANDLE, req);
    ssh_put_string(&w, b, 4);
    end(f, &w);
}

enum { OPEN_LOOK, OPEN_FILE, OPEN_REPLACEMENT };

/* A replacement is path with ".part-N" appended, for the first N not in use. The request's other fields leave room for
 * the suffix in a path buffer. */
static bool open_file(struct ssh_chan *ch, uint32_t id, unsigned flags)
{
    struct ssh_sftp *f = ch->sftp;
    const char *path = f->path[0];
    long rc;
    struct sftp_handle *h = opening(ch, path, false);
    if (!h) { status(f, id, FX_FAILURE); return true; }
    if (f->step == OPEN_LOOK) {
        f->step = OPEN_FILE;
        if ((flags & SSH_FS_WRITE) && !(flags & (SSH_FS_TRUNCATE | SSH_FS_APPEND | SSH_FS_EXCLUSIVE))) {
            struct ssh_fs_stat st;
            f->step = OPEN_LOOK;
            if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_STAT, .path = path }, &st, &rc)) return false;
            h->replaces = h->keep_tail = !rc && !st.directory && st.size;
            f->step = h->replaces ? OPEN_REPLACEMENT : OPEN_FILE;
        }
    }
    struct ssh_file_request q = { .op = SSH_FILE_OPEN, .path = path, .flags = flags };
    if (h->replaces) {
        q.path = f->path[1];
        q.path2 = path;
        q.flags = (flags & SSH_FS_READ) | SSH_FS_WRITE | SSH_FS_CREATE | SSH_FS_EXCLUSIVE;
    }
    for (;; f->step++) {
        if (h->replaces) {
            struct ssh_text t;
            ssh_text_init(&t, f->path[1], sizeof f->path[1]);
            ssh_text_str(&t, path);
            ssh_text_str(&t, ".part-");
            ssh_text_u64(&t, f->step - OPEN_REPLACEMENT, 0);
        }
        if (!file(ch, q, NULL, &rc)) return false;
        if (!h->replaces || rc != -EEXIST) break;
    }
    opened(ch, id, rc);
    return true;
}

enum { CLOSE_ORIGINAL, CLOSE_READ, CLOSE_WRITE, CLOSE_FILE };

/* Closes a handle. A replacement that keeps the original's tail gets it first, through the reply buffer, which is free
 * until the status is built; if that fails, the replacement is abandoned and the original stays. */
static bool close_handle(struct ssh_chan *ch, uint32_t id, struct sftp_handle *h)
{
    struct ssh_sftp *f = ch->sftp;
    long rc = 0;
    if (f->step < CLOSE_FILE && !(h->replaces && h->keep_tail)) f->step = CLOSE_FILE;
    if (f->step == CLOSE_ORIGINAL) {
        if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_OPEN, .path = h->path, .flags = SSH_FS_READ }, NULL, &rc))
            return false;
        if (rc >= 0) { f->original = (int)rc; f->step = CLOSE_READ; }
    }
    while (rc >= 0 && f->step < CLOSE_FILE) {
        struct ssh_file_request q = { .op = SSH_FILE_READ, .fd = f->original, .offset = h->written, .data = f->reply,
                                      .bytes = SFTP_DATA_MAX };
        if (f->step == CLOSE_WRITE) { q.op = SSH_FILE_WRITE; q.fd = h->fd; q.bytes = f->tail; }
        if (!file(ch, q, NULL, &rc)) return false;
        if (f->step == CLOSE_READ) {
            f->tail = rc > 0 ? (size_t)rc : 0;
            f->step = rc ? CLOSE_WRITE : CLOSE_FILE;
        } else if (rc >= 0) {
            if ((size_t)rc != f->tail) rc = -EIO;
            h->written += f->tail;
            f->step = CLOSE_READ;
        }
    }
    if (f->original >= 0) { ssh_file_abandon(ch, f->original, false); f->original = -1; }
    if (rc >= 0) {
        /* The descriptor is the queue's from here on, whether or not its close has run. */
        const struct ssh_file_request q = { .op = h->dir ? SSH_FILE_CLOSEDIR : SSH_FILE_CLOSE, .fd = h->fd };
        h->fd = -1;
        if (!file(ch, q, NULL, &rc)) return false;
    }
    for (struct sftp_handle **p = &f->handles; *p; p = &(*p)->next)
        if (*p == h) { *p = h->next; break; }
    free_handle(ch, h);
    status(f, id, rc < 0 ? status_of((int)rc) : FX_OK);
    return true;
}

static bool path_arg(struct ssh_rd *r, char *out)
{
    size_t n;
    const uint8_t *p = ssh_get_string(r, &n);
    return !r->bad && ssh_path_normalize(p, n, out, SFTP_MESSAGE_MAX);
}

/* Serves the request in f->request. False while a file operation of it is queued: it is then served again. */
static bool serve(struct ssh_chan *ch)
{
    struct ssh_sftp *f = ch->sftp;
    struct ssh_rd r = { f->request + 1, f->request_len - 1, false };
    uint8_t type = f->request[0];
    if (type == FXP_INIT) {
        struct ssh_wr w = { f->reply, 4, sizeof f->reply, false };
        ssh_put_u8(&w, FXP_VERSION);
        ssh_put_u32(&w, 3);
        ssh_put_cstring(&w, "limits@openssh.com");
        ssh_put_cstring(&w, "1");
        ssh_put_cstring(&w, "posix-rename@openssh.com");
        ssh_put_cstring(&w, "1");
        end(f, &w);
        f->initialized = true;
        return true;
    }
    uint32_t id = ssh_get_u32(&r);
    if (r.bad || !f->initialized) { status(f, id, FX_BAD_MESSAGE); return true; }
    char *p0 = f->path[0], *p1 = f->path[1];
    struct ssh_fs_stat st = { 0 };
    long rc;
    switch (type) {
    case FXP_REALPATH: {
        if (!path_arg(&r, p0)) break;
        struct ssh_wr w = begin(f, FXP_NAME, id);
        ssh_put_u32(&w, 1);
        ssh_put_cstring(&w, p0);
        ssh_put_cstring(&w, "");
        ssh_put_u32(&w, 0);
        end(f, &w);
        return true;
    }
    case FXP_STAT: case FXP_LSTAT: case FXP_FSTAT: {
        struct ssh_file_request q = { .op = SSH_FILE_STAT, .path = p0 };
        if (type == FXP_FSTAT) {
            struct sftp_handle *h = handle_of(ch, &r);
            if (!h || h->dir) { status(f, id, FX_FAILURE); return true; }
            q = (struct ssh_file_request){ .op = SSH_FILE_FSTAT, .fd = h->fd };
        } else if (!path_arg(&r, p0)) break;
        if (!file(ch, q, &st, &rc)) return false;
        if (rc < 0) { status(f, id, status_of((int)rc)); return true; }
        struct ssh_wr w = begin(f, FXP_ATTRS, id);
        put_attrs(&w, &st);
        end(f, &w);
        return true;
    }
    case FXP_SETSTAT: case FXP_FSETSTAT: {
        /* The file service stores no permissions, owners or times, and changes a size only by appending. A size equal
         * to the current size succeeds; on a replacement it also drops the original's tail. */
        struct sftp_handle *h = NULL;
        if (type == FXP_FSETSTAT) { h = handle_of(ch, &r); if (!h || h->dir) { status(f, id, FX_FAILURE); return true; } }
        else if (!path_arg(&r, p0)) break;
        uint32_t flags = ssh_get_u32(&r);
        if (!r.bad && !flags) { status(f, id, FX_OK); return true; }
        uint64_t size = (uint64_t)ssh_get_u32(&r) << 32;
        size |= ssh_get_u32(&r);
        if (r.bad || !(flags & ATTR_SIZE)) { status(f, id, r.bad ? FX_BAD_MESSAGE : FX_OP_UNSUPPORTED); return true; }
        if (flags != ATTR_SIZE) { status(f, id, FX_OP_UNSUPPORTED); return true; }
        if (h && h->replaces) {
            if (size == h->written) h->keep_tail = false;
            status(f, id, size == h->written ? FX_OK : FX_OP_UNSUPPORTED);
            return true;
        }
        if (!file(ch, h ? (struct ssh_file_request){ .op = SSH_FILE_FSTAT, .fd = h->fd }
                        : (struct ssh_file_request){ .op = SSH_FILE_STAT, .path = p0 }, &st, &rc)) return false;
        status(f, id, rc < 0 ? status_of((int)rc) : st.size == size ? FX_OK : FX_OP_UNSUPPORTED);
        return true;
    }
    case FXP_OPEN: {
        if (!path_arg(&r, p0)) break;
        uint32_t pflags = ssh_get_u32(&r);
        if (r.bad) break;
        return open_file(ch, id,
                         (pflags & FXF_READ ? SSH_FS_READ : 0) | (pflags & FXF_WRITE ? SSH_FS_WRITE : 0) |
                         (pflags & FXF_CREAT ? SSH_FS_CREATE : 0) | (pflags & FXF_TRUNC ? SSH_FS_TRUNCATE : 0) |
                         (pflags & FXF_EXCL ? SSH_FS_EXCLUSIVE : 0) | (pflags & FXF_APPEND ? SSH_FS_APPEND : 0));
    }
    case FXP_OPENDIR:
        if (!path_arg(&r, p0)) break;
        if (!opening(ch, p0, true)) { status(f, id, FX_FAILURE); return true; }
        if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_OPENDIR, .path = p0 }, NULL, &rc)) return false;
        opened(ch, id, rc);
        return true;
    case FXP_CLOSE: {
        struct sftp_handle *h = handle_of(ch, &r);
        if (!h) { status(f, id, FX_FAILURE); return true; }
        return close_handle(ch, id, h);
    }
    case FXP_READ: {
        struct sftp_handle *h = handle_of(ch, &r);
        uint64_t off = (uint64_t)ssh_get_u32(&r) << 32;
        off |= ssh_get_u32(&r);
        uint32_t n = ssh_get_u32(&r);
        if (r.bad) break;
        if (!h || h->dir) { status(f, id, FX_FAILURE); return true; }
        if (n > SFTP_DATA_MAX) n = SFTP_DATA_MAX;
        struct ssh_wr w = begin(f, FXP_DATA, id);
        if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_READ, .fd = h->fd, .offset = off,
                                                 .data = f->reply + w.n + 4, .bytes = n }, NULL, &rc)) return false;
        if (rc <= 0) { status(f, id, rc ? status_of((int)rc) : FX_EOF); return true; }
        ssh_put_u32(&w, (uint32_t)rc);
        w.n += (size_t)rc;
        end(f, &w);
        return true;
    }
    case FXP_WRITE: {
        struct sftp_handle *h = handle_of(ch, &r);
        uint64_t off = (uint64_t)ssh_get_u32(&r) << 32;
        off |= ssh_get_u32(&r);
        size_t n;
        const uint8_t *data = ssh_get_string(&r, &n);
        if (r.bad) break;
        if (!h || h->dir) { status(f, id, FX_FAILURE); return true; }
        if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_WRITE, .fd = h->fd, .offset = off, .data = (void *)data,
                                                 .bytes = n }, NULL, &rc)) return false;
        if (rc > 0) h->written += (uint64_t)rc;
        status(f, id, rc < 0 ? status_of((int)rc) : (size_t)rc == n ? FX_OK : FX_FAILURE);
        return true;
    }
    case FXP_READDIR: {
        struct sftp_handle *h = handle_of(ch, &r);
        if (!h || !h->dir) { status(f, id, FX_FAILURE); return true; }
        /* step counts the entries, which follow their count in the reply. */
        struct ssh_wr w = begin(f, FXP_NAME, id);
        size_t count_at = w.n;
        ssh_put_u32(&w, 0);
        if (f->step) w.n = f->listed;
        char name[256];
        /* Entries are taken while one more of the longest kind surely fits; a directory read is not rewound. */
        while (w.n + 2 * sizeof name + 128 < sizeof f->reply) {
            if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_READDIR, .fd = h->fd, .data = name,
                                                     .bytes = sizeof name }, &st, &rc)) return false;
            if (rc < 0) { status(f, id, status_of((int)rc)); return true; }
            if (!rc) break;
            ssh_put_cstring(&w, name);
            put_longname(&w, name, &st);
            put_attrs(&w, &st);
            f->step++;
            f->listed = w.n;
        }
        if (!f->step) { status(f, id, FX_EOF); return true; }
        ssh_put_be32(f->reply + count_at, f->step);
        end(f, &w);
        return true;
    }
    case FXP_REMOVE: case FXP_MKDIR: case FXP_RMDIR:
        if (!path_arg(&r, p0)) break;
        if (!file(ch, (struct ssh_file_request){ .op = type == FXP_REMOVE ? SSH_FILE_REMOVE : type == FXP_MKDIR
                                                     ? SSH_FILE_MKDIR : SSH_FILE_RMDIR, .path = p0 }, NULL, &rc)) return false;
        status(f, id, rc < 0 ? status_of((int)rc) : FX_OK);
        return true;
    case FXP_RENAME: case FXP_EXTENDED: {
        bool replace = false;
        if (type == FXP_EXTENDED) {
            size_t n;
            const uint8_t *name = ssh_get_string(&r, &n);
            if (r.bad) break;
            if (n == 18 && !memcmp(name, "limits@openssh.com", 18)) {
                /* Maximum packet, read and write lengths, and open handles (0: no limit but memory). */
                struct ssh_wr w = begin(f, FXP_EXTENDED_REPLY, id);
                uint64_t v[4] = { SFTP_MESSAGE_MAX, SFTP_DATA_MAX, SFTP_DATA_MAX, 0 };
                for (unsigned i = 0; i < 4; i++) { ssh_put_u32(&w, (uint32_t)(v[i] >> 32)); ssh_put_u32(&w, (uint32_t)v[i]); }
                end(f, &w);
                return true;
            }
            if (n != 24 || memcmp(name, "posix-rename@openssh.com", 24)) { status(f, id, FX_OP_UNSUPPORTED); return true; }
            replace = true;
        }
        if (!path_arg(&r, p0) || !path_arg(&r, p1)) break;
        /* Version 3: renaming onto an existing name is an error. posix-rename is rename(2), which replaces it
         * (OpenSSH PROTOCOL 4.3). */
        if (!replace && !f->step) {
            if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_STAT, .path = p1 }, &st, &rc)) return false;
            if (!rc) { status(f, id, FX_FAILURE); return true; }
            f->step = 1;
        }
        if (!file(ch, (struct ssh_file_request){ .op = SSH_FILE_RENAME, .path = p0, .path2 = p1 }, NULL, &rc)) return false;
        status(f, id, rc < 0 ? status_of((int)rc) : FX_OK);
        return true;
    }
    default:
        status(f, id, FX_OP_UNSUPPORTED);
        return true;
    }
    status(f, id, FX_BAD_MESSAGE);
    return true;
}

/* Sends the reply in progress, then serves the next complete request, until the client or the files make it wait.
 * False when the client broke the framing. */
bool ssh_sftp_poll(struct ssh_chan *ch)
{
    struct ssh_sftp *f = ch->sftp;
    for (;;) {
        while (f->reply_sent < f->reply_len) {
            size_t n = ssh_chan_write(ch, f->reply + f->reply_sent, f->reply_len - f->reply_sent, false);
            if (!n) return true;
            f->reply_sent += n;
        }
        f->reply_len = f->reply_sent = 0;
        if (!f->request_len) {
            if (ch->in_len < 4) return true;
            uint8_t head[4];
            for (unsigned i = 0; i < 4; i++) head[i] = ch->in[(ch->in_head + i) % ch->window];
            uint32_t len = ssh_be32(head);
            if (len < 1 || len > SFTP_MESSAGE_MAX - 4) return false;
            if (ch->in_len < 4 + (size_t)len) return true;
            ssh_chan_read(ch, head, 4);
            ssh_chan_read(ch, f->request, len);
            f->request_len = len;
            f->step = 0;
        }
        if (!serve(ch)) return true;
        f->request_len = 0;
    }
}

/* Every request received whole has been served and its reply taken. */
bool ssh_sftp_idle(const struct ssh_chan *ch)
{
    const struct ssh_sftp *f = ch->sftp;
    return !f->request_len && f->reply_sent == f->reply_len;
}
