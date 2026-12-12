/* Shell tokenization and per-channel line editing (docs/designs/ssh.md, section 8). */
#include "ssh_editor.h"

static bool blank(char k)
{
    return k == ' ' || k == '\t';
}

static bool operator_byte(char k)
{
    return k == '|' || k == '&' || k == ';' || k == '<' || k == '>';
}

enum ssh_token ssh_shell_token(const char *line, size_t len, size_t *cursor, char *out, size_t *bytes,
                               bool incomplete)
{
    size_t i = *cursor;
    while (i < len && blank(line[i])) ++i;
    *bytes = 0;
    *cursor = i;
    if (i == len) return SSH_TOKEN_END;

    char k = line[i];
    if (operator_byte(k)) {
        *cursor = ++i;
        if (k == ';') return SSH_TOKEN_SEMI;
        if (k == '|') return SSH_TOKEN_PIPE;
        if (k == '<') return SSH_TOKEN_IN;
        if (i < len && line[i] == k) {
            ++*cursor;
            return k == '&' ? SSH_TOKEN_AND : SSH_TOKEN_APPEND;
        }
        return k == '&' ? SSH_TOKEN_INVALID : SSH_TOKEN_OUT;
    }

    size_t n = 0;
    char quote = 0;
    while (i < len) {
        k = line[i];
        if (!quote && (blank(k) || operator_byte(k))) break;
        ++i;
        if (quote) {
            if (k == quote) { quote = 0; continue; }
        } else if (k == '\'' || k == '"') {
            quote = k;
            continue;
        } else if (k == '\\') {
            if (i == len) {
                if (incomplete) break;
                *cursor = i;
                return SSH_TOKEN_INVALID;
            }
            k = line[i++];
        }
        if (!k) { *cursor = i; return SSH_TOKEN_INVALID; }
        if (out) out[n] = k;
        ++n;
    }
    *cursor = i;
    *bytes = n;
    if (out) out[n] = 0;
    return quote && !incomplete ? SSH_TOKEN_INVALID : SSH_TOKEN_WORD;
}

#include "ssh_internal.h"
#include <sunstone_stack_callbacks.h>
#include "ssh_file_commands.h"
#include <errno.h>

static const char prompt[] = "sunstone> ";

static void *allocate(struct ssh_chan *ch, size_t bytes)
{
    struct ssh_env *e = &ch->conn->server->env;
    return SS_STACK_CALL(ssh_env.alloc, e->alloc)(e->ctx, bytes);
}

static void release(struct ssh_chan *ch, void *ptr, size_t bytes)
{
    struct ssh_env *e = &ch->conn->server->env;
    if (ptr) SS_STACK_CALL(ssh_env.release, e->release)(e->ctx, ptr, bytes);
}

/* Display and completion output each grow only as their owner needs more bytes. */
static bool append(struct ssh_chan *ch, struct ssh_edit_bytes *b, const char *s, size_t n)
{
    if (!n) return true;
    if (n > SIZE_MAX - b->size) return false;
    size_t need = b->size + n;
    if (need > b->capacity) {
        size_t cap = need;
        if (b->capacity <= SIZE_MAX / 2 && b->capacity * 2 > cap) cap = b->capacity * 2;
        char *p = allocate(ch, cap);
        if (!p) return false;
        if (b->size) memcpy(p, b->data, b->size);
        release(ch, b->data, b->capacity);
        b->data = p;
        b->capacity = cap;
    }
    memcpy(b->data + b->size, s, n);
    b->size = need;
    return true;
}

static void display(struct ssh_chan *ch, const char *s, size_t n)
{
    if (!append(ch, &ch->editor.display, s, n)) {
        ssh_disconnect(ch->conn, SSH_DISCONNECT_BY_APPLICATION, "shell display out of memory");
        ch->shell_exit = true;
    }
}

static void puts_edit(struct ssh_chan *ch, const char *s)
{
    display(ch, s, strlen(s));
}

static bool flush_display(struct ssh_chan *ch)
{
    struct ssh_editor *e = &ch->editor;
    while (e->sent < e->display.size) {
        size_t n = ssh_chan_write(ch, (const uint8_t *)e->display.data + e->sent,
                                  e->display.size - e->sent, false);
        if (!n) return false;
        e->sent += n;
    }
    e->sent = e->display.size = 0;
    return true;
}

static void redraw(struct ssh_chan *ch)
{
    puts_edit(ch, "\r\033[2K");
    puts_edit(ch, prompt);
    display(ch, ch->line, ch->line_len);
}

static void forget_draft(struct ssh_chan *ch)
{
    struct ssh_editor *e = &ch->editor;
    release(ch, e->draft, e->draft_bytes);
    e->draft = NULL;
    e->draft_bytes = 0;
    e->recalled = e->used;
}

/* Evict complete NUL-terminated entries. Allocate the session's history only on the first saved line. */
static void remember(struct ssh_chan *ch)
{
    struct ssh_editor *e = &ch->editor;
    size_t cap = ch->conn->server->config.history_bytes;
    size_t n = ch->line_len + 1;
    if (n > cap || n == 1) return;
    if (!e->history && !(e->history = allocate(ch, cap))) return;
    size_t drop = 0;
    while (e->used - drop > cap - n) drop += strlen(e->history + drop) + 1;
    if (drop) {
        e->used -= drop;
        memmove(e->history, e->history + drop, e->used);
    }
    memcpy(e->history + e->used, ch->line, n - 1);
    e->used += n;
    e->history[e->used - 1] = 0;
    e->recalled = e->used;
}

static void recall(struct ssh_chan *ch, bool older)
{
    struct ssh_editor *e = &ch->editor;
    size_t pos = e->recalled;
    if (older) {
        if (!pos) return;
        if (pos == e->used) {
            size_t n = ch->line_len + 1;
            e->draft = allocate(ch, n);
            if (!e->draft) { puts_edit(ch, "\a"); return; }
            memcpy(e->draft, ch->line, n - 1);
            e->draft[n - 1] = 0;
            e->draft_bytes = n;
        }
        --pos;
        while (pos && e->history[pos - 1]) --pos;
    } else {
        if (pos == e->used) return;
        pos += strlen(e->history + pos) + 1;
    }
    e->recalled = pos;
    const char *line = pos == e->used ? e->draft : e->history + pos;
    ch->line_len = strlen(line);
    memcpy(ch->line, line, ch->line_len);
    if (pos == e->used) forget_draft(ch);
    redraw(ch);
}

struct ssh_completion {
    struct ssh_chan *ch;
    struct ssh_edit_bytes matches;   /* NUL-separated complete candidate words. */
    size_t start, command_bytes, prefix_bytes, dir_bytes, buffer_bytes;
    char *command, *prefix, *buffer, *directory;
    void *ticket;
    int fd;
    enum ssh_file_op op;
    bool failed, directories_only;
};

static char *copy_word(struct ssh_chan *ch, const char *s, size_t n)
{
    char *p = allocate(ch, n + 1);
    if (p) { memcpy(p, s, n); p[n] = 0; }
    return p;
}

static void close_completion(struct ssh_chan *ch)
{
    struct ssh_completion *c = ch->editor.completion;
    if (!c) return;
    ssh_file_cancel(ch, &c->ticket); /* An undelivered OPENDIR closes on cancellation. */
    if (c->fd >= 0) ssh_file_abandon(ch, c->fd, true);
    if (c->directory) ssh_shell_free_path(ch, c->directory);
    release(ch, c->matches.data, c->matches.capacity);
    release(ch, c->prefix, c->prefix_bytes);
    release(ch, c->command, c->command_bytes);
    release(ch, c->buffer, c->buffer_bytes);
    release(ch, c, sizeof *c);
    ch->editor.completion = NULL;
}

/* Never send control bytes from registry owners or names on the card to the terminal. */
static bool printable(const char *s)
{
    for (; *s; ++s) if ((unsigned char)*s < 0x20 || (unsigned char)*s == 0x7f) return false;
    return true;
}

static void candidate(void *ctx, const char *name)
{
    struct ssh_completion *c = ctx;
    size_t n = strlen(name);
    if (!n || c->failed || strncmp(name, c->prefix, c->prefix_bytes - 1) || !printable(name)) return;
    if (!append(c->ch, &c->matches, name, n + 1)) c->failed = true;
}

static bool needs_escape(char k)
{
    return blank(k) || operator_byte(k) || k == '\'' || k == '"' || k == '\\';
}

static void finish_completion(struct ssh_chan *ch)
{
    struct ssh_completion *c = ch->editor.completion;
    char *a = c->matches.data;
    size_t size = c->matches.size;
    if (c->failed || !size) {
        puts_edit(ch, "\a");
    } else {
        size_t first = strlen(a), common = first;
        bool multiple = first + 1 < size;
        for (size_t i = first + 1; i < size; i += strlen(a + i) + 1) {
            size_t n = 0;
            while (n < common && a[i + n] == a[n]) ++n;
            common = n;
        }
        bool space = !multiple && a[first - 1] != '/';
        size_t cap = ch->conn->server->config.line_bytes;
        size_t room = cap - 1 - c->start;
        size_t used = 0;
        for (size_t i = 0; i < common && used <= room; ++i) used += needs_escape(a[i]) ? 2u : 1u;
        if (used <= room) {
            char *p = ch->line + c->start;
            for (size_t i = 0; i < common; ++i) {
                if (needs_escape(a[i])) *p++ = '\\';
                *p++ = a[i];
            }
            if (space && used < room) *p++ = ' ';
            ch->line_len = (size_t)(p - ch->line);
        } else puts_edit(ch, "\a");
        if (multiple) {
            puts_edit(ch, "\n");
            for (size_t i = 0; i < size;) {
                size_t n = strlen(a + i);
                display(ch, a + i, n);
                puts_edit(ch, "\n");
                i += n + 1;
            }
        }
        redraw(ch);
    }
    close_completion(ch);
}

/* Decode only complete words preceding the cursor to find the role of the word being completed. */
static bool completion_context(struct ssh_chan *ch, struct ssh_completion *c, bool *file)
{
    size_t i = 0, len = ch->line_len, n = 0;
    for (;;) {
        while (i < len && blank(ch->line[i])) ++i;
        c->start = i;
        enum ssh_token tok = ssh_shell_token(ch->line, len, &i, c->buffer, &n, true);
        if (tok == SSH_TOKEN_INVALID) return false;
        if (tok == SSH_TOKEN_END || (tok == SSH_TOKEN_WORD && i == len)) break;
        switch (tok) {
        case SSH_TOKEN_WORD:
            if (!c->command && !*file) {
                c->command_bytes = n + 1;
                c->command = copy_word(ch, c->buffer, n);
                if (!c->command) return false;
            } else if (!*file && c->command && !strcmp(c->command, "watch")) {
                /* After watch's interval, the next word names the command it runs. */
                release(ch, c->command, c->command_bytes);
                c->command = NULL;
                c->command_bytes = 0;
            }
            *file = false;
            break;
        case SSH_TOKEN_PIPE: case SSH_TOKEN_SEMI: case SSH_TOKEN_AND:
            release(ch, c->command, c->command_bytes);
            c->command = NULL;
            c->command_bytes = 0;
            *file = false;
            break;
        default:
            *file = true;
        }
    }
    c->prefix = copy_word(ch, c->buffer, n);
    c->prefix_bytes = n + 1;
    return c->prefix != NULL;
}

static void start_completion(struct ssh_chan *ch)
{
    struct ssh_server *s = ch->conn->server;
    struct ssh_completion *c = allocate(ch, sizeof *c);
    if (!c) { puts_edit(ch, "\a"); return; }
    ch->editor.completion = c;
    c->ch = ch;
    c->fd = -1;
    /* Space for a whole word, a directory suffix and the terminating NUL. */
    c->buffer_bytes = (size_t)s->config.line_bytes + 1;
    c->buffer = allocate(ch, c->buffer_bytes);
    bool file = false;
    if (!c->buffer || !completion_context(ch, c, &file)) {
        c->failed = true;
    } else if (!file && !c->command) {
        for (size_t i = 0; i < s->config.command_count; ++i)
            if (ssh_find_command(s, s->config.commands[i].name) == &s->config.commands[i])
                candidate(c, s->config.commands[i].name);
        const struct ssh_command *cmd;
        for (size_t i = 0; (cmd = ssh_builtin(s, i)); ++i)
            if (ssh_find_command(s, cmd->name) == cmd) candidate(c, cmd->name);
    } else if (file || !s->config.complete_object ||
               !SS_STACK_CALL(ssh_config.complete_object, s->config.complete_object)(s->env.ctx, c->command, c->prefix,
                   SS_STACK_BIND(os_obs_view.emit, candidate), c)) {
        if (s->config.fs || s->config.files) {
            c->directories_only = !file && c->command && (!strcmp(c->command, "cd") || !strcmp(c->command, "rmdir"));
            const char *slash = strrchr(c->prefix, '/');
            c->dir_bytes = slash ? (size_t)(slash + 1 - c->prefix) : 0;
            memcpy(c->buffer, c->prefix, c->dir_bytes);
            c->buffer[c->dir_bytes] = 0;
            c->directory = ssh_shell_path(ch, c->dir_bytes ? c->buffer : ".");
            if (c->directory) { c->op = SSH_FILE_OPENDIR; return; }
        }
    }
    finish_completion(ch);
}

/* One ticket owns all inputs until the SD worker wakes this channel. */
static bool poll_completion(struct ssh_chan *ch)
{
    struct ssh_completion *c = ch->editor.completion;
    for (;;) {
        struct ssh_file_request r = { .op = c->op, .fd = c->fd };
        size_t room = c->buffer_bytes - c->dir_bytes - 1;
        if (c->op == SSH_FILE_OPENDIR) {
            r.path = c->directory;
        } else {
            r.data = c->buffer + c->dir_bytes;
            r.bytes = room;
        }
        long result;
        if (!ssh_file_call(ch, &c->ticket, &r, &result)) return false;
        if (c->op == SSH_FILE_OPENDIR) {
            if (result < 0) break;
            c->fd = (int)result;
            c->op = SSH_FILE_READDIR;
        } else {
            if (result == -ENAMETOOLONG) continue; /* The iterator advances past this entry. */
            if (result < 0) c->failed = true;
            if (result <= 0) break;
            if (c->directories_only && !r.st.directory) continue;
            const char *end = memchr(r.data, 0, room);
            if (!end) { c->failed = true; break; }
            if (r.st.directory) {
                size_t n = (size_t)(end - c->buffer);
                c->buffer[n] = '/';
                c->buffer[n + 1] = 0;
            }
            candidate(c, c->buffer);
            if (c->failed) break;
        }
    }
    finish_completion(ch);
    return true;
}

/* A command and its interrupt may arrive in one SSH packet while the shell is still editing.
 * Consume through the first Ctrl-C on this input line before the new command sees its input. */
static bool queued_interrupt(struct ssh_chan *ch)
{
    size_t at = ch->in_head;
    for (size_t n = 0; n < ch->in_len; ++n) {
        uint8_t k = ch->in[at];
        if (k == '\n' || k == '\r') break;
        if (k == 0x03) {
            size_t skip = n + 1;
            ch->in_head = (at + 1) % ch->window;
            ch->in_len -= skip;
            ch->unacked += (uint32_t)skip;
            return true;
        }
        if (++at == ch->window) at = 0;
    }
    return false;
}

static void submit_line(struct ssh_chan *ch)
{
    struct ssh_editor *e = &ch->editor;
    e->submit = false;
    forget_draft(ch);
    if (e->overflow) {
        puts_edit(ch, "shell: line too long\n");
        ch->exit_status = 2;
    } else {
        if (ch->pty) remember(ch);
        int status = ssh_shell_start(ch, ch->line, ch->line_len);
        if (status) {
            puts_edit(ch, status == 2 ? "shell: syntax error\n" : "shell: out of memory\n");
            ch->exit_status = status;
        }
        if (ch->program && ch->pty && queued_interrupt(ch)) ch->interrupted = true;
    }
    e->overflow = false;
    ch->line_len = 0;
    ch->prompt_due = true;
}

static void clear_line(struct ssh_chan *ch)
{
    forget_draft(ch);
    ch->line_len = 0;
    ch->editor.overflow = false;
    ch->editor.escape = 0;
}

static bool terminal_escape(struct ssh_chan *ch, uint8_t k)
{
    struct ssh_editor *e = &ch->editor;
    if (k == 0x1b) { e->escape = 1; return true; }
    if (!e->escape) return false;
    if (e->escape == 1) {
        e->escape = k == '[' || k == 'O' ? 2 : 0;
    } else if (k >= 0x40 && k <= 0x7e) {
        if (e->escape == 2 && (k == 'A' || k == 'B')) recall(ch, k == 'A');
        e->escape = 0;
    } else e->escape = 3; /* A parameter or intermediate byte of an unsupported sequence. */
    return true;
}

static void keystroke(struct ssh_chan *ch, uint8_t k)
{
    struct ssh_editor *e = &ch->editor;
    if (ch->pty && k == 0x03) {
        clear_line(ch);
        puts_edit(ch, "^C\n");
        ch->prompt_due = true;
        return;
    }
    if (ch->pty && terminal_escape(ch, k)) return;
    if (k == '\n' || (ch->pty && k == '\r')) {
        if (ch->pty) puts_edit(ch, "\n");
        else if (ch->line_len && ch->line[ch->line_len - 1] == '\r') --ch->line_len;
        e->submit = true;
    } else if (ch->pty && k == '\t') {
        start_completion(ch);
    } else if (ch->pty && (k == 0x7f || k == 0x08)) {
        if (ch->line_len) { --ch->line_len; puts_edit(ch, "\b \b"); }
    } else if (ch->pty && k == 0x04) {
        if (!ch->line_len) ch->shell_exit = true;
    } else if (ch->pty && k == 0x15) {
        clear_line(ch);
        redraw(ch);
    } else if (!ch->pty || k >= 0x20) {
        if (ch->line_len < ch->conn->server->config.line_bytes - 1) {
            ch->line[ch->line_len++] = (char)k;
            if (ch->pty) display(ch, (const char *)&k, 1);
        } else if (ch->pty) puts_edit(ch, "\a");
        else e->overflow = true; /* A batch command must never execute a truncated prefix. */
    }
}

void ssh_edit(struct ssh_chan *ch)
{
    struct ssh_editor *e = &ch->editor;
    while (!ch->program && !ch->shell_exit) {
        if (!flush_display(ch)) return;
        if (e->submit) {
            submit_line(ch);
        } else if (e->completion) {
            if (queued_interrupt(ch)) {
                close_completion(ch);
                keystroke(ch, 0x03);
            } else if (!poll_completion(ch)) return;
        } else if (ch->prompt_due) {
            puts_edit(ch, prompt);
            ch->prompt_due = false;
        } else if (ch->in_len) {
            uint8_t k;
            ssh_chan_read(ch, &k, 1);
            keystroke(ch, k);
        } else if (ch->eof_in && ch->line_len) {
            e->submit = true;
        } else {
            if (ch->eof_in) ch->shell_exit = true;
            return;
        }
    }
}

void ssh_editor_free(struct ssh_chan *ch)
{
    struct ssh_editor *e = &ch->editor;
    close_completion(ch);
    forget_draft(ch);
    release(ch, e->history, ch->conn->server->config.history_bytes);
    release(ch, e->display.data, e->display.capacity);
}
