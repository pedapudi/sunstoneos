/* Exercise shell editing under partial channel writes and a suspended directory iterator. */
#include "ssh_internal.h"
#include "ssh_file_commands.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static struct {
    size_t credit, written, allocated, pending, abandoned;
    char output[8192], last[128];
    unsigned calls, next_entry;
    bool hold_open, hold_read;
} fixture;

static void *reserve(void *ctx, size_t size)
{
    (void)ctx;
    void *p = calloc(1, size);
    assert(p);
    fixture.allocated += size;
    return p;
}

static void discard(void *ctx, void *p, size_t size)
{
    (void)ctx;
    assert(fixture.allocated >= size);
    fixture.allocated -= size;
    free(p);
}

static const struct ssh_command table[] = { {.name="cat"}, {.name="cd"}, {.name="echo"}, {.name="ps"} };
const struct ssh_command *ssh_builtin(const struct ssh_server *s, size_t n)
{
    (void)s;
    return n < sizeof table / sizeof *table ? &table[n] : NULL;
}
const struct ssh_command *ssh_find_command(const struct ssh_server *s, const char *name)
{
    for (size_t i = 0; ssh_builtin(s, i); ++i)
        if (!strcmp(table[i].name, name)) return &table[i];
    return NULL;
}

static bool registry(void *ctx, const char *cmd, const char *prefix, void (*emit)(void *, const char *),
                     void *emit_ctx)
{
    (void)ctx; (void)prefix;
    if (strcmp(cmd, "ps")) return false;
    emit(emit_ctx, "task.radio");
    emit(emit_ctx, "task.worker");
    return true;
}

int ssh_shell_start(struct ssh_chan *ch, const char *s, size_t n)
{
    assert(n < sizeof fixture.last);
    ++fixture.calls;
    memcpy(fixture.last, s, n);
    fixture.last[n] = 0;
    if (!strcmp(fixture.last, "run")) ch->program = (void *)ch;
    return 0;
}

size_t ssh_chan_read(struct ssh_chan *ch, uint8_t *out, size_t n)
{
    assert(n == 1 && ch->in_len);
    *out = ch->in[ch->in_head];
    ch->in_head = (ch->in_head + 1) % ch->window;
    --ch->in_len;
    ++ch->unacked;
    return 1;
}
size_t ssh_chan_write(struct ssh_chan *ch, const uint8_t *s, size_t n, bool err)
{
    (void)ch; (void)err;
    if (n > fixture.credit) n = fixture.credit;
    assert(fixture.written + n < sizeof fixture.output);
    memcpy(fixture.output + fixture.written, s, n);
    fixture.written += n;
    fixture.output[fixture.written] = 0;
    fixture.credit -= n;
    return n;
}

void ssh_disconnect(struct ssh_conn *c, unsigned reason, const char *message)
{
    (void)c; (void)reason; (void)message;
    abort();
}

char *ssh_shell_path(struct ssh_chan *ch, const char *s)
{
    assert(!strcmp(s, ".") || !strcmp(s, "card/"));
    size_t bytes = strlen(s) + 1;
    char *p = reserve(ch, bytes);
    memcpy(p, s, bytes);
    return p;
}

void ssh_shell_free_path(struct ssh_chan *ch, char *s)
{
    discard(ch, s, strlen(s) + 1);
}
int ssh_file_call(struct ssh_chan *ch, void **ticket, struct ssh_file_request *r, long *result)
{
    if ((fixture.hold_open && r->op == SSH_FILE_OPENDIR) || (fixture.hold_read && r->op == SSH_FILE_READDIR)) {
        if (!*ticket) { *ticket = ch; ++fixture.pending; }
        return 0;
    }
    if (*ticket) { *ticket = NULL; --fixture.pending; }
    if (r->op == SSH_FILE_OPENDIR) {
        fixture.next_entry = 0;
        *result = 3;
    } else {
        assert(r->op == SSH_FILE_READDIR && r->fd == 3);
        static const char *const names[] = {"file one", "subdir", "bad\033[31m"};
        if (fixture.next_entry < sizeof names / sizeof *names) {
            const char *name = names[fixture.next_entry++];
            assert(strlen(name) + 1 <= r->bytes);
            strcpy(r->data, name);
            r->st.directory = !strcmp(name, "subdir");
            *result = 1;
        } else *result = 0;
    }
    return 1;
}
void ssh_file_cancel(struct ssh_chan *ch, void **ticket)
{
    if (*ticket) { assert(*ticket == ch); *ticket = NULL; --fixture.pending; }
}
void ssh_file_abandon(struct ssh_chan *ch, int fd, bool dir)
{
    (void)ch;
    assert(fd == 3 && dir);
    ++fixture.abandoned;
}

static void feed(struct ssh_chan *ch, const char *s)
{
    while (*s) {
        assert(ch->in_len < ch->window);
        ch->in[(ch->in_head + ch->in_len) % ch->window] = (uint8_t)*s++;
        ++ch->in_len;
    }
}

static void pump(struct ssh_chan *ch, const char *s)
{
    feed(ch, s);
    do {
        fixture.credit = 1;
        ssh_edit(ch);
    } while (!ch->program && !ch->shell_exit && !fixture.credit);
}
static void draft(struct ssh_chan *ch, const char *s)
{
    assert(ch->line_len == strlen(s) && !memcmp(ch->line, s, ch->line_len));
}

int main(void)
{
    struct ssh_server server = {
        .config = {.line_bytes = 64, .history_bytes = 9, .complete_object = registry},
        .env = {.alloc=reserve, .release=discard}
    };
    const struct ssh_file_ops dummy = {0};
    server.config.files = &dummy;
    struct ssh_conn conn = {.server = &server};
    char line[64];
    uint8_t input[64];
    struct ssh_chan ch = {
        .conn=&conn, .pty=true, .line=line, .in=input, .window=sizeof input, .prompt_due=true
    };
    pump(&ch, "one\rtwo\rxy\033");
    pump(&ch, "[");
    pump(&ch, "A"); draft(&ch, "two");
    pump(&ch, "\033OA"); draft(&ch, "one");
    pump(&ch, "\033[B\033OB"); draft(&ch, "xy");
    pump(&ch, "\025three\r\033[A\033[A"); draft(&ch, "three");
    pump(&ch, "\025c\t"); draft(&ch, "c");
    assert(strstr(fixture.output, "\ncat\ncd\n"));
    pump(&ch, "\025ps x; ec\t"); draft(&ch, "ps x; echo ");
    pump(&ch, "\025echo x|ps 'task.r\t"); draft(&ch, "echo x|ps task.radio ");
    pump(&ch, "\025watch 1 ec\t"); draft(&ch, "watch 1 echo ");
    pump(&ch, "\025watch 1 ps task.w\t"); draft(&ch, "watch 1 ps task.worker ");
    pump(&ch, "\025cd card/\t"); draft(&ch, "cd card/subdir/");
    pump(&ch, "\025ps > card/fi\t"); draft(&ch, "ps > card/file\\ one ");
    pump(&ch, "\025cat card/su\t"); draft(&ch, "cat card/subdir/");
    assert(fixture.abandoned == 3);
    fixture.hold_open = true;
    pump(&ch, "\025cat ca\t"); assert(fixture.pending == 1);
    pump(&ch, "\003"); draft(&ch, ""); assert(!fixture.pending);
    pump(&ch, "run\r\003next"); assert(ch.program && ch.interrupted && ch.in_len == 4);
    ch.program = NULL;
    pump(&ch, "\r");
    assert(!strcmp(fixture.last, "next"));
    fixture.hold_open = false;
    fixture.hold_read = true;
    pump(&ch, "cat ca\t");
    assert(fixture.pending == 1);
    ssh_editor_free(&ch);
    assert(!fixture.pending && fixture.abandoned == 4 && !fixture.allocated);

    ch.editor = (struct ssh_editor){0};
    ch.pty = false;
    server.config.line_bytes = 4;
    unsigned calls = fixture.calls;
    pump(&ch, "toolong\n");
    assert(fixture.calls == calls && ch.exit_status == 2);
    assert(strstr(fixture.output, "shell: line too long\n"));
    pump(&ch, "ok");
    ch.eof_in = true;
    pump(&ch, "");
    assert(!strcmp(fixture.last, "ok") && ch.shell_exit);
    ssh_editor_free(&ch);
    assert(!fixture.allocated);
    puts("SSH shell editor passed");
}
