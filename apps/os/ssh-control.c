#include "ssh-control.h"
#include "sunstone_net.h"
#include "sunstone_stack_callbacks.h"
#include <stdatomic.h>
#include <string.h>

void *sunstone_net_memory(size_t);
void sunstone_net_memory_release(void *);

struct request {
    struct sunstone_net_query query;
    struct sunstone_net_call call;
    atomic_uint refs;
    char name[];
};

void os_ssh_query_release(struct sunstone_net_query *q)
{
    struct request *r = (struct request *)q;
    if (atomic_fetch_sub_explicit(&r->refs, 1, memory_order_acq_rel) == 1)
        sunstone_net_memory_release(r);
}

/* The engine owns one reference while a command is running. The other is
 * transferred by post and returned by the radio when callbacks are detached. */
static void stop_query(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    struct request *r = (void *)(uintptr_t)st[0];
    if (r) {
        if (atomic_load_explicit(&r->call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE)
            sunstone_net_query_cancel(&r->query);
        os_ssh_query_release(&r->query);
        st[0] = 0;
    }
}

static int output(struct ssh_cmd *cmd, const char *line, int status)
{
    uint64_t *st = ssh_cmd_state(cmd);
    size_t length = strlen(line);
    st[1] += status ? ssh_cmd_write_err(cmd, line + st[1], length - st[1])
                    : ssh_cmd_write(cmd, line + st[1], length - st[1]);
    if (st[1] < length) return SSH_CMD_MORE;
    stop_query(cmd);
    return status;
}

static bool timeout_ms(const char *s, uint64_t *us)
{
    uint64_t ms = 0;
    if (!s || !*s) return false;
    do {
        unsigned d = (unsigned)((unsigned char)*s - '0');
        if (d > 9 || ms > (UINT64_MAX / 1000 - d) / 10) return false;
        ms = ms * 10 + d;
    } while (*++s);
    *us = ms * 1000;
    return *us != 0;
}

static char *decimal(char *p, uint64_t n)
{
    char digits[20];
    size_t i = 0;
    do { digits[i++] = (char)('0' + n % 10); n /= 10; } while (n);
    while (i) *p++ = digits[--i];
    return p;
}

static int failure(struct ssh_cmd *cmd, const char *message, int status)
{
    uint64_t *st = ssh_cmd_state(cmd);
    st[2] = (uintptr_t)message;
    st[3] = status;
    return output(cmd, message, status);
}

static int query(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    struct request *r = (void *)(uintptr_t)st[0];
    const bool ping = (uintptr_t)ssh_cmd_ctx(cmd) == SUNSTONE_NET_CALL_PING;
    if (ssh_cmd_interrupted(cmd)) { stop_query(cmd); return 130; }
    if (st[2]) return output(cmd, (const char *)(uintptr_t)st[2], (int)st[3]);
    if (!r) {
        const char *name = ssh_cmd_arg(cmd, 1);
        size_t len = name ? strlen(name) : 0;
        uint64_t now = ssh_cmd_now(cmd), wait = sunstone_net_query_timeout_us();
        int argc = ssh_cmd_argc(cmd);
        if (argc < 2 || argc > 3 || !len || len >= SUNSTONE_NET_NAME_BYTES ||
            (argc == 3 && !timeout_ms(ssh_cmd_arg(cmd, 2), &wait)) || !wait || wait > UINT64_MAX - now)
            return failure(cmd, ping ? "usage: ping HOST|gateway [TIMEOUT_MS]\n" : "usage: nslookup HOST [TIMEOUT_MS]\n", 2);
        r = sunstone_net_memory(sizeof *r + len + 1);
        if (!r) return failure(cmd, "out of memory\n", 1);
        *r = (struct request){.query={.name=r->name, .deadline=now+wait,
            .release_owner=SS_STACK_BIND(sunstone_net_query.release_owner, os_ssh_query_release)},
            .call={.op=ping ? SUNSTONE_NET_CALL_PING : SUNSTONE_NET_CALL_LOOKUP,
                   .task=xTaskGetCurrentTaskHandle(), .query=&r->query}};
        memcpy(r->name, name, len + 1);
        atomic_init(&r->refs, 2);
        st[0] = (uintptr_t)r;
        if (!sunstone_net_call_post(&r->call)) {
            r->query.status = SUNSTONE_NET_LINK_LOST;
            atomic_store_explicit(&r->call.state, SUNSTONE_NET_CALL_DONE, memory_order_release);
            os_ssh_query_release(&r->query);
        }
    }
    if (atomic_load_explicit(&r->call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE) {
        if (ssh_cmd_now(cmd) >= r->query.deadline) {
            sunstone_net_query_cancel(&r->query);
            return failure(cmd, "timed out\n", 1);
        }
        ssh_cmd_wake_at(cmd, r->query.deadline);
        return SSH_CMD_MORE;
    }
    if (!r->call.result) {
        const char *reason = r->query.status == SUNSTONE_NET_TIMEOUT ? "timed out\n" :
            r->query.status == SUNSTONE_NET_LINK_LOST ? "network unavailable\n" :
            r->query.status == SUNSTONE_NET_ADDRESS_LOST ? "interface has no address\n" : "request failed\n";
        return failure(cmd, reason, 1);
    }
    /* Four decimal octets, three dots, and the longest unsigned microsecond count. */
    char line[4 * 3 + 3 + sizeof " 18446744073709551615 us\n"];
    char *p = line;
    for (unsigned i = 0; i < 4; ++i) {
        if (i) *p++ = '.';
        p = decimal(p, (r->query.address >> (24 - 8*i)) & 255);
    }
    if (ping) { *p++ = ' '; p = decimal(p, r->query.elapsed); memcpy(p, " us", 3); p += 3; }
    *p++ = '\n'; *p = '\0';
    return output(cmd, line, 0);
}

static int reboot(struct ssh_cmd *cmd)
{
    uint64_t *st = ssh_cmd_state(cmd);
    if (ssh_cmd_argc(cmd) != 1) return output(cmd, "usage: reboot\n", 2);
    if (!st[2]) st[2] = os_ssh_restart_allowed() ? 1 : 2;
    if (st[2] == 2) return output(cmd, "restart unavailable in this session\n", 1);
    int result = output(cmd, "return to boot ROM requested\n", 0);
    if (result == 0) os_ssh_restart_reply();
    return result;
}

const struct ssh_command os_ssh_control_commands[] = {
    {"ping", "send one IPv4 echo to HOST or gateway [TIMEOUT_MS]", query, (void *)SUNSTONE_NET_CALL_PING, stop_query, NULL},
    {"nslookup", "resolve HOST [TIMEOUT_MS]", query, (void *)SUNSTONE_NET_CALL_LOOKUP, stop_query, NULL},
    {"reboot", "request an orderly return through the session supervisor", reboot, NULL, NULL, NULL},
};
const size_t os_ssh_control_command_count = sizeof os_ssh_control_commands / sizeof os_ssh_control_commands[0];
