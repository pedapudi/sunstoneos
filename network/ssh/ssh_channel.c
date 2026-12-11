/* Session channels (RFC 4254 5, 6): a shell's line editor and commands from the server's table, run by a shell line or
 * an exec request (docs/designs/ssh.md 7, 8). */
#include "ssh_internal.h"

#ifdef SSH_NO_FILE_PROVIDER
/* No channel in this composition can enter file transfer mode. */
static inline bool ssh_sftp_start(struct ssh_chan *ch) { (void)ch; return false; }
static inline bool ssh_sftp_poll(struct ssh_chan *ch) { (void)ch; return false; }
static inline void ssh_sftp_free(struct ssh_chan *ch) { (void)ch; }
#endif

#define DATA_HEADER 9u          /* type, recipient channel, string length */
#define EXT_HEADER 13u          /* the same with the data type code */
static const char PROMPT[] = "sunstone> ";

static void *zalloc(struct ssh_conn *c, size_t n) { return SS_STACK_CALL(ssh_env.alloc, c->server->env.alloc)(c->server->env.ctx, n); }
static void release(struct ssh_conn *c, void *p, size_t n)
{
    if (p) SS_STACK_CALL(ssh_env.release, c->server->env.release)(c->server->env.ctx, p, n);
}

static struct ssh_chan *find(struct ssh_conn *c, uint32_t id)
{
    for (struct ssh_chan *ch = c->chans; ch; ch = ch->next) if (ch->id == id) return ch;
    return NULL;
}

static void end_command(struct ssh_chan *ch)
{
    struct ssh_conn *c = ch->conn;
    release(c, ch->cmd.argv, ((size_t)ch->cmd.argc + 1) * sizeof(char *));
    release(c, ch->cmd.words, ch->cmd.words_bytes);
    ch->cmd = (struct ssh_cmd){ .chan = ch };
    ch->interrupted = false;
}

static void free_chan(struct ssh_chan *ch)
{
    struct ssh_conn *c = ch->conn;
    if (ch->cmd.running && ch->cmd.def->stop) SS_STACK_CALL(ssh_command.stop, ch->cmd.def->stop)(&ch->cmd);
    end_command(ch);
    ssh_sftp_free(ch);
    for (struct ssh_chan **p = &c->chans; *p; p = &(*p)->next)
        if (*p == ch) { *p = ch->next; break; }
    release(c, ch->in, ch->window);
    release(c, ch->line, c->server->config.line_bytes);
    release(c, ch, sizeof *ch);
}

void ssh_channels_free(struct ssh_conn *c)
{
    while (c->chans) free_chan(c->chans);
}

/* Output. */

static size_t data_limit(const struct ssh_chan *ch, size_t header)
{
    if (!ssh_can_send_data(ch->conn) || ch->eof_sent || ch->close_sent) return 0;
    size_t room = ssh_out_room(ch->conn);
    if (room <= header) return 0;
    room -= header;
    if (room > ch->peer_window) room = ch->peer_window;
    if (room > ch->peer_max) room = ch->peer_max;
    return room;
}

/* Sends data, turning each line feed into CR LF on a terminal; returns the source bytes taken. */
size_t ssh_chan_write(struct ssh_chan *ch, const uint8_t *data, size_t n, bool err)
{
    size_t header = err ? EXT_HEADER : DATA_HEADER;
    size_t limit = data_limit(ch, header);
    if (!limit || !n) return 0;
    struct ssh_conn *c = ch->conn;
    uint8_t *p = c->payload;
    size_t used = 0, out = 0;
    while (used < n) {
        if (ch->pty && data[used] == '\n') {
            if (out + 2 > limit) break;
            p[header + out++] = '\r';
        } else if (out + 1 > limit) break;
        p[header + out++] = data[used++];
    }
    if (!out) return 0;
    p[0] = err ? SSH_MSG_CHANNEL_EXTENDED_DATA : SSH_MSG_CHANNEL_DATA;
    ssh_put_be32(p + 1, ch->peer_id);
    if (err) ssh_put_be32(p + 5, 1);    /* SSH_EXTENDED_DATA_STDERR */
    ssh_put_be32(p + header - 4, (uint32_t)out);
    if (!ssh_send(c, p, header + out)) return 0;
    ch->peer_window -= (uint32_t)out;
    return used;
}

static bool write_all(struct ssh_chan *ch, const char *s)
{
    size_t n = strlen(s);
    if (data_limit(ch, DATA_HEADER) < 2 * n) return false;
    return ssh_chan_write(ch, (const uint8_t *)s, n, false) == n;
}

static bool send_simple(struct ssh_conn *c, uint8_t type, uint32_t peer)
{
    uint8_t b[5] = { type };
    ssh_put_be32(b + 1, peer);
    return ssh_send(c, b, sizeof b);
}

/* Input ring: the command's standard input, or the shell's keystrokes. */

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

static void return_window(struct ssh_chan *ch)
{
    /* Half the window, so the client is never stalled by an adjustment it has not yet received. */
    if (ch->unacked < ch->window / 2 || ch->close_sent || !ssh_can_send_data(ch->conn)) return;
    uint8_t b[9] = { SSH_MSG_CHANNEL_WINDOW_ADJUST };
    ssh_put_be32(b + 1, ch->peer_id);
    ssh_put_be32(b + 5, ch->unacked);
    if (!ssh_send(ch->conn, b, sizeof b)) return;
    ch->credit += ch->unacked;
    ch->unacked = 0;
}

/* The command interface. */

size_t ssh_cmd_write(struct ssh_cmd *cmd, const void *data, size_t n) { return ssh_chan_write(cmd->chan, data, n, false); }
size_t ssh_cmd_write_err(struct ssh_cmd *cmd, const void *data, size_t n)
{
    /* A terminal merges the two streams, as a pseudo-terminal does. */
    return ssh_chan_write(cmd->chan, data, n, !cmd->chan->pty);
}
size_t ssh_cmd_room(const struct ssh_cmd *cmd)
{
    size_t r = data_limit(cmd->chan, EXT_HEADER);
    return cmd->chan->pty ? r / 2 : r;
}
size_t ssh_cmd_read(struct ssh_cmd *cmd, void *data, size_t n) { return ssh_chan_read(cmd->chan, data, n); }
size_t ssh_cmd_readable(const struct ssh_cmd *cmd) { return cmd->chan->in_len; }
bool ssh_cmd_input_ended(const struct ssh_cmd *cmd) { return cmd->chan->eof_in && !cmd->chan->in_len; }
bool ssh_cmd_interrupted(const struct ssh_cmd *cmd) { return cmd->chan->interrupted; }
int ssh_cmd_argc(const struct ssh_cmd *cmd) { return cmd->argc; }
const char *ssh_cmd_arg(const struct ssh_cmd *cmd, int i) { return i >= 0 && i < cmd->argc ? cmd->argv[i] : NULL; }
void *ssh_cmd_ctx(const struct ssh_cmd *cmd) { return cmd->def->ctx; }
uint64_t ssh_cmd_now(const struct ssh_cmd *cmd) { return cmd->chan->conn->now; }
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

/* Splits a command line into words at spaces and tabs; double quotes group words. Returns false without memory. */
static bool split(struct ssh_chan *ch, const char *line, size_t len)
{
    struct ssh_conn *c = ch->conn;
    struct ssh_cmd *cmd = &ch->cmd;
    cmd->words_bytes = len + 1;
    cmd->words = zalloc(c, cmd->words_bytes);
    if (!cmd->words) return false;
    int count = 0;
    size_t w = 0;
    for (size_t i = 0; i < len;) {
        while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
        if (i == len) break;
        bool quoted = false;
        while (i < len && (quoted || (line[i] != ' ' && line[i] != '\t'))) {
            if (line[i] == '"') quoted = !quoted;
            else cmd->words[w++] = line[i];
            i++;
        }
        cmd->words[w++] = 0;
        count++;
    }
    cmd->argv = zalloc(c, ((size_t)count + 1) * sizeof(char *));
    if (!cmd->argv) { cmd->argc = -1; return false; }
    cmd->argc = count;
    for (int i = 0, k = 0; i < count; i++) {
        cmd->argv[i] = cmd->words + k;
        k += (int)strlen(cmd->words + k) + 1;
    }
    return true;
}

/* Starts the command a line names; false when the line names none (nothing to run, or an unknown name, reported). */
static bool start_line(struct ssh_chan *ch, const char *line, size_t len)
{
    if (!split(ch, line, len)) {
        end_command(ch);
        ssh_chan_write(ch, (const uint8_t *)"out of memory\n", 14, true);
        return false;
    }
    if (!ch->cmd.argc) { end_command(ch); return false; }
    const struct ssh_command *def = ssh_find_command(ch->conn->server, ch->cmd.argv[0]);
    if (!def) {
        char msg[96];
        struct ssh_text t;
        ssh_text_init(&t, msg, sizeof msg);
        ssh_text_strn(&t, ch->cmd.argv[0], 64);
        ssh_text_str(&t, ": unknown command\n");
        ssh_chan_write(ch, (const uint8_t *)msg, t.n, true);
        end_command(ch);
        return false;
    }
    ch->cmd.def = def;
    ch->cmd.wake_us = UINT64_MAX;
    ch->cmd.running = true;
    return true;
}

/* The shell's line editor (design section 8): echo, backspace, Ctrl-C, Ctrl-D, Ctrl-U; escape sequences are dropped. */
static void edit(struct ssh_chan *ch)
{
    const size_t cap = ch->conn->server->config.line_bytes;
    while (ch->in_len && !ch->cmd.running && !ch->shell_exit) {
        if (ch->prompt_due) {
            if (!write_all(ch, PROMPT)) return;
            ch->prompt_due = false;
        }
        if (data_limit(ch, DATA_HEADER) < 16) return;
        uint8_t k;
        ssh_chan_read(ch, &k, 1);
        if (ch->in_escape) {
            if (k >= 0x40 && k <= 0x7e && k != '[') ch->in_escape = false;
            continue;
        }
        bool enter = ch->pty ? (k == '\r' || k == '\n') : k == '\n';
        if (enter) {
            if (ch->pty) write_all(ch, "\n");
            size_t len = ch->line_len;
            ch->line_len = 0;
            ch->prompt_due = true;
            if (start_line(ch, ch->line, len)) return;
        } else if (k == 0x7f || k == 0x08) {
            if (ch->line_len) { ch->line_len--; if (ch->pty) write_all(ch, "\b \b"); }
        } else if (k == 0x03) {
            if (ch->pty) write_all(ch, "^C\n");
            ch->line_len = 0;
            ch->prompt_due = true;
        } else if (k == 0x04) {
            if (!ch->line_len) ch->shell_exit = true;
        } else if (k == 0x15) {
            for (; ch->line_len; ch->line_len--) if (ch->pty) write_all(ch, "\b \b");
        } else if (k == 0x1b) {
            ch->in_escape = true;
        } else if (k == '\r') {
            /* Without a terminal a line ends with LF; a CR before it is dropped. */
        } else if (k >= 0x20) {
            if (ch->line_len + 1 >= cap) { if (ch->pty) write_all(ch, "\a"); continue; }
            ch->line[ch->line_len++] = (char)k;
            if (ch->pty) ssh_chan_write(ch, &k, 1, false);
        }
    }
    if (ch->prompt_due && !ch->cmd.running && !ch->shell_exit && write_all(ch, PROMPT)) ch->prompt_due = false;
}

/* Ends a channel: exit status, EOF and CLOSE (RFC 4254 6.10, 5.3), sent once there is room. */
static void finish(struct ssh_chan *ch)
{
    struct ssh_conn *c = ch->conn;
    if (ch->close_sent || !ssh_can_send_data(c) || ssh_out_room(c) < 64) return;
    uint8_t b[64];
    struct ssh_wr w = { b, 0, sizeof b, false };
    ssh_put_u8(&w, SSH_MSG_CHANNEL_REQUEST);
    ssh_put_u32(&w, ch->peer_id);
    ssh_put_cstring(&w, "exit-status");
    ssh_put_u8(&w, 0);
    ssh_put_u32(&w, (uint32_t)ch->exit_status);
    ssh_send(c, b, w.n);
    if (!ch->eof_sent) send_simple(c, SSH_MSG_CHANNEL_EOF, ch->peer_id);
    send_simple(c, SSH_MSG_CHANNEL_CLOSE, ch->peer_id);
    ch->eof_sent = ch->close_sent = true;
}

void ssh_channels_poll(struct ssh_conn *c, uint64_t *deadline)
{
    struct ssh_chan *next;
    for (struct ssh_chan *ch = c->chans; ch; ch = next) {
        next = ch->next;
        if (ch->close_received && ch->close_sent) { free_chan(ch); continue; }
        if (ch->mode == CHAN_SHELL) edit(ch);
        if (ch->mode == CHAN_SFTP && !ch->finished) {
            if (!ssh_sftp_poll(ch)) { ch->exit_status = 1; ch->finished = true; ssh_log(c, "sftp: malformed request"); }
            else if (ch->eof_in && !ch->in_len) ch->finished = true;
        }
        if (ch->cmd.running) {
            struct ssh_cmd *cmd = &ch->cmd;
            if (cmd->wake_us <= c->now) cmd->wake_us = UINT64_MAX;
            int status = SS_STACK_CALL(ssh_command.step, cmd->def->step)(cmd);
            if (status != SSH_CMD_MORE) {
                bool exit_shell = ch->shell_exit;
                end_command(ch);
                if (ch->mode == CHAN_EXEC || exit_shell) { ch->exit_status = status & 255; ch->finished = true; }
                else edit(ch);
            } else if (cmd->wake_us < *deadline) *deadline = cmd->wake_us;
        }
        if (ch->shell_exit && !ch->cmd.running) ch->finished = true;
        if (ch->finished) finish(ch);
        return_window(ch);
    }
}

/* Input messages. */

static uint32_t channel_packet_bytes(const struct ssh_conn *c)
{
    const uint32_t wire_limit = c->server->config.packet_bytes - SSH_MAX_WIRE_OVERHEAD - EXT_HEADER;
    const uint32_t window = c->server->config.channel_window;
    return window < wire_limit ? window : wire_limit;
}

static bool open_channel(struct ssh_conn *c, struct ssh_rd *r)
{
    size_t type_len;
    const uint8_t *type = ssh_get_string(r, &type_len);
    uint32_t peer = ssh_get_u32(r), window = ssh_get_u32(r), max = ssh_get_u32(r);
    if (r->bad) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "malformed channel open"); return true; }
    uint32_t reason = SSH_OPEN_UNKNOWN_CHANNEL_TYPE;
    struct ssh_chan *ch = NULL;
    if (type_len == 7 && !memcmp(type, "session", 7)) {
        reason = SSH_OPEN_RESOURCE_SHORTAGE;
        ch = zalloc(c, sizeof *ch);
        if (ch) {
            ch->window = c->server->config.channel_window;
            ch->in = zalloc(c, ch->window);
            if (!ch->in) { release(c, ch, sizeof *ch); ch = NULL; }
        }
    }
    if (!ch) {
        uint8_t b[64];
        struct ssh_wr w = { b, 0, sizeof b, false };
        ssh_put_u8(&w, SSH_MSG_CHANNEL_OPEN_FAILURE);
        ssh_put_u32(&w, peer);
        ssh_put_u32(&w, reason);
        ssh_put_cstring(&w, reason == SSH_OPEN_UNKNOWN_CHANNEL_TYPE ? "unknown channel type" : "no memory");
        ssh_put_cstring(&w, "");
        ssh_send(c, b, w.n);
        return true;
    }
    ch->conn = c;
    ch->id = c->next_chan_id++;
    ch->peer_id = peer;
    ch->peer_window = window;
    ch->peer_max = max;
    ch->credit = ch->window;
    ch->cmd.chan = ch;
    ch->next = c->chans;
    c->chans = ch;
    uint8_t b[17] = { SSH_MSG_CHANNEL_OPEN_CONFIRMATION };
    ssh_put_be32(b + 1, peer);
    ssh_put_be32(b + 5, ch->id);
    ssh_put_be32(b + 9, ch->window);
    ssh_put_be32(b + 13, channel_packet_bytes(c));
    ssh_send(c, b, sizeof b);
    return true;
}

static void take_data(struct ssh_chan *ch, const uint8_t *data, size_t n)
{
    if (!ch->pty) {
        size_t tail = (ch->in_head + ch->in_len) % ch->window;
        size_t first = ch->window - tail < n ? ch->window - tail : n;
        memcpy(ch->in + tail, data, first);
        memcpy(ch->in, data + first, n - first);
        ch->in_len += n;
        return;
    }
    for (size_t i = 0; i < n; i++) {
        /* On a terminal, Ctrl-C interrupts a running command instead of reaching its input. */
        if (ch->pty && ch->cmd.running && data[i] == 0x03) { ch->interrupted = true; ch->unacked++; continue; }
        ch->in[(ch->in_head + ch->in_len) % ch->window] = data[i];
        ch->in_len++;
    }
}

static bool request(struct ssh_conn *c, struct ssh_chan *ch, struct ssh_rd *r)
{
    size_t len;
    const uint8_t *name = ssh_get_string(r, &len);
    bool want_reply = ssh_get_bool(r);
    bool ok = false;
#define IS(s) (len == sizeof(s) - 1 && !memcmp(name, s, len))
    if (r->bad) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "malformed channel request"); return true; }
    if (IS("pty-req")) {
        ok = ch->mode == CHAN_IDLE;
        ch->pty = ok;
    } else if (IS("env") || IS("window-change")) {
        ok = true;
    } else if (IS("shell")) {
        if (ch->mode == CHAN_IDLE && (ch->line = zalloc(c, c->server->config.line_bytes))) {
            ch->mode = CHAN_SHELL;
            ch->prompt_due = true;
            ok = true;
        }
    } else if (IS("exec")) {
        size_t cmd_len;
        const uint8_t *cmd = ssh_get_string(r, &cmd_len);
        if (!r->bad && ch->mode == CHAN_IDLE) {
            ch->mode = CHAN_EXEC;
            ok = true;
            if (!start_line(ch, (const char *)cmd, cmd_len)) { ch->exit_status = 127; ch->finished = true; }
        }
    } else if (IS("subsystem")) {
        size_t sub_len;
        const uint8_t *sub = ssh_get_string(r, &sub_len);
        if (!r->bad && ch->mode == CHAN_IDLE && sub_len == 4 && !memcmp(sub, "sftp", 4) && ssh_sftp_start(ch)) {
            ch->mode = CHAN_SFTP;
            ch->pty = false;    /* SFTP is binary; no line-feed translation. */
            ok = true;
        }
    } else if (IS("signal")) {
        size_t sig_len;
        const uint8_t *sig = ssh_get_string(r, &sig_len);
        if (!r->bad && sig_len == 3 && !memcmp(sig, "INT", 3)) ch->interrupted = ch->cmd.running;
        ok = true;
    }
#undef IS
    if (want_reply) send_simple(c, ok ? SSH_MSG_CHANNEL_SUCCESS : SSH_MSG_CHANNEL_FAILURE, ch->peer_id);
    return true;
}

bool ssh_channel_message(struct ssh_conn *c, uint8_t type, struct ssh_rd *r)
{
    if (type == SSH_MSG_CHANNEL_OPEN) return open_channel(c, r);
    uint32_t id = ssh_get_u32(r);
    struct ssh_chan *ch = find(c, id);
    if (r->bad || !ch || ch->close_received) {
        ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "message for no open channel");
        return true;
    }
    switch (type) {
    case SSH_MSG_CHANNEL_DATA: case SSH_MSG_CHANNEL_EXTENDED_DATA: {
        if (type == SSH_MSG_CHANNEL_EXTENDED_DATA) (void)ssh_get_u32(r);
        size_t n;
        const uint8_t *data = ssh_get_string(r, &n);
        if (r->bad || n > ch->credit || n > channel_packet_bytes(c)) {
            ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "channel data exceeds the advertised limit");
            return true;
        }
        ch->credit -= (uint32_t)n;
        /* Data after EOF, and extended data from a client, have no reader; their window returns at once. */
        if (ch->eof_in || type == SSH_MSG_CHANNEL_EXTENDED_DATA) ch->unacked += (uint32_t)n;
        else take_data(ch, data, n);
        return true;
    }
    case SSH_MSG_CHANNEL_WINDOW_ADJUST: {
        uint32_t add = ssh_get_u32(r);
        ch->peer_window = add > UINT32_MAX - ch->peer_window ? UINT32_MAX : ch->peer_window + add;
        return true;
    }
    case SSH_MSG_CHANNEL_EOF:
        ch->eof_in = true;
        return true;
    case SSH_MSG_CHANNEL_CLOSE:
        ch->close_received = true;
        if (!ch->close_sent) {
            send_simple(c, SSH_MSG_CHANNEL_CLOSE, ch->peer_id);
            ch->close_sent = true;
        }
        free_chan(ch);
        return true;
    case SSH_MSG_CHANNEL_REQUEST:
        return request(c, ch, r);
    case SSH_MSG_CHANNEL_SUCCESS: case SSH_MSG_CHANNEL_FAILURE:
        return true;
    default:
        ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "unexpected channel message");
        return true;
    }
}

bool ssh_global_request(struct ssh_conn *c, struct ssh_rd *r)
{
    size_t len;
    (void)ssh_get_string(r, &len);
    bool want_reply = ssh_get_bool(r);
    if (r->bad) { ssh_disconnect(c, SSH_DISCONNECT_PROTOCOL_ERROR, "malformed global request"); return true; }
    if (want_reply) {
        uint8_t b = SSH_MSG_REQUEST_FAILURE;
        ssh_send(c, &b, 1);
    }
    return true;
}
