/* The network task (net.h): receive demultiplexing, frame building, the choice of the next frame, UDP sockets and
 * the kernel's side of the shared socket rings. */
#include "net_internal.h"
#ifdef SUNSTONE_RADIO_PROFILE
#include "a733_radio_profile.h" /* the radio owner's diagnostic profile (include/a733_radio_profile.h) */
#else
#define A733_PROFILE_BEGIN(name) do{}while(0)
#define A733_PROFILE_END(region,name) do{}while(0)
#endif

#include <string.h>

#define ETH 14
#define IP SS_IPV4_HEADER_BYTES
#define UDP SS_UDP_HEADER_BYTES
#define IP_MORE_FRAGMENTS 0x2000u
#define IP_DONT_FRAGMENT 0x4000u
#define IP_FRAGMENT_UNIT 8u
#define IPV4_MIN_MTU (60u + IP_FRAGMENT_UNIT) /* Maximum header plus minimum fragment, RFC 791 §3.2. */
#define TCP_MIN 20
#define DEFAULT_RING (1u << 20)
#define ST_APP_FAULT 100u       /* Status error code: the application's index was impossible (sockring.h rule 2). */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16), wr16(p + 2, v); }

void net_params_default(struct net_params *p)
{
    stcp_params_default(&p->tcp);
    p->quantum = 1514;
}

static void *nalloc(struct net *n, size_t b) { return n->env.alloc(n->env.ctx, b); }
static void nfree(struct net *n, void *p, size_t b)
{
    if (p)
        n->env.release(n->env.ctx, p, b);
}
static void *shalloc(struct net *n, size_t b)
{
    return n->env.shared_alloc ? n->env.shared_alloc(n->env.ctx, b) : nalloc(n, b);
}
static void shfree(struct net *n, void *p, size_t b)
{
    if (!p)
        return;
    if (n->env.shared_release)
        n->env.shared_release(n->env.ctx, p, b);
    else
        nfree(n, p, b);
}

/* Scheduling (design 3.5 step 1): strict priority between levels, then deficit round robin in each, with flows
 * that were idle served first, as RFC 8290 4.2 does with its new and old lists. */

static void fl_push(struct flist *l, struct net_sock *s)
{
    s->flow_next = NULL;
    if (l->tail)
        l->tail->flow_next = s;
    else
        l->head = s;
    l->tail = s;
}

static bool fl_remove(struct flist *l, struct net_sock *s)
{
    struct net_sock *prev = NULL;
    for (struct net_sock *x = l->head; x; prev = x, x = x->flow_next)
        if (x == s) {
            if (prev)
                prev->flow_next = s->flow_next;
            else
                l->head = s->flow_next;
            if (l->tail == s)
                l->tail = prev;
            return true;
        }
    return false;
}

static void flow_remove(struct net_sock *s)
{
    struct net *n = s->net;
    if (s->list == FL_NEW)
        fl_remove(&n->fresh[s->prio], s);
    else if (s->list == FL_OLD)
        fl_remove(&n->old[s->prio], s);
    else if (s->list == FL_PARKED) {
        struct flist l = {n->parked, NULL};
        fl_remove(&l, s);
        n->parked = l.head;
    }
    s->list = FL_NONE;
}

static void flow_activate(struct net_sock *s)
{
    if (s->list == FL_NEW || s->list == FL_OLD)
        return;
    flow_remove(s);
    s->deficit = (int32_t)s->net->p.quantum;
    s->list = FL_NEW;
    fl_push(&s->net->fresh[s->prio], s);
}

void net_arp_changed(struct net *n)
{
    while (n->parked) {
        struct net_sock *s = n->parked;
        n->parked = s->flow_next;
        s->list = FL_NONE;
        flow_activate(s);
    }
}

/* Socket bookkeeping. */

static void poll_add(struct net_sock *s)
{
    if (s->polled || !s->mapped || s->faulted)
        return;
    s->polled = true;
    s->poll_next = s->net->polled;
    s->net->polled = s;
}

static void mark_dirty(struct net_sock *s)
{
    if (s->dirty || !s->mapped)
        return;
    s->dirty = true;
    s->dirty_next = s->net->dirty;
    s->net->dirty = s;
}

/* A socket is freed at the end of the pass, once no list the pass walks can hold it. */
static void bury(struct net_sock *s)
{
    flow_remove(s);
    s->kind = SK_CONTROL; /* Inert from here: the walks below skip it. */
    s->grave_next = s->net->graves;
    s->net->graves = s;
}

static struct net_sock *sock_new(struct net *n, enum sock_kind kind, struct stcp_conn *c)
{
    struct net_sock *s = nalloc(n, sizeof *s);
    if (s) {
        s->net = n;
        s->kind = kind;
        s->c = c;
#ifdef SUNSTONE_SYSINFO_NET
        os_observe_socket(&s->obs, kind == SK_UDP, kind == SK_LISTEN, 0, c, n->now);
#endif
        s->all_next = n->all;
        if (n->all)
            n->all->all_prev = s;
        n->all = s;
    }
    return s;
}

static void sock_free(struct net_sock *s)
{
    struct net *n = s->net;
#ifdef SUNSTONE_SYSINFO_NET
    if (s->obs.object) ss_obs_retire(&s->obs);
#endif
    if (s->all_prev)
        s->all_prev->all_next = s->all_next;
    else
        n->all = s->all_next;
    if (s->all_next)
        s->all_next->all_prev = s->all_prev;
    if (s->pcb)
        net_lwip_udp_unbind(s->pcb);
    shfree(n, s->sh, sizeof *s->sh);
    shfree(n, s->block, s->ring_bytes);
    nfree(n, s, sizeof *s);
}

/* Give the application a shared page for s, over the rings tx and rx. */
static bool sock_map(struct net_sock *s, uint8_t *tx, uint32_t tx_size, uint8_t *rx, uint32_t rx_size)
{
    s->sh = shalloc(s->net, sizeof *s->sh);
    if (!s->sh)
        return false;
    ss_kernel_init(&s->k, s->sh, tx, tx_size, rx, rx_size);
    if (s->kind == SK_TCP)
        stcp_peer(s->c, &s->sh->peer_address, &s->sh->peer_port, &s->sh->local_port);
    s->mapped = true;
    poll_add(s);
    mark_dirty(s);
    return true;
}

/* TCP's callbacks. */

static void tcp_pending(void *ctx, struct stcp_conn *c)
{
    struct net *n = ctx;
    struct net_sock *s = stcp_context(c);
    if (!s) {
        /* A connection a listener created, which sends its SYN-ACK before it is accepted. */
        s = sock_new(n, SK_TCP, c);
        if (!s)
            return;
        s->c = c;
        stcp_set_context(c, s);
    }
    flow_activate(s);
}

static void tcp_event(void *ctx, struct stcp_conn *c, unsigned events)
{
    struct net *n = ctx;
    struct net_sock *s = stcp_context(c);
    if (events & STCP_EV_ACCEPT)
        n->accept_waiting = true;
    if (!s)
        return;
    if (events & STCP_EV_CONNECTED)
        poll_add(s); /* Data the application wrote before the handshake can now be given to TCP. */
    if (events & STCP_EV_FREE) {
        s->c = NULL;
        s->freed_conn = true;
        flow_remove(s); /* Safe while the scheduler serves s: it removes s from its list again, which is a no-op. */
        if (!s->mapped || s->app_closed)
            bury(s);
    }
#ifdef SUNSTONE_SYSINFO_NET
    /* An incoming handshake can be visible before accept maps its rings. */
    if (!s->mapped && s->kind == SK_TCP) os_observe_socket(&s->obs, false, false, s->lport, s->c, n->now);
#endif
    mark_dirty(s);
}

static void *tcp_alloc(void *ctx, size_t b) { return nalloc(ctx, b); }
static void tcp_release(void *ctx, void *p, size_t b) { nfree(ctx, p, b); }
static void *tcp_ring_alloc(void *ctx, size_t b) { return shalloc(ctx, b); }
static void tcp_ring_release(void *ctx, void *p, size_t b) { shfree(ctx, p, b); }

struct net *net_create(const struct net_env *env, struct net_dev *dev, const struct net_params *params)
{
    if (dev->mtu < IPV4_MIN_MTU || dev->mtu > UINT16_MAX - ETH)
        return NULL;
    struct net *n = env->alloc(env->ctx, sizeof *n);
    if (!n)
        return NULL;
    n->env = *env;
    if (params)
        n->p = *params;
    else
        net_params_default(&n->p);
    n->dev = dev;
    n->control.net = n;
    n->control.kind = SK_CONTROL;
    n->control.prio = PRIORITIES - 1; /* ARP, DHCP and resets: other flows depend on them, and they are small. */
    /* lwIP's frames (ARP, ICMP, DHCP, DNS) and the TCP's resets answer a peer that retries, or retry themselves, so
     * one dropped is sent again and the drop is counted. The rings hold what one pass can make: a reply to every frame
     * of one receive transfer, and the frames lwIP's timers and ARP requests add. A drop happens only when frames keep
     * arriving while the device takes none, as in the chip's 12 to 49 ms pauses. */
    n->control_size = dev->rx_burst + (uint32_t)net_lwip_timer_frames();
    n->p.tcp.reset_ring = dev->rx_burst / (ETH + IP + TCP_MIN + 32);
    n->control_ring = nalloc(n, n->control_size);
    struct stcp_env te = {
        .alloc = tcp_alloc,
        .release = tcp_release,
        .event = tcp_event,
        .pending = tcp_pending,
        .ring_alloc = tcp_ring_alloc,
        .ring_release = tcp_ring_release, .ctx = n,
    };
    memcpy(te.secret, env->secret, sizeof te.secret);
    n->tcp = stcp_stack_create(&te, &n->p.tcp);
    if (!n->tcp || !n->control_ring) {
        if (n->tcp)
            stcp_stack_destroy(n->tcp);
        nfree(n, n->control_ring, n->control_size);
        env->release(env->ctx, n, sizeof *n);
        return NULL;
    }
    n->next_port = (uint16_t)(49152 + ((env->secret[0] | env->secret[1] << 8) % 16384));
    net_lwip_init(n);
    return n;
}

void net_destroy(struct net *n)
{
    stcp_stack_destroy(n->tcp); /* Frees the listeners, and reports each connection freed to tcp_event. */
    n->tcp = NULL; /* Releasing DHCP in net_lwip_fini can still report an address change. */
    while (n->all)
        sock_free(n->all);
    net_lwip_fini(n);
    nfree(n, n->control_ring, n->control_size);
    n->env.release(n->env.ctx, n, sizeof *n);
}

void net_set_address(struct net *n, uint32_t addr, uint32_t mask, uint32_t gateway)
{
    net_lwip_static(n, addr, mask, gateway);
}

void net_dhcp_start(struct net *n, uint64_t now)
{
    n->now = now;
    net_lwip_dhcp(n);
}

void net_dhcp_start_reboot(struct net *n, uint64_t now, uint32_t address)
{
    n->now = now;
    if (address) net_lwip_dhcp_reboot(n, address);
    else net_lwip_dhcp(n);
}

static void sock_publish(struct net_sock *s);

/* TCP connections use a fixed local address. Listeners and UDP sockets bind only a port.
 * A completed handshake can still be in TCP's queue until the next network pass. */
static void drop_connections(struct net *n, bool link_down)
{
    for (struct net_sock *l = n->listeners; l; l = l->udp_next) {
        for (struct stcp_conn *c; (c = stcp_accept(l->l));) {
            stcp_drop(c, STCP_ERR_LINK_LOST);
            stcp_release(c);
        }
        for (struct net_sock *a; (a = net_tcp_accept(l));)
            net_sock_close(a);
    }
    n->accept_waiting = false;
    for (struct net_sock *s = n->all, *next; s; s = next) {
        next = s->all_next;
        if (s->kind == SK_TCP) {
            if (!(s->k.status & SS_ST_ERROR))
                s->k.status |= SS_ST_ERROR | ((uint32_t)STCP_ERR_LINK_LOST << SS_ST_ERROR_SHIFT);
            flow_remove(s);
            if (s->c)
                stcp_drop(s->c, STCP_ERR_LINK_LOST);
            mark_dirty(s);
        } else if (link_down && s->kind == SK_UDP) {
            s->faulted = true; /* A queued notification must not restart this flow after reassociation. */
            s->udp_tx.offset = 0;
            flow_remove(s);
            if (!(s->k.status & SS_ST_ERROR))
                s->k.status |= SS_ST_ERROR | ((uint32_t)STCP_ERR_LINK_LOST << SS_ST_ERROR_SHIFT);
            mark_dirty(s);
        }
    }
    uint8_t discard[TCP_MIN];
    uint32_t src, dst;
    while (stcp_output_reset(n->tcp, discard, sizeof discard, &src, &dst))
        ;
}

void net_link_down(struct net *n, uint64_t now)
{
    n->now = now;
    n->control_head = n->control_tail = 0;
    flow_remove(&n->control);
    drop_connections(n, true);
    n->addr = 0;
    net_lwip_link_down(n);
    /* Discard any frames lwIP queued during teardown (such as DHCPRELEASE on a dead link). */
    n->control_head = n->control_tail = 0;
    flow_remove(&n->control);
    while (n->dirty) {
        struct net_sock *s = n->dirty;
        n->dirty = s->dirty_next;
        s->dirty = false;
        if (s->kind != SK_CONTROL)
            sock_publish(s);
    }
    for (struct net_sock **p = &n->graves, *s; (s = *p);) {
        if (s->polled || s->dirty || atomic_load_explicit(&s->notify_queued, memory_order_acquire)) {
            p = &s->grave_next;
            continue;
        }
        *p = s->grave_next;
        sock_free(s);
    }
}

void net_link_up(struct net *n, uint64_t now)
{
    n->now = now;
    net_lwip_link_up(n);
}

uint32_t net_address(const struct net *n) { return n->addr; }

void net_address_changed(struct net *n, uint32_t addr, uint32_t mask, uint32_t gw)
{
    if (n->addr && n->addr != addr && n->tcp)
        drop_connections(n, false);
    n->addr = addr;
    n->mask = mask;
    n->gw = gw;
}

void net_resolve(struct net *n, const char *name, void (*done)(void *ctx, uint32_t addr), void *ctx, uint64_t now)
{
    n->now = now;
    net_lwip_resolve(n, name, done, ctx);
}

uint32_t net_gateway(const struct net *n) { return n->gw; }

void net_stats(const struct net *n, struct net_stats *out) { *out = n->stats; }

/* Frames. */

static void ip_header(struct net *n, uint8_t *f, const uint8_t mac[6], uint32_t src, uint32_t dst, uint8_t proto,
                      size_t payload, uint16_t id, uint16_t fragment)
{
    memcpy(f, mac, 6);
    memcpy(f + 6, n->dev->mac, 6);
    f[12] = 0x08, f[13] = 0x00;
    uint8_t *ip = f + ETH;
    memset(ip, 0, IP);
    ip[0] = 0x45;
    wr16(ip + 2, (uint32_t)(IP + payload));
    wr16(ip + 4, id);
    wr16(ip + 6, fragment);
    ip[8] = 64;
    ip[9] = proto;
    wr32(ip + 12, src);
    wr32(ip + 16, dst);
    wr16(ip + 10, stcp_csum_fold(stcp_csum_add(0, ip, IP)));
}

/* The application asked for something impossible: the socket ends in error. */
static void sock_fault(struct net_sock *s)
{
    s->faulted = true;
    s->k.status |= SS_ST_ERROR | ST_APP_FAULT << SS_ST_ERROR_SHIFT;
    if (s->c)
        stcp_abort(s->c);
    s->udp_tx.offset = 0;
    s->k.tx_seen = s->k.tx_cons; /* Nothing more is taken from the TX ring. */
    mark_dirty(s);
}

static void udp_header(uint8_t *u, uint16_t sport, uint16_t port, uint16_t bytes)
{
    wr16(u, sport);
    wr16(u + 2, port);
    wr16(u + 4, bytes);
    wr16(u + 6, 0);
}

/* The fragment offset is in units of eight bytes (RFC 791 §3.1). The ring
 * record remains published until the last fragment, so transmitting any
 * fragment needs only one copy from the ring into the link's TX buffer. */
static long udp_fragment(struct net *n, struct net_sock *s, uint8_t *f)
{
    uint16_t offset = s->udp_tx.offset;
    size_t bytes = s->udp_tx.bytes - offset;
    size_t room = n->dev->mtu - IP;
    uint16_t flags = offset / IP_FRAGMENT_UNIT;
    if (bytes > room) {
        bytes = room - room % IP_FRAGMENT_UNIT;
        flags |= IP_MORE_FRAGMENTS;
    }
    uint8_t *data = f + ETH + IP;
    size_t header = offset ? 0 : UDP;
    if (header)
        memcpy(data, s->udp_tx.header, header);
    struct ss_kernel *k = &s->k;
    ss_ring_read(k->tx, k->tx_size, k->tx_cons + SS_RECORD_HEADER + offset + header - UDP,
                 data + header, bytes - header);
    ip_header(n, f, s->udp_tx.mac, s->udp_tx.src, s->udp_tx.dst, 17, bytes, s->udp_tx.id, flags);
    offset += (uint16_t)bytes;
    if (offset == s->udp_tx.bytes) {
        k->tx_cons += SS_RECORD_HEADER + s->udp_tx.bytes - UDP;
        mark_dirty(s);
        offset = 0;
    }
    s->udp_tx.offset = offset;
    return (long)(ETH + IP + bytes);
}

/* One frame of the next UDP datagram, or 0 when there are no records.
 * -1 parks the flow until address resolution completes. */
static long udp_frame(struct net *n, struct net_sock *s, uint8_t *f)
{
    struct ss_kernel *k = &s->k;
    if (s->udp_tx.offset && s->udp_tx.src == n->addr)
        return udp_fragment(n, s, f);
    if (s->udp_tx.offset) {
        /* The old source address is no longer ours. Discard its partial datagram. */
        k->tx_cons += SS_RECORD_HEADER + s->udp_tx.bytes - UDP;
        s->udp_tx.offset = 0;
        mark_dirty(s);
    }
    while (k->tx_seen - k->tx_cons >= SS_RECORD_HEADER) {
        uint8_t h[SS_RECORD_HEADER];
        ss_ring_read(k->tx, k->tx_size, k->tx_cons, h, sizeof h);
        size_t len = (size_t)(h[0] | h[1] << 8);
        uint16_t port = (uint16_t)(h[2] | h[3] << 8);
        uint32_t addr = (uint32_t)h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
        if (len > SS_IPV4_UDP_MAX_BYTES || len + SS_RECORD_HEADER > k->tx_seen - k->tx_cons) {
            sock_fault(s);
            return 0;
        }
        if (!addr)
            addr = s->raddr, port = s->rport;
        uint8_t mac[6];
        int hop = addr && port ? net_lwip_next_hop(n, addr, mac) : -1;
        if (hop == 0)
            return -1;
        if (hop < 0) {
            n->stats.unroutable++;
            k->tx_cons += SS_RECORD_HEADER + len;
            mark_dirty(s);
            continue;
        }
        uint16_t bytes = (uint16_t)(UDP + len);
        bool fragmented = (size_t)bytes + IP > n->dev->mtu;
        uint8_t *u = fragmented ? s->udp_tx.header : f + ETH + IP;
        udp_header(u, s->lport, port, bytes);
        uint32_t sum = (n->addr >> 16) + (n->addr & 0xffff) + (addr >> 16) + (addr & 0xffff) + 17 + bytes;
        sum = stcp_csum_add(sum, u, UDP);
        uint64_t at = k->tx_cons + SS_RECORD_HEADER;
        size_t pos = (size_t)(at % k->tx_size), first = k->tx_size - pos < len ? k->tx_size - pos : len;
        if (fragmented) {
            sum = stcp_csum_add(sum, k->tx + pos, first);
            uint32_t tail = stcp_csum_add(0, k->tx, len - first);
            sum += first & 1 ? (tail >> 8) | ((tail & 0xff) << 8) : tail;
        } else {
            sum = stcp_csum_copy(u + UDP, k->tx + pos, first, sum, false);
            sum = stcp_csum_copy(u + UDP + first, k->tx, len - first, sum, first & 1);
        }
        uint16_t c = stcp_csum_fold(sum);
        wr16(u + 6, c ? c : 0xffff); /* RFC 768: a computed zero is sent as all ones. */
        uint16_t id = n->ip_id++;
        if (fragmented) {
            s->udp_tx.src = n->addr;
            s->udp_tx.dst = addr;
            s->udp_tx.bytes = bytes;
            s->udp_tx.id = id;
            memcpy(s->udp_tx.mac, mac, 6);
            return udp_fragment(n, s, f);
        }
        ip_header(n, f, mac, n->addr, addr, 17, bytes, id, 0);
        k->tx_cons += SS_RECORD_HEADER + len;
        mark_dirty(s);
        return (long)(ETH + IP + bytes);
    }
    return 0;
}

static long control_frame(struct net *n, uint8_t *f)
{
    uint32_t src, dst;
    size_t len;
    while ((len = stcp_output_reset(n->tcp, f + ETH + IP, n->dev->mtu - IP, &src, &dst))) {
        uint8_t mac[6];
        if (net_lwip_next_hop(n, dst, mac) == 1) {
            ip_header(n, f, mac, src, dst, 6, len, 0, IP_DONT_FRAGMENT);
            return (long)(ETH + IP + len);
        }
        n->stats.unroutable++; /* A reset to an unresolved address is dropped; the peer's next segment asks again. */
    }
    if (n->control_head == n->control_tail)
        return 0;
    uint8_t h[2];
    ss_ring_read(n->control_ring, n->control_size, n->control_head, h, 2);
    len = (size_t)(h[0] | h[1] << 8);
    ss_ring_read(n->control_ring, n->control_size, n->control_head + 2, f, len);
    n->control_head += 2 + len;
    return (long)len;
}

bool net_control_pending(const struct net *n)
{
    return n->control_head != n->control_tail;
}

void net_control_frame(struct net *n, const void *frame, size_t len)
{
    if (len > (size_t)n->dev->mtu + ETH || 2 + len > n->control_size - (n->control_tail - n->control_head)) {
        n->stats.control_dropped++;
        return;
    }
    uint8_t h[2] = {(uint8_t)len, (uint8_t)(len >> 8)};
    ss_ring_write(n->control_ring, n->control_size, n->control_tail, h, 2);
    ss_ring_write(n->control_ring, n->control_size, n->control_tail + 2, frame, len);
    n->control_tail += 2 + len;
    n->stats.from_lwip++;
    flow_activate(&n->control);
}

/* The next frame of flow s into f: its length, 0 when s has nothing to send, -1 when it waits for ARP. */
static long flow_frame(struct net *n, struct net_sock *s, uint8_t *f, uint64_t now)
{
    switch (s->kind) {
    case SK_CONTROL:
        return s == &n->control ? control_frame(n, f) : 0;
    case SK_UDP:
        return udp_frame(n, s, f);
    case SK_TCP: {
        if (!s->c)
            return 0;
        uint32_t src, dst;
        uint8_t mac[6];
        stcp_addresses(s->c, &src, &dst);
        int hop = net_lwip_next_hop(n, dst, mac);
        if (hop <= 0) {
            n->stats.unroutable += hop < 0;
            return -1; /* TCP's own retransmissions bring the flow back; each attempt asks ARP again. */
        }
        size_t len = stcp_output(s->c, f + ETH + IP, n->dev->mtu - IP, now);
        if (!len)
            return 0;
        ip_header(n, f, mac, src, dst, 6, len, 0, IP_DONT_FRAGMENT);
        return (long)(ETH + IP + len);
    }
    default:
        return 0;
    }
}

/* Fill the device while it has room. */
static void output(struct net *n, uint64_t now)
{
    struct net_dev *d = n->dev;
    unsigned room = d->ops->tx_room(d->ctx), sent = 0;
    while (room) {
        int prio = PRIORITIES - 1;
        struct flist *from = NULL;
        for (; prio >= 0 && !from; prio--)
            from = n->fresh[prio].head ? &n->fresh[prio] : n->old[prio].head ? &n->old[prio] : NULL;
        if (!from)
            break;
        prio++;
        struct net_sock *s = from->head;
        if (s->deficit <= 0) {
            fl_remove(from, s);
            s->deficit += (int32_t)n->p.quantum;
            s->list = FL_OLD;
            fl_push(&n->old[prio], s);
            continue;
        }
        uint8_t *f = d->ops->tx_reserve(d->ctx, (size_t)d->mtu + ETH);
        if (!f)
            break;
        long len = flow_frame(n, s, f, now);
        if (len > 0) {
            d->ops->tx_commit(d->ctx, (size_t)len, s->prio);
            n->stats.tx_bytes += (size_t)len;
            s->deficit -= (int32_t)len;
            room--, sent++;
            continue;
        }
        fl_remove(from, s);
        if (len < 0) {
            s->list = FL_PARKED;
            s->flow_next = n->parked;
            n->parked = s;
            n->stats.arp_waits++;
        } else if (from == &n->fresh[prio] && !s->freed_conn) {
            s->list = FL_OLD; /* RFC 8290 4.2: an empty new flow goes to the old list once, so it cannot jump the queue. */
            fl_push(&n->old[prio], s);
        } else {
            s->list = FL_NONE;
        }
    }
    if (sent) {
        n->stats.tx_frames += sent;
        d->ops->tx_flush(d->ctx);
    }
}

/* Input. */

void net_tcp_input(struct net *n, uint32_t src, uint32_t dst, const uint8_t *seg, size_t len)
{
    stcp_input(n->tcp, src, dst, seg, len, n->now);
}

static struct net_sock *udp_find(struct net *n, uint16_t port)
{
    for (struct net_sock *s = n->udp[port % UDP_BUCKETS]; s; s = s->udp_next)
        if (s->lport == port)
            return s;
    return NULL;
}

bool net_udp_input(struct net *n, uint32_t src, uint32_t dst, const uint8_t *d, size_t len)
{
    if (len < UDP || rd16(d + 4) < UDP || rd16(d + 4) > len)
        return false;
    uint16_t sport = rd16(d), dport = rd16(d + 2);
    struct net_sock *s = udp_find(n, dport);
    if (!s || (s->raddr && (s->raddr != src || s->rport != sport)))
        return false; /* lwIP's own clients, or ICMP port unreachable from lwIP. */
    if (s->faulted)
        return true; /* The port stays bound until close. */
    len = rd16(d + 4);
    size_t plen = len - UDP;
    struct ss_kernel *k = &s->k;
    if (SS_RECORD_HEADER + plen > k->rx_size - (k->rx_prod - k->rx_seen)) {
        n->stats.udp_rx_dropped++; /* The application has not made room: dropped, as a full socket buffer does. */
        return true;
    }
    uint8_t h[SS_RECORD_HEADER] = {(uint8_t)plen, (uint8_t)(plen >> 8), (uint8_t)sport, (uint8_t)(sport >> 8),
                                   (uint8_t)src, (uint8_t)(src >> 8), (uint8_t)(src >> 16), (uint8_t)(src >> 24)};
    uint64_t at = k->rx_prod + SS_RECORD_HEADER;
    size_t pos = (size_t)(at % k->rx_size), first = k->rx_size - pos < plen ? k->rx_size - pos : plen;
    uint32_t sum = (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + 17 + (uint32_t)len;
    sum = stcp_csum_add(sum, d, UDP);
    sum = stcp_csum_copy(k->rx + pos, d + UDP, first, sum, false);
    sum = stcp_csum_copy(k->rx, d + UDP + first, plen - first, sum, first & 1);
    if (rd16(d + 6) && stcp_csum_fold(sum) != 0)
        return true; /* RFC 768: a bad checksum is discarded; 0 means none was sent. */
    ss_ring_write(k->rx, k->rx_size, k->rx_prod, h, sizeof h);
    k->rx_prod += SS_RECORD_HEADER + plen;
    mark_dirty(s);
    return true;
}

void net_rx(struct net *n, const uint8_t *f, size_t len, uint64_t now)
{
    n->now = now;
    n->stats.rx_frames++;
    n->stats.rx_bytes += len;
    if (len < ETH)
        return;
    uint16_t type = rd16(f + 12);
    if (type == 0x0800 && len >= ETH + IP) {
        const uint8_t *ip = f + ETH;
        size_t ihl = (ip[0] & 15) * 4u, total = rd16(ip + 2);
        /* The fast path: an unfragmented TCP or UDP packet to this host (design 3.4 step 4). */
        if (ip[0] >> 4 == 4 && ihl >= IP && total >= ihl && total <= len - ETH && !(rd16(ip + 6) & 0x3fff) &&
            n->addr && rd32(ip + 16) == n->addr && stcp_csum_fold(stcp_csum_add(0, ip, ihl)) == 0) {
            if (ip[9] == 6) {
                A733_PROFILE_BEGIN(tcp_in);
                stcp_input(n->tcp, rd32(ip + 12), n->addr, ip + ihl, total - ihl, now);
                A733_PROFILE_END(A733_PROFILE_TCP_INPUT, tcp_in);
                return;
            }
            if (ip[9] == 17 && net_udp_input(n, rd32(ip + 12), n->addr, ip + ihl, total - ihl))
                return;
        }
    }
    if (type != 0x0800 && type != 0x0806)
        return;
    n->stats.to_lwip++;
    net_lwip_input(n, f, len);
    if (type == 0x0806 && n->parked)
        net_arp_changed(n);
}

void net_rx_end(struct net *n, uint64_t now)
{
    n->now = now;
    n->stats.rx_batches++;
}

/* The pass. */

void net_notify(struct net *n, struct net_sock *s)
{
    if (atomic_exchange_explicit(&s->notify_queued, true, memory_order_acq_rel))
        return;
    struct net_sock *head = atomic_load_explicit(&n->notified, memory_order_relaxed);
    do
        atomic_store_explicit(&s->notify_next, head, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&n->notified, &head, s, memory_order_release, memory_order_relaxed));
    if (n->env.wake_task)
        n->env.wake_task(n->env.ctx);
}

/* Apply what the application published on s. */
static void sock_take(struct net_sock *s)
{
    struct ss_kernel *k = &s->k;
    if (s->faulted)
        return;
    if (!ss_kernel_read(k)) {
        sock_fault(s);
        return;
    }
    if (s->kind == SK_UDP) {
        if (k->tx_seen != k->tx_cons)
            flow_activate(s);
        return;
    }
    if (s->kind != SK_TCP || !s->c)
        return;
    size_t take = (size_t)(k->tx_seen - s->tx_committed), room = stcp_writable(s->c);
    if (take > room)
        take = room;
    if (take) {
        stcp_tx_commit(s->c, take);
        s->tx_committed += take;
    }
    if (k->rx_seen != s->rx_given) {
        stcp_rx_consume(s->c, (size_t)(k->rx_seen - s->rx_given));
        s->rx_given = k->rx_seen;
        mark_dirty(s);
    }
    /* Shutdown in SYN_SENT cancels the connect. STCP_EV_CONNECTED polls this socket again.
     * A full close still calls stcp_shutdown directly to cancel a pending connect. */
    if ((k->request_seen & SS_REQ_SHUTDOWN) && !s->shutdown_sent && stcp_state(s->c) != STCP_SYN_SENT) {
        s->shutdown_sent = true;
        stcp_shutdown(s->c);
    }
}

static void sock_publish(struct net_sock *s)
{
    struct ss_kernel *k = &s->k;
    if (s->kind == SK_TCP && s->c) {
        struct stcp_conn *c = s->c;
        k->tx_cons = s->tx_committed - stcp_tx_used(c);
        k->rx_prod = s->rx_given + stcp_readable(c);
        k->rto_us = stcp_rto_us(c);
        enum stcp_state st = stcp_state(c);
        if (st >= STCP_ESTABLISHED || st == STCP_CLOSED)
            k->status |= SS_ST_CONNECTED;
        if (stcp_peer_fin(c))
            k->status |= SS_ST_EOF;
        if (st == STCP_CLOSED && stcp_error(c) != STCP_OK && !(k->status & SS_ST_ERROR))
            k->status |= SS_ST_ERROR | (uint32_t)stcp_error(c) << SS_ST_ERROR_SHIFT;
    } else if (s->kind == SK_TCP && s->freed_conn && !(k->status & (SS_ST_EOF | SS_ST_ERROR))) {
        k->status |= SS_ST_ERROR | (uint32_t)STCP_ERR_ABORTED << SS_ST_ERROR_SHIFT;
    }
#ifdef SUNSTONE_SYSINFO_NET
    os_observe_socket(&s->obs, s->kind == SK_UDP, s->kind == SK_LISTEN, s->lport, s->c, s->net->now);
#endif
    if (ss_kernel_publish(k) && s->net->env.wake_app)
        s->net->env.wake_app(s->net->env.ctx, s);
}

static void accept_queued(struct net *n)
{
    n->accept_waiting = false;
    for (struct net_sock *l = n->listeners; l; l = l->udp_next) {
        struct stcp_conn *c;
        while ((c = stcp_accept_handoff(l->l))) {
            struct net_sock *s = stcp_context(c);
            if (!s && !(s = sock_new(n, SK_TCP, c))) {
                stcp_accept_done(l->l);
                stcp_abort(c);
                stcp_release(c);
                continue;
            }
            s->c = c;
            stcp_set_context(c, s);
            bool active = s->list != FL_NONE;
            flow_remove(s);
            s->prio = l->opts.priority < PRIORITIES ? l->opts.priority : PRIORITIES - 1;
            if (active)
                flow_activate(s);
            uint8_t *tx, *rx;
            size_t txs, rxs;
            stcp_rings(c, &tx, &txs, &rx, &rxs);
            if (!sock_map(s, tx, (uint32_t)txs, rx, (uint32_t)rxs)) {
                stcp_accept_done(l->l);
                stcp_abort(c);
                stcp_release(c);
                continue;
            }
            s->acc_next = NULL;
            if (l->acc_tail)
                l->acc_tail->acc_next = s;
            else
                l->acc_head = s;
            l->acc_tail = s;
            l->k.rx_prod++;
            mark_dirty(l);
        }
    }
}

uint64_t net_pass(struct net *n, uint64_t now)
{
    n->now = now;
    n->stats.passes++;
    for (struct net_sock *s = atomic_exchange_explicit(&n->notified, NULL, memory_order_acquire), *next; s; s = next) {
        next = atomic_load_explicit(&s->notify_next, memory_order_relaxed);
        atomic_store_explicit(&s->notify_queued, false, memory_order_release);
        ss_kernel_awake(&s->k);
        poll_add(s);
    }
    stcp_timers(n->tcp, now);
    uint64_t next = net_lwip_timers(n, now);
    /* Rule 2: each socket woken or still awake is read once in this pass. */
    struct net_sock *polled = n->polled;
    n->polled = NULL;
    A733_PROFILE_BEGIN(taken);
    for (struct net_sock *s = polled; s; s = s->poll_next)
        if (s->kind != SK_CONTROL)
            sock_take(s);
    A733_PROFILE_END(A733_PROFILE_NET_SOCKETS, taken);
    if (n->accept_waiting)
        accept_queued(n);
    if (stcp_resets_pending(n->tcp))
        flow_activate(&n->control);
    A733_PROFILE_BEGIN(out);
    output(n, now);
    A733_PROFILE_END(A733_PROFILE_NET_OUTPUT, out);
    A733_PROFILE_BEGIN(published);
    while (n->dirty) {
        struct net_sock *s = n->dirty;
        n->dirty = s->dirty_next;
        s->dirty = false;
        if (s->kind != SK_CONTROL)
            sock_publish(s);
    }
    A733_PROFILE_END(A733_PROFILE_NET_SOCKETS, published);
    /* Rule 3: each socket read this pass goes to sleep unless the application published meanwhile. */
    for (struct net_sock *s = polled, *nx; s; s = nx) {
        nx = s->poll_next;
        s->polled = false;
        if (s->kind != SK_CONTROL && !s->faulted && !ss_kernel_sleep(&s->k))
            poll_add(s);
    }
    /* A buried socket still on a list for the next pass is freed after that pass. */
    for (struct net_sock **p = &n->graves, *s; (s = *p);) {
        if (s->polled || s->dirty || atomic_load_explicit(&s->notify_queued, memory_order_acquire)) {
            p = &s->grave_next;
            continue;
        }
        *p = s->grave_next;
        sock_free(s);
    }
    uint64_t t = stcp_next_deadline(n->tcp);
    if (t <= now)
        t = stcp_timers(n->tcp, now);
    if (t < next)
        next = t;
    if (n->polled || atomic_load_explicit(&n->notified, memory_order_relaxed))
        next = now; /* Work found during this pass waits for the next one. */
    return next;
}

/* Sockets. */

static uint32_t ring_size(uint32_t asked) { return asked ? asked : DEFAULT_RING; }

static const struct net_sock_opts default_opts; /* What a NULL opts means: every field's default. */

struct net_sock *net_tcp_connect(struct net *n, uint32_t addr, uint16_t port, const struct net_sock_opts *o,
                                 uint64_t now)
{
    o = o ? o : &default_opts;
    if (!n->addr)
        return NULL;
    struct stcp_open so = {.local_addr = n->addr, .remote_addr = addr, .remote_port = port,
                           .tx_size = ring_size(o->tx_size), .rx_size = ring_size(o->rx_size), .mtu = n->dev->mtu,
                           .nodelay = o->nodelay, .keepalive = o->keepalive};
    unsigned tries = 0;
    do {
        if (tries++ == 16384)
            return NULL; /* Every dynamic port already has a connection to this peer. */
        so.local_port = n->next_port;
        n->next_port = n->next_port == 65535 ? 49152 : n->next_port + 1;
    } while (stcp_in_use(n->tcp, &so));
    struct stcp_conn *c = stcp_connect(n->tcp, &so, now);
    if (!c)
        return NULL;
    struct net_sock *s = stcp_context(c);
    if (!s && !(s = sock_new(n, SK_TCP, c))) {
        stcp_abort(c);
        stcp_release(c);
        return NULL;
    }
    s->c = c;
    stcp_set_context(c, s);
    if (s->list != FL_NONE)
        flow_remove(s);
    s->prio = o->priority < PRIORITIES ? o->priority : PRIORITIES - 1;
    flow_activate(s);
    uint8_t *tx, *rx;
    size_t txs, rxs;
    stcp_rings(c, &tx, &txs, &rx, &rxs);
    if (!sock_map(s, tx, (uint32_t)txs, rx, (uint32_t)rxs)) {
        stcp_abort(c);
        stcp_release(c);
        return NULL;
    }
    return s;
}

struct net_sock *net_tcp_listen(struct net *n, uint16_t port, const struct net_sock_opts *o, unsigned backlog)
{
    o = o ? o : &default_opts;
    struct stcp_open so = {.local_port = port, .tx_size = ring_size(o->tx_size), .rx_size = ring_size(o->rx_size),
                           .mtu = n->dev->mtu, .nodelay = o->nodelay, .keepalive = o->keepalive};
    struct net_sock *s = sock_new(n, SK_LISTEN, NULL);
    if (!s)
        return NULL;
    s->l = stcp_listen(n->tcp, &so, backlog);
    s->opts = *o;
    s->lport = port;
    if (!s->l || !sock_map(s, NULL, 0, NULL, 0)) {
        if (s->l)
            stcp_listener_close(s->l);
        sock_free(s);
        return NULL;
    }
    s->udp_next = n->listeners;
    n->listeners = s;
    return s;
}

struct net_sock *net_tcp_accept(struct net_sock *l)
{
    struct net_sock *s = l->acc_head;
    if (!s)
        return NULL;
    l->acc_head = s->acc_next;
    if (!l->acc_head)
        l->acc_tail = NULL;
    stcp_accept_done(l->l);
    s->app = l->app;
    return s;
}

struct net_sock *net_udp_open(struct net *n, uint16_t port, const struct net_sock_opts *o)
{
    o = o ? o : &default_opts;
    struct net_sock *s = sock_new(n, SK_UDP, NULL);
    if (!s)
        return NULL;
    uint32_t tx = ring_size(o->tx_size), rx = ring_size(o->rx_size);
    s->ring_bytes = (size_t)tx + rx;
    s->block = shalloc(n, s->ring_bytes);
    if (!s->block || !(s->pcb = net_lwip_udp_bind(&port)) || !sock_map(s, s->block, tx, s->block + tx, rx)) {
        sock_free(s);
        return NULL;
    }
    s->lport = port;
    s->prio = o->priority < PRIORITIES ? o->priority : PRIORITIES - 1;
    s->udp_next = n->udp[port % UDP_BUCKETS];
    n->udp[port % UDP_BUCKETS] = s;
    return s;
}

void net_udp_connect(struct net_sock *s, uint32_t addr, uint16_t port)
{
    s->raddr = addr;
    s->rport = port;
}

static void close_tcp_socket(struct net_sock *s)
{
    s->app_closed = true;
    if (s->mapped)
        sock_take(s); /* What the application wrote since the last pass goes before the FIN. */
    if (s->c) {
        if (!s->shutdown_sent)
            stcp_shutdown(s->c);
        s->shutdown_sent = true;
        stcp_release(s->c); /* TCP sends the rest and its FIN, then frees the connection (tcp_event buries s). */
    } else {
        bury(s);
    }
}

void net_sock_close(struct net_sock *s)
{
    struct net *n = s->net;
    s->app_closed = true;
    switch (s->kind) {
    case SK_TCP:
        close_tcp_socket(s);
        return;
    case SK_LISTEN:
        for (struct net_sock **p = &n->listeners; *p; p = &(*p)->udp_next)
            if (*p == s) {
                *p = s->udp_next;
                break;
            }
        /* The accept queue contains connected TCP sockets. */
        for (struct net_sock *a; (a = net_tcp_accept(s));)
            close_tcp_socket(a);
        stcp_listener_close(s->l);
        bury(s);
        return;
    case SK_UDP:
        for (struct net_sock **p = &n->udp[s->lport % UDP_BUCKETS]; *p; p = &(*p)->udp_next)
            if (*p == s) {
                *p = s->udp_next;
                break;
            }
        bury(s);
        return;
    default:
        return;
    }
}

struct ss_shared *net_sock_shared(struct net_sock *s, uint8_t **tx, uint8_t **rx)
{
    *tx = s->k.tx;
    *rx = s->k.rx;
    return s->sh;
}

struct stcp_conn *net_sock_tcp(struct net_sock *s) { return s->c; }
uint16_t net_sock_port(const struct net_sock *s) { return s->lport; }
void net_sock_set_app(struct net_sock *s, void *app) { s->app = app; }
void *net_sock_app(const struct net_sock *s) { return s->app; }
