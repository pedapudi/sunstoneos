/* The SunstoneOS TCP: stack, connection table, opening and closing, the rings and the timers (network/tcp/tcp.h). */
#include "tcp_internal.h"

#include <string.h>
#ifdef SUNSTONE_RADIO_PROFILE
#include "a733_radio_profile.h" /* the radio owner's diagnostic profile (include/a733_radio_profile.h) */
#else
#define A733_PROFILE_BEGIN(name) do{}while(0)
#define A733_PROFILE_END(region,name) do{}while(0)
#endif

void stcp_params_default(struct stcp_params *p)
{
    *p = (struct stcp_params){
        .rto_min_us = 200000, .rto_max_us = 60000000, .rto_initial_us = 1000000, .delack_us = 40000,
        .tlp_max_ack_delay_us = 200000, .time_wait_us = 60000000, .syn_timeout_us = 180000000,
        .data_timeout_us = 100000000, .keepalive_idle_us = 7200000000u, .keepalive_interval_us = 75000000,
        .keepalive_probes = 9, .initial_window = 10, .cc = STCP_CC_BBR, .reset_ring = 128,
    };
}

void *stcp_alloc(struct stcp_stack *s, size_t bytes) { return s->env.alloc(s->env.ctx, bytes); }

static void *ring_alloc(struct stcp_stack *s, size_t bytes)
{
    return s->env.ring_alloc ? s->env.ring_alloc(s->env.ctx, bytes) : stcp_alloc(s, bytes);
}

static void ring_free(struct stcp_stack *s, void *p, size_t bytes)
{
    if (!p)
        return;
    if (s->env.ring_release)
        s->env.ring_release(s->env.ctx, p, bytes);
    else
        stcp_free(s, p, bytes);
}

void stcp_free(struct stcp_stack *s, void *p, size_t bytes)
{
    if (p)
        s->env.release(s->env.ctx, p, bytes);
}

/* SipHash-2-4 (Aumasson and Bernstein), keyed by the stack's secret: the keyed function F of RFC 6528's initial
 * sequence numbers, the timestamp offsets and the connection table's hash. */
#define ROTL(x, b) (uint64_t)(((x) << (b)) | ((x) >> (64 - (b))))
#define SIPROUND \
    do { \
        v0 += v1; v1 = ROTL(v1, 13); v1 ^= v0; v0 = ROTL(v0, 32); \
        v2 += v3; v3 = ROTL(v3, 16); v3 ^= v2; \
        v0 += v3; v3 = ROTL(v3, 21); v3 ^= v0; \
        v2 += v1; v1 = ROTL(v1, 17); v1 ^= v2; v2 = ROTL(v2, 32); \
    } while (0)

uint64_t stcp_siphash(const struct stcp_stack *s, const void *data, size_t n)
{
    const uint8_t *in = data;
    uint64_t v0 = 0x736f6d6570736575ull ^ s->sip_k0, v1 = 0x646f72616e646f6dull ^ s->sip_k1;
    uint64_t v2 = 0x6c7967656e657261ull ^ s->sip_k0, v3 = 0x7465646279746573ull ^ s->sip_k1;
    uint64_t b = (uint64_t)n << 56;
    for (; n >= 8; n -= 8, in += 8) {
        uint64_t m = 0;
        for (int i = 0; i < 8; i++)
            m |= (uint64_t)in[i] << (8 * i);
        v3 ^= m;
        SIPROUND;
        SIPROUND;
        v0 ^= m;
    }
    for (size_t i = 0; i < n; i++)
        b |= (uint64_t)in[i] << (8 * i);
    v3 ^= b;
    SIPROUND;
    SIPROUND;
    v0 ^= b;
    v2 ^= 0xff;
    SIPROUND;
    SIPROUND;
    SIPROUND;
    SIPROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

struct stcp_stack *stcp_stack_create(const struct stcp_env *env, const struct stcp_params *params)
{
    struct stcp_stack *s = env->alloc(env->ctx, sizeof *s);
    if (!s)
        return NULL;
    s->env = *env;
    if (params)
        s->p = *params;
    else
        stcp_params_default(&s->p);
    memcpy(&s->sip_k0, env->secret, 8);
    memcpy(&s->sip_k1, env->secret + 8, 8);
    s->table_size = 16;
    s->table = stcp_alloc(s, s->table_size * sizeof *s->table);
    s->reset_cap = s->p.reset_ring ? s->p.reset_ring : 1;
    s->resets = stcp_alloc(s, s->reset_cap * sizeof *s->resets);
    if (!s->table || !s->resets) {
        stcp_free(s, s->table, s->table_size * sizeof *s->table);
        stcp_free(s, s->resets, s->reset_cap * sizeof *s->resets);
        env->release(env->ctx, s, sizeof *s);
        return NULL;
    }
    return s;
}

static void conn_free(struct stcp_conn *c);

void stcp_stack_destroy(struct stcp_stack *s)
{
    while (s->all)
        conn_free(s->all);
    while (s->listeners) {
        struct stcp_listener *l = s->listeners;
        s->listeners = l->next;
        stcp_free(s, l, sizeof *l);
    }
    stcp_free(s, s->table, s->table_size * sizeof *s->table);
    stcp_free(s, s->resets, s->reset_cap * sizeof *s->resets);
    stcp_free(s, s->heap, s->heap_cap * sizeof *s->heap);
    s->env.release(s->env.ctx, s, sizeof *s);
}

void stcp_stack_params(struct stcp_stack *s, struct stcp_params *out) { *out = s->p; }

static uint32_t tuple_hash(const struct stcp_stack *s, uint32_t laddr, uint16_t lport, uint32_t raddr, uint16_t rport)
{
    uint32_t key[3] = {laddr, raddr, (uint32_t)lport << 16 | rport};
    return (uint32_t)stcp_siphash(s, key, sizeof key);
}

static void table_insert(struct stcp_stack *s, struct stcp_conn *c)
{
    if (s->conn_count + 1 > s->table_size) {
        /* Grow at a load of one, so a lookup walks about one entry; memory is the only bound. */
        uint32_t size = s->table_size * 2;
        struct stcp_conn **t = stcp_alloc(s, size * sizeof *t);
        if (t) {
            for (uint32_t i = 0; i < s->table_size; i++)
                for (struct stcp_conn *e = s->table[i], *next; e; e = next) {
                    next = e->hash_next;
                    uint32_t h = tuple_hash(s, e->laddr, e->lport, e->raddr, e->rport) & (size - 1);
                    e->hash_next = t[h];
                    t[h] = e;
                }
            stcp_free(s, s->table, s->table_size * sizeof *s->table);
            s->table = t;
            s->table_size = size;
        }
    }
    uint32_t h = tuple_hash(s, c->laddr, c->lport, c->raddr, c->rport) & (s->table_size - 1);
    c->hash_next = s->table[h];
    s->table[h] = c;
    c->in_table = true;
    s->conn_count++;
}

static void table_remove(struct stcp_stack *s, struct stcp_conn *c)
{
    if (!c->in_table)
        return;
    uint32_t h = tuple_hash(s, c->laddr, c->lport, c->raddr, c->rport) & (s->table_size - 1);
    for (struct stcp_conn **p = &s->table[h]; *p; p = &(*p)->hash_next)
        if (*p == c) {
            *p = c->hash_next;
            break;
        }
    c->in_table = false;
    s->conn_count--;
}

static struct stcp_conn *table_find(struct stcp_stack *s, uint32_t laddr, uint16_t lport, uint32_t raddr,
                                    uint16_t rport)
{
    /* Single-connection fast path derived from s->conn_count: skips SipHash-2-4 (~15 ns on host). */
    if (s->conn_count == 1 && s->all && s->all->in_table) {
        struct stcp_conn *c = s->all;
        return c->laddr == laddr && c->lport == lport && c->raddr == raddr && c->rport == rport ? c : NULL;
    }
    uint32_t h = tuple_hash(s, laddr, lport, raddr, rport) & (s->table_size - 1);
    for (struct stcp_conn *c = s->table[h]; c; c = c->hash_next)
        if (c->laddr == laddr && c->lport == lport && c->raddr == raddr && c->rport == rport)
            return c;
    return NULL;
}

uint32_t stcp_ts_now(const struct stcp_conn *c, uint64_t now)
{
    /* A 1 ms timestamp clock, as Linux's (linux:include/net/tcp.h:1023), offset per connection (RFC 7323 7.1). */
    return (uint32_t)(now / 1000) + c->ts_offset;
}

struct stcp_conn *stcp_conn_new(struct stcp_stack *s, const struct stcp_open *o, uint64_t now)
{
    if (o->tx_size == 0 || o->rx_size == 0)
        return NULL;
    struct stcp_conn *c = stcp_alloc(s, sizeof *c);
    if (!c)
        return NULL;
    c->stack = s;
    c->laddr = o->local_addr;
    c->raddr = o->remote_addr;
    c->lport = o->local_port;
    c->rport = o->remote_port;
    c->nodelay = o->nodelay;
    c->keepalive = o->keepalive;
    c->mtu = o->mtu ? o->mtu : 1500;
    c->tx_size = o->tx_size;
    c->rx_size = o->rx_size;
    /* Scoreboard records for a ring of full-size segments; smaller segments grow the array (seg_room). */
    c->seg_cap = o->tx_size / 1024 + 16;
    /* One received range per 512 bytes of RX ring: every hole between full-size segments fits. A segment that would
     * need a range beyond these is dropped, which RFC 9293 allows for out-of-order data. */
    c->ooo_cap = o->rx_size / 512 + 4;
    c->heap_i = HEAP_NONE;
    c->tx = ring_alloc(s, c->tx_size);
    c->rx = ring_alloc(s, c->rx_size);
    c->segs = stcp_alloc(s, c->seg_cap * sizeof *c->segs);
    c->ooo = stcp_alloc(s, c->ooo_cap * sizeof *c->ooo);
    if (!c->tx || !c->rx || !c->segs || !c->ooo) {
        ring_free(s, c->tx, c->tx_size);
        ring_free(s, c->rx, c->rx_size);
        stcp_free(s, c->segs, c->seg_cap * sizeof *c->segs);
        stcp_free(s, c->ooo, c->ooo_cap * sizeof *c->ooo);
        stcp_free(s, c, sizeof *c);
        return NULL;
    }
    /* RFC 6528: ISN = M + F(localip, localport, remoteip, remoteport, secretkey), M a 4 us clock. */
    uint32_t key[4] = {c->laddr, c->raddr, (uint32_t)c->lport << 16 | c->rport, 0};
    uint64_t f = stcp_siphash(s, key, sizeof key);
    c->iss = (uint32_t)(now / 4) + (uint32_t)f;
    c->ts_offset = (uint32_t)(f >> 32);
    c->snd_una = c->snd_nxt = c->iss;
    c->rack_fack = c->rack_end_seq = c->recovery_point = c->iss;
    c->tx_seq = c->iss + 1;
    /* Window scale: the smallest shift at which the RX ring fits the 16-bit field (RFC 7323 2.2), at most 14. */
    while (c->rcv_wscale < 14 && (c->rx_size >> c->rcv_wscale) > 65535)
        c->rcv_wscale++;
    c->peer_mss = DEFAULT_MSS;
    c->rto_us = s->p.rto_initial_us;
    c->reo_wnd_mult = 1;
    c->cc = s->p.cc;
    c->last_recv_us = now;
    c->list_next = s->all;
    if (s->all)
        s->all->list_prev = c;
    s->all = c;
    return c;
}

static void heap_remove(struct stcp_conn *c);
static void unpend(struct stcp_conn *c);

static void conn_free(struct stcp_conn *c)
{
    struct stcp_stack *s = c->stack;
    stcp_notify(c, STCP_EV_FREE);
    table_remove(s, c);
    heap_remove(c);
    if (c->pending)
        unpend(c);
    if (c->list_prev)
        c->list_prev->list_next = c->list_next;
    else
        s->all = c->list_next;
    if (c->list_next)
        c->list_next->list_prev = c->list_prev;
    ring_free(s, c->tx, c->tx_size);
    ring_free(s, c->rx, c->rx_size);
    stcp_free(s, c->segs, c->seg_cap * sizeof *c->segs);
    stcp_free(s, c->ooo, c->ooo_cap * sizeof *c->ooo);
    stcp_free(s, c, sizeof *c);
}

void stcp_mark_pending(struct stcp_conn *c)
{
    struct stcp_stack *s = c->stack;
    if (c->pending)
        return;
    if (s->env.pending && !s->env.pending(s->env.ctx, c)) {
        /* No socket can drive this handshake. Let the input or connect caller finish cleanup. */
        stcp_close_with(c, STCP_ERR_MEMORY);
        return;
    }
    c->pending = true;
    c->pend_next = NULL;
    c->pend_prev = s->pend_tail;
    if (s->pend_tail)
        s->pend_tail->pend_next = c;
    else
        s->pend_head = c;
    s->pend_tail = c;
}

struct stcp_conn *stcp_pending(struct stcp_stack *s) { return s->pend_head; }

/* Take c off the pending list; stcp_output does this when c has nothing to send. */
static void unpend(struct stcp_conn *c)
{
    struct stcp_stack *s = c->stack;
    if (!c->pending)
        return;
    if (c->pend_prev)
        c->pend_prev->pend_next = c->pend_next;
    else
        s->pend_head = c->pend_next;
    if (c->pend_next)
        c->pend_next->pend_prev = c->pend_prev;
    else
        s->pend_tail = c->pend_prev;
    c->pend_next = c->pend_prev = NULL;
    c->pending = false;
}

/* The deadline heap: a binary min-heap of the connections that have a deadline, keyed by the earliest one. */

static void heap_place(struct stcp_stack *s, uint32_t i, struct stcp_conn *c)
{
    s->heap[i] = c;
    c->heap_i = i;
}

static void heap_up(struct stcp_stack *s, uint32_t i)
{
    struct stcp_conn *c = s->heap[i];
    while (i > 0 && s->heap[(i - 1) / 2]->heap_key > c->heap_key) {
        heap_place(s, i, s->heap[(i - 1) / 2]);
        i = (i - 1) / 2;
    }
    heap_place(s, i, c);
}

static void heap_down(struct stcp_stack *s, uint32_t i)
{
    struct stcp_conn *c = s->heap[i];
    for (;;) {
        uint32_t k = 2 * i + 1;
        if (k >= s->heap_n)
            break;
        if (k + 1 < s->heap_n && s->heap[k + 1]->heap_key < s->heap[k]->heap_key)
            k++;
        if (s->heap[k]->heap_key >= c->heap_key)
            break;
        heap_place(s, i, s->heap[k]);
        i = k;
    }
    heap_place(s, i, c);
}

static void heap_remove(struct stcp_conn *c)
{
    struct stcp_stack *s = c->stack;
    uint32_t i = c->heap_i;
    if (i == HEAP_NONE)
        return;
    c->heap_i = HEAP_NONE;
    struct stcp_conn *last = s->heap[--s->heap_n];
    if (last == c)
        return;
    heap_place(s, i, last);
    heap_up(s, i);
    heap_down(s, last->heap_i);
}

/* Bring c's place in the heap up to date with its deadlines; every entry point that can change them calls this. */
void stcp_deadline_sync(struct stcp_conn *c)
{
    struct stcp_stack *s = c->stack;
    uint64_t key = stcp_deadline(c);
    if (key == UINT64_MAX) {
        heap_remove(c);
        return;
    }
    if (c->heap_i != HEAP_NONE) {
        if (key == c->heap_key)
            return;
        c->heap_key = key;
        heap_up(s, c->heap_i);
        heap_down(s, c->heap_i);
        return;
    }
    if (s->heap_n == s->heap_cap) {
        uint32_t cap = s->heap_cap ? 2 * s->heap_cap : 16;
        struct stcp_conn **h = stcp_alloc(s, cap * sizeof *h);
        if (!h)
            return; /* Without memory the connection's timers wait for its next event. */
        if (s->heap_n)
            memcpy(h, s->heap, s->heap_n * sizeof *h);
        stcp_free(s, s->heap, s->heap_cap * sizeof *h);
        s->heap = h;
        s->heap_cap = cap;
    }
    c->heap_key = key;
    heap_place(s, s->heap_n++, c);
    heap_up(s, c->heap_i);
}

void stcp_notify(struct stcp_conn *c, unsigned events)
{
    if (c->stack->env.event && events)
        c->stack->env.event(c->stack->env.ctx, c, events);
}

void stcp_set_state(struct stcp_conn *c, enum stcp_state state) { c->state = state; }

void stcp_close_with(struct stcp_conn *c, enum stcp_error error)
{
    struct stcp_listener *l = c->listener;
    if (c->state == STCP_CLOSED)
        return;
    /* An active open can end before ARP permits the first SYN. No output
     * or retransmission timer will retire that SYN after cancellation. */
    if (c->state == STCP_SYN_SENT)
        unpend(c);
    bool notified = c->state == STCP_TIME_WAIT; /* Entering TIME-WAIT reported the close. */
    if (c->error == STCP_OK)
        c->error = error;
    c->state = STCP_CLOSED;
    c->rtx_at = c->delack_at = c->keepalive_at = c->pace_at = 0;
    c->rtx_kind = RTX_NONE;
    stcp_deadline_sync(c);
    table_remove(c->stack, c);
    if (l && !c->released) {
        /* Not yet accepted: the listener owned it. A connection already in the accept queue stays there, closed, as
         * POSIX accept still returns it. */
        bool queued = false;
        for (struct stcp_conn *e = l->accept_head; e; e = e->accept_next)
            queued |= e == c;
        if (!queued) {
            l->half_open--;
            c->released = true;
        }
    }
    if (!notified)
        stcp_notify(c, STCP_EV_CLOSED);
}

void stcp_enter_time_wait(struct stcp_conn *c, uint64_t now)
{
    c->state = STCP_TIME_WAIT;
    c->rtx_kind = RTX_TIME_WAIT;
    c->rtx_at = now + c->stack->p.time_wait_us;
    c->keepalive_at = c->pace_at = 0;
    stcp_deadline_sync(c);
    stcp_notify(c, STCP_EV_CLOSED);
}

void stcp_queue_reset(struct stcp_stack *s, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, uint32_t seq,
                      uint32_t ack, bool with_ack)
{
    if (s->reset_count == s->reset_cap) {
        s->resets_dropped++;
        return;
    }
    s->resets[(s->reset_head + s->reset_count++) % s->reset_cap] =
        (struct reset){src, dst, sport, dport, seq, ack, with_ack};
}

bool stcp_in_use(struct stcp_stack *s, const struct stcp_open *o)
{
    return table_find(s, o->local_addr, o->local_port, o->remote_addr, o->remote_port);
}

struct stcp_conn *stcp_connect(struct stcp_stack *s, const struct stcp_open *o, uint64_t now)
{
    if (stcp_in_use(s, o))
        return NULL;
    struct stcp_conn *c = stcp_conn_new(s, o, now);
    if (!c)
        return NULL;
    table_insert(s, c);
    c->state = STCP_SYN_SENT;
    c->syn_needed = true;
    c->rtx_first_us = now;
    stcp_mark_pending(c);
    stcp_deadline_sync(c);
    return c;
}

struct stcp_listener *stcp_listen(struct stcp_stack *s, const struct stcp_open *o, unsigned backlog)
{
    for (struct stcp_listener *l = s->listeners; l; l = l->next)
        if (l->open.local_port == o->local_port && l->open.local_addr == o->local_addr)
            return NULL;
    struct stcp_listener *l = stcp_alloc(s, sizeof *l);
    if (!l)
        return NULL;
    l->stack = s;
    l->open = *o;
    l->backlog = backlog ? backlog : 1;
    l->next = s->listeners;
    s->listeners = l;
    return l;
}

struct stcp_conn *stcp_accept(struct stcp_listener *l)
{
    struct stcp_conn *c = l->accept_head;
    if (!c)
        return NULL;
    l->accept_head = c->accept_next;
    if (!l->accept_head)
        l->accept_tail = NULL;
    l->queued--;
    c->listener = NULL;
    return c;
}

struct stcp_conn *stcp_accept_handoff(struct stcp_listener *l)
{
    struct stcp_conn *c = stcp_accept(l);
    if (c) ++l->handed_off;
    return c;
}

void stcp_accept_done(struct stcp_listener *l)
{
    --l->handed_off;
}

void stcp_listener_close(struct stcp_listener *l)
{
    struct stcp_stack *s = l->stack;
    for (struct stcp_listener **p = &s->listeners; *p; p = &(*p)->next)
        if (*p == l) {
            *p = l->next;
            break;
        }
    /* Connections not yet accepted are reset (POSIX close of a listening socket). */
    for (struct stcp_conn *c = s->all, *next; c; c = next) {
        next = c->list_next;
        if (c->listener == l) {
            c->listener = NULL;
            c->released = true;
            stcp_abort(c);
            if (c->state == STCP_CLOSED && !c->pending)
                conn_free(c);
        }
    }
    stcp_free(s, l, sizeof *l);
}

void stcp_set_cc(struct stcp_conn *c, enum stcp_cc cc)
{
    c->cc = cc;
    /* An accepted connection has finished its handshake: set the new algorithm's state up again. */
    if (c->state >= STCP_ESTABLISHED)
        cc_init(c, c->last_recv_us);
}

void stcp_shutdown(struct stcp_conn *c)
{
    if (c->fin_queued)
        return;
    switch (c->state) {
    case STCP_SYN_SENT:
        stcp_close_with(c, STCP_ERR_ABORTED);
        return;
    case STCP_SYN_RECEIVED:
    case STCP_ESTABLISHED:
    case STCP_CLOSE_WAIT:
        c->fin_queued = true;
        stcp_mark_pending(c);
        return;
    default:
        return;
    }
}

void stcp_abort(struct stcp_conn *c)
{
    switch (c->state) {
    case STCP_SYN_RECEIVED:
    case STCP_ESTABLISHED:
    case STCP_FIN_WAIT_1:
    case STCP_FIN_WAIT_2:
    case STCP_CLOSE_WAIT:
        /* RFC 9293 3.10.5: send a reset; the connection is closed once it is out. */
        c->rst_needed = true;
        c->error = STCP_ERR_ABORTED;
        stcp_mark_pending(c);
        return;
    default:
        stcp_close_with(c, STCP_ERR_ABORTED);
    }
}

void stcp_drop(struct stcp_conn *c, enum stcp_error error)
{
    stcp_close_with(c, error);
    c->rst_needed = false;
    unpend(c);
    if (c->released)
        conn_free(c);
}

void stcp_set_context(struct stcp_conn *c, void *context) { c->context = context; }
void *stcp_context(const struct stcp_conn *c) { return c->context; }

void stcp_rings(const struct stcp_conn *c, uint8_t **tx, size_t *tx_size, uint8_t **rx, size_t *rx_size)
{
    *tx = c->tx;
    *tx_size = c->tx_size;
    *rx = c->rx;
    *rx_size = c->rx_size;
}

size_t stcp_tx_used(const struct stcp_conn *c) { return c->tx_len; }
bool stcp_peer_fin(const struct stcp_conn *c) { return c->fin_in_order; }

bool stcp_resets_pending(const struct stcp_stack *s) { return s->reset_count != 0; }

/* Release and the ACK of our FIN can arrive in either order. If the timer heap cannot grow,
 * discard an orphan now because there may never be another packet to trigger cleanup. */
static void finish_event(struct stcp_conn *c)
{
    if (c->state == STCP_CLOSED && c->released && !c->pending) {
        conn_free(c);
        return;
    }
    stcp_deadline_sync(c);
    if (c->released && c->state == STCP_FIN_WAIT_2 && c->heap_i == HEAP_NONE)
        stcp_drop(c, STCP_ERR_MEMORY);
}

void stcp_release(struct stcp_conn *c)
{
    c->released = true;
    finish_event(c);
}

/* Rings. */

static bool can_send_data(const struct stcp_conn *c)
{
    return !c->fin_queued && (c->state == STCP_SYN_SENT || c->state == STCP_SYN_RECEIVED ||
                              c->state == STCP_ESTABLISHED || c->state == STCP_CLOSE_WAIT);
}

size_t stcp_writable(const struct stcp_conn *c) { return can_send_data(c) ? c->tx_size - c->tx_len : 0; }

size_t stcp_tx_reserve(struct stcp_conn *c, uint8_t **p1, size_t *n1, uint8_t **p2, size_t *n2)
{
    size_t free = stcp_writable(c);
    uint32_t at = (c->tx_idx + c->tx_len) % (c->tx_size ? c->tx_size : 1);
    size_t first = c->tx_size - at < free ? c->tx_size - at : free;
    *p1 = c->tx + at;
    *n1 = first;
    *p2 = c->tx;
    *n2 = free - first;
    return free;
}

void stcp_tx_commit(struct stcp_conn *c, size_t n)
{
    if (n == 0 || n > stcp_writable(c))
        return;
    c->tx_len += (uint32_t)n;
    if (c->state >= STCP_ESTABLISHED)
        stcp_mark_pending(c);
}

size_t stcp_send(struct stcp_conn *c, const void *data, size_t n)
{
    uint8_t *p1, *p2;
    size_t n1, n2;
    size_t free = stcp_tx_reserve(c, &p1, &n1, &p2, &n2);
    if (n > free)
        n = free;
    size_t a = n < n1 ? n : n1;
    memcpy(p1, data, a);
    memcpy(p2, (const uint8_t *)data + a, n - a);
    stcp_tx_commit(c, n);
    return n;
}

size_t stcp_readable(const struct stcp_conn *c)
{
    uint32_t end = c->fin_in_order ? c->rcv_fin_seq : c->rcv_nxt;
    return end - c->rx_seq;
}

bool stcp_rx_eof(const struct stcp_conn *c)
{
    return (c->fin_in_order && c->rx_seq == c->rcv_fin_seq) || (c->state == STCP_CLOSED && c->error != STCP_OK);
}

size_t stcp_rx_peek(struct stcp_conn *c, const uint8_t **p1, size_t *n1, const uint8_t **p2, size_t *n2)
{
    size_t avail = stcp_readable(c);
    size_t first = c->rx_size - c->rx_idx < avail ? c->rx_size - c->rx_idx : avail;
    *p1 = c->rx + c->rx_idx;
    *n1 = first;
    *p2 = c->rx;
    *n2 = avail - first;
    return avail;
}

void stcp_rx_consume(struct stcp_conn *c, size_t n)
{
    size_t avail = stcp_readable(c);
    if (n > avail)
        n = avail;
    if (n == 0)
        return;
    c->rx_seq += (uint32_t)n;
    c->rx_idx = (uint32_t)((c->rx_idx + n) % c->rx_size);
    if (c->state == STCP_CLOSED || c->state == STCP_TIME_WAIT || c->state == STCP_SYN_SENT)
        return;
    /* A window update goes at once only when the window advertised has fallen to half the ring or less and would at
     * least double, as Linux decides after a read (linux:net/ipv4/tcp.c:1596-1611); otherwise the next ACK carries
     * the larger window. The edge still moves only by the receiver's SWS threshold (stcp_window_to_advertise). */
    uint32_t current = SEQ_GT(c->rcv_adv, c->rcv_nxt) ? c->rcv_adv - c->rcv_nxt : 0;
    if (2 * (uint64_t)current <= c->rx_size && stcp_window_to_advertise(c) >= 2 * (uint64_t)current &&
        stcp_window_to_advertise(c) > current) {
        c->ack_now = true;
        stcp_mark_pending(c);
    }
}

size_t stcp_recv(struct stcp_conn *c, void *data, size_t n)
{
    const uint8_t *p1, *p2;
    size_t n1, n2;
    size_t avail = stcp_rx_peek(c, &p1, &n1, &p2, &n2);
    if (n > avail)
        n = avail;
    size_t a = n < n1 ? n : n1;
    memcpy(data, p1, a);
    memcpy((uint8_t *)data + a, p2, n - a);
    stcp_rx_consume(c, n);
    return n;
}

/* Timers. */

uint64_t stcp_deadline(const struct stcp_conn *c)
{
    uint64_t d = UINT64_MAX;
    if (c->rtx_at && c->rtx_at < d)
        d = c->rtx_at;
    if (c->delack_at && c->delack_at < d)
        d = c->delack_at;
    if (c->keepalive_at && c->keepalive_at < d && (c->state != STCP_FIN_WAIT_2 || c->released))
        d = c->keepalive_at;
    if (c->pace_at && c->pace_at < d)
        d = c->pace_at;
    return d;
}

static void keepalive_timer(struct stcp_conn *c, uint64_t now)
{
    const struct stcp_params *p = &c->stack->p;
    if (c->state == STCP_FIN_WAIT_2) {
        if (c->released) {
            unpend(c);
            stcp_close_with(c, STCP_ERR_TIMEOUT);
        }
        return;
    }
    c->keepalive_at = 0;
    if (!c->keepalive || (c->state != STCP_ESTABLISHED && c->state != STCP_CLOSE_WAIT))
        return;
    uint64_t idle_end = c->last_recv_us + p->keepalive_idle_us + (uint64_t)c->keepalive_sent * p->keepalive_interval_us;
    if (now < idle_end) {
        c->keepalive_at = idle_end;
        return;
    }
    if (c->keepalive_sent >= p->keepalive_probes) {
        stcp_close_with(c, STCP_ERR_TIMEOUT);
        return;
    }
    /* RFC 9293 3.8.4: a probe with SEG.SEQ = SND.NXT - 1 and no data, which the peer answers with an ACK. */
    c->keepalive_sent++;
    c->probe_needed = true;
    c->keepalive_at = now + p->keepalive_interval_us;
    stcp_mark_pending(c);
}

static void conn_timers(struct stcp_conn *c, uint64_t now)
{
    /* The pacing deadline: a quantum may depart, so the connection has something to send again. */
    if (c->pace_at && now >= c->pace_at) {
        c->pace_at = 0;
        stcp_mark_pending(c);
    }
    if (c->delack_at && now >= c->delack_at) {
        c->delack_at = 0;
        if (c->ack_delayed) {
            c->ack_now = true;
            stcp_mark_pending(c);
        }
    }
    if (c->keepalive_at && now >= c->keepalive_at)
        keepalive_timer(c, now);
    if (c->rtx_at && now >= c->rtx_at) {
        if (c->rtx_kind == RTX_TIME_WAIT) {
            c->rtx_at = 0;
            c->rtx_kind = RTX_NONE;
            stcp_close_with(c, STCP_OK);
        } else {
            loss_timer(c, now);
        }
    }
}

uint64_t stcp_timers(struct stcp_stack *s, uint64_t now)
{
    /* Take every expired connection off the heap first, so a timer that re-arms at or before now runs once per call. */
    struct stcp_conn *expired = NULL;
    while (s->heap_n && s->heap[0]->heap_key <= now) {
        struct stcp_conn *c = s->heap[0];
        heap_remove(c);
        c->expired_next = expired;
        expired = c;
    }
    while (expired) {
        struct stcp_conn *c = expired;
        expired = c->expired_next;
        conn_timers(c, now);
        finish_event(c);
    }
    return s->heap_n ? s->heap[0]->heap_key : UINT64_MAX;
}

uint64_t stcp_next_deadline(const struct stcp_stack *s)
{
    return s->heap_n ? s->heap[0]->heap_key : UINT64_MAX;
}

/* Input demultiplexing (RFC 9293 3.10.7). */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static struct stcp_listener *find_listener(struct stcp_stack *s, uint32_t addr, uint16_t port)
{
    struct stcp_listener *any = NULL;
    for (struct stcp_listener *l = s->listeners; l; l = l->next)
        if (l->open.local_port == port) {
            if (l->open.local_addr == addr)
                return l;
            if (l->open.local_addr == 0)
                any = l;
        }
    return any;
}

/* RFC 9293 3.10.7.1: a segment to a closed port is answered with a reset, unless it is one. */
static void reset_for(struct stcp_stack *s, uint32_t src, uint32_t dst, const uint8_t *seg, size_t len)
{
    uint8_t flags = seg[13];
    if (flags & TH_RST)
        return;
    uint32_t seq = rd32(seg + 4), ack = rd32(seg + 8);
    uint32_t seglen = (uint32_t)(len - (seg[12] >> 4) * 4u) + !!(flags & TH_SYN) + !!(flags & TH_FIN);
    if (flags & TH_ACK)
        stcp_queue_reset(s, dst, src, rd16(seg + 2), rd16(seg), ack, 0, false);
    else
        stcp_queue_reset(s, dst, src, rd16(seg + 2), rd16(seg), 0, seq + seglen, true);
}

void stcp_input(struct stcp_stack *s, uint32_t src, uint32_t dst, const uint8_t *seg, size_t len, uint64_t now)
{
    if (len < TCP_HEADER)
        return;
    uint32_t hl = (seg[12] >> 4) * 4u;
    if (hl < TCP_HEADER || hl > len)
        return;
    uint16_t sport = rd16(seg), dport = rd16(seg + 2);
    struct stcp_conn *c = table_find(s, dst, dport, src, sport);
    if (c) {
        uint8_t flags = seg[13];
        uint32_t datalen = (uint32_t)(len - hl);
        bool copied = false;
        /* Single-pass RX fast path: on an established in-order data segment that fits
         * inside free ring space strictly before any OOO block, verify the checksum
         * while copying directly into the unexposed tail of c->rx. A bad checksum
         * returns immediately without advancing rcv_nxt or modifying connection state. */
        if (c->state == STCP_ESTABLISHED && datalen > 0 && !(flags & (TH_SYN | TH_RST))) {
            uint32_t seq = rd32(seg + 4);
            uint32_t rcv_space = (uint32_t)((c->rx_seq + c->rx_size) - c->rcv_nxt);
            if (seq == c->rcv_nxt && datalen <= rcv_space && SEQ_LEQ(seq + datalen, c->rcv_adv) &&
                (c->ooo_count == 0 || SEQ_LEQ(seq + datalen, c->ooo[0].start))) {
                A733_PROFILE_BEGIN(copy);
                uint32_t sum = stcp_pseudo_sum(src, dst, len);
                sum = stcp_csum_add(sum, seg, hl);
                uint32_t at = (uint32_t)(((uint64_t)c->rx_idx + (seq - c->rx_seq)) % c->rx_size);
                uint32_t first = c->rx_size - at < datalen ? c->rx_size - at : datalen;
                sum = stcp_csum_copy(c->rx + at, seg + hl, first, sum, false);
                if (datalen > first)
                    sum = stcp_csum_copy(c->rx, seg + hl + first, datalen - first, sum, first & 1);
                A733_PROFILE_END(A733_PROFILE_TCP_COPY, copy);
                if (stcp_csum_fold(sum) != 0)
                    return;
                copied = true;
            }
        }
        /* RFC 9293 3.1 (MUST-2, MUST-3): verify the checksum. */
        if (!copied && stcp_checksum(src, dst, seg, len) != 0)
            return;
        stcp_conn_input(c, seg, len, now, copied);
        finish_event(c);
        return;
    }
    if (stcp_checksum(src, dst, seg, len) != 0)
        return;
    uint8_t flags = seg[13];
    struct stcp_listener *l = find_listener(s, dst, dport);
    /* RFC 9293 3.10.7.2 (LISTEN): a RST is ignored, an ACK is reset, and a SYN opens a connection. */
    if (!l || (flags & (TH_RST | TH_ACK | TH_SYN)) != TH_SYN) {
        if (!(l && (flags & TH_RST)))
            reset_for(s, src, dst, seg, len);
        return;
    }
    if (l->queued + l->half_open + l->handed_off >= l->backlog)
        return; /* The peer retransmits its SYN, as with a full Linux backlog. */
    struct stcp_open o = l->open;
    o.local_addr = dst;
    o.remote_addr = src;
    o.remote_port = sport;
    c = stcp_conn_new(s, &o, now);
    if (!c)
        return;
    c->listener = l;
    l->half_open++;
    table_insert(s, c);
    c->state = STCP_LISTEN;
    stcp_conn_input(c, seg, len, now, false);
    finish_event(c);
}

void stcp_listener_queue(struct stcp_conn *c);
void stcp_listener_queue(struct stcp_conn *c)
{
    struct stcp_listener *l = c->listener;
    if (!l)
        return;
    l->half_open--;
    l->queued++;
    c->accept_next = NULL;
    if (l->accept_tail)
        l->accept_tail->accept_next = c;
    else
        l->accept_head = c;
    l->accept_tail = c;
    stcp_notify(c, STCP_EV_ACCEPT);
}

/* Output entry points shared with tcp_out.c. */
size_t stcp_conn_output(struct stcp_conn *c, uint8_t *buf, size_t room, uint64_t now);

size_t stcp_output(struct stcp_conn *c, uint8_t *buf, size_t room, uint64_t now)
{
    size_t n = stcp_conn_output(c, buf, room, now);
    if (n == 0) {
        unpend(c);
        if (c->state == STCP_CLOSED && c->released) {
            conn_free(c);
            return 0;
        }
    }
    stcp_deadline_sync(c);
    return n;
}

size_t stcp_output_reset(struct stcp_stack *s, uint8_t *buf, size_t room, uint32_t *src, uint32_t *dst)
{
    if (s->reset_count == 0 || room < TCP_HEADER)
        return 0;
    struct reset r = s->resets[s->reset_head];
    s->reset_head = (s->reset_head + 1) % s->reset_cap;
    s->reset_count--;
    memset(buf, 0, TCP_HEADER);
    buf[0] = (uint8_t)(r.sport >> 8), buf[1] = (uint8_t)r.sport;
    buf[2] = (uint8_t)(r.dport >> 8), buf[3] = (uint8_t)r.dport;
    for (int i = 0; i < 4; i++) {
        buf[4 + i] = (uint8_t)(r.seq >> (24 - 8 * i));
        buf[8 + i] = (uint8_t)(r.ack >> (24 - 8 * i));
    }
    buf[12] = 5 << 4;
    buf[13] = TH_RST | (r.with_ack ? TH_ACK : 0);
    uint16_t sum = stcp_csum_fold(stcp_csum_add(0, buf, TCP_HEADER) + (r.src >> 16) + (r.src & 0xffff) +
                                  (r.dst >> 16) + (r.dst & 0xffff) + 6 + TCP_HEADER);
    buf[16] = (uint8_t)(sum >> 8);
    buf[17] = (uint8_t)sum;
    *src = r.src;
    *dst = r.dst;
    return TCP_HEADER;
}

void stcp_addresses(const struct stcp_conn *c, uint32_t *local, uint32_t *remote)
{
    *local = c->laddr;
    *remote = c->raddr;
}

void stcp_peer(const struct stcp_conn *c, uint32_t *address, uint16_t *port, uint16_t *local_port)
{
    *address = c->raddr;
    *port = c->rport;
    *local_port = c->lport;
}

enum stcp_state stcp_state(const struct stcp_conn *c) { return c->state; }
enum stcp_error stcp_error(const struct stcp_conn *c) { return c->error; }

uint32_t stcp_rto_us(const struct stcp_conn *c) { return c->rto_us; }

void stcp_info(const struct stcp_conn *c, struct stcp_info *o)
{
    *o = c->stats;
    o->state = c->state;
    o->mss = c->smss;
    o->cwnd = c->cwnd;
    o->ssthresh = c->ssthresh;
    o->srtt_us = c->srtt_us;
    o->rttvar_us = c->rttvar_us;
    o->rto_us = c->rto_us;
    o->min_rtt_us = c->min_rtt_us;
    o->snd_wnd = c->snd_wnd;
    o->rcv_wnd = c->rcv_adv - c->rcv_nxt;
    o->in_flight = loss_pipe(c);
    o->snd_wscale = c->snd_wscale;
    o->rcv_wscale = c->rcv_wscale;
    o->sack = c->sack_ok;
    o->timestamps = c->ts_ok;
    o->reordering_seen = c->rack_reordering_seen;
    o->reo_wnd_mult = c->reo_wnd_mult;
    o->bytes_delivered = c->delivered;
    o->bytes_lost = c->lost_total;
    o->delivery_rate = c->delivery_rate;
    o->app_limited = c->app_limited != 0;
    o->pacing_rate = c->pace_rate;
    bbr_info(c, o);
}
