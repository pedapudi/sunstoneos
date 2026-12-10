/* The built-in commands that need nothing from the operating system (docs/designs/ssh.md 8). The OS adds its own,
 * such as the network's counters and core load, through the server's command table. */
#include "ssh_internal.h"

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
    size_t total = s->config.command_count + ssh_builtin_count;
    while (*next < total) {
        const struct ssh_command *def = *next < s->config.command_count ? &s->config.commands[*next]
                                                                         : &ssh_builtin_commands[*next - s->config.command_count];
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

/* Copies standard input to standard output until the input ends. */
static int cat(struct ssh_cmd *cmd)
{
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

const struct ssh_command ssh_builtin_commands[] = {
    { "help", "list the commands", help, NULL, NULL },
    { "echo", "write the arguments", echo, NULL, NULL },
    { "cat", "copy input to output", cat, NULL, NULL },
    { "uptime", "time since the board started", uptime, NULL, NULL },
    { "sleep", "wait SECONDS", sleep_cmd, NULL, NULL },
    { "exit", "end the session", exit_cmd, NULL, NULL },
};
const size_t ssh_builtin_count = sizeof ssh_builtin_commands / sizeof ssh_builtin_commands[0];
