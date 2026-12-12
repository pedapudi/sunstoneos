/* SFTP version 3 (draft-ietf-secsh-filexfer-02), the version OpenSSH speaks, over the server's file interface
 * (docs/designs/ssh.md 8). Requests are served one at a time in arrival order; a reply is written completely before
 * the next request is read, so replies never interleave in the channel's byte stream. */
#include "ssh_internal.h"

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

/* A file opened for writing without truncation over an existing file is written to a new file beside it and renamed
 * over the original at close, because the file service accepts writes only at a file's end. Bytes of the original
 * beyond the new file's end are copied over at close unless the client set the size to the bytes written, which is
 * how OpenSSH ends an upload. A connection that ends first removes the new file and leaves the original intact. */
struct sftp_replace {
    char *target, *temp;
    size_t target_bytes, temp_bytes;
    uint64_t written;
    bool keep_tail;
};

struct sftp_handle {
    struct sftp_handle *next;
    uint32_t id;
    int fd;
    bool dir;
    struct sftp_replace *replace;
};

struct ssh_sftp {
    uint8_t request[SFTP_MESSAGE_MAX];
    uint8_t reply[SFTP_MESSAGE_MAX];
    size_t reply_len, reply_sent;
    struct sftp_handle *handles;
    uint32_t next_handle;
    bool initialized;
    char path[2][SFTP_MESSAGE_MAX];  /* Normalized paths of the current request: no longer than the request. */
};

static const struct ssh_fs *fs_of(struct ssh_chan *ch) { return ch->conn->server->config.fs; }

static void release_replace(const struct ssh_env *env, struct sftp_replace *x)
{
    if (!x) return;
    if (x->target) SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, x->target, x->target_bytes);
    if (x->temp) SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, x->temp, x->temp_bytes);
    SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, x, sizeof *x);
}

bool ssh_sftp_start(struct ssh_chan *ch)
{
    if (!fs_of(ch)) return false;
    ch->sftp = SS_STACK_CALL(ssh_env.alloc, ch->conn->server->env.alloc)(ch->conn->server->env.ctx, sizeof *ch->sftp);
    return ch->sftp != NULL;
}

void ssh_sftp_free(struct ssh_chan *ch)
{
    struct ssh_sftp *f = ch->sftp;
    if (!f) return;
    const struct ssh_fs *fs = fs_of(ch);
    const struct ssh_env *env = &ch->conn->server->env;
    while (f->handles) {
        struct sftp_handle *h = f->handles;
        f->handles = h->next;
        if (h->dir) SS_STACK_CALL(ssh_fs.closedir, fs->closedir)(fs->ctx, h->fd);
        else SS_STACK_CALL(ssh_fs.close, fs->close)(fs->ctx, h->fd);
        if (h->replace) SS_STACK_CALL(ssh_fs.remove, fs->remove)(fs->ctx, h->replace->temp);
        release_replace(env, h->replace);
        SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, h, sizeof *h);
    }
    SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, f, sizeof *f);
    ch->sftp = NULL;
}

bool ssh_path_normalize(const uint8_t *in, size_t n, char *out, size_t cap)
{
    size_t len = 0;
    out[0] = '/';
    len = 1;
    size_t i = 0;
    while (i < n) {
        while (i < n && in[i] == '/') i++;
        size_t start = i;
        while (i < n && in[i] != '/') i++;
        size_t k = i - start;
        if (!k || (k == 1 && in[start] == '.')) continue;
        if (k == 2 && in[start] == '.' && in[start + 1] == '.') {
            while (len > 1 && out[len - 1] != '/') len--;
            if (len > 1) len--;
            continue;
        }
        for (size_t j = start; j < i; j++) if (!in[j]) return false;
        if (len + (len > 1) + k + 1 > cap) return false;
        if (len > 1) out[len++] = '/';
        memcpy(out + len, in + start, k);
        len += k;
    }
    out[len] = 0;
    return true;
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

static void new_handle(struct ssh_chan *ch, uint32_t req, int fd, bool dir, struct sftp_replace *replace)
{
    struct ssh_sftp *f = ch->sftp;
    const struct ssh_env *env = &ch->conn->server->env;
    const struct ssh_fs *fs = fs_of(ch);
    struct sftp_handle *h = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, sizeof *h);
    if (!h) {
        if (dir) SS_STACK_CALL(ssh_fs.closedir, fs->closedir)(fs->ctx, fd);
        else SS_STACK_CALL(ssh_fs.close, fs->close)(fs->ctx, fd);
        if (replace) SS_STACK_CALL(ssh_fs.remove, fs->remove)(fs->ctx, replace->temp);
        release_replace(env, replace);
        status(f, req, FX_FAILURE);
        return;
    }
    h->id = f->next_handle++;
    h->fd = fd;
    h->dir = dir;
    h->replace = replace;
    h->next = f->handles;
    f->handles = h;
    uint8_t b[4];
    ssh_put_be32(b, h->id);
    struct ssh_wr w = begin(f, FXP_HANDLE, req);
    ssh_put_string(&w, b, 4);
    end(f, &w);
}

static void drop_handle(struct ssh_chan *ch, struct sftp_handle *gone)
{
    for (struct sftp_handle **p = &ch->sftp->handles; *p; p = &(*p)->next)
        if (*p == gone) { *p = gone->next; break; }
    release_replace(&ch->conn->server->env, gone->replace);
    SS_STACK_CALL(ssh_env.release, ch->conn->server->env.release)(ch->conn->server->env.ctx, gone, sizeof *gone);
}

static char *copy_string(const struct ssh_env *env, const char *s, const char *suffix, uint32_t n, size_t *bytes)
{
    char tail[24] = "";
    if (suffix) {
        struct ssh_text t;
        ssh_text_init(&t, tail, sizeof tail);
        ssh_text_str(&t, suffix);
        ssh_text_u64(&t, n, 0);
    }
    *bytes = strlen(s) + strlen(tail) + 1;
    char *out = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, *bytes);
    if (out) { memcpy(out, s, strlen(s)); memcpy(out + strlen(s), tail, strlen(tail) + 1); }
    return out;
}

/* Opens the new file that replaces path at close: path with ".part-N" appended, for the first N not in use. */
static int open_replace(struct ssh_chan *ch, const char *path, unsigned flags, struct sftp_replace **out)
{
    const struct ssh_env *env = &ch->conn->server->env;
    const struct ssh_fs *fs = fs_of(ch);
    struct sftp_replace *x = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, sizeof *x);
    if (!x) return -ENOMEM;
    x->keep_tail = true;
    x->target = copy_string(env, path, NULL, 0, &x->target_bytes);
    if (!x->target) { release_replace(env, x); return -ENOMEM; }
    for (uint32_t n = 0;; n++) {
        x->temp = copy_string(env, path, ".part-", n, &x->temp_bytes);
        if (!x->temp) { release_replace(env, x); return -ENOMEM; }
        int fd = SS_STACK_CALL(ssh_fs.open, fs->open)(fs->ctx, x->temp, (flags & SSH_FS_READ) | SSH_FS_WRITE | SSH_FS_CREATE | SSH_FS_EXCLUSIVE);
        if (fd >= 0) { *out = x; return fd; }
        SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, x->temp, x->temp_bytes);
        x->temp = NULL;
        if (fd != -EEXIST) { release_replace(env, x); return fd; }
    }
}

/* Completes a replacing handle whose descriptor is closed: copies the original's tail if it is kept, then renames
 * the new file over the original. The tail copy uses the reply buffer, which is free until the status is built. */
static int finish_replace(struct ssh_chan *ch, int fd, struct sftp_replace *x)
{
    const struct ssh_fs *fs = fs_of(ch);
    int rc = 0;
    if (x->keep_tail) {
        int orig = SS_STACK_CALL(ssh_fs.open, fs->open)(fs->ctx, x->target, SSH_FS_READ);
        if (orig < 0) rc = orig;
        for (uint64_t off = x->written; orig >= 0;) {
            long got = SS_STACK_CALL(ssh_fs.read, fs->read)(fs->ctx, orig, off, ch->sftp->reply, SFTP_DATA_MAX);
            if (got <= 0) { rc = (int)got; break; }
            long put = SS_STACK_CALL(ssh_fs.write, fs->write)(fs->ctx, fd, off, ch->sftp->reply, (size_t)got);
            if (put != got) { rc = put < 0 ? (int)put : -EIO; break; }
            off += (uint64_t)got;
        }
        if (orig >= 0) SS_STACK_CALL(ssh_fs.close, fs->close)(fs->ctx, orig);
    }
    int closed = SS_STACK_CALL(ssh_fs.close, fs->close)(fs->ctx, fd);
    if (!rc) rc = closed;
    if (!rc) rc = SS_STACK_CALL(ssh_fs.rename, fs->rename)(fs->ctx, x->temp, x->target);
    if (rc) SS_STACK_CALL(ssh_fs.remove, fs->remove)(fs->ctx, x->temp);
    return rc;
}

static bool path_arg(struct ssh_rd *r, char *out)
{
    size_t n;
    const uint8_t *p = ssh_get_string(r, &n);
    return !r->bad && ssh_path_normalize(p, n, out, SFTP_MESSAGE_MAX);
}

static void serve(struct ssh_chan *ch, const uint8_t *msg, size_t len)
{
    struct ssh_sftp *f = ch->sftp;
    const struct ssh_fs *fs = fs_of(ch);
    struct ssh_rd r = { msg + 1, len - 1, false };
    uint8_t type = msg[0];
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
        return;
    }
    uint32_t id = ssh_get_u32(&r);
    if (r.bad || !f->initialized) { status(f, id, FX_BAD_MESSAGE); return; }
    char *p0 = f->path[0], *p1 = f->path[1];
    struct ssh_fs_stat st = { 0 };
    int rc;
    switch (type) {
    case FXP_REALPATH: {
        if (!path_arg(&r, p0)) break;
        struct ssh_wr w = begin(f, FXP_NAME, id);
        ssh_put_u32(&w, 1);
        ssh_put_cstring(&w, p0);
        ssh_put_cstring(&w, "");
        ssh_put_u32(&w, 0);
        end(f, &w);
        return;
    }
    case FXP_STAT: case FXP_LSTAT: case FXP_FSTAT: {
        if (type == FXP_FSTAT) {
            struct sftp_handle *h = handle_of(ch, &r);
            if (!h || h->dir) { status(f, id, FX_FAILURE); return; }
            rc = SS_STACK_CALL(ssh_fs.fstat, fs->fstat)(fs->ctx, h->fd, &st);
        } else {
            if (!path_arg(&r, p0)) break;
            rc = SS_STACK_CALL(ssh_fs.stat, fs->stat)(fs->ctx, p0, &st);
        }
        if (rc < 0) { status(f, id, status_of(rc)); return; }
        struct ssh_wr w = begin(f, FXP_ATTRS, id);
        put_attrs(&w, &st);
        end(f, &w);
        return;
    }
    case FXP_SETSTAT: case FXP_FSETSTAT: {
        /* The file service stores no permissions, owners or times, and changes a size only by appending. A size equal
         * to the current size succeeds; on a replacing handle it also drops the original's tail. */
        struct sftp_handle *h = NULL;
        if (type == FXP_FSETSTAT) { h = handle_of(ch, &r); if (!h || h->dir) { status(f, id, FX_FAILURE); return; } }
        else if (!path_arg(&r, p0)) break;
        uint32_t flags = ssh_get_u32(&r);
        if (!r.bad && !flags) { status(f, id, FX_OK); return; }
        uint64_t size = (uint64_t)ssh_get_u32(&r) << 32;
        size |= ssh_get_u32(&r);
        if (r.bad || !(flags & ATTR_SIZE)) { status(f, id, r.bad ? FX_BAD_MESSAGE : FX_OP_UNSUPPORTED); return; }
        if (flags != ATTR_SIZE) { status(f, id, FX_OP_UNSUPPORTED); return; }
        if (h && h->replace) {
            if (size != h->replace->written) { status(f, id, FX_OP_UNSUPPORTED); return; }
            h->replace->keep_tail = false;
            status(f, id, FX_OK);
            return;
        }
        rc = h ? SS_STACK_CALL(ssh_fs.fstat, fs->fstat)(fs->ctx, h->fd, &st) : SS_STACK_CALL(ssh_fs.stat, fs->stat)(fs->ctx, p0, &st);
        status(f, id, rc < 0 ? status_of(rc) : st.size == size ? FX_OK : FX_OP_UNSUPPORTED);
        return;
    }
    case FXP_OPEN: {
        if (!path_arg(&r, p0)) break;
        uint32_t pflags = ssh_get_u32(&r);
        if (r.bad) break;
        unsigned flags = (pflags & FXF_READ ? SSH_FS_READ : 0) | (pflags & FXF_WRITE ? SSH_FS_WRITE : 0) |
                         (pflags & FXF_CREAT ? SSH_FS_CREATE : 0) | (pflags & FXF_TRUNC ? SSH_FS_TRUNCATE : 0) |
                         (pflags & FXF_EXCL ? SSH_FS_EXCLUSIVE : 0) | (pflags & FXF_APPEND ? SSH_FS_APPEND : 0);
        struct sftp_replace *replace = NULL;
        if ((flags & SSH_FS_WRITE) && !(flags & (SSH_FS_TRUNCATE | SSH_FS_APPEND | SSH_FS_EXCLUSIVE)) &&
            SS_STACK_CALL(ssh_fs.stat, fs->stat)(fs->ctx, p0, &st) == 0 && !st.directory && st.size)
            rc = open_replace(ch, p0, flags, &replace);
        else
            rc = SS_STACK_CALL(ssh_fs.open, fs->open)(fs->ctx, p0, flags);
        if (rc < 0) { status(f, id, status_of(rc)); return; }
        new_handle(ch, id, rc, false, replace);
        return;
    }
    case FXP_OPENDIR:
        if (!path_arg(&r, p0)) break;
        rc = SS_STACK_CALL(ssh_fs.opendir, fs->opendir)(fs->ctx, p0);
        if (rc < 0) { status(f, id, status_of(rc)); return; }
        new_handle(ch, id, rc, true, NULL);
        return;
    case FXP_CLOSE: {
        struct sftp_handle *h = handle_of(ch, &r);
        if (!h) { status(f, id, FX_FAILURE); return; }
        rc = h->dir ? SS_STACK_CALL(ssh_fs.closedir, fs->closedir)(fs->ctx, h->fd) : h->replace ? finish_replace(ch, h->fd, h->replace)
                                                                : SS_STACK_CALL(ssh_fs.close, fs->close)(fs->ctx, h->fd);
        drop_handle(ch, h);
        status(f, id, rc < 0 ? status_of(rc) : FX_OK);
        return;
    }
    case FXP_READ: {
        struct sftp_handle *h = handle_of(ch, &r);
        uint64_t off = (uint64_t)ssh_get_u32(&r) << 32;
        off |= ssh_get_u32(&r);
        uint32_t n = ssh_get_u32(&r);
        if (r.bad) break;
        if (!h || h->dir) { status(f, id, FX_FAILURE); return; }
        if (n > SFTP_DATA_MAX) n = SFTP_DATA_MAX;
        struct ssh_wr w = begin(f, FXP_DATA, id);
        long got = SS_STACK_CALL(ssh_fs.read, fs->read)(fs->ctx, h->fd, off, f->reply + w.n + 4, n);
        if (got < 0) { status(f, id, status_of((int)got)); return; }
        if (!got) { status(f, id, FX_EOF); return; }
        ssh_put_u32(&w, (uint32_t)got);
        w.n += (size_t)got;
        end(f, &w);
        return;
    }
    case FXP_WRITE: {
        struct sftp_handle *h = handle_of(ch, &r);
        uint64_t off = (uint64_t)ssh_get_u32(&r) << 32;
        off |= ssh_get_u32(&r);
        size_t n;
        const uint8_t *data = ssh_get_string(&r, &n);
        if (r.bad) break;
        if (!h || h->dir) { status(f, id, FX_FAILURE); return; }
        long put = SS_STACK_CALL(ssh_fs.write, fs->write)(fs->ctx, h->fd, off, data, n);
        if (put > 0 && h->replace) h->replace->written += (uint64_t)put;
        status(f, id, put < 0 ? status_of((int)put) : (size_t)put == n ? FX_OK : FX_FAILURE);
        return;
    }
    case FXP_READDIR: {
        struct sftp_handle *h = handle_of(ch, &r);
        if (!h || !h->dir) { status(f, id, FX_FAILURE); return; }
        struct ssh_wr w = begin(f, FXP_NAME, id);
        size_t count_at = w.n;
        ssh_put_u32(&w, 0);
        uint32_t count = 0;
        char name[256];
        /* Entries are taken while one more of the longest kind surely fits; a directory read is not rewound. */
        while (w.n + 2 * sizeof name + 128 < sizeof f->reply) {
            rc = SS_STACK_CALL(ssh_fs.readdir, fs->readdir)(fs->ctx, h->fd, name, sizeof name, &st);
            if (rc < 0) { status(f, id, status_of(rc)); return; }
            if (!rc) break;
            ssh_put_cstring(&w, name);
            put_longname(&w, name, &st);
            put_attrs(&w, &st);
            count++;
        }
        if (!count) { status(f, id, FX_EOF); return; }
        ssh_put_be32(f->reply + count_at, count);
        end(f, &w);
        return;
    }
    case FXP_REMOVE: case FXP_MKDIR: case FXP_RMDIR:
        if (!path_arg(&r, p0)) break;
        rc = type == FXP_REMOVE ? SS_STACK_CALL(ssh_fs.remove, fs->remove)(fs->ctx, p0) : type == FXP_MKDIR ? SS_STACK_CALL(ssh_fs.mkdir, fs->mkdir)(fs->ctx, p0)
                                                                              : SS_STACK_CALL(ssh_fs.rmdir, fs->rmdir)(fs->ctx, p0);
        status(f, id, rc < 0 ? status_of(rc) : FX_OK);
        return;
    case FXP_RENAME:
        if (!path_arg(&r, p0) || !path_arg(&r, p1)) break;
        /* Version 3: renaming onto an existing name is an error. */
        if (SS_STACK_CALL(ssh_fs.stat, fs->stat)(fs->ctx, p1, &st) == 0) { status(f, id, FX_FAILURE); return; }
        rc = SS_STACK_CALL(ssh_fs.rename, fs->rename)(fs->ctx, p0, p1);
        status(f, id, rc < 0 ? status_of(rc) : FX_OK);
        return;
    case FXP_EXTENDED: {
        size_t n;
        const uint8_t *name = ssh_get_string(&r, &n);
        if (r.bad) break;
        if (n == 18 && !memcmp(name, "limits@openssh.com", 18)) {
            /* Maximum packet, read and write lengths, and open handles (0: no limit but memory). */
            struct ssh_wr w = begin(f, FXP_EXTENDED_REPLY, id);
            uint64_t v[4] = { SFTP_MESSAGE_MAX, SFTP_DATA_MAX, SFTP_DATA_MAX, 0 };
            for (unsigned i = 0; i < 4; i++) { ssh_put_u32(&w, (uint32_t)(v[i] >> 32)); ssh_put_u32(&w, (uint32_t)v[i]); }
            end(f, &w);
            return;
        }
        if (n == 24 && !memcmp(name, "posix-rename@openssh.com", 24)) {
            /* rename(2): an existing target is replaced (OpenSSH PROTOCOL 4.3). */
            if (!path_arg(&r, p0) || !path_arg(&r, p1)) break;
            rc = SS_STACK_CALL(ssh_fs.rename, fs->rename)(fs->ctx, p0, p1);
            status(f, id, rc < 0 ? status_of(rc) : FX_OK);
            return;
        }
        status(f, id, FX_OP_UNSUPPORTED);
        return;
    }
    default:
        status(f, id, FX_OP_UNSUPPORTED);
        return;
    }
    status(f, id, FX_BAD_MESSAGE);
}

/* Sends the reply in progress, then serves the next complete request. False when the client broke the framing. */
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
        if (ch->in_len < 4) return true;
        uint8_t head[4];
        for (unsigned i = 0; i < 4; i++) head[i] = ch->in[(ch->in_head + i) % ch->window];
        uint32_t len = ssh_be32(head);
        if (len < 1 || len > SFTP_MESSAGE_MAX - 4) return false;
        if (ch->in_len < 4 + (size_t)len) return true;
        ssh_chan_read(ch, head, 4);
        ssh_chan_read(ch, f->request, len);
        serve(ch, f->request, len);
    }
}
