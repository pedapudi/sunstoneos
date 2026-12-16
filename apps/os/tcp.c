/* SPDX-License-Identifier: Apache-2.0 */
/* The application's TCP and UDP calls (include/sunstone_tcp.h, include/sunstone_udp.h). The network task opens, accepts,
 * connects and closes sockets on request (include/sunstone_net.h struct sunstone_net_call); the bytes move through the
 * rings here, in the caller. */
#include "sunstone_tcp.h"
#include "sunstone_udp.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_net.h"
#include "sockring.h"
#include <sunstone_stack_callbacks.h>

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
    ss_sock_attach(&t->ring, c->shared, c->tx, c->rx, SS_STACK_BIND(ss_sock.kernel_call, kernel_call), c->sock);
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
        if (status & (SS_ST_EOF | SS_ST_ERROR)) return -1;
        if (!pass && sleeps(t, SS_WAIT_RX)) return 0;
    }
    return 0;
}

long ss_tcp_send(struct ss_tcp *t, const void *data, size_t bytes)
{
    const int open = opened(t);
    if (open != 1) return open;
    if (!bytes) return -1;
    t->waits &= ~SS_WAIT_TX;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (ss_sock_status(&t->ring) & SS_ST_ERROR) return -1;
        const size_t n = ss_sock_send(&t->ring, data, bytes);
        if (n) return (long)n;
        if (!pass && sleeps(t, SS_WAIT_TX)) return 0;
    }
    return 0;
}

static void served(const struct ss_tcp *t)
{
    while (pending(t)) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}
static void end(struct ss_tcp *t)
{
    ss_sock_shutdown(&t->ring);
    (void)post(t, SUNSTONE_NET_CALL_CLOSE); /* refused: the radio has ended, and its sockets with it */
    served(t);
}

void ss_tcp_close(struct ss_tcp *t)
{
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
    /* The wait may have taken another socket's notification. */
    (void)xTaskNotifyGive(xTaskGetCurrentTaskHandle());
}

/* A UDP socket is opened, waited for and closed as a connection is; its rings hold datagrams. */
struct ss_udp { struct ss_tcp t; };

struct ss_udp *ss_udp_open(uint32_t buffer_bytes)
{
    if (!buffer_bytes) return NULL;
    struct ss_udp *u = pvPortMalloc(sizeof(*u));
    if (!u) return NULL;
    *u = (struct ss_udp){.t = {.call = {.ring_bytes = buffer_bytes}}};
    if (post(&u->t, SUNSTONE_NET_CALL_UDP)) return u;
    vPortFree(u);
    return NULL;
}

int ss_udp_send(struct ss_udp *u, uint32_t address, uint16_t port, const void *data, size_t bytes)
{
    struct ss_tcp *t = &u->t;
    const int open = opened(t);
    if (open != 1) return open;
    if (!bytes || bytes + SS_RECORD_HEADER > t->ring.tx_size) return -1;
    if (ss_sock_status(&t->ring) & SS_ST_ERROR) return -1;
    return ss_sock_sendto(&t->ring, address, port, data, bytes) ? 1 : 0;
}

long ss_udp_receive(struct ss_udp *u, void *data, size_t bytes, uint32_t *address, uint16_t *port)
{
    struct ss_tcp *t = &u->t;
    const int open = opened(t);
    if (open != 1) return open;
    t->waits &= ~SS_WAIT_RX;
    for (unsigned pass = 0; pass < 2; ++pass) {
        long n;
        while (!(n = ss_sock_recvfrom(&t->ring, data, bytes, address, port))) {}
        if (n > 0) return n;
        if (ss_sock_status(&t->ring) & SS_ST_ERROR) return -1;
        if (!pass && sleeps(t, SS_WAIT_RX)) return 0;
    }
    return 0;
}

void ss_udp_close(struct ss_udp *u) { ss_tcp_close(&u->t); }
