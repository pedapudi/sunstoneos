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

enum { RING = 16, DATAGRAMS = 32, LARGE_DATAGRAM_RING = 65536 };
struct net_sock {
    struct ss_shared shared;
    struct ss_kernel kernel;
    uint8_t tx[DATAGRAMS], rx[DATAGRAMS];
    int closed;
};
static struct sunstone_net_call *posted;
static struct net_sock listener, peer[2], remote;
static uint8_t large_tx[LARGE_DATAGRAM_RING], large_rx[LARGE_DATAGRAM_RING];
static int offline;
static unsigned notified, queued, accepted, refuse, live;

uint64_t sunstone_deadline_now_us(void) { return 1000; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)&notified; }
static int notify_task(TaskHandle_t t) { assert(t == xTaskGetCurrentTaskHandle()); return (int)++notified; }
static void notify(void) { ++notified; }
static unsigned woken(void) { const unsigned n = notified; notified = 0; return n; }
void *pvPortMalloc(size_t n) { ++live; return malloc(n); }
void vPortFree(void *p) { if (p) --live; free(p); }

/* Every wait for a posted call lends to the radio owner, and ends its loan before it returns. */
static int lending;
int sunstone_net_call_lend(void) { assert(!lending); lending = 1; return 1; }
void sunstone_net_call_lend_end(int lent) { assert(lent && lending); lending = 0; }
int sunstone_net_call_post(struct sunstone_net_call *c)
{
    assert(c->task == xTaskGetCurrentTaskHandle() && !posted);
    if (refuse) return 0;
    atomic_store(&c->state, SUNSTONE_NET_CALL_POSTED);
    posted = c;
    return 1;
}
void sunstone_net_call_notify(struct net_sock *s) { (void)s; }
static unsigned canceled;
void sunstone_net_call_cancel(struct sunstone_net_call *c)
{
    assert(c == posted);
    /* Online, model a call already executing when the close races it. */
    if (offline) atomic_store(&c->state, SUNSTONE_NET_CALL_CANCEL);
}

static void give(struct sunstone_net_call *c, struct net_sock *s)
{
    const uint32_t size = c->ring_bytes;
    uint8_t *tx = size == LARGE_DATAGRAM_RING ? large_tx : s->tx;
    uint8_t *rx = size == LARGE_DATAGRAM_RING ? large_rx : s->rx;
    ss_kernel_init(&s->kernel, &s->shared, tx, size, rx, size);
    c->sock = s; c->shared = &s->shared; c->tx = tx; c->rx = rx; c->result = 1;
}
static void publish(struct net_sock *s) { if (ss_kernel_publish(&s->kernel)) notify(); }

/* The board's name for the application: a name file's line, or the default of the chip identity. */
static size_t name_line_bytes;
static uint8_t name_line[SS_BOARD_NAME_READ_BYTES];
size_t os_storage_board_name(uint8_t line[SS_BOARD_NAME_READ_BYTES]) { memcpy(line, name_line, name_line_bytes); return name_line_bytes; }
static const struct board_radio_chip_id chip = {.words = {1, 2, 3, 4}};
/* The choice itself is checked with the name file's reader (checks/ssh-admission.c): here the file's line, or a default. */
int os_board_name_choose(char name[SS_BOARD_NAME_MAX + 1], const uint8_t *line, size_t bytes, const uint32_t *sid)
{
    if (bytes) { memcpy(name, line, bytes); name[bytes] = 0; return 1; }
    if (!sid) return 0;
    assert(sid[3] == 4);
    strcpy(name, "sunstone-default");
    return 1;
}
const struct board_radio_chip_id *board_radio_chip_id(void) { return &chip; }
static int mdns_places = 1, mdns_published, mdns_withdrawn;
static const char *mdns_name = "sunstone-default";

/* The port a UDP call must carry, and whether the network task finds it taken. */
static uint16_t udp_port;
static uint32_t udp_ring = DATAGRAMS;
static int udp_taken;
/* The network task performs the posted call. */
static void serve(void)
{
    struct sunstone_net_call *c = posted;
    assert(c);
    posted = NULL;
    if (atomic_load(&c->state) == SUNSTONE_NET_CALL_CANCEL) {
        ++canceled;
        c->result = 0;
    } else if (c->op == SUNSTONE_NET_CALL_LISTEN) {
        assert(c->port == 80 && c->backlog == 2 && c->ring_bytes == RING);
        give(c, &listener);
    } else if (c->op == SUNSTONE_NET_CALL_ACCEPT) {
        assert(c->sock == &listener);
        if (accepted < queued) {
            give(c, &peer[accepted++]);
            c->shared->peer_address = 0xc0000200 + accepted;
            c->shared->peer_port = 50000 + accepted;
            c->shared->local_port = 80;
        }
    } else if (c->op == SUNSTONE_NET_CALL_CONNECT) {
        assert(c->address == 0xc0000201 && c->port == 8080 && c->ring_bytes == RING);
        if (!offline) {
            remote = (struct net_sock){0};
            give(c, &remote);
            c->shared->peer_address = c->address;
            c->shared->peer_port = c->port;
            c->shared->local_port = 54321;
        }
    } else if (c->op == SUNSTONE_NET_CALL_UDP) {
        assert(c->ring_bytes == udp_ring && c->port == udp_port);
        if (!udp_taken) {
            c->handle = c->port ? c->port : 54321;
            remote = (struct net_sock){0};
            give(c, &remote);
        }
    } else if (c->op == SUNSTONE_NET_CALL_MDNS_PUBLISH) {
        assert(!strcmp(c->name, mdns_name));
        assert(c->type ? !strcmp(c->type, "_demo._tcp") && c->port == 8080 && c->txt_bytes == 9 &&
                         !memcmp(c->txt, "\x04" "a=bc" "\x03" "d=e", 9)
                       : !c->port && !c->txt_bytes);
        c->result = mdns_places > 0;
        if (c->result) { --mdns_places; ++mdns_published; c->handle = 3; }
    } else if (c->op == SUNSTONE_NET_CALL_MDNS_UNPUBLISH) {
        assert(c->handle == 3);
        ++mdns_places; ++mdns_withdrawn; c->result = 1;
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
    /* Closing without a link cancels the open and waits for the owner's acknowledgement. */
    offline = 1;
    ss_tcp_close(ss_tcp_listen(80, 2, RING));
    ss_udp_close(ss_udp_open(DATAGRAMS));
    ss_mdns_withdraw(ss_mdns_advertise(NULL, 0, NULL, 0));
    assert(canceled == 3 && !posted && !live);
    offline = 0;
    (void)woken();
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
    uint32_t address;
    uint16_t peer_port, local_port;
    assert(ss_tcp_shutdown_write(l) == -1);
    assert(ss_tcp_peer(l, &address, NULL, NULL) == -1);
    assert(woken() && ss_tcp_accept(l, &two) == 1 && two && two != one);
    assert(ss_tcp_peer(one, &address, &peer_port, &local_port) == 1);
    assert(address == 0xc0000201 && peer_port == 50001 && local_port == 80);
    assert(ss_tcp_peer(two, &address, NULL, NULL) == 1 && address == 0xc0000202);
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
    assert(woken() && ss_tcp_receive(one, data, sizeof(data)) == 4 && !memcmp(data, "last", 4));
    assert(ss_tcp_receive(one, data, sizeof(data)) == SS_TCP_EOF);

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
    /* A failure after FIN still leaves queued bytes readable, then overrides EOF. */
    peer[1].kernel.status |= SS_ST_EOF | SS_ST_ERROR;
    receive(&peer[1], "end");
    assert(ss_tcp_receive(two, data, sizeof(data)) == 3 && !memcmp(data, "end", 3));
    assert(ss_tcp_receive(two, data, sizeof(data)) == -1 && ss_tcp_send(two, "X", 1) == -1);
    assert(ss_tcp_peer(two, &address, NULL, NULL) == -1 && ss_tcp_shutdown_write(two) == -1);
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
    assert(ss_tcp_peer(out, &address, NULL, NULL) == 0 && ss_tcp_shutdown_write(out) == 0);
    serve();
    assert(ss_tcp_peer(out, &address, &peer_port, &local_port) == 1);
    assert(address == 0xc0000201 && peer_port == 8080 && local_port == 54321);
    assert(woken() && ss_tcp_send(out, "hello", 5) == 5 && ss_tcp_receive(out, data, sizeof(data)) == 0);
    assert(ss_tcp_shutdown_write(out) == 1 && ss_tcp_shutdown_write(out) == 1);
    assert(ss_tcp_send(out, "!", 1) == -1 && !remote.closed);
    sent(&remote, "hello");
    assert(remote.kernel.request_seen == SS_REQ_SHUTDOWN);
    (void)woken();
    assert(ss_tcp_receive(out, data, sizeof(data)) == 0 && !woken());
    remote.kernel.status |= SS_ST_CONNECTED | SS_ST_EOF;
    receive(&remote, "world");
    assert(woken() && ss_tcp_receive(out, data, sizeof(data)) == 5 && !memcmp(data, "world", 5));
    assert(ss_tcp_receive(out, data, sizeof(data)) == SS_TCP_EOF);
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
    assert(u && ss_udp_local_port(u) == 0);
    assert(u && !ss_udp_send(u, 0xe00000fb, 5353, "query", 5) && !ss_udp_receive(u, data, sizeof(data), NULL, NULL) && !woken());
    serve();
    assert(ss_udp_local_port(u) == 54321 && !posted);
    assert(woken() && ss_udp_send(u, 0xe00000fb, 5353, "query", 0) == -1 && ss_udp_send(u, 0xe00000fb, 5353, data, DATAGRAMS - 7) == -1);
    static const char third[] = "third message";
    assert(ss_udp_send(u, 0xe00000fb, 5353, "query", 5) == 1 && ss_udp_send(u, 0xe00000fb, 5353, "again", 5) == 1);
    assert(!ss_udp_send(u, 0xe00000fb, 5353, third, 11));
    assert(!ss_udp_send(u, 0xe00000fb, 5353, third, sizeof(third) - 1));
    static const uint8_t record[] = {5, 0, 0xe9, 0x14, 0xfb, 0, 0, 0xe0, 'q', 'u', 'e', 'r', 'y'};
    assert(ss_kernel_read(&remote.kernel) && remote.kernel.tx_seen == 2 * sizeof(record) && !memcmp(remote.tx, record, sizeof(record)));
    assert(!ss_udp_receive(u, data, sizeof(data), &from, &port) && !woken());
    /* Retiring the first record leaves 19 bytes free. The later send needs 21 bytes, including the header. */
    remote.kernel.tx_cons += sizeof(record);
    publish(&remote);
    assert(!woken());
    /* An empty datagram and then one of five bytes, from 192.0.2.1 port 5353. */
    static const uint8_t arrived[] = {0, 0, 0xe9, 0x14, 1, 2, 0, 0xc0, 5, 0, 0xe9, 0x14, 1, 2, 0, 0xc0, 'r', 'e', 'p', 'l', 'y'};
    memcpy(remote.rx, arrived, sizeof(arrived));
    remote.kernel.rx_prod += sizeof(arrived);
    publish(&remote);
    assert(woken() && ss_udp_receive(u, data, 3, &from, &port) == 5 && from == 0xc0000201 && port == 5353 && !memcmp(data, "rep", 3));
    /* Receiving a datagram leaves the send armed. The retry publishes one complete record across the ring boundary. */
    remote.kernel.tx_cons += sizeof(record);
    publish(&remote);
    assert(woken() == 1 && !ss_udp_receive(u, data, sizeof(data), NULL, NULL) && !woken());
    assert(ss_udp_send(u, 0xe00000fb, 5353, third, sizeof(third) - 1) == 1);
    assert(ss_kernel_read(&remote.kernel) && remote.kernel.tx_seen - remote.kernel.tx_cons == SS_RECORD_HEADER + sizeof(third) - 1);
    char wrapped[sizeof(third)] = {0};
    ss_ring_read(remote.tx, DATAGRAMS, remote.kernel.tx_cons + SS_RECORD_HEADER, wrapped, sizeof(third) - 1);
    assert(!strcmp(wrapped, third));
    /* Sending a datagram leaves the receive armed. */
    ss_ring_write(remote.rx, DATAGRAMS, remote.kernel.rx_prod, arrived, sizeof(arrived));
    remote.kernel.rx_prod += sizeof(arrived);
    publish(&remote);
    assert(woken() == 1 && ss_udp_receive(u, data, sizeof(data), NULL, NULL) == 5);
    publish(&remote);
    assert(!woken() && !ss_udp_send(u, 0xe00000fb, 5353, third, sizeof(third) - 1));
    remote.kernel.status |= SS_ST_ERROR;
    publish(&remote);
    assert(ss_udp_local_port(u) == -1);
    assert(woken() && ss_udp_receive(u, data, sizeof(data), NULL, NULL) == -1 && ss_udp_send(u, 1, 1, "x", 1) == -1);
    ss_udp_close(u);
    assert(remote.closed && !posted && !live);
    /* A port the application chooses reaches the network task; one that is taken fails the socket as a failed open. */
    udp_port = 5000;
    u = ss_udp_open_on(5000, DATAGRAMS);
    assert(u && ss_udp_local_port(u) == 0);
    serve();
    assert(ss_udp_local_port(u) == 5000);
    assert(woken() && ss_udp_send(u, 0xe00000fb, 5353, "query", 5) == 1);
    ss_udp_close(u);
    assert(remote.closed && !posted && !live);
    udp_taken = 1;
    u = ss_udp_open_on(5000, DATAGRAMS);
    assert(u);
    serve();
    assert(ss_udp_local_port(u) == -1);
    assert(woken() && ss_udp_send(u, 1, 1, "x", 1) == -1 && ss_udp_receive(u, data, sizeof(data), NULL, NULL) == -1);
    ss_udp_close(u);
    assert(!posted && !live);
    udp_taken = 0; udp_port = 0;

    /* The largest IPv4 payload queues unchanged. Larger and overflowing lengths fail before the ring is touched. */
    static uint8_t payload[SS_UDP_MAX_PAYLOAD_BYTES];
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)i;
    udp_ring = LARGE_DATAGRAM_RING;
    u = ss_udp_open(udp_ring);
    assert(u && ss_udp_send(u, 1, 1, NULL, sizeof(payload) + 1) == -1 && !woken());
    serve();
    assert(woken() && ss_udp_send(u, 1, 1, NULL, SIZE_MAX) == -1 && ss_udp_send(u, 1, 1, NULL, sizeof(payload) + 1) == -1);
    assert(ss_kernel_read(&remote.kernel) && !remote.kernel.tx_seen && !woken());
    assert(ss_udp_send(u, 1, 1, payload, sizeof(payload)) == 1 && ss_kernel_read(&remote.kernel));
    assert(remote.kernel.tx_seen == sizeof(payload) + SS_RECORD_HEADER &&
           ((unsigned)large_tx[0] | (unsigned)large_tx[1] << 8) == sizeof(payload) &&
           !memcmp(large_tx + SS_RECORD_HEADER, payload, sizeof(payload)));
    assert(!ss_udp_send(u, 1, 1, payload, sizeof(payload)));
    publish(&remote);
    assert(!woken());
    remote.kernel.tx_cons = remote.kernel.tx_seen;
    publish(&remote);
    assert(woken() == 1 && ss_udp_send(u, 1, 1, payload, sizeof(payload)) == 1);
    ss_udp_close(u);
    assert(remote.closed && woken() && !posted && !live);

    /* The publisher may make room before the wait is armed. The post-arm recheck observes the new consumer index. */
    struct net_sock edge = {0};
    struct ss_sock edge_app;
    ss_kernel_init(&edge.kernel, &edge.shared, edge.tx, DATAGRAMS, edge.rx, DATAGRAMS);
    ss_sock_attach(&edge_app, &edge.shared, edge.tx, edge.rx, NULL, NULL);
    assert(ss_sock_sendto(&edge_app, 1, 1, third, sizeof(third) - 1));
    assert(!ss_sock_sendto(&edge_app, 1, 1, third, sizeof(third) - 1) && ss_kernel_read(&edge.kernel));
    edge.kernel.tx_cons = edge.kernel.tx_seen;
    publish(&edge);
    assert(!woken());
    assert(ss_sock_wait_datagram(&edge_app, true, SS_RECORD_HEADER + sizeof(third) - 1) == SS_WAIT_TX);

    /* A service: the board's name from its default and from a name file, published once the network task serves, refused when
     * the places are taken, and withdrawn with its handle; the name alone has no type. */
    static const char *const text[] = {"a=bc", "d=e"};
    char board[SS_MDNS_NAME_MAX + 1];
    assert(ss_mdns_name(board) && !strcmp(board, "sunstone-default"));
    assert(!ss_mdns_advertise("_demo._tcp", 0, text, 2) &&
           !ss_mdns_advertise("_a-very-long-service-name._tcp", 8080, text, 2) && !ss_mdns_advertise(NULL, 80, NULL, 0));
    static const char *const too_long[] = {"0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"};
    assert(!ss_mdns_advertise("_demo._tcp", 8080, too_long, 1) && !live);
    struct ss_mdns *service = ss_mdns_advertise("_demo._tcp", 8080, text, 2);
    assert(service && ss_mdns_status(service) == 0 && posted);
    serve();
    assert(ss_mdns_status(service) == 1 && mdns_published == 1 && !posted);
    struct ss_mdns *other = ss_mdns_advertise("_demo._tcp", 8080, text, 2);
    assert(other);
    serve();
    assert(ss_mdns_status(other) == -1 && mdns_published == 1);
    ss_mdns_withdraw(other);                     /* a refused service is only freed */
    ss_mdns_withdraw(service);
    assert(mdns_withdrawn == 1 && !posted && mdns_places == 1);
    memcpy(name_line, "bench-7", 7); name_line_bytes = 7; mdns_name = "bench-7";
    assert(ss_mdns_name(board) && !strcmp(board, "bench-7"));
    struct ss_mdns *held = ss_mdns_advertise(NULL, 0, NULL, 0);
    assert(held);
    serve();
    assert(ss_mdns_status(held) == 1);
    ss_mdns_withdraw(held);
    assert(!live && mdns_withdrawn == 2);
    mdns_name = "sunstone-default"; name_line_bytes = 0;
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
    assert(!lending);
    puts("Application UDP: opening, IPv4 payload limit, datagrams both ways, whole-record wakes and the end passed.");
    puts("Application TCP: accept, connect, both directions, end after the last byte, close and refusals passed.");
    return 0;
}
