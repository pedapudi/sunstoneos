/* A parsed line owns its words. Only the currently executing pipeline owns stream endpoints. */
#include "ssh_internal.h"
#include "ssh_file_commands.h"

/* Redirection reads and writes files through the file commands (ssh_file_commands.c), which come with the SSH service:
 * without them a redirection does not parse. */
#pragma weak ssh_file_source
#pragma weak ssh_file_sink
#pragma weak ssh_file_prepare

#include <errno.h>
#include <limits.h>

static void *alloc(struct ssh_chan *ch, size_t n)
{
    struct ssh_env *e = &ch->conn->server->env;
    return e->alloc(e->ctx, n);
}
static void drop(struct ssh_chan *ch, void *p, size_t n)
{
    struct ssh_env *e = &ch->conn->server->env;
    if (p) e->release(e->ctx, p, n);
}

const char *ssh_shell_cwd(const struct ssh_chan *ch) { return ch->cwd ? ch->cwd : "/"; }
const char *ssh_cmd_cwd(const struct ssh_cmd *cmd) { return ssh_shell_cwd(cmd->chan); }

char *ssh_shell_path(struct ssh_chan *ch, const char *path)
{
    const char *base = *path == '/' ? "" : ssh_shell_cwd(ch);
    size_t a = strlen(base), b = strlen(path);
    if (a > SIZE_MAX - 2 || b > SIZE_MAX - a - 2) return NULL;
    size_t bytes = a + b + 2;
    if (bytes > SIZE_MAX - sizeof(size_t)) return NULL;
    char *joined = alloc(ch, bytes);
    size_t *storage = alloc(ch, sizeof *storage + bytes);
    char *out = NULL;
    if (joined && storage) {
        memcpy(joined, base, a);
        joined[a] = '/';
        memcpy(joined + a + 1, path, b);
        out = (char *)(storage + 1);
        *storage = bytes;
        if (!ssh_path_normalize((uint8_t *)joined, a + b + 1, out, bytes)) out = NULL;
    }
    if (!out) drop(ch, storage, sizeof *storage + bytes);
    drop(ch, joined, bytes);
    return out;
}
void ssh_shell_free_path(struct ssh_chan *ch, char *p)
{
    if (!p) return;
    size_t *storage = (size_t *)p - 1;
    drop(ch, storage, sizeof *storage + *storage);
}
char *ssh_cmd_path(struct ssh_cmd *cmd, const char *path) { return ssh_shell_path(cmd->chan, path); }
void ssh_cmd_free_path(struct ssh_cmd *cmd, char *p) { ssh_shell_free_path(cmd->chan, p); }
int ssh_cmd_set_cwd(struct ssh_cmd *cmd, const char *path)
{
    char *copy = ssh_shell_path(cmd->chan, path);
    if (!copy) return -ENOMEM;
    ssh_shell_free_path(cmd->chan, cmd->chan->cwd);
    cmd->chan->cwd = copy;
    return 0;
}

bool ssh_duration_us(const char *s, uint64_t *out)
{
    uint64_t whole = 0, frac = 0, scale = 1000000;
    if (!s || *s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
        unsigned digit = (unsigned)(*s++ - '0');
        if (whole > (UINT64_MAX - digit) / 10) return false;
        whole = whole * 10 + digit;
    }
    if (*s == '.') {
        ++s;
        if (*s < '0' || *s > '9') return false;
        while (*s >= '0' && *s <= '9') {
            unsigned digit = (unsigned)(*s++ - '0');
            scale /= 10;
            if (!scale && digit) return false;
            frac += scale * digit;
        }
    }
    if (*s || whole > (UINT64_MAX - frac) / 1000000) return false;
    *out = whole * 1000000 + frac;
    return true;
}

struct pipeline {
    size_t first, count, prepared;
    bool conditional, admitted, bound;
};

struct ssh_program {
    struct pipeline *jobs;
    struct ssh_cmd *storage, **order;
    char **argv, *words;
    size_t slots, job_slots, arg_slots, bytes;
    size_t used, ordered, count, current;
    const char *error, *error_name;
    size_t error_pos;
    int status;
};

static void stop_stage(struct ssh_cmd *cmd)
{
    if ((cmd->started || cmd->admitted) && cmd->def && cmd->def->stop) cmd->def->stop(cmd);
    cmd->admitted = cmd->started = false;
}

static void finish_stage(struct ssh_cmd *cmd, int status, bool cancel)
{
    if (cmd->finished) return;
    if (cancel) stop_stage(cmd);
    if (cmd->private_input && !cmd->input) ssh_chan_discard_input(cmd->chan);
    ssh_pipe_end(cmd->input, false);
    ssh_pipe_end(cmd->output, true);
    cmd->admitted = cmd->started = false;
    cmd->finished = true;
    cmd->status = status;
    ++cmd->chan->progress;
}

static void release_job(struct ssh_program *p, struct pipeline *j)
{
    /* Deliver cancellation to every live worker before a pipe close can be mistaken for its cause. */
    for (size_t i = 0; i < j->count; ++i) stop_stage(p->order[j->first + i]);
    for (size_t i = 0; i < j->count; ++i) finish_stage(p->order[j->first + i], 130, false);
    for (size_t i = 0; i < j->count; ++i) {
        struct ssh_cmd *cmd = p->order[j->first + i];
        ssh_pipe_release(cmd->output);
        cmd->input = cmd->output = NULL;
    }
}

void ssh_shell_stop(struct ssh_chan *ch)
{
    struct ssh_program *p = ch->program;
    if (!p) return;
    if (p->current < p->count) release_job(p, &p->jobs[p->current]);
    if (ch->private_input) {
        ssh_chan_discard_input(ch);
        ch->private_input = false;
    }
    drop(ch, p->jobs, p->job_slots * sizeof *p->jobs);
    drop(ch, p->storage, p->slots * sizeof *p->storage);
    drop(ch, p->order, p->slots * sizeof *p->order);
    drop(ch, p->argv, p->arg_slots * sizeof *p->argv);
    drop(ch, p->words, p->bytes);
    drop(ch, p, sizeof *p);
    ch->program = NULL;
}

static struct ssh_cmd *stage(struct ssh_chan *ch, char **argv)
{
    struct ssh_program *p = ch->program;
    struct ssh_cmd *cmd = &p->storage[p->used++];
    *cmd = (struct ssh_cmd){ .chan = ch, .argv = argv, .wake_us = UINT64_MAX };
    return cmd;
}

static bool redirect(enum ssh_token t)
{
    return t == SSH_TOKEN_IN || t == SSH_TOKEN_OUT || t == SSH_TOKEN_APPEND;
}

static void resolve_command(struct ssh_cmd *cmd)
{
    /* Resolve the wrapped name before admission. An interrupt can cancel a parsed line
     * before any stage starts or takes its input. */
    int name = cmd->argc >= 3 && !strcmp(cmd->argv[0], "watch") ? 2 : 0;
    cmd->def = ssh_find_command(cmd->chan->conn->server, cmd->argv[name]);
    /* One answer to a request for help, whatever the command: its usage and help line. */
    if (cmd->def && cmd->def->usage && cmd->argc == name + 2 &&
        (!strcmp(cmd->argv[name + 1], "help") || !strcmp(cmd->argv[name + 1], "-h") ||
         !strcmp(cmd->argv[name + 1], "--help"))) {
        cmd->def = &ssh_describe;
        return;
    }
    const char *subcommand = cmd->def ? cmd->def->private_input_subcommand : NULL;
    if (subcommand && cmd->argc > name + 1 && !strcmp(cmd->argv[name + 1], subcommand)) {
        cmd->private_input = true;
        cmd->chan->private_input = true;
    }
}

static int parse(struct ssh_chan *ch, const char *line, size_t len)
{
    struct ssh_program *p = ch->program;
    struct pipeline *job = p->jobs;
    struct ssh_cmd *cmd = NULL, *source = NULL, *sink = NULL;
    size_t pos = 0, bytes, front = 0, back = p->arg_slots, written = 0;
    enum ssh_token last = SSH_TOKEN_END;
    for (;;) {
        char *word = p->words + written;
        enum ssh_token t = ssh_shell_token(line, len, &pos, word, &bytes, false);
        if (t == SSH_TOKEN_WORD) {
            written += bytes + 1;
            if (!cmd) {
                cmd = stage(ch, p->argv + front);
                p->order[p->ordered++] = cmd;
                ++job->count;
            }
            if (cmd->argc == INT_MAX) return 2;
            cmd->argv[cmd->argc++] = word;
            ++front;
        } else if (redirect(t)) {
            if (!cmd || (t == SSH_TOKEN_IN ? (source || job->count > 1) : sink != NULL)) return 2;
            if (!ssh_file_prepare) return 2;
            if (ssh_shell_token(line, len, &pos, word, &bytes, false) != SSH_TOKEN_WORD) return 2;
            written += bytes + 1;
            back -= 3;
            struct ssh_cmd *file = stage(ch, p->argv + back);
            file->argc = 2;
            file->argv[0] = t == SSH_TOKEN_IN ? "<" : t == SSH_TOKEN_OUT ? ">" : ">>";
            file->argv[1] = word;
            file->argv[2] = NULL;
            if (t == SSH_TOKEN_IN) {
                file->def = &ssh_file_source;
                source = file;
            } else {
                file->def = &ssh_file_sink;
                sink = file;
            }
        } else {
            if (!cmd) return t == SSH_TOKEN_END && last == SSH_TOKEN_SEMI ? 0 : 2;
            p->argv[front++] = NULL;
            resolve_command(cmd);
            if (t == SSH_TOKEN_PIPE) {
                if (sink) return 2;
            } else {
                if (source) {
                    struct ssh_cmd **begin = p->order + job->first;
                    memmove(begin + 1, begin, job->count * sizeof *begin);
                    begin[0] = source;
                    ++job->count;
                    ++p->ordered;
                }
                if (sink) { p->order[p->ordered++] = sink; ++job->count; }
                ++p->count;
                if (t == SSH_TOKEN_END) return 0;
                job = &p->jobs[p->count];
                job->first = p->ordered;
                job->conditional = t == SSH_TOKEN_AND;
                source = sink = NULL;
            }
            cmd = NULL;
        }
        last = t;
    }
}

int ssh_shell_start(struct ssh_chan *ch, const char *line, size_t len)
{
    size_t pos = 0, n, words = 0, bytes = 0, stages = 1, jobs = 1, files = 0;
    for (;;) {
        enum ssh_token t = ssh_shell_token(line, len, &pos, NULL, &n, false);
        if (t == SSH_TOKEN_INVALID) return 2;
        if (t == SSH_TOKEN_END) break;
        if (t == SSH_TOKEN_WORD) { ++words; bytes += n + 1; }
        else if (redirect(t)) ++files;
        else {
            ++stages;
            if (t != SSH_TOKEN_PIPE) ++jobs;
        }
    }
    if (!words) return stages + files == 1 ? 0 : 2;
    /* Exec lines arrive in one checked SSH packet. Interactive lines use the image's uint32_t allowance. */
    if (stages + files > SIZE_MAX / sizeof(struct ssh_cmd) ||
        words > SIZE_MAX / sizeof(char *) - stages - 3 * files) return 1;
    struct ssh_program *p = alloc(ch, sizeof *p);
    if (!p) return 1;
    ch->program = p;
    *p = (struct ssh_program){ .slots = stages + files, .job_slots = jobs, .bytes = bytes,
                              .arg_slots = words + stages + 3 * files };
    p->jobs = alloc(ch, jobs * sizeof *p->jobs);
    p->storage = alloc(ch, p->slots * sizeof *p->storage);
    p->order = alloc(ch, p->slots * sizeof *p->order);
    p->argv = alloc(ch, p->arg_slots * sizeof *p->argv);
    p->words = alloc(ch, bytes);
    int rc = p->jobs && p->storage && p->order && p->argv && p->words ? parse(ch, line, len) : 1;
    if (rc) ssh_shell_stop(ch);
    return rc;
}

static bool is_file(const struct ssh_cmd *cmd)
{
    return ssh_file_prepare && (cmd->def == &ssh_file_source || cmd->def == &ssh_file_sink);
}

static int error(struct ssh_program *p, const char *name, const char *msg, int status)
{
    p->error = msg;
    p->error_name = name;
    p->error_pos = 0;
    return status;
}

static int missing_command(struct ssh_cmd *cmd)
{
    const char *parts[] = { cmd->argv[0], ": unknown command\n" };
    uint64_t *st = ssh_cmd_state(cmd);
    while (st[0] < 2) {
        const char *text = parts[st[0]];
        size_t n = strlen(text);
        while (st[1] < n) {
            size_t sent = ssh_cmd_write_err(cmd, text + st[1], n - st[1]);
            if (!sent) return SSH_CMD_MORE;
            st[1] += sent;
        }
        ++st[0];
        st[1] = 0;
    }
    return 127;
}
static const struct ssh_command missing = { "", NULL, missing_command, NULL, NULL, NULL, NULL };

static int admit(struct ssh_chan *ch, struct pipeline *j)
{
    struct ssh_program *p = ch->program;
    struct ssh_cmd **cmds = p->order + j->first;
    struct ssh_server *s = ch->conn->server;
    size_t users = j->count - is_file(cmds[0]) - (j->count > 1 && is_file(cmds[j->count - 1]));
    for (size_t i = 0; i < j->count; ++i) {
        struct ssh_cmd *cmd = cmds[i];
        if (is_file(cmd)) continue;
        const char *name = cmd->argv[0];
        if (!strcmp(name, "watch")) {
            if (cmd->argc < 3 || !ssh_duration_us(cmd->argv[1], &cmd->period_us) || !cmd->period_us)
                return error(p, NULL, "usage: watch INTERVAL COMMAND\n", 2);
            cmd->argv += 2;
            cmd->argc -= 2;
            name = cmd->argv[0];
        }
        if (!cmd->def) {
            cmd->def = &missing;
        }
        if (users > 1 && (!strcmp(name, "cd") || !strcmp(name, "exit") || !strcmp(name, "reboot")))
            return error(p, name, ": requires a single command\n", 2);
    }
    if (j->count > 1 && s->config.admit_pipeline) {
        if (s->config.admit_pipeline(s->env.ctx, cmds, j->count)) return error(p, NULL, "pipeline busy\n", 1);
        for (size_t i = 0; i < j->count; ++i) cmds[i]->admitted = true;
    }
    size_t default_bytes = s->config.pipe_bytes ? s->config.pipe_bytes : ch->window;
    for (size_t i = 1; i < j->count; ++i) {
        if (!ssh_pipe_connect(s, cmds[i - 1], cmds[i], default_bytes))
            return error(p, NULL, "out of memory\n", 1);
    }
    j->admitted = true;
    return 0;
}

static void run_stage(struct ssh_cmd *cmd, uint64_t *deadline)
{
    if (cmd->finished) return;
    if (cmd->output && ssh_pipe_broken(cmd->output)) { finish_stage(cmd, 141, true); return; }
    uint64_t now = ssh_cmd_now(cmd);
    if (cmd->period_us && !cmd->started && cmd->next_us > now) {
        if (cmd->next_us < *deadline) *deadline = cmd->next_us;
        return;
    }
    if (!cmd->started && cmd->period_us && !cmd->next_us) cmd->next_us = now;
    cmd->started = true;
    if (cmd->wake_us <= now) cmd->wake_us = UINT64_MAX;
    int rc = cmd->def->step(cmd);
    if (rc != SSH_CMD_MORE && cmd->period_us && !cmd->chan->shell_exit) {
        memset(cmd->state, 0, sizeof cmd->state);
        cmd->admitted = cmd->started = false;
        uint64_t delay = cmd->period_us - (now - cmd->next_us) % cmd->period_us;
        cmd->next_us = delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
        cmd->wake_us = cmd->next_us;
    } else if (rc != SSH_CMD_MORE) finish_stage(cmd, rc, false);
    if (!cmd->finished && cmd->wake_us < *deadline) *deadline = cmd->wake_us;
}

static bool diagnostic(struct ssh_chan *ch, struct ssh_program *p)
{
    if (!p->error) return true;
    const char *name = p->error_name ? p->error_name : "";
    size_t prefix = strlen(name), len = strlen(p->error);
    while (p->error_pos < prefix + len) {
        size_t at = p->error_pos;
        const char *s = at < prefix ? name + at : p->error + at - prefix;
        size_t n = at < prefix ? prefix - at : prefix + len - at;
        size_t sent = ssh_chan_write(ch, (const uint8_t *)s, n, !ch->pty);
        if (!sent) return false;
        p->error_pos += sent;
    }
    p->error = NULL;
    return true;
}

void ssh_shell_poll(struct ssh_chan *ch, uint64_t *deadline)
{
    struct ssh_program *p = ch->program;
    struct pipeline *j = &p->jobs[p->current];
    struct ssh_cmd **cmds = p->order + j->first;
    struct ssh_server *s = ch->conn->server;
    uint64_t start = ch->progress;
    if (ch->interrupted) {
        bool standalone = p->count == 1 && j->count == 1 && !cmds[0]->period_us;
        if (!standalone || !cmds[0]->handles_interrupt) { p->status = 130; goto done; }
    }
    if (p->error) goto advance;
    if (j->conditional && p->status) goto advance;
    if (!j->admitted) {
        p->status = admit(ch, j);
        if (p->status) goto advance;
    }
    while (j->prepared < j->count) {
        struct ssh_cmd *cmd = cmds[j->prepared];
        if (is_file(cmd)) {
            cmd->started = true;
            int rc = ssh_file_prepare(cmd);
            if (rc == SSH_CMD_MORE) {
                if (cmd->wake_us < *deadline) *deadline = cmd->wake_us;
                return;
            }
            if (rc) { p->status = rc; goto advance; }
        }
        ++j->prepared;
    }
    if (!j->bound) {
        if (j->count > 1 && s->config.bind_pipeline && s->config.bind_pipeline(s->env.ctx, cmds, j->count)) {
            p->status = error(p, NULL, "pipeline busy\n", 1);
            goto advance;
        }
        j->bound = true;
    }
    bool complete = true;
    for (size_t i = 0; i < j->count; ++i) {
        run_stage(cmds[i], deadline);
        if (!cmds[i]->finished) complete = false;
    }
    if (!complete) {
        if (ch->progress != start) *deadline = ch->conn->now;
        return;
    }
    p->status = cmds[j->count - 1]->status;
    if (ssh_file_prepare && cmds[j->count - 1]->def == &ssh_file_sink && !p->status) p->status = cmds[j->count - 2]->status;
    if (ssh_file_prepare && cmds[0]->def == &ssh_file_source && !p->status && cmds[0]->status != 141) p->status = cmds[0]->status;
advance:
    release_job(p, j);
    if (!diagnostic(ch, p)) return;
    if (!ch->shell_exit && ++p->current < p->count) {
        *deadline = ch->conn->now;
        return;
    }
done:
    ch->exit_status = p->status & 255;
    ssh_shell_stop(ch);
    ch->interrupted = false;
    if (ch->mode == CHAN_EXEC || ch->shell_exit) ch->finished = true;
    else *deadline = ch->conn->now;
}
