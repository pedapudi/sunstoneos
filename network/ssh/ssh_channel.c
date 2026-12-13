/* Session channels (RFC 4254 5, 6): a shell's line editor and commands from the server's table, run by a shell line or
 * an exec request (docs/designs/ssh.md 7, 8). */
#include "ssh_internal.h"
#include <sunstone_stack_callbacks.h>

#ifdef SSH_NO_FILE_PROVIDER
/* No channel in this composition can enter file transfer mode. */
static inline bool ssh_sftp_start(struct ssh_chan *ch) { (void)ch; return false; }
static inline bool ssh_sftp_poll(struct ssh_chan *ch) { (void)ch; return false; }
static inline void ssh_sftp_free(struct ssh_chan *ch) { (void)ch; }
#endif

#define DATA_HEADER 9u          /* type, recipient channel, string length */
#define EXT_HEADER 13u          /* the same with the data type code */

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

/* The SSH transport's half of a channel (ssh_session.c calls these for a channel of a connection). */

void ssh_chan_transport_free(struct ssh_chan *ch)
{
    ssh_editor_free(ch);
    ssh_sftp_free(ch);
}

size_t ssh_chan_data_room(const struct ssh_chan *ch, bool err)
{
    const size_t header = err ? EXT_HEADER : DATA_HEADER;
    if (!ssh_can_send_data(ch->conn) || ch->eof_sent || ch->close_sent) return 0;
    size_t room = ssh_out_room(ch->conn);
    if (room <= header) return 0;
    room -= header;
    if (room > ch->peer_window) room = ch->peer_window;
    if (room > ch->peer_max) room = ch->peer_max;
    return room;
}

/* Sends data, turning each line feed into CR LF on a terminal; returns the source bytes taken. */
size_t ssh_chan_send(struct ssh_chan *ch, const uint8_t *data, size_t n, bool err)
{
    size_t header = err ? EXT_HEADER : DATA_HEADER;
    size_t limit = ssh_chan_data_room(ch, err);
    if (!limit || (!n && !ch->pending_lf)) return 0;
    struct ssh_conn *c = ch->conn;
    uint8_t *p = c->payload;
    size_t used = 0, out = 0;
    bool lf = false, cr = ch->previous_cr;
    if (ch->pending_lf) p[header + out++] = '\n';
    if (!ch->pty) {
        const size_t room = limit - out;
        used = n < room ? n : room;
        if (used) {
            memcpy(p + header + out, data, used);
            cr = data[used - 1] == '\r';
            out += used;
        }
    } else {
        while (used < n && out < limit) {
            if (!cr && data[used] == '\n') {
                p[header + out++] = '\r';
                if (out == limit) { ++used; lf = true; break; }
            }
            cr = data[used] == '\r';
            p[header + out++] = data[used++];
        }
    }
    p[0] = err ? SSH_MSG_CHANNEL_EXTENDED_DATA : SSH_MSG_CHANNEL_DATA;
    ssh_put_be32(p + 1, ch->peer_id);
    if (err) ssh_put_be32(p + 5, 1);
    ssh_put_be32(p + header - 4, (uint32_t)out);
    if (!ssh_send(c, p, header + out)) return 0;
    ch->pending_lf = lf;
    ch->previous_cr = cr;
    ch->peer_window -= (uint32_t)out;
    ++ch->progress;
    return used;
}


void ssh_channels_free(struct ssh_conn *c)
{
    while (c->chans) ssh_chan_free(c->chans);
}

/* Output. */

static bool send_simple(struct ssh_conn *c, uint8_t type, uint32_t peer)
{
    uint8_t b[5] = { type };
    ssh_put_be32(b + 1, peer);
    return ssh_send(c, b, sizeof b);
}

/* Input ring: the command's standard input, or the shell's keystrokes. */

static void return_window(struct ssh_chan *ch)
{
    /* Half the window, so the client is never stalled by an adjustment it has not yet received. */
    if (!ch->unacked || ch->unacked < ch->window / 2 || ch->close_sent || !ssh_can_send_data(ch->conn)) return;
    uint8_t b[9] = { SSH_MSG_CHANNEL_WINDOW_ADJUST };
    ssh_put_be32(b + 1, ch->peer_id);
    ssh_put_be32(b + 5, ch->unacked);
    if (!ssh_send(ch->conn, b, sizeof b)) return;
    ch->credit += ch->unacked;
    ch->unacked = 0;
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
        if (ch->close_received && ch->close_sent) { ssh_chan_free(ch); continue; }
        if (ch->pending_lf) (void)ssh_chan_write(ch, NULL, 0, false);
        if (ch->mode == CHAN_SHELL && !ch->program && !ch->finished) ssh_edit(ch);
        if (ch->mode == CHAN_SFTP && !ch->finished) {
            if (!ssh_sftp_poll(ch)) { ch->exit_status = 1; ch->finished = true; ssh_log(c, "sftp: malformed request"); }
            else if (ch->eof_in && !ch->in_len) ch->finished = true;
        }
        if (ch->program) ssh_shell_poll(ch, deadline);
        if (ch->shell_exit && !ch->program) ch->finished = true;
        if (ch->diagnostic) {
            const char *msg = ch->diagnostic;
            size_t sent = ssh_chan_write(ch, (const uint8_t *)msg, strlen(msg), !ch->pty);
            ch->diagnostic = msg[sent] ? msg + sent : NULL;
        }
        if (ch->finished && !ch->pending_lf && !ch->diagnostic) finish(ch);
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
        if (ch->program && data[i] == 0x03) {
            /* The terminal discards input preceding its interrupt; later bytes belong to the new prompt. */
            ch->interrupted = true;
            ch->unacked += (uint32_t)ch->in_len + 1;
            ch->in_head = ch->in_len = 0;
            continue;
        }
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
            int rc = ssh_shell_start(ch, (const char *)cmd, cmd_len);
            if (!ch->program) {
                ch->exit_status = rc;
                ch->finished = true;
                ch->diagnostic = rc == 2 ? "shell syntax error\n" : rc ? "out of memory\n" : NULL;
            }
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
        if (!r->bad && sig_len == 3 && !memcmp(sig, "INT", 3)) ch->interrupted = ch->program != NULL;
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
        ssh_chan_free(ch);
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

