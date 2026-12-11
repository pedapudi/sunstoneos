/* A channel can close before the radio handles its call. Exercise both
 * orders and a window which accepts one byte per step. */
#include "../apps/os/ssh-control.h"
#include "sunstone_net.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct ssh_cmd {
    const struct ssh_command *def;
    int argc;
    const char *argv[3];
    uint64_t now, wake, st[4];
    size_t bytes;
    char out[96];
    bool interrupt;
};
static struct sunstone_net_call *pending;
static unsigned allocations, releases, restarts;
static bool restart_allowed;
static const uint32_t peer_address = UINT32_C(0xc0000201);  /* RFC 5737 TEST-NET-1 */
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (void *)1; }
void *sunstone_net_memory(size_t bytes) { allocations++; return malloc(bytes); }
void sunstone_net_memory_release(void *ptr) { releases++; free(ptr); }
uint64_t sunstone_net_query_timeout_us(void) { return 1000; }
void sunstone_net_query_cancel(struct sunstone_net_query *q) { atomic_store(&q->canceled, true); }
int sunstone_net_call_post(struct sunstone_net_call *c) { assert(!pending); pending=c; return 1; }
int os_ssh_restart_allowed(void) { return restart_allowed; }
void os_ssh_restart_reply(void) { restarts++; }
static void answer(enum sunstone_net_result e)
{
    assert(pending);
    struct sunstone_net_query *q = pending->query;
    q->status=e; q->address=peer_address; q->elapsed=45;
    pending->result=e==SUNSTONE_NET_OK;
    atomic_store(&pending->state,SUNSTONE_NET_CALL_DONE);
    pending=NULL;
    q->release_owner(q);
}
size_t ssh_cmd_write(struct ssh_cmd *cmd,const void *p,size_t bytes)
{
    if (!bytes) return 0;
    assert(cmd->bytes+1<sizeof cmd->out);
    cmd->out[cmd->bytes++]=*(const char *)p;
    return 1;
}
size_t ssh_cmd_write_err(struct ssh_cmd *c,const void *p,size_t bytes) { return ssh_cmd_write(c,p,bytes); }
uint64_t *ssh_cmd_state(struct ssh_cmd *c) { return c->st; }
uint64_t ssh_cmd_now(const struct ssh_cmd *c) { return c->now; }
void ssh_cmd_wake_at(struct ssh_cmd *c,uint64_t when) { c->wake=when; }
bool ssh_cmd_interrupted(const struct ssh_cmd *c) { return c->interrupt; }
int ssh_cmd_argc(const struct ssh_cmd *c) { return c->argc; }
const char *ssh_cmd_arg(const struct ssh_cmd *c,int i) { return i<c->argc?c->argv[i]:NULL; }
void *ssh_cmd_ctx(const struct ssh_cmd *c) { return c->def->ctx; }
static struct ssh_cmd command(const char *name)
{
    for (size_t i=0;i<os_ssh_control_command_count;i++)
        if (!strcmp(os_ssh_control_commands[i].name,name))
            return (struct ssh_cmd){.def=os_ssh_control_commands+i,.argc=2,.argv={name,"example.invalid"}};
    abort();
}
static int flush(struct ssh_cmd *c)
{
    int status;
    do status=c->def->step(c); while(status==SSH_CMD_MORE);
    return status;
}
int main(void)
{
    struct ssh_cmd c=command("nslookup");
    assert(c.def->step(&c)==SSH_CMD_MORE && c.wake==1000);
    c.now=c.wake;
    assert(c.def->step(&c)==SSH_CMD_MORE && atomic_load(&pending->query->canceled));
    answer(SUNSTONE_NET_CANCELED);
    assert(flush(&c)==1 && !strcmp(c.out,"timed out\n"));

    c=command("ping");
    assert(c.def->step(&c)==SSH_CMD_MORE);
    c.def->stop(&c);
    assert(allocations==releases+1 && atomic_load(&pending->query->canceled));
    answer(SUNSTONE_NET_CANCELED);
    assert(allocations==releases);

    c=command("ping");
    assert(c.def->step(&c)==SSH_CMD_MORE);
    answer(SUNSTONE_NET_OK);
    struct in_addr peer = {.s_addr=htonl(peer_address)};
    char address[INET_ADDRSTRLEN], expected[INET_ADDRSTRLEN + sizeof " 45 us\n"];
    assert(inet_ntop(AF_INET,&peer,address,sizeof address));
    snprintf(expected,sizeof expected,"%s 45 us\n",address);
    assert(flush(&c)==0 && !strcmp(c.out,expected));
    c=command("nslookup");
    assert(c.def->step(&c)==SSH_CMD_MORE);
    answer(SUNSTONE_NET_OK);
    snprintf(expected,sizeof expected,"%s\n",address);
    assert(flush(&c)==0 && !strcmp(c.out,expected));

    c=command("nslookup");
    assert(c.def->step(&c)==SSH_CMD_MORE);
    c.interrupt=true;
    assert(c.def->step(&c)==130 && atomic_load(&pending->query->canceled));
    answer(SUNSTONE_NET_CANCELED);
    assert(allocations==releases);

    c=command("reboot"); c.argc=1;
    assert(flush(&c)==1 && restarts==0 && !strcmp(c.out,"restart unavailable in this session\n"));
    restart_allowed=true;
    c=command("reboot"); c.argc=1;
    assert(c.def->step(&c)==SSH_CMD_MORE && restarts==0);
    assert(flush(&c)==0 && restarts==1 && !strcmp(c.out,"return to boot ROM requested\n"));
}
