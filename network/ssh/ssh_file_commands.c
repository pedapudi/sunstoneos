#include "ssh_internal.h"
#include <sunstone_stack_callbacks.h>
#include "ssh_file_commands.h"
#include "fat32_rw.h"
#include <errno.h>
#include <string.h>

static long sync_file_call(const struct ssh_fs *fs, struct ssh_file_request *r)
{
    if (!fs) return -ENODEV;
    void *ctx = fs->ctx;
    switch (r->op) {
    case SSH_FILE_OPEN:     return SS_STACK_LOAD(ssh_fs.open, fs->open)(ctx, r->path, r->flags);
    case SSH_FILE_READ:     return SS_STACK_LOAD(ssh_fs.read, fs->read)(ctx, r->fd, r->offset, r->data, r->bytes);
    case SSH_FILE_WRITE:    return SS_STACK_LOAD(ssh_fs.write, fs->write)(ctx, r->fd, r->offset, r->data, r->bytes);
    case SSH_FILE_CLOSE:    return SS_STACK_LOAD(ssh_fs.close, fs->close)(ctx, r->fd);
    case SSH_FILE_STAT:     return SS_STACK_LOAD(ssh_fs.stat, fs->stat)(ctx, r->path, &r->st);
    case SSH_FILE_FSTAT:    return SS_STACK_LOAD(ssh_fs.fstat, fs->fstat)(ctx, r->fd, &r->st);
    case SSH_FILE_OPENDIR:  return SS_STACK_LOAD(ssh_fs.opendir, fs->opendir)(ctx, r->path);
    case SSH_FILE_READDIR:  return SS_STACK_LOAD(ssh_fs.readdir, fs->readdir)(ctx, r->fd, r->data, r->bytes, &r->st);
    case SSH_FILE_CLOSEDIR: return SS_STACK_LOAD(ssh_fs.closedir, fs->closedir)(ctx, r->fd);
    case SSH_FILE_REMOVE:   return SS_STACK_LOAD(ssh_fs.remove, fs->remove)(ctx, r->path);
    case SSH_FILE_MKDIR:    return SS_STACK_LOAD(ssh_fs.mkdir, fs->mkdir)(ctx, r->path);
    case SSH_FILE_RMDIR:    return SS_STACK_LOAD(ssh_fs.rmdir, fs->rmdir)(ctx, r->path);
    case SSH_FILE_RENAME:   return SS_STACK_LOAD(ssh_fs.rename, fs->rename)(ctx, r->path, r->path2);
    case SSH_FILE_SYNC:     return -ENOSYS;
    }
    return -EINVAL;
}

void ssh_file_abandon(struct ssh_chan *ch, int fd, bool directory)
{
    const struct ssh_config *config = &ch->conn->server->config;
    if (config->files) SS_STACK_CALL(ssh_file_ops.abandon, config->files->abandon)(config->files->ctx, fd, directory);
    else {
        struct ssh_file_request r = { .fd = fd, .op = directory ? SSH_FILE_CLOSEDIR : SSH_FILE_CLOSE };
        (void)sync_file_call(config->fs, &r);
    }
}

int ssh_file_call(struct ssh_chan *ch, void **ticket, struct ssh_file_request *r, long *result)
{
    const struct ssh_config *config = &ch->conn->server->config;
    const struct ssh_file_ops *ops = config->files;
    if (!ops) {
        *result = sync_file_call(config->fs, r);
        return 1;
    }
    if (!*ticket) {
        int rc = SS_STACK_CALL(ssh_file_ops.submit, ops->submit)(ops->ctx, r, ticket);
        if (rc < 0) {
            if (r->op == SSH_FILE_CLOSE || r->op == SSH_FILE_CLOSEDIR)
                ssh_file_abandon(ch, r->fd, r->op == SSH_FILE_CLOSEDIR);
            *result = rc;
            return 1;
        }
    }
    if (!SS_STACK_CALL(ssh_file_ops.poll, ops->poll)(ops->ctx, *ticket, r, result)) return 0;
    *ticket = NULL;
    return 1;
}

void ssh_file_cancel(struct ssh_chan *ch, void **ticket)
{
    if (*ticket) {
        const struct ssh_file_ops *ops = ch->conn->server->config.files;
        SS_STACK_CALL(ssh_file_ops.cancel, ops->cancel)(ops->ctx, *ticket);
        *ticket = NULL;
    }
}

enum file_action { CAT, SOURCE, SINK, LS, CD, PWD, REMOVE, MKDIR, RMDIR, RENAME };
enum file_phase { NEXT, STAT, OPEN, TELL_END, READ, WRITE, OPENDIR, READDIR, CHANGE, CLOSE, END };

struct file_state {
    enum file_phase phase;
    int fd, arg, status;
    bool directory;
    char *path, *path2;
    void *ticket;
    uint64_t offset;
    uint8_t *buffer, *read_target;
    size_t capacity, bytes, position, requested;

    /* Names read from the FAT directory and the type and decimal size printed beside them. */
    char name[FWR_NAME_MAX + 1];
    char columns[sizeof("d 18446744073709551615  ")];
    /* The longest diagnostic consists of command, ": ", operand, ": ", reason, newline and terminator. */
    const char *parts[7];
    size_t part, part_pos;
    bool diagnostic;
};

static void clear_paths(struct ssh_cmd *cmd, struct file_state *s)
{
    if (s->path) ssh_cmd_free_path(cmd, s->path);
    if (s->path2) ssh_cmd_free_path(cmd, s->path2);
    s->path = s->path2 = NULL;
}

void ssh_file_stop(struct ssh_cmd *cmd)
{
    struct file_state *s = (void *)(uintptr_t)ssh_cmd_state(cmd)[0];
    if (!s) return;
    bool closing = s->phase == CLOSE && s->ticket;
    ssh_file_cancel(cmd->chan, &s->ticket);
    if (s->fd >= 0 && !closing) ssh_file_abandon(cmd->chan, s->fd, s->directory);
    clear_paths(cmd, s);
    const struct ssh_env *env = &ssh_cmd_server(cmd)->env;
    if (s->buffer) SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, s->buffer, s->capacity);
    SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, s, sizeof *s);
    ssh_cmd_state(cmd)[0] = 0;
}

static bool drain_text(struct ssh_cmd *cmd, struct file_state *s)
{
    while (s->parts[s->part]) {
        const char *p = s->parts[s->part] + s->part_pos;
        size_t left = strlen(p);
        size_t n = s->diagnostic ? ssh_cmd_write_err(cmd, p, left) : ssh_cmd_write(cmd, p, left);
        if (n < left) { s->part_pos += n; return false; }
        s->part++;
        s->part_pos = 0;
    }
    s->part = 0;
    s->parts[0] = NULL;
    return true;
}

static void failure(struct ssh_cmd *cmd, struct file_state *s, int error)
{
    const char *arg = s->arg < ssh_cmd_argc(cmd) ? ssh_cmd_arg(cmd, s->arg) : s->path;
    size_t n = 0;
    s->parts[n++] = ssh_cmd_arg(cmd, 0);
    s->parts[n++] = ": ";
    if (arg) {
        s->parts[n++] = arg;
        s->parts[n++] = ": ";
    }
    s->parts[n++] = strerror(-error);
    s->parts[n++] = "\n";
    s->parts[n] = NULL;
    s->diagnostic = true;
    s->status = 1;
    s->phase = s->fd >= 0 ? CLOSE : NEXT;
}

static const char *usage(enum file_action action, int argc)
{
    switch (action) {
    case LS:     return argc <= 2 ? NULL : "usage: ls [PATH]\n";
    case CD:     return argc <= 2 ? NULL : "usage: cd [DIR]\n";
    case PWD:    return argc == 1 ? NULL : "usage: pwd\n";
    case REMOVE: return argc >= 2 ? NULL : "usage: rm PATH...\n";
    case MKDIR:  return argc >= 2 ? NULL : "usage: mkdir PATH...\n";
    case RMDIR:  return argc >= 2 ? NULL : "usage: rmdir PATH...\n";
    case RENAME: return argc == 3 ? NULL : "usage: mv FROM TO\n";
    case SOURCE: case SINK: return argc == 2 ? NULL : "missing redirection operand\n";
    case CAT: return NULL;
    }
    return NULL;
}

static struct file_state *start(struct ssh_cmd *cmd, enum file_action action)
{
    struct file_state *s = (void *)(uintptr_t)ssh_cmd_state(cmd)[0];
    if (s) return s;
    const struct ssh_env *env = &ssh_cmd_server(cmd)->env;
    s = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, sizeof *s);
    if (!s) return NULL;
    ssh_cmd_state(cmd)[0] = (uintptr_t)s;
    s->fd = -1;
    s->parts[0] = usage(action, ssh_cmd_argc(cmd));
    if (s->parts[0]) {
        s->phase = END;
        s->diagnostic = true;
        s->status = 2;
    }
    return s;
}

static void list_entry(struct file_state *s, const char *name, const struct ssh_fs_stat *st)
{
    struct ssh_text text;
    ssh_text_init(&text, s->columns, sizeof s->columns);
    ssh_text_str(&text, st->directory ? "d " : "- ");
    ssh_text_u64(&text, st->size, 12);
    ssh_text_str(&text, "  ");
    s->parts[0] = s->columns;
    s->parts[1] = name;
    s->parts[2] = st->directory ? "/\n" : "\n";
    s->parts[3] = NULL;
    s->diagnostic = false;
}

static void next_operand(struct ssh_cmd *cmd, struct file_state *s, enum file_action action)
{
    clear_paths(cmd, s);
    int argc = ssh_cmd_argc(cmd);
    bool multiple = action == CAT || action == MKDIR || action == RMDIR || action == REMOVE;
    if (s->arg && (!multiple || s->arg >= argc - 1)) {
        s->phase = END;
        return;
    }
    s->arg++;
    const char *operand = s->arg < argc ? ssh_cmd_arg(cmd, s->arg) : action == CD ? "/" : ".";
    s->path = ssh_cmd_path(cmd, operand);
    if (action == RENAME) s->path2 = ssh_cmd_path(cmd, ssh_cmd_arg(cmd, 2));
    if (!s->path || (action == RENAME && !s->path2)) {
        failure(cmd, s, -ENOMEM);
        return;
    }
    s->offset = 0;
    switch (action) {
    case CAT: case SOURCE: case SINK: s->phase = OPEN; break;
    case LS: case CD: s->phase = STAT; break;
    case REMOVE: case MKDIR: case RMDIR: case RENAME: s->phase = CHANGE; break;
    case PWD:
        s->parts[0] = s->path;
        s->parts[1] = "\n";
        s->parts[2] = NULL;
        s->phase = END;
        break;
    }
}

static bool file_buffer(struct ssh_cmd *cmd, struct file_state *s, size_t need)
{
    if (need <= s->capacity) return true;
    const struct ssh_env *env = &ssh_cmd_server(cmd)->env;
    uint8_t *buf = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, need);
    if (!buf) {
        failure(cmd, s, -ENOMEM);
        return false;
    }
    if (s->buffer) SS_STACK_CALL(ssh_env.release, env->release)(env->ctx, s->buffer, s->capacity);
    s->buffer = buf;
    s->capacity = need;
    return true;
}

static bool read_file(struct ssh_cmd *cmd, struct file_state *s)
{
    struct ssh_pipe *edge = ssh_cmd_pipe(cmd, true);
    if (edge && ssh_pipe_broken(edge)) {
        ssh_file_cancel(cmd->chan, &s->ticket);
        s->phase = CLOSE;
        return true;
    }
    if (s->bytes != s->position) {
        s->position += ssh_cmd_write(cmd, s->buffer + s->position, s->bytes - s->position);
        if (s->position != s->bytes) return false;
        s->bytes = s->position = 0;
    }
    if (!s->ticket) {
        /* The channel availability calls arm the pipe and recheck before the shell sleeps. */
        size_t room = ssh_cmd_room(cmd);
        if (room && edge) room = ssh_pipe_reserve(edge, &s->read_target);
        if (!room) return edge && ssh_pipe_broken(edge);
        s->requested = room;
        if (!edge) {
            if (!file_buffer(cmd, s, s->requested)) return true;
            s->read_target = s->buffer;
        }
    }
    /* The output span belongs to this producer through completion of the request. */
    struct ssh_file_request r = {
        .op = SSH_FILE_READ, .fd = s->fd, .offset = s->offset, .data = s->read_target, .bytes = s->requested,
    };
    long n;
    if (!ssh_file_call(cmd->chan, &s->ticket, &r, &n)) return false;
    if (n < 0 || (size_t)n > s->requested) failure(cmd, s, n < 0 ? (int)n : -EIO);
    else if (!n) s->phase = CLOSE;
    else {
        s->offset += (size_t)n;
        if (edge) {
            ssh_pipe_commit(edge, (size_t)n);
            ++cmd->chan->progress;
        } else s->bytes = (size_t)n;
    }
    return true;
}

static bool write_file(struct ssh_cmd *cmd, struct file_state *s)
{
    struct ssh_pipe *edge = ssh_cmd_pipe(cmd, false);
    const uint8_t *src = NULL;
    if (edge) {
        size_t span = ssh_cmd_readable(cmd) ? ssh_pipe_peek(edge, &src) : 0;
        if (!s->ticket) s->requested = span;
    } else {
        if (s->bytes == s->position) {
            size_t take = ssh_cmd_readable(cmd);
            if (!file_buffer(cmd, s, take)) return true;
            s->bytes = take ? ssh_cmd_read(cmd, s->buffer, take) : 0;
            s->position = 0;
        }
        s->requested = s->bytes - s->position;
        src = s->requested ? s->buffer + s->position : NULL;
    }
    if (!s->requested) {
        if (!(edge ? ssh_pipe_eof(edge) : ssh_cmd_input_ended(cmd))) return false;
        /* ss_close flushes the writer and returns a flush or close failure to the pipeline. */
        s->phase = CLOSE;
        return true;
    }
    struct ssh_file_request r = {
        .op = SSH_FILE_WRITE, .fd = s->fd, .offset = s->offset, .data = (void *)src, .bytes = s->requested,
    };
    long n;
    if (!ssh_file_call(cmd->chan, &s->ticket, &r, &n)) return false;
    if (n <= 0 || (size_t)n > s->requested) failure(cmd, s, n < 0 ? (int)n : -EIO);
    else {
        s->offset += (size_t)n;
        if (edge) {
            ssh_pipe_consume(edge, (size_t)n);
            ++cmd->chan->progress;
        } else s->position += (size_t)n;
    }
    return true;
}

static enum ssh_file_op change_op(enum file_action action)
{
    switch (action) {
    case REMOVE: return SSH_FILE_REMOVE;
    case MKDIR:  return SSH_FILE_MKDIR;
    case RMDIR:  return SSH_FILE_RMDIR;
    default:     return SSH_FILE_RENAME;
    }
}

static int file_run(struct ssh_cmd *cmd, enum file_action action, bool prepare)
{
    struct file_state *s = start(cmd, action);
    if (!s) return 1;
    while (!ssh_cmd_interrupted(cmd)) {
        if (!drain_text(cmd, s)) return SSH_CMD_MORE;
        struct ssh_file_request r = { .fd = s->fd, .path = s->path };
        long rc;
        switch (s->phase) {
        case NEXT:
            next_operand(cmd, s, action);
            continue;
        case OPEN:
            r.op = SSH_FILE_OPEN;
            r.flags = SSH_FS_READ;
            if (action == SINK) {
                bool append = !strcmp(ssh_cmd_arg(cmd, 0), ">>");
                r.flags = SSH_FS_WRITE | SSH_FS_CREATE | (append ? SSH_FS_APPEND : SSH_FS_TRUNCATE);
            }
            if (!ssh_file_call(cmd->chan, &s->ticket, &r, &rc)) return SSH_CMD_MORE;
            if (rc < 0) break;
            s->fd = (int)rc;
            if (action == SINK) s->phase = (r.flags & SSH_FS_APPEND) ? TELL_END : WRITE;
            else s->phase = READ;
            continue;
        case TELL_END:
            r.op = SSH_FILE_FSTAT;
            if (!ssh_file_call(cmd->chan, &s->ticket, &r, &rc)) return SSH_CMD_MORE;
            if (rc < 0) break;
            s->offset = r.st.size;
            s->phase = WRITE;
            continue;
        case READ: case WRITE:
            if (prepare) return 0;
            if (s->phase == READ ? !read_file(cmd, s) : !write_file(cmd, s)) return SSH_CMD_MORE;
            continue;
        case STAT:
            r.op = SSH_FILE_STAT;
            if (!ssh_file_call(cmd->chan, &s->ticket, &r, &rc)) return SSH_CMD_MORE;
            if (rc < 0) break;
            if (action == CD) {
                rc = r.st.directory ? ssh_cmd_set_cwd(cmd, s->path) : -ENOTDIR;
                if (rc < 0) break;
                s->phase = END;
            } else if (r.st.directory) s->phase = OPENDIR;
            else {
                const char *leaf = s->path;
                for (const char *p = leaf; *p; p++) if (*p == '/') leaf = p + 1;
                list_entry(s, leaf, &r.st);
                s->phase = END;
            }
            continue;
        case OPENDIR:
            r.op = SSH_FILE_OPENDIR;
            if (!ssh_file_call(cmd->chan, &s->ticket, &r, &rc)) return SSH_CMD_MORE;
            if (rc < 0) break;
            s->directory = true;
            s->fd = (int)rc;
            s->phase = READDIR;
            continue;
        case READDIR:
            r.op = SSH_FILE_READDIR;
            r.data = s->name;
            r.bytes = sizeof s->name;
            if (!ssh_file_call(cmd->chan, &s->ticket, &r, &rc)) return SSH_CMD_MORE;
            if (rc < 0) break;
            if (rc) list_entry(s, s->name, &r.st);
            else s->phase = CLOSE;
            continue;
        case CHANGE:
            r.op = change_op(action);
            r.path2 = s->path2;
            if (!ssh_file_call(cmd->chan, &s->ticket, &r, &rc)) return SSH_CMD_MORE;
            if (rc < 0) break;
            s->phase = NEXT;
            continue;
        case CLOSE:
            r.op = s->directory ? SSH_FILE_CLOSEDIR : SSH_FILE_CLOSE;
            if (!ssh_file_call(cmd->chan, &s->ticket, &r, &rc)) return SSH_CMD_MORE;
            s->fd = -1;
            s->directory = false;
            s->bytes = s->position = 0;
            if (rc < 0) break;
            s->phase = NEXT;
            continue;
        case END: {
            int status = s->status;
            ssh_file_stop(cmd);
            return status;
        }
        }
        failure(cmd, s, (int)rc);
    }
    ssh_file_stop(cmd);
    return 130;
}

int ssh_cat_files(struct ssh_cmd *cmd) { return file_run(cmd, CAT, false); }
static int source(struct ssh_cmd *cmd) { return file_run(cmd, SOURCE, false); }
static int sink(struct ssh_cmd *cmd) { return file_run(cmd, SINK, false); }
static int ls(struct ssh_cmd *cmd) { return file_run(cmd, LS, false); }
static int cd(struct ssh_cmd *cmd) { return file_run(cmd, CD, false); }
static int pwd(struct ssh_cmd *cmd) { return file_run(cmd, PWD, false); }
static int remove_file(struct ssh_cmd *cmd) { return file_run(cmd, REMOVE, false); }
static int make_dir(struct ssh_cmd *cmd) { return file_run(cmd, MKDIR, false); }
static int remove_dir(struct ssh_cmd *cmd) { return file_run(cmd, RMDIR, false); }
static int rename_file(struct ssh_cmd *cmd) { return file_run(cmd, RENAME, false); }

const struct ssh_command ssh_file_source = { "<", NULL, source, NULL, ssh_file_stop, NULL };
const struct ssh_command ssh_file_sink = { ">", NULL, sink, NULL, ssh_file_stop, NULL };

int ssh_file_prepare(struct ssh_cmd *cmd)
{
    /* The shell runs a redirection's stage through its definition (ssh_shell.c). */
    SS_STACK_TABLE(ssh_command.step, ssh_file_source, step);
    SS_STACK_TABLE(ssh_command.stop, ssh_file_source, stop);
    SS_STACK_TABLE(ssh_command.step, ssh_file_sink, step);
    SS_STACK_TABLE(ssh_command.stop, ssh_file_sink, stop);
    return file_run(cmd, cmd->def == &ssh_file_source ? SOURCE : SINK, true);
}

const struct ssh_command *ssh_file_builtin(const struct ssh_server *server, size_t index)
{
    static const struct ssh_command commands[] = {
        { "pwd", "print the working directory", pwd, NULL, ssh_file_stop, NULL },
        { "cd", "change the working directory: cd [DIR]", cd, NULL, ssh_file_stop, NULL },
        { "ls", "list a directory, or show a file: ls [PATH]", ls, NULL, ssh_file_stop, NULL },
        { "rm", "remove files: rm PATH...", remove_file, NULL, ssh_file_stop, NULL },
        { "mv", "rename within a directory, replacing TO: mv FROM TO", rename_file, NULL, ssh_file_stop, NULL },
        { "mkdir", "make directories: mkdir PATH...", make_dir, NULL, ssh_file_stop, NULL },
        { "rmdir", "remove empty directories: rmdir PATH...", remove_dir, NULL, ssh_file_stop, NULL },
    };
    SS_STACK_ARRAY(ssh_command.step, commands, step);
    SS_STACK_ARRAY(ssh_command.stop, commands, stop);
    if (index && !server->config.files && !server->config.fs) return NULL;
    return index < sizeof commands / sizeof commands[0] ? &commands[index] : NULL;
}
