/* The built-in commands that need nothing from the operating system (docs/designs/ssh.md 8), and the file commands of
 * a server that serves files (struct ssh_config fs). The OS adds its own, such as the network's counters and core load,
 * through the server's command table. */
#include "ssh_internal.h"

#include <errno.h>
#include <stdlib.h>

/* Writes a line of at most 255 bytes once the channel has room for all of it; false until then. */
static bool say(struct ssh_cmd *cmd, const char *text)
{
    size_t n = strlen(text);
    if (ssh_cmd_room(cmd) < n) return false;
    return ssh_cmd_write(cmd, text, n) == n;
}

/* state[0]: the next entry to list. */
static int help(struct ssh_cmd *cmd)
{
    const struct ssh_server *s = ssh_cmd_server(cmd);
    uint64_t *next = ssh_cmd_state(cmd);
    for (;;) {
        const struct ssh_command *def = *next < s->config.command_count ? &s->config.commands[*next]
                                                                         : ssh_builtin(s, *next - s->config.command_count);
        if (!def) break;
        /* A built-in command that the table replaces is listed once, with the table's entry. */
        if (*next >= s->config.command_count && ssh_find_command(s, def->name) != def) { ++*next; continue; }
        char line[256];
        struct ssh_text t;
        ssh_text_init(&t, line, sizeof line);
        ssh_text_str(&t, def->name);
        ssh_text_pad(&t, 10);
        ssh_text_str(&t, " ");
        ssh_text_str(&t, def->help ? def->help : "");
        ssh_text_str(&t, "\n");
        if (!say(cmd, line)) return SSH_CMD_MORE;
        ++*next;
    }
    return 0;
}

/* state[0]: arguments written; state[1]: bytes of the current one written; state[2]: its separator written. */
static int echo(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    int argc = ssh_cmd_argc(cmd);
    for (; (int)st[0] + 1 < argc; st[0]++, st[1] = 0, st[2] = 0) {
        if (st[0] && !st[2]) {
            if (ssh_cmd_write(cmd, " ", 1) != 1) return SSH_CMD_MORE;
            st[2] = 1;
        }
        const char *a = ssh_cmd_arg(cmd, (int)st[0] + 1);
        size_t len = strlen(a);
        while (st[1] < len) {
            size_t n = ssh_cmd_write(cmd, a + st[1], len - st[1]);
            if (!n) return SSH_CMD_MORE;
            st[1] += n;
        }
    }
    return ssh_cmd_write(cmd, "\n", 1) == 1 ? 0 : SSH_CMD_MORE;
}

/* --- file commands: paths are taken from "/", the served root, as SFTP takes them --------------------------------- */

/* Normalized paths fit here: the file service's paths are shorter (SS_FS_PATH_MAX, include/sunstone_fs.h). */
#define PATH_BYTES 1024u
/* A listing line: the type, the size, two spaces, a name of at most 255 bytes, "/" and the line feed. */
#define LS_LINE_BYTES 300u

static const struct ssh_fs *files(const struct ssh_cmd *cmd) { return ssh_cmd_server(cmd)->config.fs; }

/* Writes "NAME: PATH: reason" to standard error and returns 1. The client's window holds far more than one line at a
 * command's start; a line that finds no room is dropped rather than repeating the operation. */
static int fail(struct ssh_cmd *cmd, const char *path, int err)
{
    char line[PATH_BYTES + 128];
    struct ssh_text t;
    ssh_text_init(&t, line, sizeof line);
    ssh_text_str(&t, ssh_cmd_arg(cmd, 0));
    ssh_text_str(&t, ": ");
    if (path) { ssh_text_str(&t, path); ssh_text_str(&t, ": "); }
    ssh_text_str(&t, strerror(-err));
    ssh_text_str(&t, "\n");
    (void)ssh_cmd_write_err(cmd, line, strlen(line));
    return 1;
}
static int usage(struct ssh_cmd *cmd, const char *text)
{
    (void)ssh_cmd_write_err(cmd, text, strlen(text));
    return 2;
}

/* Argument i as a normalized path; "/" when it is absent. */
static bool arg_path(const struct ssh_cmd *cmd, int i, char out[PATH_BYTES])
{
    const char *a = i < ssh_cmd_argc(cmd) ? ssh_cmd_arg(cmd, i) : "/";
    return ssh_path_normalize((const uint8_t *)a, strlen(a), out, PATH_BYTES);
}

static void ls_line(struct ssh_cmd *cmd, const char *name, const struct ssh_fs_stat *st)
{
    char line[LS_LINE_BYTES + 16];
    struct ssh_text t;
    ssh_text_init(&t, line, sizeof line);
    ssh_text_str(&t, st->directory ? "d " : "- ");
    ssh_text_u64(&t, st->size, 12);
    ssh_text_str(&t, "  ");
    ssh_text_str(&t, name);
    ssh_text_str(&t, st->directory ? "/\n" : "\n");
    (void)ssh_cmd_write(cmd, line, strlen(line));
}

/* ls [PATH]: a directory's entries, one a line ("d" or "-", the size, the name), or the one line of a file.
 * state[0]: the directory's descriptor plus one while it lists. */
static int ls(struct ssh_cmd *cmd)
{
    const struct ssh_fs *fs = files(cmd);
    uint64_t *st = ssh_cmd_state(cmd);
    if (ssh_cmd_argc(cmd) > 2) return usage(cmd, "usage: ls [PATH]\n");
    struct ssh_fs_stat s;
    if (!st[0]) {
        char path[PATH_BYTES];
        if (!arg_path(cmd, 1, path)) return fail(cmd, ssh_cmd_arg(cmd, 1), -ENAMETOOLONG);
        int rc = SS_STACK_CALL(ssh_fs.stat, fs->stat)(fs->ctx, path, &s);
        if (rc < 0) return fail(cmd, path, rc);
        if (!s.directory) {
            if (ssh_cmd_room(cmd) < LS_LINE_BYTES) return SSH_CMD_MORE;
            size_t leaf = strlen(path);
            while (path[leaf - 1] != '/') leaf--;   /* a file's normalized path has a "/" before its name */
            ls_line(cmd, path + leaf, &s);
            return 0;
        }
        if ((rc = SS_STACK_CALL(ssh_fs.opendir, fs->opendir)(fs->ctx, path)) < 0) return fail(cmd, path, rc);
        st[0] = (uint64_t)rc + 1;
    }
    char name[256];
    /* An entry is taken only when its line surely fits, since a listing is not rewound. */
    while (ssh_cmd_room(cmd) >= LS_LINE_BYTES) {
        if (ssh_cmd_interrupted(cmd)) break;
        int rc = SS_STACK_CALL(ssh_fs.readdir, fs->readdir)(fs->ctx, (int)st[0] - 1, name, sizeof name, &s);
        if (rc <= 0) {
            SS_STACK_CALL(ssh_fs.closedir, fs->closedir)(fs->ctx, (int)st[0] - 1);
            st[0] = 0;
            return rc < 0 ? fail(cmd, NULL, rc) : 0;
        }
        ls_line(cmd, name, &s);
    }
    if (!ssh_cmd_interrupted(cmd)) return SSH_CMD_MORE;
    SS_STACK_CALL(ssh_fs.closedir, fs->closedir)(fs->ctx, (int)st[0] - 1);
    st[0] = 0;
    return 130;
}
static void ls_stop(struct ssh_cmd *cmd)
{
    const uint64_t *st = ssh_cmd_state(cmd);
    if (st[0]) SS_STACK_CALL(ssh_fs.closedir, files(cmd)->closedir)(files(cmd)->ctx, (int)st[0] - 1);
}

/* rm, mkdir and rmdir PATH...: each path in turn; status 1 when any failed. */
static int each_path(struct ssh_cmd *cmd, int (*op)(void *ctx, const char *path))
{
    if (ssh_cmd_argc(cmd) < 2) {
        char text[64];
        struct ssh_text t;
        ssh_text_init(&t, text, sizeof text);
        ssh_text_str(&t, "usage: ");
        ssh_text_str(&t, ssh_cmd_arg(cmd, 0));
        ssh_text_str(&t, " PATH...\n");
        return usage(cmd, text);
    }
    int status = 0;
    for (int i = 1; i < ssh_cmd_argc(cmd); i++) {
        char path[PATH_BYTES];
        int rc = arg_path(cmd, i, path) ? SS_STACK_CALL(ssh_fs.path, op)(files(cmd)->ctx, path) : -ENAMETOOLONG;
        if (rc < 0) status = fail(cmd, ssh_cmd_arg(cmd, i), rc);
    }
    return status;
}
static int rm(struct ssh_cmd *cmd) { return each_path(cmd, files(cmd)->remove); }
static int mkdir_cmd(struct ssh_cmd *cmd) { return each_path(cmd, files(cmd)->mkdir); }
static int rmdir_cmd(struct ssh_cmd *cmd) { return each_path(cmd, files(cmd)->rmdir); }

/* mv FROM TO: renames within one directory, replacing TO when it exists. */
static int mv(struct ssh_cmd *cmd)
{
    if (ssh_cmd_argc(cmd) != 3) return usage(cmd, "usage: mv FROM TO\n");
    char from[PATH_BYTES], to[PATH_BYTES];
    if (!arg_path(cmd, 1, from) || !arg_path(cmd, 2, to)) return fail(cmd, NULL, -ENAMETOOLONG);
    int rc = SS_STACK_CALL(ssh_fs.rename, files(cmd)->rename)(files(cmd)->ctx, from, to);
    return rc < 0 ? fail(cmd, from, rc) : 0;
}

/* cat FILE...: state[0] the next argument, state[1] the open file's descriptor plus one, state[2] the offset in it,
 * state[3] the status so far. */
static int cat_files(struct ssh_cmd *cmd)
{
    const struct ssh_fs *fs = files(cmd);
    uint64_t *st = ssh_cmd_state(cmd);
    if (!fs) return fail(cmd, NULL, -ENOTSUP);
    if (!st[0]) st[0] = 1;
    for (;;) {
        if (ssh_cmd_interrupted(cmd)) {
            if (st[1]) SS_STACK_CALL(ssh_fs.close, fs->close)(fs->ctx, (int)st[1] - 1);
            st[1] = 0;
            return 130;
        }
        if (!st[1]) {
            if ((int)st[0] >= ssh_cmd_argc(cmd)) return (int)st[3];
            char path[PATH_BYTES];
            const int i = (int)st[0]++;
            int fd = arg_path(cmd, i, path) ? SS_STACK_CALL(ssh_fs.open, fs->open)(fs->ctx, path, SSH_FS_READ) : -ENAMETOOLONG;
            if (fd < 0) { st[3] = (uint64_t)fail(cmd, ssh_cmd_arg(cmd, i), fd); continue; }
            st[1] = (uint64_t)fd + 1;
            st[2] = 0;
        }
        uint8_t buf[8192];
        size_t room = ssh_cmd_room(cmd);
        if (!room) return SSH_CMD_MORE;
        long got = SS_STACK_CALL(ssh_fs.read, fs->read)(fs->ctx, (int)st[1] - 1, st[2], buf, room < sizeof buf ? room : sizeof buf);
        if (got <= 0) {
            SS_STACK_CALL(ssh_fs.close, fs->close)(fs->ctx, (int)st[1] - 1);
            st[1] = 0;
            if (got < 0) st[3] = (uint64_t)fail(cmd, ssh_cmd_arg(cmd, (int)st[0] - 1), (int)got);
            continue;
        }
        if (ssh_cmd_write(cmd, buf, (size_t)got) != (size_t)got) return 1;   /* Room was checked. */
        st[2] += (uint64_t)got;
    }
}
static void cat_stop(struct ssh_cmd *cmd)
{
    const uint64_t *st = ssh_cmd_state(cmd);
    if (ssh_cmd_argc(cmd) > 1 && st[1]) SS_STACK_CALL(ssh_fs.close, files(cmd)->close)(files(cmd)->ctx, (int)st[1] - 1);
}

/* cat: copies standard input to standard output until the input ends; cat FILE... writes the files. */
static int cat(struct ssh_cmd *cmd)
{
    if (ssh_cmd_argc(cmd) > 1) return cat_files(cmd);
    for (;;) {
        if (ssh_cmd_interrupted(cmd)) return 130;
        size_t room = ssh_cmd_room(cmd), have = ssh_cmd_readable(cmd);
        if (!have) return ssh_cmd_input_ended(cmd) ? 0 : SSH_CMD_MORE;
        if (!room) return SSH_CMD_MORE;
        uint8_t buf[4096];
        size_t n = have < room ? have : room;
        if (n > sizeof buf) n = sizeof buf;
        n = ssh_cmd_read(cmd, buf, n);
        if (ssh_cmd_write(cmd, buf, n) != n) return 1;   /* Room was checked; a short write is a defect. */
    }
}

static int uptime(struct ssh_cmd *cmd)
{
    char line[64];
    uint64_t s = ssh_cmd_now(cmd) / 1000000;
    struct ssh_text t;
    ssh_text_init(&t, line, sizeof line);
    ssh_text_str(&t, "up ");
    ssh_text_u64(&t, s, 0);
    ssh_text_str(&t, " s\n");
    return say(cmd, line) ? 0 : SSH_CMD_MORE;
}

/* sleep SECONDS: state[0] is the end time plus one, once known. */
static int sleep_cmd(struct ssh_cmd *cmd)
{
    uint64_t *end = ssh_cmd_state(cmd);
    if (!*end) {
        const char *a = ssh_cmd_arg(cmd, 1);
        char *stop;
        unsigned long s = a ? strtoul(a, &stop, 10) : 0;
        if (!a || *stop || s > 86400) return say(cmd, "usage: sleep SECONDS (at most 86400)\n") ? 2 : SSH_CMD_MORE;
        *end = ssh_cmd_now(cmd) + (uint64_t)s * 1000000 + 1;
    }
    if (ssh_cmd_interrupted(cmd)) return 130;
    if (ssh_cmd_now(cmd) + 1 >= *end) return 0;
    ssh_cmd_wake_at(cmd, *end - 1);
    return SSH_CMD_MORE;
}

static int exit_cmd(struct ssh_cmd *cmd)
{
    cmd->chan->shell_exit = true;
    const char *a = ssh_cmd_arg(cmd, 1);
    return a ? atoi(a) & 255 : 0;
}

static const struct ssh_command general[] = {
    { "help", "list the commands", help, NULL, NULL },
    { "echo", "write the arguments", echo, NULL, NULL },
    { "cat", "copy input, or FILE..., to output", cat, NULL, cat_stop },
    { "uptime", "time since the board started", uptime, NULL, NULL },
    { "sleep", "wait SECONDS", sleep_cmd, NULL, NULL },
    { "exit", "end the session", exit_cmd, NULL, NULL },
};
static const struct ssh_command file_commands[] = {
    { "ls", "list a directory, or show a file: ls [PATH]", ls, NULL, ls_stop },
    { "rm", "remove files: rm PATH...", rm, NULL, NULL },
    { "mv", "rename within a directory, replacing TO: mv FROM TO", mv, NULL, NULL },
    { "mkdir", "make directories: mkdir PATH...", mkdir_cmd, NULL, NULL },
    { "rmdir", "remove empty directories: rmdir PATH...", rmdir_cmd, NULL, NULL },
};

const struct ssh_command *ssh_builtin(const struct ssh_server *s, size_t i)
{
    SS_STACK_ARRAY(ssh_command.step, general, step);
    SS_STACK_ARRAY(ssh_command.stop, general, stop);
#if defined(SSH_FILES) || !defined(SUNSTONE_A733_OS)
    SS_STACK_ARRAY(ssh_command.step, file_commands, step);
    SS_STACK_ARRAY(ssh_command.stop, file_commands, stop);
#endif
    const size_t n = sizeof general / sizeof general[0];
    if (i < n) return &general[i];
    i -= n;
    return s->config.fs && i < sizeof file_commands / sizeof file_commands[0] ? &file_commands[i] : NULL;
}
