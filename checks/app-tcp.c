/* SPDX-License-Identifier: Apache-2.0 */
/* The application's TCP and UDP calls (apps/os/tcp.c) over the real socket rings (network/sockring.c), with this file as the
 * network task: what each call returns, that a call returning 0 is followed by a notification when it can succeed, that a
 * connection's end is reported after its last byte, and that the waits inside a call (a lookup, a close) are OS waits
 * (os_application_wait_ready) that take none of the application's own index-0 notifications. */
#include <stddef.h>
#include "FreeRTOS.h"
#include "task.h"
void *pvPortMalloc(size_t);
void vPortFree(void *);
uint32_t ulTaskNotifyTake(BaseType_t, TickType_t);
#ifndef portMAX_DELAY
#define portMAX_DELAY UINT32_MAX
#endif
#undef xTaskNotifyGive
#define xTaskNotifyGive(task) notify_task(task)
static int notify_task(TaskHandle_t);
/* What apps/os/tcp.c takes from the OS headers: the network task's window, and the OS wait and its wake-up. */
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
enum { OS_TASK_NETWORK };
struct os_task_row { const char *name; uint64_t window_us; };
static const struct os_task_row os_task_rows[] = {[OS_TASK_NETWORK] = {"network", 1000000}};
static unsigned os_waits, os_wakes;
static int os_application_wait_ready(uint64_t until, int (*ready)(void *), void *context);
static void os_application_wake_task(TaskHandle_t task) { (void)task; ++os_wakes; }
#include "../apps/os/tcp.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RING = 16, DATAGRAMS = 32 };
struct net_sock {
    struct ss_shared shared;
    struct ss_kernel kernel;
    uint8_t tx[DATAGRAMS], rx[DATAGRAMS];
    int closed;
};
static struct sunstone_net_call *posted;
static struct net_sock listener, peer[2], remote;
static int offline;
static unsigned notified, queued, accepted, refuse, live;

uint64_t sunstone_deadline_now_us(void) { return 1000; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)&notified; }
static int notify_task(TaskHandle_t t) { assert(t == xTaskGetCurrentTaskHandle()); return (int)++notified; }
static void notify(void) { ++notified; }
static unsigned woken(void) { const unsigned n = notified; notified = 0; return n; }
void *pvPortMalloc(size_t n) { ++live; return malloc(n); }
void vPortFree(void *p) { if (p) --live; free(p); }

int sunstone_net_call_post(struct sunstone_net_call *c)
{
    assert(c->task == xTaskGetCurrentTaskHandle() && !posted);
    if (refuse) return 0;
    atomic_store(&c->state, SUNSTONE_NET_CALL_POSTED);
    posted = c;
    return 1;
}
void sunstone_net_call_notify(struct net_sock *s) { (void)s; }

static void give(struct sunstone_net_call *c, struct net_sock *s)
{
    const uint32_t size = c->op == SUNSTONE_NET_CALL_UDP ? DATAGRAMS : RING;
    ss_kernel_init(&s->kernel, &s->shared, s->tx, size, s->rx, size);
    c->sock = s; c->shared = &s->shared; c->tx = s->tx; c->rx = s->rx; c->result = 1;
}
static void publish(struct net_sock *s) { if (ss_kernel_publish(&s->kernel)) notify(); }

/* The port a UDP call must carry, and whether the network task finds it taken. */
static uint16_t udp_port;
static int udp_taken;
/* The network task performs the posted call. */
static void serve(void)
{
    struct sunstone_net_call *c = posted;
    assert(c);
    posted = NULL;
    if (c->op == SUNSTONE_NET_CALL_LISTEN) {
        assert(c->port == 80 && c->backlog == 2 && c->ring_bytes == RING);
        give(c, &listener);
    } else if (c->op == SUNSTONE_NET_CALL_ACCEPT) {
        assert(c->sock == &listener);
        if (accepted < queued) give(c, &peer[accepted++]);
    } else if (c->op == SUNSTONE_NET_CALL_CONNECT) {
        assert(c->address == 0xc0000201 && c->port == 8080 && c->ring_bytes == RING);
        if (!offline) { remote = (struct net_sock){0}; give(c, &remote); }
    } else if (c->op == SUNSTONE_NET_CALL_UDP) {
        assert(c->ring_bytes == DATAGRAMS && c->port == udp_port);
        if (!udp_taken) { remote = (struct net_sock){0}; give(c, &remote); }
    } else if (c->op == SUNSTONE_NET_CALL_LOOKUP) {
        assert(!strcmp(c->query->name, "host.example") && c->query->deadline == 1000 + 500);
        if (!offline) { c->query->address = 0xc0000207; c->result = 1; }
    } else {
        assert(c->op == SUNSTONE_NET_CALL_CLOSE && atomic_load(&c->sock->shared.app_request) == SS_REQ_SHUTDOWN);
        c->sock->closed = 1;
        c->result = 1;
    }
    struct sunstone_net_query *const q = c->query;
    atomic_store(&c->state, SUNSTONE_NET_CALL_DONE);
    notify();               /* the call's own wake-up of the task, which an application may sleep on */
    ++os_wakes;             /* and of its OS wait, if it is in one */
    if (q) q->release_owner(q);
}
/* The OS never takes the application's notification index 0 inside its calls. */
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait)
{
    (void)clear; (void)wait;
    assert(!"an OS wait took the application's notification");
    return 0;
}
/* The caller sleeps in an OS wait for a time ahead, and the network task runs meanwhile. */
static int os_application_wait_ready(uint64_t until, int (*ready)(void *), void *context)
{
    assert(until > sunstone_deadline_now_us());
    ++os_waits;
    if (!ready(context)) serve();
    assert(ready(context));
    return 0;
}

static void arrive(void) { ++queued; ++listener.kernel.rx_prod; publish(&listener); }
static void receive(struct net_sock *s, const char *text)
{
    ss_ring_write(s->rx, RING, s->kernel.rx_prod, text, strlen(text));
    s->kernel.rx_prod += strlen(text);
    publish(s);
}
static void sent(struct net_sock *s, const char *text)
{
    char out[RING + 1] = {0};
    assert(ss_kernel_read(&s->kernel) && s->kernel.tx_seen - s->kernel.tx_cons == strlen(text));
    ss_ring_read(s->tx, RING, s->kernel.tx_cons, out, strlen(text));
    assert(!strcmp(out, text));
    s->kernel.tx_cons += strlen(text);
    publish(s);
}

int main(void)
{
    char data[32];
    struct ss_tcp *one = NULL, *two = NULL, *three = NULL;
    assert(!ss_tcp_listen(0, 2, RING) && !ss_tcp_listen(80, 0, RING) && !ss_tcp_listen(80, 2, 0));
    refuse = 1;
    assert(!ss_tcp_listen(80, 2, RING) && !live);
    refuse = 0;
    struct ss_tcp *l = ss_tcp_listen(80, 2, RING);
    /* Until the board has joined a network the listener has nothing. */
    assert(l && ss_tcp_accept(l, &one) == 0 && !woken());
    serve();
    assert(woken() && ss_tcp_accept(l, &one) == 0 && !posted);

    /* Two connections arrive at once: each takes one round trip to the network task. */
    arrive(); arrive();
    assert(woken() && ss_tcp_accept(l, &one) == 0 && posted);
    assert(ss_tcp_accept(l, &one) == 0);
    serve();
    assert(woken() && ss_tcp_accept(l, &one) == 1 && one);
    assert(ss_tcp_accept(l, &two) == 0 && posted);
    serve();
    assert(woken() && ss_tcp_accept(l, &two) == 1 && two && two != one);
    assert(ss_tcp_accept(l, &two) == 0 && !posted && !woken());

    /* The network is lost after a connection arrived and takes it away: the next one is still accepted, and a listener
     * with nothing queued waits. */
    arrive(); --queued;
    assert(woken() && ss_tcp_accept(l, &three) == 0 && posted);
    serve();
    assert(woken() && ss_tcp_accept(l, &three) == 0 && !posted && !woken());

    /* Nothing yet, then bytes, then bytes with the end behind them. */
    assert(ss_tcp_receive(one, data, sizeof(data)) == 0 && !woken());
    receive(&peer[0], "GET /");
    assert(woken() && ss_tcp_receive(one, data, 3) == 3 && !memcmp(data, "GET", 3));
    assert(ss_tcp_receive(one, data, sizeof(data)) == 2 && !memcmp(data, " /", 2));
    assert(ss_tcp_receive(one, data, sizeof(data)) == 0);
    peer[0].kernel.status |= SS_ST_EOF;
    receive(&peer[0], "last");
    assert(woken() && ss_tcp_receive(one, data, sizeof(data)) == 4 && ss_tcp_receive(one, data, sizeof(data)) == -1);

    /* A full buffer takes part of the bytes, then none until the peer has taken some. */
    assert(ss_tcp_send(one, "0123456789abcdefXYZ", 19) == 16 && ss_tcp_send(one, "XYZ", 3) == 0 && !woken());
    sent(&peer[0], "0123456789abcdef");
    assert(woken() && ss_tcp_send(one, "XYZ", 3) == 3);

    /* A connection that waits in both directions is notified for either. */
    assert(ss_tcp_receive(two, data, sizeof(data)) == 0);
    assert(ss_tcp_send(two, "0123456789abcdef", 16) == 16 && ss_tcp_send(two, "X", 1) == 0);
    receive(&peer[1], "in");
    assert(woken() && ss_tcp_receive(two, data, sizeof(data)) == 2 && ss_tcp_send(two, "X", 1) == 0);

    /* Close sends what is queued and waits for the network task in an OS wait. The wake-ups the application is owed stay
     * its own: none is taken. */
    (void)woken();
    notified = 2;
    const unsigned waited = os_waits;
    ss_tcp_close(one);
    assert(peer[0].closed && os_waits == waited + 1 && woken() >= 2);
    sent(&peer[0], "XYZ");
    peer[1].kernel.status |= SS_ST_ERROR;
    publish(&peer[1]);
    assert(ss_tcp_receive(two, data, sizeof(data)) == -1 && ss_tcp_send(two, "X", 1) == -1);
    refuse = 1; /* The radio has ended. */
    ss_tcp_close(two);
    refuse = 0;

    /* A listener closed while a connection is on its way to it: both end. */
    (void)woken();
    struct ss_tcp *brief = ss_tcp_listen(80, 2, RING);
    assert(ss_tcp_accept(brief, &three) == 0);
    serve();
    arrive();
    assert(ss_tcp_accept(brief, &three) == 0 && posted);
    accepted = 0; queued = 1; peer[0].closed = 0; listener.closed = 0;
    ss_tcp_close(brief);
    assert(peer[0].closed && listener.closed && !posted);
    (void)woken();

    /* A port that is taken. */
    struct ss_tcp *busy = ss_tcp_listen(80, 2, RING);
    posted->result = 0;
    atomic_store(&posted->state, SUNSTONE_NET_CALL_DONE);
    posted = NULL;
    assert(ss_tcp_accept(busy, &one) == -1 && ss_tcp_accept(busy, &one) == -1);
    vPortFree(busy);
    listener.kernel.status |= SS_ST_ERROR;
    publish(&listener);
    assert(ss_tcp_accept(l, &one) == -1);
    ss_tcp_close(l);

    /* An outgoing connection takes bytes before the peer accepts it. */
    assert(!ss_tcp_connect(0, 8080, RING) && !ss_tcp_connect(0xc0000201, 0, RING) && !ss_tcp_connect(0xc0000201, 8080, 0));
    refuse = 1;
    assert(!ss_tcp_connect(0xc0000201, 8080, RING));
    refuse = 0;
    (void)woken();
    struct ss_tcp *out = ss_tcp_connect(0xc0000201, 8080, RING);
    assert(out && ss_tcp_send(out, "hello", 5) == 0 && ss_tcp_receive(out, data, sizeof(data)) == 0 && !woken());
    serve();
    assert(woken() && ss_tcp_send(out, "hello", 5) == 5 && ss_tcp_receive(out, data, sizeof(data)) == 0);
    sent(&remote, "hello");
    remote.kernel.status |= SS_ST_CONNECTED;
    receive(&remote, "world");
    assert(woken() && ss_tcp_receive(out, data, sizeof(data)) == 5 && !memcmp(data, "world", 5));
    ss_tcp_close(out);
    assert(remote.closed && woken());
    /* Closed before the network task opened it, refused by the peer, and without a network. */
    out = ss_tcp_connect(0xc0000201, 8080, RING);
    ss_tcp_close(out);
    assert(remote.closed && woken());
    out = ss_tcp_connect(0xc0000201, 8080, RING);
    serve();
    assert(ss_tcp_receive(out, data, sizeof(data)) == 0);
    remote.kernel.status |= SS_ST_ERROR;
    publish(&remote);
    assert(woken() && ss_tcp_receive(out, data, sizeof(data)) == -1 && ss_tcp_send(out, "x", 1) == -1);
    ss_tcp_close(out);
    offline = 1;
    out = ss_tcp_connect(0xc0000201, 8080, RING);
    serve();
    assert(woken() && ss_tcp_send(out, "x", 1) == -1 && ss_tcp_receive(out, data, sizeof(data)) == -1);
    ss_tcp_close(out);
    assert(!posted && !live);

    /* Datagrams: nothing before the socket opens, whole ones after it, and only as many as fit. */
    uint32_t from = 0; uint16_t port = 0;
    offline = 0;
    assert(!ss_udp_open(0));
    (void)woken();      /* the last close left a notification */
    struct ss_udp *u = ss_udp_open(DATAGRAMS);
    assert(u && !ss_udp_send(u, 0xe00000fb, 5353, "query", 5) && !ss_udp_receive(u, data, sizeof(data), NULL, NULL) && !woken());
    serve();
    assert(woken() && ss_udp_send(u, 0xe00000fb, 5353, "query", 0) == -1 && ss_udp_send(u, 0xe00000fb, 5353, data, DATAGRAMS - 7) == -1);
    assert(ss_udp_send(u, 0xe00000fb, 5353, "query", 5) == 1 && ss_udp_send(u, 0xe00000fb, 5353, "again", 5) == 1 &&
           !ss_udp_send(u, 0xe00000fb, 5353, "third", 5));
    static const uint8_t record[] = {5, 0, 0xe9, 0x14, 0xfb, 0, 0, 0xe0, 'q', 'u', 'e', 'r', 'y'};
    assert(ss_kernel_read(&remote.kernel) && remote.kernel.tx_seen == 2 * sizeof(record) && !memcmp(remote.tx, record, sizeof(record)));
    assert(!ss_udp_receive(u, data, sizeof(data), &from, &port) && !woken());
    /* An empty datagram and then one of five bytes, from 192.0.2.1 port 5353. */
    static const uint8_t arrived[] = {0, 0, 0xe9, 0x14, 1, 2, 0, 0xc0, 5, 0, 0xe9, 0x14, 1, 2, 0, 0xc0, 'r', 'e', 'p', 'l', 'y'};
    memcpy(remote.rx, arrived, sizeof(arrived));
    remote.kernel.rx_prod += sizeof(arrived);
    publish(&remote);
    assert(woken() && ss_udp_receive(u, data, 3, &from, &port) == 5 && from == 0xc0000201 && port == 5353 && !memcmp(data, "rep", 3));
    assert(!ss_udp_receive(u, data, sizeof(data), NULL, NULL));
    remote.kernel.status |= SS_ST_ERROR;
    publish(&remote);
    assert(woken() && ss_udp_receive(u, data, sizeof(data), NULL, NULL) == -1 && ss_udp_send(u, 1, 1, "x", 1) == -1);
    ss_udp_close(u);
    assert(remote.closed && !posted && !live);
    /* A port the application chooses reaches the network task; one that is taken fails the socket as a failed open. */
    udp_port = 5000;
    u = ss_udp_open_on(5000, DATAGRAMS);
    assert(u);
    serve();
    assert(woken() && ss_udp_send(u, 0xe00000fb, 5353, "query", 5) == 1);
    ss_udp_close(u);
    assert(remote.closed && !posted && !live);
    udp_taken = 1;
    u = ss_udp_open_on(5000, DATAGRAMS);
    assert(u);
    serve();
    assert(woken() && ss_udp_send(u, 1, 1, "x", 1) == -1 && ss_udp_receive(u, data, sizeof(data), NULL, NULL) == -1);
    ss_udp_close(u);
    assert(!posted && !live);
    udp_taken = 0; udp_port = 0;
    /* A name: its address, or 0 without an answer, without the radio and for a name DNS cannot hold. */
    char name[256];
    memset(name, 'a', sizeof(name)); name[255] = 0;
    (void)woken();
    notified = 3;   /* wake-ups the application is owed: the lookup's OS wait takes none of them */
    const unsigned lookups = os_waits;
    assert(ss_net_lookup("host.example", 500) == 0xc0000207 && os_waits == lookups + 1 && woken() >= 3);
    offline = 1;
    assert(!ss_net_lookup("host.example", 500) && !posted);
    refuse = 1;
    assert(!ss_net_lookup("host.example", 500));
    refuse = 0;
    assert(!ss_net_lookup("", 500) && !ss_net_lookup(name, 500) && !posted);
    puts("Application lookup: an address, no answer and refusals passed.");
    puts("Application UDP: opening, datagrams both ways, a full buffer and the end passed.");
    puts("Application TCP: accept, connect, both directions, end after the last byte, close and refusals passed.");
    return 0;
}
