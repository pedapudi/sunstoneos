/* The shell's sessions, without a transport (docs/designs/ssh.md 7, 8): the command interface over a channel, the
 * local connection that the USB0 console runs commands on (ssh.h ssh_local_*), and the text and path helpers the
 * commands share. An image links this with the shell (ssh_shell.c, ssh_commands.c, ssh_pipe.c) and no SSH transport;
 * the SSH service adds a connection's half of a channel (ssh_channel.c), which this file calls through weak
 * references, and the file commands and the line editor, which only an SSH channel has. */
#include "ssh_internal.h"
#include <sunstone_stack_callbacks.h>

/* The SSH transport's half of a channel (ssh_channel.c), absent from an image without the SSH service. */
#pragma weak ssh_chan_transport_free
#pragma weak ssh_chan_data_room
#pragma weak ssh_chan_send

static void *zalloc(struct ssh_conn *c, size_t n) { return SS_STACK_CALL(ssh_env.alloc, c->server->env.alloc)(c->server->env.ctx, n); }
static void release(struct ssh_conn *c, void *p, size_t n)
{
    if (p) SS_STACK_CALL(ssh_env.release, c->server->env.release)(c->server->env.ctx, p, n);
}
static void *szalloc(struct ssh_server *s, size_t n) { return SS_STACK_CALL(ssh_env.alloc, s->env.alloc)(s->env.ctx, n); }

void ssh_chan_free(struct ssh_chan *ch)
{
    struct ssh_conn *c = ch->conn;
    ssh_shell_stop(ch);
    ssh_shell_free_path(ch, ch->cwd);
    if (!c->server->local && ssh_chan_transport_free) ssh_chan_transport_free(ch);
    for (struct ssh_chan **p = &c->chans; *p; p = &(*p)->next)
        if (*p == ch) { *p = ch->next; break; }
    release(c, ch->in, ch->window);
    release(c, ch->line, c->server->config.line_bytes);
    release(c, ch, sizeof *ch);
}

/* Output: a local channel's bytes go to its connection's queue as they are; a connection's through the SSH transport. */
static size_t data_room(const struct ssh_chan *ch, bool err)
{
    if (ch->conn->server->local) return ch->close_sent ? 0 : ssh_local_room(ch->conn);
    return ssh_chan_data_room ? ssh_chan_data_room(ch, err) : 0;
}

size_t ssh_chan_write(struct ssh_chan *ch, const uint8_t *data, size_t n, bool err)
{
    struct ssh_conn *c = ch->conn;
    if (!c->server->local) return ssh_chan_send ? ssh_chan_send(ch, data, n, err) : 0;
    if (!data_room(ch, err) || !n) return 0;
    /* Standard error and output share the one stream. */
    size_t used = ssh_local_append(c, data, n);
    if (used) ++ch->progress;
    return used;
}

size_t ssh_chan_read(struct ssh_chan *ch, uint8_t *out, size_t n)
{
    if (n > ch->in_len) n = ch->in_len;
    size_t first = ch->window - ch->in_head < n ? ch->window - ch->in_head : n;
    memcpy(out, ch->in + ch->in_head, first);
    memcpy(out + first, ch->in, n - first);
    ch->in_head = (ch->in_head + n) % ch->window;
    ch->in_len -= n;
    ch->unacked += (uint32_t)n;
    return n;
}

void ssh_chan_discard_input(struct ssh_chan *ch)
{
    memset(ch->in, 0, ch->window);
    ch->unacked += (uint32_t)ch->in_len;
    ch->in_head = ch->in_len = 0;
}

/* The command interface. */

struct ssh_pipe *ssh_cmd_pipe(const struct ssh_cmd *cmd, bool output) { return output ? cmd->output : cmd->input; }
const struct ssh_command *ssh_cmd_definition(const struct ssh_cmd *cmd) { return cmd->def; }
uint64_t ssh_cmd_refresh_us(const struct ssh_cmd *cmd) { return cmd->chan->conn->server->config.refresh_us; }

static size_t available(struct ssh_pipe *p, bool output)
{
    size_t n = ssh_pipe_available(p, output);
    if (!n && !ssh_pipe_arm(p, output)) n = ssh_pipe_available(p, output);
    if (n) ssh_pipe_disarm(p, output);
    return n;
}

size_t ssh_cmd_write(struct ssh_cmd *cmd, const void *data, size_t n)
{
    struct ssh_pipe *p = cmd->output;
    if (!p) return ssh_chan_write(cmd->chan, data, n, false);
    size_t room = available(p, true);
    size_t sent = ssh_pipe_write(p, data, n < room ? n : room);
    if (sent) ++cmd->chan->progress;
    return sent;
}
size_t ssh_cmd_write_err(struct ssh_cmd *cmd, const void *data, size_t n)
{
    return ssh_chan_write(cmd->chan, data, n, !cmd->chan->pty);
}
size_t ssh_cmd_room(const struct ssh_cmd *cmd)
{
    if (cmd->output) return available(cmd->output, true);
    size_t r = data_room(cmd->chan, false);
    if (cmd->chan->pending_lf && r) --r;
    return cmd->chan->pty ? (r + 1) / 2 : r;
}
size_t ssh_cmd_read(struct ssh_cmd *cmd, void *data, size_t n)
{
    struct ssh_pipe *p = cmd->input;
    if (!p) return ssh_chan_read(cmd->chan, data, n);
    size_t have = available(p, false);
    size_t got = ssh_pipe_read(p, data, n < have ? n : have);
    if (got) ++cmd->chan->progress;
    return got;
}
size_t ssh_cmd_readable(const struct ssh_cmd *cmd)
{
    return cmd->input ? available(cmd->input, false) : cmd->chan->in_len;
}
bool ssh_cmd_terminal(const struct ssh_cmd *cmd) { return cmd->chan->pty; }
bool ssh_cmd_input_ended(const struct ssh_cmd *cmd)
{
    return cmd->input ? ssh_pipe_eof(cmd->input) : cmd->chan->eof_in && !cmd->chan->in_len;
}
bool ssh_cmd_interrupted(const struct ssh_cmd *cmd) { return cmd->chan->interrupted; }
bool ssh_cmd_take_interrupt(struct ssh_cmd *cmd)
{
    cmd->handles_interrupt = true;
    bool pending = cmd->chan->interrupted;
    cmd->chan->interrupted = false;
    return pending;
}
int ssh_cmd_argc(const struct ssh_cmd *cmd) { return cmd->argc; }
const char *ssh_cmd_arg(const struct ssh_cmd *cmd, int i) { return i >= 0 && i < cmd->argc ? cmd->argv[i] : NULL; }
void *ssh_cmd_ctx(const struct ssh_cmd *cmd) { return cmd->def->ctx; }
uint64_t ssh_cmd_now(const struct ssh_cmd *cmd) { return cmd->chan->conn->now; }
bool ssh_cmd_local(const struct ssh_cmd *cmd) { return cmd->chan->conn->server->local; }
void ssh_cmd_wake_at(struct ssh_cmd *cmd, uint64_t when_us) { if (when_us < cmd->wake_us) cmd->wake_us = when_us; }
uint64_t *ssh_cmd_state(struct ssh_cmd *cmd) { return cmd->state; }
struct ssh_server *ssh_cmd_server(const struct ssh_cmd *cmd) { return cmd->chan->conn->server; }

const struct ssh_command *ssh_find_command(const struct ssh_server *s, const char *name)
{
    size_t i_builtin = 0;
    for (size_t i = 0; i < s->config.command_count; i++)
        if (!strcmp(s->config.commands[i].name, name)) return &s->config.commands[i];
    for (const struct ssh_command *b; (b = ssh_builtin(s, i_builtin)); i_builtin++)
        if (!strcmp(b->name, name)) return b;
    return NULL;
}

/* The local connection: a server with commands only, and its one connection, whose output queue holds the command's
 * bytes as they are. */

struct ssh_server *ssh_server_create_local(const struct ssh_env *env, const struct ssh_config *config)
{
    if (!env || !env->alloc || !env->release || !config) return NULL;
    struct ssh_server *s = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, sizeof *s);
    if (!s) return NULL;
    s->env = *env;
    s->config = *config;
    s->config.host_seed = NULL;
    s->config.fs = NULL;
    s->config.files = NULL;
    if (!s->config.channel_window) s->config.channel_window = SSH_MIN_PAYLOAD_BYTES;
    if (!s->config.line_bytes) s->config.line_bytes = 4096;
    if (!s->config.out_bytes) s->config.out_bytes = SSH_MIN_PAYLOAD_BYTES;
    s->local = true;
    return s;
}

struct ssh_conn *ssh_local_open(struct ssh_server *s)
{
    if (!s || !s->local) return NULL;
    struct ssh_conn *c = szalloc(s, sizeof *c);
    if (!c) return NULL;
    c->server = s;
    c->phase = PH_PACKETS;
    c->out_cap = s->config.out_bytes;
    c->out = szalloc(s, c->out_cap);
    if (!c->out) { release(c, c, sizeof *c); return NULL; }
    return c;
}

size_t ssh_out_free(struct ssh_conn *c, size_t need)
{
    if (c->out_head && c->out_cap - c->out_len < need) {
        memmove(c->out, c->out + c->out_head, c->out_len - c->out_head);
        c->out_len -= c->out_head;
        c->out_head = 0;
    }
    return c->out_cap - c->out_len;
}

/* A local channel's output is the command's bytes, unframed. */
size_t ssh_local_room(const struct ssh_conn *c) { return c->out_cap - (c->out_len - c->out_head); }

size_t ssh_local_append(struct ssh_conn *c, const uint8_t *data, size_t n)
{
    size_t room = ssh_out_free(c, n);
    if (n > room) n = room;
    memcpy(c->out + c->out_len, data, n);
    c->out_len += n;
    return n;
}

size_t ssh_conn_output(struct ssh_conn *c, const uint8_t **data)
{
    *data = c->out + c->out_head;
    return c->out_len - c->out_head;
}

void ssh_conn_sent(struct ssh_conn *c, size_t n)
{
    c->out_head += n;
    if (c->out_head == c->out_len) c->out_head = c->out_len = 0;
}

/* Local channels (ssh.h): one exec channel at a time on a connection without a transport. */

#define LOCAL_INPUT 16u         /* The input ring of a channel with no input: ended at once and never filled. */

int ssh_local_start(struct ssh_conn *c, const char *line, size_t n, uint64_t now_us)
{
    if (!c->server->local || c->chans) return 1;
    struct ssh_chan *ch = zalloc(c, sizeof *ch);
    if (!ch) return 1;
    ch->window = LOCAL_INPUT;
    ch->in = zalloc(c, ch->window);
    if (!ch->in) { release(c, ch, sizeof *ch); return 1; }
    ch->conn = c;
    ch->mode = CHAN_EXEC;
    ch->eof_in = true;
    c->chans = ch;
    c->now = now_us;
    int rc = ssh_shell_start(ch, line, n);
    if (!ch->program) {
        ch->exit_status = rc;
        ch->finished = true;
        ch->diagnostic = rc == 2 ? "shell syntax error\n" : rc ? "out of memory\n" : NULL;
    }
    return 0;
}

int ssh_local_poll(struct ssh_conn *c, uint64_t now_us, uint64_t *deadline)
{
    struct ssh_chan *ch = c->chans;
    if (!ch) return 0;
    c->now = now_us;
    if (ch->program) ssh_shell_poll(ch, deadline);
    if (ch->diagnostic) {
        const char *msg = ch->diagnostic;
        size_t sent = ssh_chan_write(ch, (const uint8_t *)msg, strlen(msg), false);
        ch->diagnostic = msg[sent] ? msg + sent : NULL;
    }
    if (!ch->finished || ch->diagnostic) return SSH_CMD_MORE;
    int status = ch->exit_status;
    ssh_chan_free(ch);
    return status;
}

void ssh_local_end(struct ssh_conn *c)
{
    if (c->chans) ssh_chan_free(c->chans);
    c->out_head = c->out_len = 0;
}

/* Text and paths. */

void ssh_text_init(struct ssh_text *t, char *buf, size_t cap)
{
    t->p = buf;
    t->cap = cap;
    t->n = 0;
    if (cap) buf[0] = 0;
}
static void text_char(struct ssh_text *t, char ch)
{
    if (t->n + 1 >= t->cap) return;
    t->p[t->n++] = ch;
    t->p[t->n] = 0;
}
void ssh_text_strn(struct ssh_text *t, const char *s, size_t max)
{
    for (size_t i = 0; i < max && s[i]; i++) text_char(t, s[i]);
}
void ssh_text_str(struct ssh_text *t, const char *s) { ssh_text_strn(t, s, SIZE_MAX); }
void ssh_text_u64(struct ssh_text *t, uint64_t v, unsigned width)
{
    char digits[20];
    unsigned n = 0;
    do digits[n++] = (char)('0' + v % 10); while ((v /= 10));
    for (unsigned i = n; i < width; i++) text_char(t, ' ');
    while (n) text_char(t, digits[--n]);
}
void ssh_text_pad(struct ssh_text *t, size_t column)
{
    while (t->n < column && t->n + 1 < t->cap) text_char(t, ' ');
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
