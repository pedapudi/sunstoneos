/* SPDX-License-Identifier: Apache-2.0 */
/* The application's TCP and UDP calls (include/sunstone_tcp.h, include/sunstone_udp.h). The network task opens, accepts,
 * connects and closes sockets on request (include/sunstone_net.h struct sunstone_net_call); the bytes move through the
 * rings here, in the caller. */
#include "sunstone_tcp.h"
#include "sunstone_udp.h"
#include "sunstone_mdns.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_net.h"
#include "sockring.h"
#include "sunstone_deadline.h"
#include "os.h"
#include "application.h"
#include "sunstone_board_name.h"
#include "storage.h"
#include "identity.h"
#include "net.h"
#include <string.h>

struct ss_tcp {
    struct sunstone_net_call call;  /* a listener's LISTEN, then one ACCEPT after another; a connection's CONNECT, if it made one, and CLOSE */
    struct ss_sock ring;
    struct net_sock *sock;          /* NULL until LISTEN or CONNECT is done */
    struct ss_tcp *next;            /* a listener's next connection, allocated before the network is asked for it */
    int posted;
    unsigned waits;                 /* SS_WAIT_*: what the last calls found none of */
};

static void kernel_call(void *ctx) { sunstone_net_call_notify(ctx); }

static int post(struct ss_tcp *t, enum sunstone_net_call_op op)
{
    t->call.op = op;
    t->call.task = xTaskGetCurrentTaskHandle();
    t->call.sock = t->sock;
    t->call.result = 0;
    return t->posted = sunstone_net_call_post(&t->call);
}

static int pending(const struct ss_tcp *t)
{
    return t->posted && atomic_load_explicit(&t->call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE;
}

static void attach(struct ss_tcp *t, const struct sunstone_net_call *c)
{
    t->sock = c->sock;
    ss_sock_attach(&t->ring, c->shared, c->tx, c->rx, kernel_call, c->sock);
}

struct ss_tcp *ss_tcp_listen(uint16_t port, unsigned backlog, uint32_t buffer_bytes)
{
    if (!port || !backlog || !buffer_bytes) return NULL;
    struct ss_tcp *t = pvPortMalloc(sizeof(*t));
    if (!t) return NULL;
    *t = (struct ss_tcp){.call = {.port = port, .backlog = backlog, .ring_bytes = buffer_bytes}};
    if (post(t, SUNSTONE_NET_CALL_LISTEN)) return t;
    vPortFree(t);
    return NULL;
}

int ss_tcp_accept(struct ss_tcp *listener, struct ss_tcp **connection)
{
    struct ss_tcp *t = listener;
    if (pending(t)) return 0;
    if (t->posted) {
        t->posted = 0;
        if (t->call.op == SUNSTONE_NET_CALL_LISTEN) {
            if (t->call.result == 1) attach(t, &t->call);
        } else {
            /* One connection of the count below, also when the loss of the network took it away before this call. */
            ss_sock_rx_consume(&t->ring, 1);
            if (t->call.result == 1) {
                *connection = t->next;
                t->next = NULL;
                attach(*connection, &t->call);
                return 1;
            }
        }
    }
    /* The listener's RX index counts the connections queued. */
    if (!t->sock) return -1;
    if (ss_sock_wait_prepare(&t->ring, SS_WAIT_RX)) return 0;
    if (ss_sock_status(&t->ring) & SS_ST_ERROR) return -1;
    if (!t->next) {
        t->next = pvPortMalloc(sizeof(*t->next));
        if (!t->next) return -1;
        *t->next = (struct ss_tcp){0};
    }
    return post(t, SUNSTONE_NET_CALL_ACCEPT) ? 0 : -1;
}

struct ss_tcp *ss_tcp_connect(uint32_t address, uint16_t port, uint32_t buffer_bytes)
{
    if (!address || !port || !buffer_bytes) return NULL;
    struct ss_tcp *t = pvPortMalloc(sizeof(*t));
    if (!t) return NULL;
    *t = (struct ss_tcp){.call = {.address = address, .port = port, .ring_bytes = buffer_bytes}};
    if (post(t, SUNSTONE_NET_CALL_CONNECT)) return t;
    vPortFree(t);
    return NULL;
}

struct lookup {
    struct sunstone_net_query query;    /* first: lookup_released gets its address */
    struct sunstone_net_call call;
    atomic_uint released;
};

/* A wait of this file inside an application's call ends by the network task's completion of a call, which wakes the
 * calling task's OS wait (os_application_wake_task: index 2, docs in include/sunstone_notify.h) and never takes the
 * application's own notification, index 0. The network task serves a posted call at its next pass and owes the
 * supervisor a report within its window, so the wait is certified for one window at a time (a stalled network task
 * is the supervisor's to find: it stops renewing the watchdog). */
static uint64_t pass_end(uint64_t not_before)
{
    const uint64_t now = sunstone_deadline_now_us();
    return (not_before > now ? not_before : now) + os_task_rows[OS_TASK_NETWORK].window_us;
}

/* The network task's last use of the query, after it has completed the call. The lookup ends with the store. */
static void lookup_released(struct sunstone_net_query *q)
{
    struct lookup *l = (struct lookup *)q;
    const TaskHandle_t task = l->call.task;
    atomic_store_explicit(&l->released, 1, memory_order_release);
    os_application_wake_task(task);
}
static int lookup_done(void *context)
{
    return atomic_load_explicit(&((struct lookup *)context)->released, memory_order_acquire);
}

uint32_t ss_net_lookup(const char *name, uint64_t timeout_us)
{
    const size_t length = strnlen(name, SUNSTONE_NET_NAME_BYTES);
    const uint64_t now = sunstone_deadline_now_us();
    if (!length || length == SUNSTONE_NET_NAME_BYTES || timeout_us > UINT64_MAX - now) return 0;
    struct lookup l = {.query = {.name = name, .deadline = now + timeout_us,
                                 .release_owner = lookup_released},
                       .call = {.op = SUNSTONE_NET_CALL_LOOKUP, .task = xTaskGetCurrentTaskHandle(), .query = &l.query}};
    if (!sunstone_net_call_post(&l.call)) return 0;
    /* The network task ends the lookup at its deadline at the latest. */
    const int lent = sunstone_net_call_lend();  /* while the radio owner serves it */
    while (!lookup_done(&l)) (void)os_application_wait_ready(pass_end(l.query.deadline), lookup_done, &l);
    sunstone_net_call_lend_end(lent);
    return l.call.result ? l.query.address : 0;
}

/* A connection's socket: 1 it has one, 0 the network task has still to open it, -1 it could not. */
static int opened(struct ss_tcp *t)
{
    if (pending(t)) return 0;
    if (t->posted) {
        t->posted = 0;
        if (t->call.result == 1) attach(t, &t->call);
    }
    return t->sock ? 1 : -1;
}

static int connection_open(struct ss_tcp *t)
{
    if (t->call.op == SUNSTONE_NET_CALL_LISTEN || t->call.op == SUNSTONE_NET_CALL_ACCEPT) return -1;
    const int open = opened(t);
    if (open != 1) return open;
    return ss_sock_status(&t->ring) & SS_ST_ERROR ? -1 : 1;
}

int ss_tcp_peer(struct ss_tcp *t, uint32_t *address, uint16_t *port, uint16_t *local_port)
{
    const int open = connection_open(t);
    if (open != 1) return open;
    const struct ss_shared *sh = t->ring.sh;
    if (address) *address = sh->peer_address;
    if (port) *port = sh->peer_port;
    if (local_port) *local_port = sh->local_port;
    return 1;
}

/* what is arranged to notify this task: 1. Otherwise something is ready already, perhaps not what this call needs. */
static int sleeps(struct ss_tcp *t, unsigned what)
{
    t->waits |= what;
    if (ss_sock_wait_prepare(&t->ring, t->waits)) return 1;
    (void)xTaskNotifyGive(xTaskGetCurrentTaskHandle());
    return 0;
}

long ss_tcp_receive(struct ss_tcp *t, void *data, size_t bytes)
{
    const int open = opened(t);
    if (open != 1) return open;
    if (!bytes) return -1;
    t->waits &= ~SS_WAIT_RX;
    for (unsigned pass = 0; pass < 2; ++pass) {
        /* Read before the bytes: the end is the end only once none follow it. */
        const uint32_t status = ss_sock_status(&t->ring);
        const size_t n = ss_sock_recv(&t->ring, data, bytes);
        if (n) return (long)n;
        if (status & SS_ST_ERROR) return -1;
        if (status & SS_ST_EOF) return SS_TCP_EOF;
        if (!pass && sleeps(t, SS_WAIT_RX)) return 0;
    }
    return 0;
}

long ss_tcp_send(struct ss_tcp *t, const void *data, size_t bytes)
{
    const int open = opened(t);
    if (open != 1) return open;
    if (!bytes || (atomic_load_explicit(&t->ring.sh->app_request, memory_order_relaxed) & SS_REQ_SHUTDOWN)) return -1;
    t->waits &= ~SS_WAIT_TX;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (ss_sock_status(&t->ring) & SS_ST_ERROR) return -1;
        const size_t n = ss_sock_send(&t->ring, data, bytes);
        if (n) return (long)n;
        if (!pass && sleeps(t, SS_WAIT_TX)) return 0;
    }
    return 0;
}

int ss_tcp_shutdown_write(struct ss_tcp *t)
{
    const int open = connection_open(t);
    if (open != 1) return open;
    t->waits &= ~SS_WAIT_TX;
    ss_sock_shutdown(&t->ring);
    return 1;
}

static int served_call(void *context) { return !pending(context); }
static void served(const struct ss_tcp *t)
{
    const int lent = sunstone_net_call_lend();  /* while the radio owner serves it */
    while (pending(t)) (void)os_application_wait_ready(pass_end(0), served_call, (void *)t);
    sunstone_net_call_lend_end(lent);
}
static void end(struct ss_tcp *t)
{
    ss_sock_shutdown(&t->ring);
    (void)post(t, SUNSTONE_NET_CALL_CLOSE); /* refused: the radio has ended, and its sockets with it */
    served(t);
}

void ss_tcp_close(struct ss_tcp *t)
{
    if (pending(t)) sunstone_net_call_cancel(&t->call);
    served(t);
    if (t->posted && t->call.op == SUNSTONE_NET_CALL_ACCEPT) {
        /* A listener whose accept was on its way: the connection it took ends too. */
        t->posted = 0;
        if (t->call.result == 1) {
            attach(t->next, &t->call);
            end(t->next);
        }
    }
    if (opened(t) == 1) end(t);
    vPortFree(t->next);
    vPortFree(t);
}

/* A UDP socket is opened, waited for and closed as a connection is; its rings hold datagrams. */
struct ss_udp {
    struct ss_tcp t;
    uint16_t tx_wait_bytes;
};

_Static_assert(SS_UDP_MAX_PAYLOAD_BYTES == SS_IPV4_UDP_MAX_BYTES &&
               SS_UDP_MAX_PAYLOAD_BYTES + SS_RECORD_HEADER <= UINT16_MAX, "UDP payload and ring record limits");

static unsigned udp_wait(struct ss_udp *u)
{
    return ss_sock_wait_datagram(&u->t.ring, u->t.waits & SS_WAIT_RX, u->tx_wait_bytes);
}

struct ss_udp *ss_udp_open(uint32_t buffer_bytes) { return ss_udp_open_on(0, buffer_bytes); }

struct ss_udp *ss_udp_open_on(uint16_t port, uint32_t buffer_bytes)
{
    if (!buffer_bytes) return NULL;
    struct ss_udp *u = pvPortMalloc(sizeof(*u));
    if (!u) return NULL;
    *u = (struct ss_udp){.t = {.call = {.port = port, .ring_bytes = buffer_bytes}}};
    if (post(&u->t, SUNSTONE_NET_CALL_UDP)) return u;
    vPortFree(u);
    return NULL;
}

int ss_udp_local_port(struct ss_udp *u)
{
    struct ss_tcp *t = &u->t;
    const int open = opened(t);
    if (open != 1) return open;
    return ss_sock_status(&t->ring) & SS_ST_ERROR ? -1 : t->call.handle;
}

int ss_udp_send(struct ss_udp *u, uint32_t address, uint16_t port, const void *data, size_t bytes)
{
    if (!bytes || bytes > SS_UDP_MAX_PAYLOAD_BYTES) return -1;
    struct ss_tcp *t = &u->t;
    const int open = opened(t);
    if (open != 1) return open;
    const size_t record = bytes + SS_RECORD_HEADER;
    if (record > t->ring.tx_size) return -1;
    int result = -1;
    while (!(ss_sock_status(&t->ring) & SS_ST_ERROR)) {
        if (ss_sock_sendto(&t->ring, address, port, data, bytes)) {
            result = 1;
            break;
        }
        u->tx_wait_bytes = (uint16_t)record;
        if (!(udp_wait(u) & SS_WAIT_TX)) return 0;
    }
    if (u->tx_wait_bytes) {
        u->tx_wait_bytes = 0;
        (void)udp_wait(u);
    }
    return result;
}

long ss_udp_receive(struct ss_udp *u, void *data, size_t bytes, uint32_t *address, uint16_t *port)
{
    struct ss_tcp *t = &u->t;
    const int open = opened(t);
    if (open != 1) return open;
    long n;
    for (;;) {
        const uint32_t status = ss_sock_status(&t->ring);
        n = ss_sock_recvfrom(&t->ring, data, bytes, address, port);
        if (n == 0) continue;
        if (n > 0 || (status & SS_ST_ERROR)) break;
        t->waits |= SS_WAIT_RX;
        if (!(udp_wait(u) & SS_WAIT_RX)) return 0;
    }
    if (t->waits & SS_WAIT_RX) {
        t->waits &= ~SS_WAIT_RX;
        (void)udp_wait(u);
    }
    return n;
}

void ss_udp_close(struct ss_udp *u) { ss_tcp_close(&u->t); }

/* An advertised service: the call that publishes it, then the one that withdraws it, with the memory they carry. */
struct ss_mdns {
    struct sunstone_net_call call;
    char name[SS_MDNS_NAME_MAX + 1], type[NET_MDNS_TYPE_MAX + sizeof "._tcp"];
    uint8_t txt[NET_MDNS_TXT_MAX];
    int posted;
};
_Static_assert(SS_MDNS_NAME_MAX == NET_SSH_NAME_MAX && SS_MDNS_TXT_MAX == NET_MDNS_TXT_MAX &&
               SS_MDNS_TYPE_MAX + 1 == NET_MDNS_TYPE_MAX, "the application's limits are the responder's");

int ss_mdns_name(char name[SS_MDNS_NAME_MAX + 1])
{
    uint8_t line[SS_BOARD_NAME_READ_BYTES];
    const size_t bytes = os_storage_board_name(line);
    const struct board_radio_chip_id *id = board_radio_chip_id();
    return os_board_name_choose(name, line, bytes, id ? id->words : NULL);
}

static int mdns_pending(const struct ss_mdns *m)
{
    return m->posted && atomic_load_explicit(&m->call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE;
}
static int mdns_served(void *context) { return !mdns_pending(context); }

struct ss_mdns *ss_mdns_advertise(const char *type, uint16_t port, const char *const *txt, unsigned txt_count)
{
    enum { TYPE_BYTES = NET_MDNS_TYPE_MAX + sizeof "._tcp" };   /* "_name._tcp" and its NUL */
    const size_t type_bytes = type ? strnlen(type, TYPE_BYTES) : 0;
    size_t bytes = 0;
    if (type ? (!port || !type_bytes || type_bytes >= TYPE_BYTES) : (port || txt_count)) return NULL;
    if (txt_count && !txt) return NULL;
    for (unsigned i = 0; i < txt_count; ++i) {
        const size_t n = txt[i] ? strnlen(txt[i], 256) : 256;
        if (n > 255 || bytes + 1 + n > SS_MDNS_TXT_MAX) return NULL;
        bytes += 1 + n;
    }
    struct ss_mdns *m = pvPortMalloc(sizeof(*m));
    if (!m) return NULL;
    *m = (struct ss_mdns){0};
    if (!ss_mdns_name(m->name)) { vPortFree(m); return NULL; }
    if (type) memcpy(m->type, type, type_bytes);
    for (unsigned i = 0, at = 0; i < txt_count; ++i) {
        const size_t n = strlen(txt[i]);
        m->txt[at++] = (uint8_t)n;
        memcpy(m->txt + at, txt[i], n);
        at += (unsigned)n;
    }
    m->call = (struct sunstone_net_call){.op = SUNSTONE_NET_CALL_MDNS_PUBLISH, .task = xTaskGetCurrentTaskHandle(),
        .name = m->name, .type = type ? m->type : NULL, .port = port, .txt = m->txt, .txt_bytes = bytes, .handle = -1};
    if (sunstone_net_call_post(&m->call)) { m->posted = 1; return m; }
    vPortFree(m);
    return NULL;
}

int ss_mdns_status(const struct ss_mdns *m)
{
    if (mdns_pending(m)) return 0;
    return m->call.op == SUNSTONE_NET_CALL_MDNS_PUBLISH && m->call.result == 1 ? 1 : -1;
}

void ss_mdns_withdraw(struct ss_mdns *m)
{
    if (mdns_pending(m)) sunstone_net_call_cancel(&m->call);
    const int lent = sunstone_net_call_lend();  /* while the radio owner serves it */
    while (mdns_pending(m)) (void)os_application_wait_ready(pass_end(0), mdns_served, m);
    if (m->call.op == SUNSTONE_NET_CALL_MDNS_PUBLISH && m->call.result == 1) {
        m->call.op = SUNSTONE_NET_CALL_MDNS_UNPUBLISH;
        m->call.result = 0;
        if (sunstone_net_call_post(&m->call))      /* refused: the network has ended, and the records with it */
            while (mdns_pending(m)) (void)os_application_wait_ready(pass_end(0), mdns_served, m);
    }
    sunstone_net_call_lend_end(lent);
    vPortFree(m);
}
