/* lwIP below the network task's own transports (design 4 and 3.6).
 *
 * lwIP sees every frame the fast path does not take: ARP, ICMP, fragments, broadcasts and lwIP's own DHCP and DNS
 * traffic. Its frames go to the task's control flow. Two raw PCBs hand reassembled TCP and UDP datagrams back to the
 * task's transports.
 *
 * lwIP's cyclic timers (lwip:core/timeouts.c:77-113) are run as one-shot deadlines. Each counts ticks of a fixed
 * period, and running it k times in a row has the effect of k periods passing, so a timer whose next action is known
 * runs when that action is due, and the others catch up on the ticks they missed whenever lwIP is next used:
 *  - DHCP's fine timer is due when a request times out (request_timeout ticks of SUNSTONE_DHCP_TICK_MSECS, 125 ms), and its coarse timer at
 *    the lease's renewal, rebinding or expiry (ticks of 60 s); both are read from struct dhcp.
 *  - DNS's timer resends queries, so it ticks each second while a lookup is outstanding.
 *  - ARP catches up before its table is used, up to its longest age.
 *  - Reassembly frees pending fragments when their datagram expires.
 *  - DNS checks cached records against monotonic expiration times.
 * An idle link with no pending datagrams wakes for DHCP and for the time client's polls.
 *
 * The time client (sntp.h) is lwIP's UDP client too, beside DHCP and DNS: its requests leave by lwIP's output and its
 * replies arrive by lwIP's input, both in the task's passes. A request is stamped with the pass's time, which is when its
 * frame is chosen for the device, and a reply with the receive transfer's. */
#include "net_internal.h"
#include "lwip/sunstone_lwip_port.h"
#include "sntp.h"
#include "../include/sunstone_time.h"

#include "lwip/apps/mdns.h"
#include "lwip/igmp.h"
#include "lwip/dhcp.h"
#include "lwip/prot/dhcp.h"
#include "lwip/dns.h"
#include "lwip/prot/dns.h"
#include "lwip/etharp.h"
#include "lwip/init.h"
#include "lwip/inet_chksum.h"
#include "lwip/prot/icmp.h"
#include "lwip/ip4_frag.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/raw.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "netif/ethernet.h"

#include <string.h>

/* lwIP's state is global, so its port is too: one network task per process uses lwIP. */
static struct net *g_net;
static struct netif g_netif;
static struct raw_pcb *g_raw_tcp, *g_raw_udp, *g_raw_echo;
struct echo_wait {
    struct echo_wait *next;
    uint32_t addr;
    uint64_t nonce;
    void (*done)(void *, uint32_t);
    void *ctx;
};
static struct echo_wait *echoes;
static uint64_t echo_nonce;
struct lookup {
    struct lookup *next;
    void (*done)(void *, uint32_t);
    void *ctx;
};
static struct lookup *lookups;
static uint8_t *g_linear;           /* One reassembled datagram, for the transports. */
static uint64_t g_rand;
static unsigned g_dns_pending;
static bool g_closing;
static uint8_t *g_dhcp_dns;
static size_t g_dhcp_dns_bytes, g_dhcp_dns_capacity;
static struct udp_pcb *g_time_pcb;
static struct sntp g_sntp;
/* The responder's state: the board's name, and the services published under it. A service is the SSH listener, one an
 * application advertises (net_mdns_publish), or a hold, which keeps the name alone. */
static struct mdns_host {
    char base[NET_SSH_NAME_MAX + 1], name[NET_SSH_NAME_MAX + 1];
    char fingerprint[SS_MDNS_FINGERPRINT_TEXT + 1];
    uint64_t run, retry;
    uint32_t addr;
    unsigned suffix;
    bool claimed;
    struct mdns_service {
        bool used, ssh, hold;
        s8_t slot;                   /* in lwIP's table, or -1 while the responder is off the interface */
        uint8_t proto, txt_bytes;
        uint16_t port;
        char type[NET_MDNS_TYPE_MAX + 1];
        uint8_t txt[NET_MDNS_TXT_MAX];   /* the TXT strings, each after its length byte */
    } service[MDNS_MAX_SERVICES];
} *g_mdns;
_Static_assert(NET_MDNS_TYPE_MAX == SS_MDNS_TYPE_MAX && NET_MDNS_TXT_MAX == SS_MDNS_APP_TXT_MAX &&
               NET_MDNS_TXT_MAX < SS_MDNS_TXT_WIRE, "the packet size accounts for the services' type and text");
static struct lwip_timeout {
    struct lwip_timeout *next;
    uint64_t due;
    sys_timeout_handler handler;
    void *arg;
} *g_timeouts;
static bool g_timeout_failed, g_dhcp_logged;
static bool g_dhcp_requested;
static uint8_t g_dhcp_failures;
static uint64_t g_dhcp_retry;
static unsigned g_dhcp_traced;
#define DHCP_TRACE_MAX 12 /* The schedule reaches its 60 s cap at the tenth transmission; a network with no server adds one line a minute. */

extern void os_log_ssh(void *, const char *) __attribute__((weak));
/* Boot milestones in the OS log (include/sunstone_log_owner.h); absent outside the OS. */
extern void os_log_milestone(const char *) __attribute__((weak));
/* When each ARP entry was last confirmed for the transports, which read it without refreshing it (see next_hop). */
static struct {
    uint32_t addr;
    uint64_t at;
} g_arp_used[ARP_TABLE_SIZE];

#define LINEAR_MAX 65535u
#define HEADER 16u                  /* lwIP's mem_free takes no size; it is kept before the block. */

void *net_lwip_malloc(size_t size)
{
    if (size > SIZE_MAX - HEADER)
        return NULL;
    uint8_t *p = g_net->env.alloc(g_net->env.ctx, size + HEADER);
    if (!p)
        return NULL;
    memcpy(p, &size, sizeof size);
    return p + HEADER;
}

void *net_lwip_calloc(size_t count, size_t size)
{
    /* net_env.alloc supplies zeroed memory for both lwIP entry points. */
    return size && count > SIZE_MAX / size ? NULL : net_lwip_malloc(count * size);
}

/* A DHCP renewal can change the route without triggering lwIP's address callback. */
uint32_t net_gateway(const struct net *n)
{
    return n->addr ? lwip_ntohl(ip4_addr_get_u32(netif_ip4_gw(&g_netif))) : 0;
}

uint32_t net_dns_server(const struct net *n)
{
    (void)n;
    const ip_addr_t *server = dns_getserver(0);
    return server && IP_IS_V4(server) ? lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(server))) : 0;
}

void net_lwip_free(void *q)
{
    if (!q)
        return;
    uint8_t *p = (uint8_t *)q - HEADER;
    size_t size;
    memcpy(&size, p, sizeof size);
    g_net->env.release(g_net->env.ctx, p, size + HEADER);
}

void net_lwip_assert(const char *message, const char *file, int line)
{
    (void)message, (void)file, (void)line;
    __builtin_trap();
}

uint32_t net_lwip_random(void)
{
    g_rand ^= g_rand << 13, g_rand ^= g_rand >> 7, g_rand ^= g_rand << 17;
    return (uint32_t)(g_rand >> 32);
}

void sys_timeouts_init(void) {}

uint32_t sys_now(void) { return (uint32_t)(g_net->now / 1000); }

/* lwIP's one-shots and the existing cyclic consumers share the owner's clock. */
void sys_timeout(uint32_t ms, sys_timeout_handler handler, void *arg)
{
    struct lwip_timeout *timer = net_lwip_malloc(sizeof *timer);
    if (!timer) {
        g_timeout_failed = true;
        return;
    }
    *timer = (struct lwip_timeout){ .due = g_net->now + 1000ull * ms, .handler = handler, .arg = arg };
    struct lwip_timeout **at = &g_timeouts;
    while (*at && (*at)->due <= timer->due)
        at = &(*at)->next;
    timer->next = *at;
    *at = timer;
}

void sys_untimeout(sys_timeout_handler handler, void *arg)
{
    for (struct lwip_timeout **at = &g_timeouts; *at; at = &(*at)->next) {
        struct lwip_timeout *timer = *at;
        if (timer->handler == handler && timer->arg == arg) {
            *at = timer->next;
            net_lwip_free(timer);
            return;
        }
    }
}

static uint64_t run_timeouts(uint64_t now)
{
    while (g_timeouts && g_timeouts->due <= now && !g_timeout_failed) {
        struct lwip_timeout timer = *g_timeouts;
        net_lwip_free(g_timeouts);
        g_timeouts = timer.next;
        timer.handler(timer.arg);
    }
    return g_timeouts ? g_timeouts->due : UINT64_MAX;
}

uint16_t sunstone_ip4_next_id(void) { return g_net->ip_id++; }

/* Timers. */

struct cyclic {
    void (*run)(void);
    uint32_t period_ms;
};

enum { T_REASS, T_ARP, T_DHCP_COARSE, T_DHCP_FINE, T_DNS, T_IGMP, T_COUNT };
static const struct cyclic g_timers[T_COUNT] = {
    [T_REASS] = {NULL, IP_TMR_INTERVAL},
    [T_ARP] = {etharp_tmr, ARP_TMR_INTERVAL},
    [T_DHCP_COARSE] = {dhcp_coarse_tmr, DHCP_COARSE_TIMER_MSECS},
    [T_DHCP_FINE] = {dhcp_fine_tmr, SUNSTONE_DHCP_TICK_MSECS},
    [T_DNS] = {NULL, DNS_TMR_INTERVAL},
    [T_IGMP] = {igmp_tmr, IGMP_TMR_INTERVAL},
};
static uint64_t timer_last[T_COUNT];

/* lwIP's IGMP counter is in 100 ms units. Only pending reports request a wake. */
static unsigned igmp_ticks(bool first)
{
    unsigned ticks = 0;
    for (const struct igmp_group *group = netif_igmp_data(&g_netif); group; group = group->next) {
        if (group->timer && (!ticks || (first ? group->timer < ticks : group->timer > ticks)))
            ticks = group->timer;
    }
    return ticks;
}

/* Ticks past which more change nothing, for a timer with no action due. */
static uint64_t useful_ticks(int t)
{
    struct dhcp *d = netif_dhcp_data(&g_netif);
    switch (t) {
    case T_IGMP:
        return igmp_ticks(false);
    case T_ARP:
        return ARP_MAXAGE + 1;
    case T_DHCP_FINE:
        return d && d->state != DHCP_STATE_OFF ? d->request_timeout : 0;
    default:
        return d && d->state != DHCP_STATE_OFF ? UINT64_MAX : 0;
    }
}

static void catch_up(uint64_t now)
{
    for (int t = 0; t < T_COUNT; t++) {
        const struct cyclic *c = &g_timers[t];
        uint64_t period = (uint64_t)c->period_ms * 1000, ticks = (now - timer_last[t]) / period;
        if (!ticks)
            continue;
        timer_last[t] += ticks * period;
        if (t == T_REASS) {
            sunstone_reass_advance(ticks > IP_REASS_MAXAGE ? IP_REASS_MAXAGE + 1u : (unsigned)ticks);
            continue;
        }
        if (t == T_DNS) {
            if (g_dns_pending)
                dns_tmr(); /* One retry step when due. Missed periods do not send a burst. */
            continue;
        }
        uint64_t runs = useful_ticks(t);
        for (uint64_t k = 0; k < ticks && k < runs; k++)
            c->run();
    }
}

static uint64_t due(int t)
{
    const struct cyclic *c = &g_timers[t];
    struct dhcp *d = netif_dhcp_data(&g_netif);
    uint64_t period = (uint64_t)c->period_ms * 1000, ticks = UINT64_MAX;
    if (t == T_REASS) {
        unsigned expiration = sunstone_reass_next_ticks();
        if (expiration)
            ticks = expiration;
    }
    if (t == T_DHCP_FINE && d && d->state != DHCP_STATE_OFF && d->request_timeout)
        ticks = d->request_timeout;
    if (t == T_DHCP_COARSE && d && d->state != DHCP_STATE_OFF) {
        if (d->t0_timeout && d->t0_timeout > d->lease_used)
            ticks = (uint64_t)(d->t0_timeout - d->lease_used);
        if (d->t2_rebind_time && d->t2_rebind_time < ticks)
            ticks = d->t2_rebind_time;
        if (d->t1_renew_time && d->t1_renew_time < ticks)
            ticks = d->t1_renew_time;
    }
    if (t == T_IGMP) {
        unsigned pending = igmp_ticks(true);
        if (pending)
            ticks = pending;
    }
    if (t == T_ARP && (g_net->parked || echoes))
        ticks = 1;
    if (t == T_DNS && g_dns_pending)
        ticks = 1;
    return ticks == UINT64_MAX ? UINT64_MAX : timer_last[t] + ticks * period;
}

/* The time client's request, when one is due. */
static void time_request(uint64_t now)
{
    uint8_t packet[SNTP_PACKET];
    uint32_t addr;
    uint16_t port;
    if (!sntp_request(&g_sntp, now, packet, &addr, &port))
        return;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, SNTP_PACKET, PBUF_RAM);
    if (!p)
        return;   /* Counted as a miss when the next request is due. */
    pbuf_take(p, packet, SNTP_PACKET);
    ip_addr_t a;
    ip_addr_set_ip4_u32_val(a, lwip_htonl(addr));
    udp_sendto(g_time_pcb, p, &a, port);
    pbuf_free(p);
}

static void discovery_log(const char *message)
{
    if (os_log_ssh)
        os_log_ssh(NULL, message);
}

static void discovery_txt(struct mdns_service *lwip, void *arg)
{
    const struct mdns_service *service = arg;
    if (!service->ssh) {
        for (unsigned at = 0; at < service->txt_bytes; at += 1u + service->txt[at])
            mdns_resp_add_service_txtitem(lwip, (const char *)service->txt + at + 1, service->txt[at]);
        return;
    }
    const struct mdns_host *ssh = g_mdns;
    char name[sizeof "name=" + NET_SSH_NAME_MAX] = "name=";
    const size_t len = strlen(ssh->name);
    memcpy(name + sizeof "name=" - 1, ssh->name, len);
    mdns_resp_add_service_txtitem(lwip, name, sizeof "name=" - 1 + len);
    if (ssh->run) {
        static const char hex[] = "0123456789abcdef";
        char run[sizeof "run=" - 1 + 2 * sizeof ssh->run] = "run=";
        uint64_t value = ssh->run;
        for (size_t i = sizeof run; i > sizeof "run=" - 1; value >>= 4)
            run[--i] = hex[value & 15];
        mdns_resp_add_service_txtitem(lwip, run, sizeof run);
    }
    char fp[sizeof "fp=SHA256:" - 1 + sizeof ssh->fingerprint - 1] = "fp=SHA256:";
    memcpy(fp + sizeof "fp=SHA256:" - 1, ssh->fingerprint, sizeof ssh->fingerprint - 1);
    mdns_resp_add_service_txtitem(lwip, fp, sizeof fp);
}

static void discovery_withdraw(struct netif *netif)
{
    if (g_mdns->claimed)
        sunstone_mdns_goodbye(netif);
    g_mdns->claimed = false;
}

/* Every service's instance name is the host's. */
static void discovery_probe(struct netif *netif)
{
    mdns_resp_rename_netif(netif, g_mdns->name);
    for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
        if (g_mdns->service[i].used && g_mdns->service[i].slot >= 0)
            mdns_resp_rename_service(netif, (u8_t)g_mdns->service[i].slot, g_mdns->name);
}

static void discovery_result(struct netif *netif, u8_t result, s8_t slot)
{
    (void)slot;
    if (result == MDNS_PROBING_SUCCESSFUL) {
        g_mdns->claimed = true;
        return;
    }
    discovery_withdraw(netif);

    /* Keep the suffix within one label even when the configured name already fills it. */
    char suffix[sizeof(unsigned) * CHAR_BIT + 1];
    unsigned value = ++g_mdns->suffix;
    size_t end = sizeof suffix;
    do {
        suffix[--end] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    suffix[--end] = '-';
    size_t stem = strlen(g_mdns->base), digits = sizeof suffix - end;
    if (stem > NET_SSH_NAME_MAX - digits)
        stem = NET_SSH_NAME_MAX - digits;
    memcpy(g_mdns->name, g_mdns->base, stem);
    memcpy(g_mdns->name + stem, suffix + end, digits);
    g_mdns->name[stem + digits] = '\0';

    discovery_probe(netif);
    discovery_log("mDNS name conflict, probing the next suffix");
}

bool net_ssh_hostname(struct net *n, const char *requested, char name[NET_SSH_NAME_MAX + 1])
{
    if (n != g_net || !g_mdns || !name)
        return false;
    if (requested) {
        size_t len = strlen(requested);
        if (!len || len > NET_SSH_NAME_MAX)
            return false;
        if (strcmp(g_mdns->base, requested) || strcmp(g_mdns->name, requested)) {
            discovery_withdraw(&g_netif);
            memcpy(g_mdns->base, requested, len + 1);
            memcpy(g_mdns->name, requested, len + 1);
            g_mdns->suffix = 1;
            if (mdns_resp_netif_active(&g_netif))
                discovery_probe(&g_netif);
        }
    }
    strcpy(name, g_mdns->name);
    return true;
}

/* Register a service with lwIP on the live interface. lwIP then probes and announces again. */
static bool service_register(struct mdns_service *service)
{
    if (service->hold)
        return true;
    service->slot = mdns_resp_add_service(&g_netif, g_mdns->name, service->type, (enum mdns_sd_proto)service->proto,
                                          service->port, discovery_txt, service);
    return service->slot >= 0;
}

/* Publishers retain their handles across address changes and allocation failures.
 * Only the interface, its timers and its copies of the services belong to lwIP. */
static void discovery_detach(void)
{
    g_timeout_failed = false;
    g_mdns->claimed = false;
    if (mdns_resp_netif_active(&g_netif))
        mdns_resp_remove_netif(&g_netif);
    for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
        g_mdns->service[i].slot = -1;
}

static void discovery_retry(void)
{
    if (!g_mdns->retry)
        discovery_log("mDNS allocation failed, retrying");
    discovery_detach();
    /* Limit retries under memory pressure to the initial announcement interval.
     * The deadline itself must not require a timer allocation. */
    g_mdns->retry = g_net->now + 1000000u;
}

static void discovery_sync(void)
{
    if (!g_mdns)
        return;
    const uint32_t addr = netif_is_link_up(&g_netif) ? g_net->addr : 0;
    if (g_mdns->addr != addr) {
        discovery_detach();
        g_mdns->addr = addr;
        g_mdns->retry = 0;
    } else if (!g_mdns->retry || g_net->now < g_mdns->retry) {
        return;
    }
    if (!addr)
        return;
    if (mdns_resp_add_netif(&g_netif, g_mdns->name) == ERR_OK) {
        bool all = true;
        for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
            if (g_mdns->service[i].used)
                all = service_register(&g_mdns->service[i]) && all;
        if (all && !g_timeout_failed) {
            g_mdns->retry = 0;
            return;
        }
    }
    discovery_retry();
}

/* The responder starts with its first service or hold, with the board's name then given. */
static bool mdns_open(struct net *n, const char *name)
{
    _Static_assert(NET_SSH_NAME_MAX == MDNS_LABEL_MAXLEN, "the host name is one mDNS label");
    if (n != g_net)
        return false;
    if (g_mdns)
        return true;
    if (!name || !*name || strlen(name) > NET_SSH_NAME_MAX)
        return false;
    struct mdns_host *host = net_lwip_calloc(1, sizeof *host);
    if (!host)
        return false;
    if (sunstone_mdns_init() != ERR_OK) {
        net_lwip_free(host);
        return false;
    }
    if (igmp_start(&g_netif) != ERR_OK) {
        sunstone_mdns_fini();
        net_lwip_free(host);
        return false;
    }
    g_netif.flags |= NETIF_FLAG_IGMP;
    strcpy(host->base, name);
    strcpy(host->name, name);
    host->suffix = 1;
    for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
        host->service[i].slot = -1;
    g_mdns = host;
    mdns_resp_register_name_result_cb(discovery_result);
    return true;
}

/* The goodbye goes out while the interface is still up. */
static void mdns_close(void)
{
    if (!g_mdns)
        return;
    if (g_mdns->claimed && netif_is_link_up(&g_netif) && g_net->addr)
        sunstone_mdns_goodbye(&g_netif);
    discovery_detach();
    sunstone_mdns_fini();
    igmp_stop(&g_netif);
    g_netif.flags &= (uint8_t)~NETIF_FLAG_IGMP;
    net_lwip_free(g_mdns);
    g_mdns = NULL;
}

static struct mdns_service *service_take(void)
{
    for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
        if (!g_mdns->service[i].used)
            return &g_mdns->service[i];
    return NULL;
}

/* A service takes its place, and joins the interface when one is up. The slot's index is its handle. */
static int service_add(struct mdns_service *service)
{
    service->used = true;
    service->slot = -1;
    if (mdns_resp_netif_active(&g_netif) && !service_register(service)) {
        *service = (struct mdns_service){.slot = -1};
        return -1;
    }
    return (int)(service - g_mdns->service);
}

bool net_ssh_discovery(struct net *n, const char *name, uint16_t port, uint64_t run, const uint8_t fingerprint[32])
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (n != g_net || !port || !fingerprint || !name || !*name)
        return false;
    const bool fresh = !g_mdns;
    if (!mdns_open(n, name))
        return false;
    for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
        if (g_mdns->service[i].used && g_mdns->service[i].ssh)
            return false;
    struct mdns_service *service = service_take();
    if (!service) {
        if (fresh)
            mdns_close();
        return false;
    }
    g_mdns->run = run;
    uint32_t bits = 0;
    unsigned held = 0;
    char *output = g_mdns->fingerprint;
    for (unsigned i = 0; i < 32; ++i) {
        bits = (bits << 8) | fingerprint[i];
        held += 8;
        while (held >= 6) {
            held -= 6;
            *output++ = alphabet[(bits >> held) & 63];
        }
    }
    if (held)
        *output++ = alphabet[(bits << (6 - held)) & 63];
    *output = '\0';
    *service = (struct mdns_service){.ssh = true, .proto = DNSSD_PROTO_TCP, .port = port, .type = "_ssh"};
    if (service_add(service) < 0) {
        if (fresh)
            mdns_close();
        return false;
    }
    return true;
}

/* The text is the TXT strings, each after its length byte, and nothing more. */
static bool txt_valid(const uint8_t *txt, size_t bytes)
{
    if (bytes > NET_MDNS_TXT_MAX || (bytes && !txt))
        return false;
    size_t at = 0;
    while (at < bytes)
        at += 1u + txt[at];
    return at == bytes;
}

/* A service type, "_name._tcp" or "_name._udp": the name is a DNS-SD service name, lower case letters, digits and
 * hyphens, at most 15 of them after the underscore (RFC 6763 section 7.2). */
static bool type_parse(const char *type, char name[NET_MDNS_TYPE_MAX + 1], uint8_t *proto)
{
    const char *dot = type ? strchr(type, '.') : NULL;
    if (!dot || type[0] != '_' || dot - type < 2 || dot - type > (long)NET_MDNS_TYPE_MAX)
        return false;
    for (const char *c = type + 1; c < dot; ++c)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-'))
            return false;
    if (!strcmp(dot, "._tcp"))
        *proto = DNSSD_PROTO_TCP;
    else if (!strcmp(dot, "._udp"))
        *proto = DNSSD_PROTO_UDP;
    else
        return false;
    memcpy(name, type, (size_t)(dot - type));
    name[dot - type] = '\0';
    return true;
}

int net_mdns_publish(struct net *n, const char *name, const char *type, uint16_t port, const uint8_t *txt, size_t txt_bytes)
{
    char label[NET_MDNS_TYPE_MAX + 1];
    uint8_t proto = 0;
    if (n != g_net || (type && (!port || !type_parse(type, label, &proto) || !txt_valid(txt, txt_bytes))) ||
        (!type && (port || txt_bytes)))
        return -1;
    const bool fresh = !g_mdns;
    if (!mdns_open(n, name))
        return -1;
    struct mdns_service *service = service_take();
    int handle = -1;
    if (service) {
        *service = (struct mdns_service){.hold = !type, .proto = proto, .port = port, .txt_bytes = (uint8_t)txt_bytes};
        if (type)
            strcpy(service->type, label);
        if (txt_bytes)
            memcpy(service->txt, txt, txt_bytes);
        handle = service_add(service);
    }
    if (handle < 0 && fresh)
        mdns_close();
    return handle;
}

void net_mdns_unpublish(struct net *n, int handle)
{
    if (n != g_net || !g_mdns || handle < 0 || handle >= MDNS_MAX_SERVICES || !g_mdns->service[handle].used)
        return;
    struct mdns_service *service = &g_mdns->service[handle];
    unsigned left = 0;
    for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
        left += g_mdns->service[i].used && &g_mdns->service[i] != service;
    if (!left) {
        mdns_close();
        return;
    }
    /* The records of the service go with a goodbye of every record, and the others are announced again. */
    if (mdns_resp_netif_active(&g_netif) && service->slot >= 0) {
        discovery_withdraw(&g_netif);
        (void)mdns_resp_del_service(&g_netif, (u8_t)service->slot);
        *service = (struct mdns_service){.slot = -1};
        mdns_resp_restart(&g_netif);
    } else {
        *service = (struct mdns_service){.slot = -1};
    }
}

void net_mdns_close(struct net *n)
{
    if (n == g_net)
        mdns_close();
}

/* The SSH listener's records go; the others stay. */
void net_ssh_discovery_stop(struct net *n)
{
    if (n != g_net || !g_mdns)
        return;
    for (unsigned i = 0; i < MDNS_MAX_SERVICES; ++i)
        if (g_mdns->service[i].used && g_mdns->service[i].ssh) {
            net_mdns_unpublish(n, (int)i);       /* the last service ends the responder: no more to look at */
            return;
        }
}

static bool start_discovery(uint64_t now)
{
    /* Each attempt gets its full retransmission wait, even after a long outage. */
    timer_last[T_DHCP_FINE] = timer_last[T_DHCP_COARSE] = now;
    if (dhcp_start(&g_netif) != ERR_OK)
        return false;
    if (!g_dhcp_logged && os_log_milestone) {
        g_dhcp_logged = true;
        os_log_milestone("DHCP request sent");
    }
    return true;
}

/* lwIP can leave the client absent or OFF if allocation fails in dhcp_start,
 * including the restart at lease expiry. In either state it owns no retry timer.
 * Below lwIP's minimum DHCP MTU (RFC 2132 §9.10), failure is permanent. */
static uint64_t dhcp_restart(uint64_t now)
{
    const struct dhcp *d = netif_dhcp_data(&g_netif);
    /* The interface can still hold a static address while DHCP starts. */
    if (!g_dhcp_requested || g_netif.mtu < 576 || (d && d->state != DHCP_STATE_OFF))
        return UINT64_MAX;
    if (g_dhcp_failures) {
        if (now < g_dhcp_retry)
            return g_dhcp_retry;
        if (start_discovery(now)) {
            g_dhcp_failures = 0;
            return UINT64_MAX;
        }
    }
    if (g_dhcp_failures < UINT8_MAX)
        g_dhcp_failures++;
    g_dhcp_retry = now + 1000u * SUNSTONE_DHCP_RETRY_MSECS(g_dhcp_failures);
    return g_dhcp_retry;
}

uint64_t net_lwip_timers(uint64_t now)
{
    catch_up(now);
    discovery_sync();
    uint64_t next = run_timeouts(now);
    if (g_timeout_failed) {
        discovery_retry();
        next = UINT64_MAX;
    }
    if (g_mdns && g_mdns->retry && g_mdns->retry < next)
        next = g_mdns->retry;
    const uint64_t restart = dhcp_restart(now);
    if (restart < next)
        next = restart;
    if (g_time_pcb) {
        if (sntp_due(&g_sntp) <= now)
            time_request(now);
        if (sntp_due(&g_sntp) < next)
            next = sntp_due(&g_sntp);
    }
    return next;
}

uint64_t net_lwip_cyclic_deadline(uint64_t next)
{
    for (int t = 0; t < T_COUNT; t++) {
        uint64_t deadline = due(t);
        if (deadline < next)
            next = deadline;
    }
    return next;
}

static void time_received(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    (void)arg, (void)pcb;
    uint8_t packet[SNTP_PACKET];
    const size_t bytes = p->tot_len < SNTP_PACKET ? p->tot_len : SNTP_PACKET;
    pbuf_copy_partial(p, packet, (u16_t)bytes, 0);
    sntp_reply(&g_sntp, lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(addr))), port, packet, bytes, g_net->now);
    pbuf_free(p);
}

/* DHCP option 42, at every lease and renewal (lwip:core/ipv4/dhcp.c dhcp_handle_ack). */
void dhcp_set_ntp_servers(u8_t count, const ip4_addr_t *servers)
{
    uint32_t addr[LWIP_DHCP_MAX_NTP_SERVERS];
    for (unsigned i = 0; i < count && i < LWIP_DHCP_MAX_NTP_SERVERS; i++)
        addr[i] = lwip_ntohl(ip4_addr_get_u32(&servers[i]));
    sntp_servers(&g_sntp, SS_TIME_SOURCE_DHCP, addr, count, SNTP_PORT, g_net->now);
}

void net_time_server(struct net *n, uint32_t addr, uint16_t port)
{
    sntp_servers(&g_sntp, SS_TIME_SOURCE_DECLARED, &addr, 1, port, n->now);
}

/* The interface. */

/* One log line per DHCP message the station sends and per server reply it parses while it acquires a lease, with the
 * counter (24 MHz) at the event ("DHCP tx discover ticks=N"). With the retransmission schedule of sunstone_lwip_port.h,
 * one run shows which transmission the server answered, and so how long the access point ignored the station after
 * the handshake. Renewals and rebinds are silent, and so is the acquisition after DHCP_TRACE_MAX transmissions: a
 * lease's hours of retries, or a network with no server, must not push the boot milestones out of the log ring. */
static void dhcp_trace(unsigned type, bool sent)
{
    static const char *const tx[] = {NULL, "DHCP tx discover", NULL, "DHCP tx request"};
    static const char *const rx[] = {NULL, NULL, "DHCP rx offer", NULL, NULL, "DHCP rx ack", "DHCP rx nak"};
    if (!g_dhcp_requested || g_net->addr || !os_log_milestone || g_dhcp_traced >= DHCP_TRACE_MAX)
        return;
    const char *name = NULL;
    if (sent && type < sizeof tx / sizeof *tx)
        name = tx[type];
    else if (!sent && type < sizeof rx / sizeof *rx)
        name = rx[type];
    if (!name)
        return;
    g_dhcp_traced += sent;
    os_log_milestone(name);
}

/* lwIP counts a timeout in ticks of the fine timer from the next tick, so the wait is measured from the transmission,
 * whatever phase the last timeout left: each transmission arms its own one-shot wait. The callers, the network task's
 * passes, have set g_net->now to the pass's time before they run lwIP. */
void sunstone_dhcp_sent(unsigned type, int sent)
{
    timer_last[T_DHCP_FINE] = g_net->now;
    if (sent)
        dhcp_trace(type, true);
}

void sunstone_dhcp_received(unsigned type)
{
    dhcp_trace(type, false);
}

static err_t link_output(struct netif *netif, struct pbuf *p)
{
    struct net *n = netif->state;
    uint8_t frame[1536];
    if (p->tot_len > sizeof frame) {
        n->stats.control_dropped++;
        return ERR_OK;
    }
    pbuf_copy_partial(p, frame, p->tot_len, 0);
    net_control_frame(n, frame, p->tot_len);
    return ERR_OK;
}

static err_t netif_setup(struct netif *netif)
{
    const struct net *n = netif->state;
    netif->name[0] = 's', netif->name[1] = 's';
    netif->mtu = n->dev->mtu;
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, n->dev->mac, 6);
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_LINK_UP;
    netif->output = etharp_output;
    netif->linkoutput = link_output;
    return ERR_OK;
}

static void clear_arp(void)
{
    etharp_cleanup_netif(&g_netif);
    memset(g_arp_used, 0, sizeof g_arp_used);
}

static void fail_echoes(void)
{
    while (echoes) {
        struct echo_wait *w = echoes;
        echoes = w->next;
        w->done(w->ctx, 0);
        net_lwip_free(w);
    }
}

static void status_changed(struct netif *netif)
{
    struct net *n = netif->state;
    const uint32_t address = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(netif)));
    const bool lost_address = n->addr && n->addr != address;
    if (lost_address) {
        sunstone_reass_clear(); /* A later lease can reuse the same destination and fragment IDs. */
        /* Both ARP and the device control queue hold packets with the old source address. */
        clear_arp();
        n->control_head = n->control_tail;
        /* lwIP announces a replacement before this callback. Restore that ARP after the flush.
         * On withdrawal DHCP starts discovery after the callback returns. */
        if (address)
            etharp_gratuitous(netif);
    }
    if (!address) {
        g_dhcp_traced = 0;
        sunstone_dns_set_servers(NULL, 0);
    } else if (!n->addr && os_log_milestone)
        os_log_milestone("address leased");
    sntp_online(&g_sntp, address != 0, n->now);
    net_address_changed(n, address);
    /* A reply to the old source address cannot answer a ping on the next lease. */
    if (lost_address)
        fail_echoes();
    discovery_sync();
}

/* A datagram lwIP reassembled, or one the fast path left to it, for the task's own TCP or UDP. */
static u8_t raw_input(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr)
{
    (void)pcb, (void)addr;
    if (p->tot_len > LINEAR_MAX || p->tot_len < 20)
        return 0;
    pbuf_copy_partial(p, g_linear, p->tot_len, 0);
    size_t ihl = (g_linear[0] & 15) * 4u;
    uint32_t src = (uint32_t)g_linear[12] << 24 | (uint32_t)g_linear[13] << 16 | (uint32_t)g_linear[14] << 8 | g_linear[15];
    uint32_t dst = (uint32_t)g_linear[16] << 24 | (uint32_t)g_linear[17] << 16 | (uint32_t)g_linear[18] << 8 | g_linear[19];
    if (ihl < 20 || ihl > p->tot_len)
        return 0;
    if (g_linear[9] == 6)
        net_tcp_input(arg, src, dst, g_linear + ihl, p->tot_len - ihl);
    else if (!net_udp_input(arg, src, dst, g_linear + ihl, p->tot_len - ihl))
        return 0; /* For lwIP's own UDP: DHCP, DNS, or ICMP port unreachable. */
    pbuf_free(p);
    return 1;
}

/* The bytes of frames that lwIP makes in one pass besides replies, each with its 2-byte record: a DHCP message, a DNS
 * query for every table entry, an ARP request for every ARP entry, and one full ARP queue flushed on a reply. */
size_t net_lwip_timer_frames(void)
{
    const size_t eth = 14, ip = 20, udp = 8, record = 2;
    const size_t dhcp = eth + ip + udp + sizeof(struct dhcp_msg) + record;
    const size_t dns = eth + ip + udp + SIZEOF_DNS_HDR + DNS_MAX_NAME_LENGTH + 2 + 4 + record;
    const size_t arp = eth + SIZEOF_ETHARP_HDR + record;
    const size_t mdns = eth + ip + udp + MDNS_OUTPUT_PACKET_SIZE + record;
    /* One probe or announcement, multicast and unicast answers, and a reply per stored question. */
    return dhcp + (DNS_TABLE_SIZE + ARP_QUEUE_LEN) * dns + ARP_TABLE_SIZE * arp + (3 + MDNS_MAX_STORED_PKTS) * mdns;
}

/* RFC 792 echoes the identifier, sequence and data unchanged. The 64-bit
 * data word distinguishes outstanding commands even when id/sequence wrap. */
struct echo_message {
    struct icmp_echo_hdr header;
    uint64_t nonce;
};

static u8_t echo_input(void *ctx, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *src)
{
    (void)ctx;
    (void)pcb;
    if (!echoes) return 0;
    const size_t offset = ip_current_header_tot_len();
    struct echo_message msg;
    if (p->tot_len != offset + sizeof msg ||
        pbuf_copy_partial(p, &msg, sizeof msg, (u16_t)offset) != sizeof msg ||
        msg.header.type != ICMP_ER || msg.header.code || inet_chksum(&msg, sizeof msg)) return 0;
    const uint32_t addr = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(src)));
    for (struct echo_wait **at = &echoes, *w; (w = *at); at = &w->next) {
        if (w->addr != addr || w->nonce != msg.nonce ||
            msg.header.id != lwip_htons((uint16_t)(w->nonce >> 16)) ||
            msg.header.seqno != lwip_htons((uint16_t)w->nonce)) continue;
        *at = w->next;
        w->done(w->ctx, addr);
        net_lwip_free(w);
        pbuf_free(p);
        return 1;
    }
    return 0;
}

void net_echo(struct net *n, uint32_t addr, void (*done)(void *, uint32_t), void *ctx, uint64_t now)
{
    n->now = now;
    ip_addr_t dest;
    ip_addr_set_ip4_u32(&dest, lwip_htonl(addr));
    if (!n->addr || !addr || ip_addr_isbroadcast(&dest, &g_netif) || ip_addr_ismulticast(&dest)) {
        done(ctx, 0);
        return;
    }
    if (!g_raw_echo) {
        g_raw_echo = raw_new(IP_PROTO_ICMP);
        if (g_raw_echo) raw_recv(g_raw_echo, echo_input, NULL);
    }
    struct echo_wait *w = net_lwip_malloc(sizeof *w);
    struct pbuf *p = pbuf_alloc(PBUF_IP, sizeof(struct echo_message), PBUF_RAM);
    if (!w || !p || !g_raw_echo || echo_nonce == UINT64_MAX) {
        if (p) pbuf_free(p);
        net_lwip_free(w);
        done(ctx, 0);
        return;
    }
    *w = (struct echo_wait){echoes, addr, ++echo_nonce, done, ctx};
    struct echo_message msg = {.header = {.type = ICMP_ECHO, .id = lwip_htons((uint16_t)(w->nonce >> 16)),
        .seqno = lwip_htons((uint16_t)w->nonce)}, .nonce = w->nonce};
    msg.header.chksum = inet_chksum(&msg, sizeof msg);
    pbuf_take(p, &msg, sizeof msg);
    echoes = w;
    if (raw_sendto(g_raw_echo, p, &dest) != ERR_OK) {
        echoes = w->next;
        net_lwip_free(w);
        done(ctx, 0);
    }
    pbuf_free(p);
}

void net_query_cancel(struct net *n, void *ctx)
{
    (void)n;
    for (struct lookup *l = lookups; l; l = l->next)
        if (l->ctx == ctx) { l->ctx = NULL; l->done = NULL; }
    for (struct echo_wait **at = &echoes, *w; (w = *at);) {
        if (w->ctx == ctx) {
            *at = w->next;
            net_lwip_free(w);
        } else at = &w->next;
    }
}

bool net_lwip_init(struct net *n)
{
    g_linear = n->env.alloc(n->env.ctx, LINEAR_MAX);
    if (!g_linear)
        return false;
    g_net = n;
    memset(g_arp_used, 0, sizeof g_arp_used);
    g_dns_pending = 0;
    g_closing = false;
    g_dhcp_logged = false;
    g_dhcp_requested = false;
    memcpy(&g_rand, n->env.secret + 8, sizeof g_rand);
    g_rand |= 1;
    lwip_init();
    for (int t = 0; t < T_COUNT; t++)
        timer_last[t] = n->now;
    if (!netif_add(&g_netif, NULL, NULL, NULL, n, netif_setup, ethernet_input)) {
        n->env.release(n->env.ctx, g_linear, LINEAR_MAX);
        g_net = NULL;
        return false;
    }
    netif_set_status_callback(&g_netif, status_changed);
    netif_set_default(&g_netif);
    netif_set_up(&g_netif);
    g_raw_tcp = raw_new(IP_PROTO_TCP);
    g_raw_udp = raw_new(IP_PROTO_UDP);
    if (!g_raw_tcp || !g_raw_udp) {
        net_lwip_fini(n);
        return false;
    }
    raw_recv(g_raw_tcp, raw_input, n);
    raw_recv(g_raw_udp, raw_input, n);
    sntp_init(&g_sntp, net_lwip_random);
    g_time_pcb = udp_new();
    if (g_time_pcb && udp_bind(g_time_pcb, IP4_ADDR_ANY, 0) != ERR_OK) {
        udp_remove(g_time_pcb);
        g_time_pcb = NULL;
    }
    if (g_time_pcb)
        udp_recv(g_time_pcb, time_received, NULL);
    return true;
}

void net_lwip_fini(struct net *n)
{
    g_closing = true;
    mdns_close();
    sunstone_dns_clear();
    sunstone_dhcp_dns_discard();
    sunstone_reass_clear();
    dhcp_release_and_stop(&g_netif);
    dhcp_cleanup(&g_netif);
    fail_echoes();
    /* Let lwIP retire its own DNS callback records before releasing its allocator.
     * With the interface down the native DNS retry count bounds these ticks. */
    netif_set_down(&g_netif);
    while (g_dns_pending) dns_tmr();
    if (g_raw_echo) { raw_remove(g_raw_echo); g_raw_echo = NULL; }
    if (g_raw_tcp) raw_remove(g_raw_tcp);
    if (g_raw_udp) raw_remove(g_raw_udp);
    if (g_time_pcb)
        udp_remove(g_time_pcb);
    g_time_pcb = NULL;
    netif_remove(&g_netif);
    n->env.release(n->env.ctx, g_linear, LINEAR_MAX);
    g_net = NULL;
}

void net_lwip_input(struct net *n, const uint8_t *frame, size_t len)
{
    catch_up(n->now);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_RAM);
    if (!p) {
        const size_t ethernet_header = 14;
        struct ip_hdr incoming;
        const struct ip_hdr *fragment = NULL;
        if (len >= ethernet_header + IP_HLEN && frame[12] == 8 && frame[13] == 0) {
            memcpy(&incoming, frame + ethernet_header, IP_HLEN);
            if (lwip_ntohs(IPH_OFFSET(&incoming)) & (IP_MF | IP_OFFMASK))
                fragment = &incoming;
        }
        if (!sunstone_reass_reclaim(fragment))
            return;
        p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_RAM);
        if (!p)
            return;
    }
    pbuf_take(p, frame, (u16_t)len);
    if (g_netif.input(p, &g_netif) != ERR_OK)
        pbuf_free(p);
}

void net_lwip_static(struct net *n, uint32_t addr, uint32_t mask, uint32_t gw)
{
    (void)n;
    g_dhcp_requested = false;
    dhcp_release_and_stop(&g_netif); /* A fixed address replaces a lease. */
    sunstone_dns_set_servers(NULL, 0);
    ip4_addr_t a, m, g;
    ip4_addr_set_u32(&a, lwip_htonl(addr));
    ip4_addr_set_u32(&m, lwip_htonl(mask));
    ip4_addr_set_u32(&g, lwip_htonl(gw));
    netif_set_addr(&g_netif, &a, &m, &g);
}

void net_lwip_dhcp(struct net *n)
{
    catch_up(n->now);
    g_dhcp_requested = true;
    g_dhcp_failures = 0;
    g_dhcp_traced = 0;
    (void)start_discovery(n->now);
}

/* lwIP enters REBOOTING only from a lease it holds, on a link that comes back (dhcp_network_changed_link_up). The same
 * entry serves a lease remembered across a restart: start the client with the link flag down, which allocates it and
 * leaves it in INIT without a discovery, state the remembered address, then raise the link, which sends the request. */
void net_lwip_dhcp_reboot(struct net *n, uint32_t address)
{
    catch_up(n->now);
    g_dhcp_requested = true;
    g_dhcp_failures = 0;
    g_dhcp_traced = 0;
    timer_last[T_DHCP_FINE] = n->now;
    timer_last[T_DHCP_COARSE] = n->now;
    g_netif.flags &= (uint8_t)~NETIF_FLAG_LINK_UP;
    const err_t started = dhcp_start(&g_netif);
    g_netif.flags |= NETIF_FLAG_LINK_UP;
    struct dhcp *d = netif_dhcp_data(&g_netif);
    if (started != ERR_OK || !d)
        return; /* The restart timer falls back to discovery. */
    ip4_addr_set_u32(&d->offered_ip_addr, lwip_htonl(address));
    d->state = DHCP_STATE_REBOOTING;
    dhcp_network_changed_link_up(&g_netif);
    if (!g_dhcp_logged && os_log_milestone) {
        g_dhcp_logged = true;
        os_log_milestone("DHCP request sent");
    }
}

void net_lwip_link_down(struct net *n)
{
    (void)n;
    sunstone_dns_clear();
    while (lookups) {
        struct lookup *l = lookups;
        lookups = l->next;
        if (g_dns_pending)
            g_dns_pending--;
        if (l->done)
            l->done(l->ctx, 0);
        net_lwip_free(l);
    }
    sunstone_dhcp_dns_discard();
    sunstone_reass_clear();
    g_dhcp_requested = false;
    netif_set_link_down(&g_netif);
    dhcp_stop(&g_netif);
    netif_set_addr(&g_netif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
    clear_arp();
    fail_echoes();
}

void net_lwip_link_up(struct net *n)
{
    catch_up(n->now);
    netif_set_link_up(&g_netif);
    netif_set_up(&g_netif);
}

int net_lwip_next_hop(struct net *n, uint32_t dst, uint8_t mac[6])
{
    /* Bound UDP sockets survive lease withdrawal. Even broadcasts need a source
     * address here. DHCP sends through lwIP's control queue. */
    if (!n->addr)
        return -1;
    const uint32_t mask = lwip_ntohl(ip4_addr_get_u32(netif_ip4_netmask(&g_netif)));
    const bool local = mask && ((dst ^ n->addr) & mask) == 0;
    if (dst == 0xffffffffu || (local && (dst | mask) == 0xffffffffu)) {
        memset(mac, 0xff, 6);
        return 1;
    }
    if (dst >> 28 == 14) { /* Multicast: the group's own address, its low 23 bits (RFC 1112 section 6.4). */
        const uint8_t group[6] = {0x01, 0x00, 0x5e, (uint8_t)(dst >> 16 & 0x7f), (uint8_t)(dst >> 8), (uint8_t)dst};
        memcpy(mac, group, 6);
        return 1;
    }
    uint32_t hop = local ? dst : net_gateway(n);
    if (!hop)
        return -1;
    ip4_addr_t a;
    ip4_addr_set_u32(&a, lwip_htonl(hop));
    struct eth_addr *eth;
    const ip4_addr_t *ip;
    ssize_t i = etharp_find_addr(&g_netif, &a, &eth, &ip);
    if (i >= 0) {
        memcpy(mac, eth->addr, 6);
        /* lwIP's own output asks again before an entry in use expires (lwip:core/ipv4/etharp.c:765-781); a lookup
         * does not. So the transports ask again ARP_MAXAGE - 15 seconds after their first use of an entry, which
         * refreshes it before it expires unless lwIP learned it long before that use. */
        uint64_t again = (uint64_t)(ARP_MAXAGE - 15) * ARP_TMR_INTERVAL * 1000;
        if (g_arp_used[i].addr != hop) {
            g_arp_used[i].addr = hop;
            g_arp_used[i].at = n->now;
        } else if (n->now - g_arp_used[i].at >= again) {
            g_arp_used[i].at = n->now;
            etharp_request(&g_netif, &a);
        }
        return 1;
    }
    etharp_query(&g_netif, &a, NULL);
    return 0;
}

void *net_lwip_udp_bind(uint16_t *port)
{
    struct udp_pcb *pcb = udp_new();
    if (!pcb)
        return NULL;
    if (udp_bind(pcb, IP4_ADDR_ANY, *port) != ERR_OK) {
        udp_remove(pcb);
        return NULL;
    }
    *port = pcb->local_port;
    return pcb;
}

void net_lwip_udp_unbind(void *pcb) { udp_remove(pcb); }

static void dns_found(const char *name, const ip_addr_t *addr, void *arg)
{
    (void)name;
    struct lookup *l = arg;
    g_dns_pending--;
    struct lookup **at = &lookups;
    while (*at != l) at = &(*at)->next;
    *at = l->next;
    if (l->done)
        l->done(l->ctx, addr ? lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(addr))) : 0);
    net_lwip_free(l);
}

void net_lwip_resolve(struct net *n, const char *name, void (*done)(void *ctx, uint32_t addr), void *ctx)
{
    if (g_closing) {
        done(ctx, 0);
        return;
    }
    catch_up(n->now);
    struct lookup *l = net_lwip_malloc(sizeof *l);
    if (!l) {
        done(ctx, 0);
        return;
    }
    *l = (struct lookup){lookups, done, ctx};
    lookups = l;
    ip_addr_t a;
    const bool was_idle = !g_dns_pending;
    g_dns_pending++;
    err_t e = dns_gethostbyname(name, &a, dns_found, l);
    if (e == ERR_INPROGRESS) {
        if (was_idle)
            timer_last[T_DNS] = n->now;
        return;
    }
    dns_found(name, e == ERR_OK ? &a : NULL, l);
}


uint64_t sunstone_dns_now_us(void) { return g_net->now; }

/* The option decoder can deliver repeated option fragments, including
 * overloaded option fields, before DHCP validates the lease. */
int sunstone_dhcp_dns_option(const struct pbuf *packet, uint16_t offset, uint16_t bytes, uint16_t limit)
{
    if (!g_dhcp_dns) {
        g_dhcp_dns = net_lwip_malloc(limit);
        if (!g_dhcp_dns)
            return 0;
        g_dhcp_dns_capacity = limit;
    }
    if (bytes > g_dhcp_dns_capacity - g_dhcp_dns_bytes ||
        pbuf_copy_partial(packet, g_dhcp_dns + g_dhcp_dns_bytes, bytes, offset) != bytes)
        return 0;
    g_dhcp_dns_bytes += bytes;
    return 1;
}

int sunstone_dhcp_dns_commit(void)
{
    _Static_assert(sizeof(ip_addr_t) == 4, "DHCP supplies IPv4 addresses");
    if (g_dhcp_dns_bytes % sizeof(ip_addr_t) != 0)
        return 0;
    size_t count = g_dhcp_dns_bytes / sizeof(ip_addr_t);
    ip_addr_t *servers = count ? net_lwip_malloc(g_dhcp_dns_bytes) : NULL;
    if (count && !servers)
        return 0;
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        ip_addr_t addr;
        memcpy(&addr, g_dhcp_dns + i * sizeof addr, sizeof addr);
        if (!ip_addr_isany(&addr))
            servers[used++] = addr;
    }
    sunstone_dhcp_dns_discard();
    sunstone_dns_set_servers(servers, used);
    /* lwIP now accepts the ACK. A renewal can change the route without changing
     * our address. Parked flows retry after lwIP binds the lease, during output. */
    if (g_net->addr)
        net_arp_changed(g_net);
    return 1;
}

void sunstone_dhcp_dns_discard(void)
{
    net_lwip_free(g_dhcp_dns);
    g_dhcp_dns = NULL;
    g_dhcp_dns_bytes = g_dhcp_dns_capacity = 0;
}
