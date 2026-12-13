/* The built-in commands that need nothing from the operating system (docs/designs/ssh.md 8), and the file commands of
 * a server that serves files (struct ssh_config fs). The OS adds its own, such as the network's counters and core load,
 * through the server's command table. */
#include "ssh_internal.h"
#include <sunstone_stack_callbacks.h>

#include "ssh_file_commands.h"
#include <stdlib.h>

/* The file commands (ssh_file_commands.c) come with the SSH service; an image without it has no files to name. */
#pragma weak ssh_file_builtin
#pragma weak ssh_cat_files
#pragma weak ssh_file_stop

/* Output fields retain their byte offset even when a whole row exceeds the pipe's capacity. */
static bool field(struct ssh_cmd *cmd, const char *text, size_t size, uint64_t *offset)
{
    while (*offset < size) {
        size_t n = ssh_cmd_write(cmd, text + *offset, size - *offset);
        if (!n) return false;
        *offset += n;
    }
    *offset = 0;
    return true;
}

static int help(struct ssh_cmd *cmd)
{
    const struct ssh_server *s = ssh_cmd_server(cmd);
    uint64_t *st = ssh_cmd_state(cmd);
    const char pad[] = "           ";
    for (;;) {
        const struct ssh_command *def = st[0] < s->config.command_count ? &s->config.commands[st[0]]
                                         : ssh_builtin(s, st[0] - s->config.command_count);
        if (!def) return 0;
        if (st[0] >= s->config.command_count && ssh_find_command(s, def->name) != def) { ++st[0]; continue; }
        size_t name = strlen(def->name);
        const char *fields[] = { def->name, pad, def->help ? def->help : "", "\n" };
        size_t sizes[] = { name, name < 10 ? 11 - name : 1, strlen(fields[2]), 1 };
        while (st[1] < 4) {
            if (!field(cmd, fields[st[1]], sizes[st[1]], &st[2])) return SSH_CMD_MORE;
            ++st[1];
        }
        st[1] = 0;
        ++st[0];
    }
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

static void cat_stop(struct ssh_cmd *cmd)
{
    if (cmd->argc > 1 && ssh_file_stop) ssh_file_stop(cmd);
}

/* cat: copies standard input to standard output until the input ends; cat FILE... writes the files. */
static int cat(struct ssh_cmd *cmd)
{
    if (ssh_cmd_argc(cmd) > 1) {
        if (ssh_cat_files) return ssh_cat_files(cmd);
        static const char none[] = "cat: no files here\n";
        return ssh_cmd_write_err(cmd, none, sizeof none - 1) ? 1 : SSH_CMD_MORE;
    }
    struct ssh_chan *ch = cmd->chan;
    for (;;) {
        if (ssh_cmd_interrupted(cmd)) return 130;
        size_t have = ssh_cmd_readable(cmd);
        if (!have) return ssh_cmd_input_ended(cmd) ? 0 : SSH_CMD_MORE;
        const uint8_t *src;
        if (cmd->input) have = ssh_pipe_peek(cmd->input, &src);
        else {
            src = ch->in + ch->in_head;
            if (have > ch->window - ch->in_head) have = ch->window - ch->in_head;
        }
        size_t n = ssh_cmd_write(cmd, src, have);
        if (!n) return SSH_CMD_MORE;
        if (cmd->input) ssh_pipe_consume(cmd->input, n);
        else {
            ch->in_head = (ch->in_head + n) % ch->window;
            ch->in_len -= n;
            ch->unacked += (uint32_t)n;
        }
    }
}

static int uptime(struct ssh_cmd *cmd)
{
    char line[64];
    if (!cmd->state[2]) { cmd->state[1] = ssh_cmd_now(cmd) / 1000000; cmd->state[2] = 1; }
    uint64_t s = cmd->state[1];
    struct ssh_text t;
    ssh_text_init(&t, line, sizeof line);
    ssh_text_str(&t, "up ");
    ssh_text_u64(&t, s, 0);
    ssh_text_str(&t, " s\n");
    return field(cmd, line, t.n, &cmd->state[0]) ? 0 : SSH_CMD_MORE;
}

static int sleep_cmd(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd), now = ssh_cmd_now(cmd);
    if (!st[0]) {
        uint64_t delay;
        if (cmd->argc != 2 || !ssh_duration_us(cmd->argv[1], &delay)) {
            const char msg[] = "usage: sleep SECONDS\n";
            return field(cmd, msg, sizeof msg - 1, &st[2]) ? 2 : SSH_CMD_MORE;
        }
        st[0] = 1;
        st[1] = delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
    }
    if (ssh_cmd_interrupted(cmd)) return 130;
    if (now >= st[1]) return 0;
    ssh_cmd_wake_at(cmd, st[1]);
    return SSH_CMD_MORE;
}

/* The parser schedules the command that follows watch's interval. */
static int watch_usage(struct ssh_cmd *cmd)
{
    const char msg[] = "usage: watch INTERVAL COMMAND\n";
    return field(cmd, msg, sizeof msg - 1, &cmd->state[0]) ? 2 : SSH_CMD_MORE;
}

static int exit_cmd(struct ssh_cmd *cmd)
{
    cmd->chan->shell_exit = true;
    const char *a = ssh_cmd_arg(cmd, 1);
    return a ? atoi(a) & 255 : 0;
}

static const struct ssh_command general[] = {
    { "help", "list the commands", help, NULL, NULL, NULL },
    { "echo", "write the arguments", echo, NULL, NULL, NULL },
    { "cat", "copy input, or FILE..., to output", cat, NULL, cat_stop, NULL },
    { "uptime", "time since the board started", uptime, NULL, NULL, NULL },
    { "watch", "repeat COMMAND every INTERVAL seconds", watch_usage, NULL, NULL, NULL },
    { "sleep", "wait SECONDS", sleep_cmd, NULL, NULL, NULL },
    { "exit", "end the session", exit_cmd, NULL, NULL, NULL },
};
const struct ssh_command *ssh_builtin(const struct ssh_server *s, size_t i)
{
    SS_STACK_ARRAY(ssh_command.step, general, step);
    SS_STACK_ARRAY(ssh_command.stop, general, stop);
    const size_t n = sizeof general / sizeof general[0];
    if (i < n) return &general[i];
    return ssh_file_builtin ? ssh_file_builtin(s, i - n) : NULL;
}
