/* Simulation of the network task (network/net.h, docs/network-task.md) on a model of the Wi-Fi chip, to find the
 * resource that limits throughput.
 *
 * The board runs the network task itself, with lwIP: it leases an address by DHCP, resolves the peer's name by DNS,
 * resolves the gateway by ARP, then moves a TCP bulk flow and a UDP echo flow through its shared-ring sockets. An
 * application on another core drives the sockets through the application side of the ring protocol. The driver
 * reorders received frames per TID (network/reorder.h). The peer is a host on the wired side of the access point,
 * running the same TCP with minimal ARP, DHCP, DNS and UDP echo servers.
 *
 * The chip model takes each property from a measurement (docs/designs/network-stack.md sections 1, 7 and 9;
 * docs/radio-data.md):
 *  - 127 buffers, shared by frames the host wrote and received frames it has not read; 2 stay free for the firmware.
 *    The host learns the free count by a register read at each pass, and keeps at most Q of its frames in the chip.
 *  - The chip frees the host's frames in releases of up to 16 to 32, 0.54 ms apart; 1% of releases are followed by a
 *    pause of 12 to 49 ms (the TCP simulation's figure, docs/network-tcp.md). Those are measured while the chip is
 *    never empty; when it is, the model starts the next release 0.54 ms after a frame enters.
 *  - A confirmation, requested on the last frame of each transfer, arrives as a received record 1.1 to 1.4 ms after
 *    the transfer, or when the frame is released if that is later; the peer receives the frame 1.0 to 1.6 ms after.
 *  - The bus: 3 us to set up a CMD53 and 15 us per 1,536 bytes; 1.5 us per register read; at most 64 frames per
 *    write and 57,344 bytes per read.
 *  - The task: 16 us per pass and 4.2 us per frame (section 7). An interrupt wakes it 5 us later and an application
 *    on another core 5.9 us later.
 *  - Towards the board, the access point's queue holds 256 frames and drops on overflow, and sends in releases like
 *    the chip's. A frame resent on the air (--resend) arrives in the next release, behind later frames of its TID.
 *
 * At each release the chip could free a burst of frames. When it holds fewer of the host's frames than that, the run
 * records why: the task was busy; the host was at Q, with the chip still holding Q frames; the host was at Q but the
 * chip had freed buffers the host had not yet learned of; the chip's buffers were full; or TCP had nothing to send
 * (congestion window, the peer's window, or an empty ring). Those shares name the binding resource. */
#include "../network/net.h"
#include "../network/reorder.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define US 1000ull
#define MS 1000000ull
#define MAXF 1536

#define CHIP_BUFFERS 127u
#define CHIP_RESERVE 2u
#define RELEASE_MIN 16u
#define RELEASE_MAX 32u
#define RELEASE_GAP (540 * US)
#define PAUSE_P 0.01
#define AP_QUEUE 256u
#define XFER_FRAMES 64u
#define RX_XFER_BYTES 57344u
#define RECORD_HEADER 32u       /* SDIO header and host descriptor of a frame record. */
#define WIRE (50 * US)

static const uint8_t board_mac[6] = {2, 0, 0, 0, 0, 2}, peer_mac[6] = {2, 0, 0, 0, 0, 1};
#define PEER_ADDR 0xc0000201u   /* 192.0.2.1 (RFC 5737): gateway, DHCP, DNS and the traffic's peer. */
#define BOARD_ADDR 0xc000020au  /* 192.0.2.10, leased. */
#define BULK_PORT 5001
#define ECHO_PORT 7

/* Options. */
static unsigned opt_q = 64;
static bool opt_download, opt_no_confirm, opt_no_reorder;
static double opt_resend, opt_seconds = 10;

static uint64_t rng = 88172645463325252ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static double rndf(void) { return (double)(rnd() >> 11) / 9007199254740992.0; }
static uint64_t rndr(uint64_t a, uint64_t b) { return b > a ? a + rnd() % (b - a + 1) : a; }

static uint64_t now; /* ns */
static uint64_t us(void) { return now / US; }

static void fail(const char *what)
{
    printf("FAIL: %s\n", what);
    exit(1);
}

static void *xalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void xfree(void *ctx, void *p, size_t n) { (void)ctx, (void)n; free(p); }

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16), wr16(p + 2, v); }
static uint8_t pattern(uint64_t off) { return (uint8_t)((off * 2654435761u) >> 13 ^ off >> 9); }

/* Frames, and the events that move them: a binary heap by time. */
enum { K_ENTER, K_CONFIRM, K_PEER, K_AP };
struct pkt {
    uint64_t at, order, written;
    uint8_t kind;
    bool confirm, resent;
    uint16_t len, seq;
    uint8_t data[MAXF];
};

static struct pkt **heap;
static size_t heap_n, heap_cap;
static uint64_t heap_order;
static bool before(const struct pkt *a, const struct pkt *b) { return a->at < b->at || (a->at == b->at && a->order < b->order); }
static void push(struct pkt *p, uint8_t kind, uint64_t at)
{
    p->kind = kind;
    p->at = at;
    p->order = heap_order++;
    if (heap_n == heap_cap)
        heap = realloc(heap, (heap_cap = heap_cap ? 2 * heap_cap : 1024) * sizeof *heap);
    size_t i = heap_n++;
    while (i && before(p, heap[(i - 1) / 2]))
        heap[i] = heap[(i - 1) / 2], i = (i - 1) / 2;
    heap[i] = p;
}
static struct pkt *pop(void)
{
    struct pkt *top = heap[0], *last = heap[--heap_n];
    size_t i = 0;
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        struct pkt *mp = last;
        if (l < heap_n && before(heap[l], mp))
            m = l, mp = heap[l];
        if (l + 1 < heap_n && before(heap[l + 1], mp))
            m = l + 1;
        if (m == i)
            break;
        heap[i] = heap[m], i = m;
    }
    if (heap_n)
        heap[i] = last;
    return top;
}
static struct pkt *pkt_new(void) { return calloc(1, sizeof(struct pkt)); }

/* A FIFO of frames. */
struct fifo {
    struct pkt **v;
    size_t head, n, cap;
};
static void fifo_put(struct fifo *f, struct pkt *p)
{
    if (f->n == f->cap) {
        size_t cap = f->cap ? 2 * f->cap : 256;
        struct pkt **v = malloc(cap * sizeof *v);
        for (size_t i = 0; i < f->n; i++)
            v[i] = f->v[(f->head + i) % f->cap];
        free(f->v);
        f->v = v, f->head = 0, f->cap = cap;
    }
    f->v[(f->head + f->n++) % f->cap] = p;
}
static void fifo_front(struct fifo *f, struct pkt *p)
{
    fifo_put(f, p); /* Grow if needed, then rotate p to the front. */
    f->n--;
    f->head = (f->head + f->cap - 1) % f->cap;
    f->v[f->head] = p;
    f->n++;
}
static struct pkt *fifo_get(struct fifo *f)
{
    struct pkt *p = f->v[f->head];
    f->head = (f->head + 1) % f->cap;
    f->n--;
    return p;
}
static struct pkt *fifo_peek(const struct fifo *f) { return f->v[f->head]; }

/* The chip. */
static struct fifo chip_tx, chip_rx;    /* The host's frames; received records not yet read. */
static uint64_t chip_release = UINT64_MAX, empty_since;
static enum cause empty_cause;
static unsigned chip_in_use(void) { return (unsigned)(chip_tx.n + chip_rx.n); }

/* The access point, towards the board. */
static struct fifo ap_q;
static uint64_t ap_release = UINT64_MAX;
static uint16_t ap_seq;

/* Statistics. */
enum cause { C_WRITING, C_WAKE, C_Q, C_UNLEARNED, C_BUFFERS, C_CWND, C_PEER_WND, C_EMPTY, C_OTHER, C_COUNT };
static const char *cause_name[C_COUNT] = {"frames on the bus", "task waking", "at Q", "freed but not yet read",
                                          "chip buffers full", "congestion window", "peer's window", "ring empty",
                                          "other"};
static struct {
    uint64_t releases, capacity, carried, short_by[C_COUNT], empty_ns[C_COUNT];
    uint64_t ap_drops, resends, chip_frames, peer_frames;
    uint64_t passes, rx_frames, tx_frames, reads, confirms, busy_ns, bus_ns, write_full;
    uint64_t dup_acks, sack_acks, idle_passes;
    uint64_t per_read[RX_XFER_BYTES / 64]; /* Reads by the frames they carried. */
} st;
static bool measuring;

/* The board. */
static struct net *net;
static struct net_dev dev;
static struct reorder ro;
static uint64_t busy_until, wake_at = UINT64_MAX;
static bool woken; /* An interrupt or a notification asked for a pass that has not started. */
static struct pkt *xfer[XFER_FRAMES], *reserved;
static unsigned xfer_n, room_q, room_buf, room_given, writing;  /* writing: frames of the pass under way. */
enum stop { S_NONE, S_Q, S_BUFFERS, S_XFER, S_SENDER };
static enum stop last_stop;

static void request_pass(uint64_t at)
{
    if (at < wake_at)
        wake_at = at;
}

static unsigned dev_tx_room(void *ctx)
{
    (void)ctx;
    /* The count read at this pass: the buffers in use are the chip's, received records included (radio-data.md). */
    unsigned used = chip_in_use(), free_ = CHIP_BUFFERS - used;
    room_q = opt_q > used ? opt_q - used : 0;
    room_buf = free_ > CHIP_RESERVE ? free_ - CHIP_RESERVE : 0;
    room_given = room_q < room_buf ? room_q : room_buf;
    if (room_given > XFER_FRAMES)
        room_given = XFER_FRAMES;
    return room_given;
}
static uint8_t *dev_tx_reserve(void *ctx, size_t bytes)
{
    (void)ctx;
    if (bytes > MAXF)
        fail("reserve larger than a record");
    if (!reserved)
        reserved = pkt_new();
    return reserved->data;
}
static void dev_tx_commit(void *ctx, size_t bytes, unsigned priority)
{
    (void)ctx, (void)priority;
    reserved->len = (uint16_t)bytes;
    xfer[xfer_n++] = reserved;
    reserved = NULL;
}
static void dev_tx_flush(void *ctx) { (void)ctx; }
static const struct net_dev_ops dev_ops = {dev_tx_room, dev_tx_reserve, dev_tx_commit, dev_tx_flush};

static void deliver(void *ctx, const uint8_t *frame, size_t len)
{
    (void)ctx;
    net_rx(net, frame, len, us());
}

/* The application on another core. */
static struct net_sock *bulk_s, *udp_s, *lst_s;
static struct ss_sock bulk, udp, lst;
static bool bulk_attached, udp_attached, lst_attached;
static uint64_t app_at = UINT64_MAX, ping_at = UINT64_MAX;
static uint64_t board_written, board_read, peer_written, peer_read, measured_from_bytes;
static uint64_t *rtt;
static size_t rtt_n, rtt_cap;

static void kernel_call(void *ctx) { net_notify(net, ctx); }
static void wake_app(void *ctx, struct net_sock *s) { (void)ctx, (void)s; if (now + 5900 < app_at) app_at = now + 5900; }
static void wake_task(void *ctx)
{
    (void)ctx;
    request_pass(now + 5900);
    woken = true;
}

static void app_run(void)
{
    app_at = UINT64_MAX;
    if (lst_attached) {
        size_t n1, n2;
        const uint8_t *q1, *q2;
        if (!bulk_attached && ss_sock_rx_peek(&lst, &q1, &n1, &q2, &n2)) {
            bulk_s = net_tcp_accept(lst_s);
            if (!bulk_s)
                fail("listener counted a connection that accept did not return");
            ss_sock_rx_consume(&lst, 1);
            uint8_t *tx, *rx;
            struct ss_shared *sh = net_sock_shared(bulk_s, &tx, &rx);
            ss_sock_attach(&bulk, sh, tx, rx, kernel_call, bulk_s);
            bulk_attached = true;
        }
        if (!bulk_attached)
            ss_sock_wait_prepare(&lst, SS_WAIT_RX);
    }
    if (bulk_attached) {
        if (ss_sock_status(&bulk) & SS_ST_ERROR)
            fail("the bulk socket failed");
        for (int round = 0; round < 4; round++) {
            if (!opt_download) {
                uint8_t *p1, *p2;
                size_t n1, n2, room = ss_sock_tx_reserve(&bulk, &p1, &n1, &p2, &n2);
                for (size_t i = 0; i < n1; i++)
                    p1[i] = pattern(board_written + i);
                for (size_t i = 0; i < n2; i++)
                    p2[i] = pattern(board_written + n1 + i);
                ss_sock_tx_commit(&bulk, room);
                board_written += room;
                if (ss_sock_wait_prepare(&bulk, SS_WAIT_TX))
                    break;
            } else {
                const uint8_t *p1, *p2;
                size_t n1, n2, n = ss_sock_rx_peek(&bulk, &p1, &n1, &p2, &n2);
                for (size_t i = 0; i < n; i++)
                    if ((i < n1 ? p1[i] : p2[i - n1]) != pattern(board_read + i))
                        fail("a downloaded byte differs");
                ss_sock_rx_consume(&bulk, n);
                board_read += n;
                if (ss_sock_wait_prepare(&bulk, SS_WAIT_RX))
                    break;
            }
        }
    }
    if (udp_attached) {
        uint8_t m[64];
        uint32_t a;
        uint16_t port;
        long n;
        while ((n = ss_sock_recvfrom(&udp, m, sizeof m, &a, &port)) >= 0) {
            if (n != 64 || a != PEER_ADDR || port != ECHO_PORT)
                fail("an echo reply differs");
            uint64_t t;
            memcpy(&t, m, 8);
            if (measuring) {
                if (rtt_n == rtt_cap)
                    rtt = realloc(rtt, (rtt_cap = rtt_cap ? 2 * rtt_cap : 1024) * sizeof *rtt);
                rtt[rtt_n++] = now - t;
            }
        }
        ss_sock_wait_prepare(&udp, SS_WAIT_RX);
    }
}

static void ping(void)
{
    uint8_t m[64] = {0};
    memcpy(m, &now, 8);
    ss_sock_sendto(&udp, PEER_ADDR, ECHO_PORT, m, sizeof m);
    ping_at = now + 10 * MS;
}

/* Why the chip holds fewer of the host's frames than a release could free. */
static enum cause cause_now(void)
{
    if (busy_until > now && writing && last_stop != S_SENDER)
        return C_WRITING;
    if (busy_until <= now && woken)
        return C_WAKE;
    if (last_stop == S_Q || last_stop == S_BUFFERS) {
        unsigned used = chip_in_use();
        if (last_stop == S_Q && used >= opt_q)
            return C_Q;
        if (last_stop == S_BUFFERS && CHIP_BUFFERS - used <= CHIP_RESERVE)
            return C_BUFFERS;
        return C_UNLEARNED;
    }
    if (last_stop == S_XFER)
        return C_WRITING;
    struct stcp_conn *c = bulk_s ? net_sock_tcp(bulk_s) : NULL;
    if (!c)
        return C_OTHER;
    struct stcp_info i;
    stcp_info(c, &i);
    if (i.in_flight + i.mss > i.cwnd)
        return C_CWND;
    if (i.in_flight + i.mss > i.snd_wnd)
        return C_PEER_WND;
    if (stcp_tx_used(c) <= i.in_flight)
        return C_EMPTY;
    return C_OTHER;
}

/* The peer. */
static struct stcp_stack *peer;
static struct stcp_conn *peer_bulk;
static struct stcp_listener *peer_lst;
static uint64_t peer_deadline = UINT64_MAX;
static uint32_t last_ack;
static bool peer_connect_due;

static void to_ap(struct pkt *p) { push(p, K_AP, now + WIRE); }

static void peer_ip(const uint8_t dmac[6], uint32_t dst, uint8_t proto, const uint8_t *payload, size_t len)
{
    struct pkt *p = pkt_new();
    uint8_t *f = p->data, *ip = f + 14;
    static uint16_t id;
    memcpy(f, dmac, 6);
    memcpy(f + 6, peer_mac, 6);
    wr16(f + 12, 0x0800);
    ip[0] = 0x45;
    wr16(ip + 2, (uint32_t)(20 + len));
    wr16(ip + 4, id++);
    ip[8] = 64;
    ip[9] = proto;
    wr32(ip + 12, PEER_ADDR);
    wr32(ip + 16, dst);
    wr16(ip + 10, stcp_csum_fold(stcp_csum_add(0, ip, 20)));
    memcpy(ip + 20, payload, len);
    p->len = (uint16_t)(34 + len);
    to_ap(p);
}

static void peer_udp(const uint8_t dmac[6], uint32_t dst, uint16_t sport, uint16_t dport, const uint8_t *d, size_t n)
{
    uint8_t u[MAXF];
    wr16(u, sport);
    wr16(u + 2, dport);
    wr16(u + 4, (uint32_t)(8 + n));
    wr16(u + 6, 0);
    memcpy(u + 8, d, n);
    uint32_t sum = (PEER_ADDR >> 16) + (PEER_ADDR & 0xffff) + (dst >> 16) + (dst & 0xffff) + 17 + (uint32_t)(8 + n);
    uint16_t c = stcp_csum_fold(stcp_csum_add(sum, u, 8 + n));
    wr16(u + 6, c ? c : 0xffff);
    peer_ip(dmac, dst, 17, u, 8 + n);
}

static void peer_pull(void)
{
    uint8_t seg[MAXF];
    uint32_t src, dst;
    size_t n;
    while ((n = stcp_output_reset(peer, seg, 1480, &src, &dst)))
        peer_ip(board_mac, dst, 6, seg, n);
    struct stcp_conn *c;
    while ((c = stcp_pending(peer)))
        if ((n = stcp_output(c, seg, 1480, us()))) {
            stcp_addresses(c, &src, &dst);
            peer_ip(board_mac, dst, 6, seg, n);
        }
}

static void peer_app(void)
{
    if (!peer_bulk && peer_lst)
        peer_bulk = stcp_accept(peer_lst);
    if (peer_connect_due && !peer_bulk) {
        struct stcp_open o = {.local_addr = PEER_ADDR, .remote_addr = BOARD_ADDR, .local_port = 40000,
                              .remote_port = BULK_PORT, .tx_size = 4 << 20, .rx_size = 4 << 20, .mtu = 1500};
        peer_bulk = stcp_connect(peer, &o, us());
        peer_connect_due = false;
    }
    if (!peer_bulk)
        return;
    if (opt_download) {
        if (stcp_state(peer_bulk) < STCP_ESTABLISHED)
            return;
        uint8_t *p1, *p2;
        size_t n1, n2, room = stcp_tx_reserve(peer_bulk, &p1, &n1, &p2, &n2);
        for (size_t i = 0; i < n1; i++)
            p1[i] = pattern(peer_written + i);
        for (size_t i = 0; i < n2; i++)
            p2[i] = pattern(peer_written + n1 + i);
        stcp_tx_commit(peer_bulk, room);
        peer_written += room;
    } else {
        const uint8_t *p1, *p2;
        size_t n1, n2, n = stcp_rx_peek(peer_bulk, &p1, &n1, &p2, &n2);
        for (size_t i = 0; i < n; i++)
            if ((i < n1 ? p1[i] : p2[i - n1]) != pattern(peer_read + i))
                fail("an uploaded byte differs");
        stcp_rx_consume(peer_bulk, n);
        peer_read += n;
    }
}

static void peer_dhcp(const uint8_t *d, size_t n)
{
    if (n < 240 || d[0] != 1 || rd32(d + 236) != 0x63825363)
        return;
    unsigned type = 0;
    for (size_t i = 240; i + 1 < n && d[i] != 255;)
        if (d[i] == 0)
            i++;
        else {
            if (d[i] == 53 && i + 2 < n)
                type = d[i + 2];
            i += 2u + d[i + 1];
        }
    if (type != 1 && type != 3)
        return;
    uint8_t m[300] = {2, 1, 6};
    memcpy(m + 4, d + 4, 4);         /* xid */
    memcpy(m + 10, d + 10, 2);       /* flags */
    wr32(m + 16, BOARD_ADDR);        /* yiaddr */
    memcpy(m + 28, d + 28, 16);      /* chaddr */
    wr32(m + 236, 0x63825363);
    uint8_t *o = m + 240;
    *o++ = 53, *o++ = 1, *o++ = type == 1 ? 2 : 5;
    *o++ = 54, *o++ = 4, wr32(o, PEER_ADDR), o += 4;
    *o++ = 51, *o++ = 4, wr32(o, 3600), o += 4;
    *o++ = 1, *o++ = 4, wr32(o, 0xffffff00u), o += 4;
    *o++ = 3, *o++ = 4, wr32(o, PEER_ADDR), o += 4;
    *o++ = 6, *o++ = 4, wr32(o, PEER_ADDR), o += 4;
    *o++ = 255;
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    peer_udp(bcast, 0xffffffffu, 67, 68, m, (size_t)(o - m));
}

static void peer_dns(uint32_t src, uint16_t sport, const uint8_t *d, size_t n)
{
    if (n < 17 || (d[2] & 0x80) || rd16(d + 4) != 1)
        return;
    size_t i = 12;
    while (i < n && d[i])
        i += 1u + d[i];
    i += 5; /* The root label, type and class. */
    if (i > n || i + 16 > MAXF - 64)
        return;
    uint8_t m[MAXF];
    memcpy(m, d, i);
    m[2] = 0x81, m[3] = 0x80;
    wr16(m + 6, 1), wr16(m + 8, 0), wr16(m + 10, 0);
    uint8_t *a = m + i;
    wr16(a, 0xc00c), wr16(a + 2, 1), wr16(a + 4, 1), wr32(a + 6, 3600), wr16(a + 10, 4), wr32(a + 12, PEER_ADDR);
    peer_udp(board_mac, src, 53, sport, m, i + 16);
}

static void peer_rx(struct pkt *p)
{
    const uint8_t *f = p->data;
    st.peer_frames++;
    if (rd16(f + 12) == 0x0806) {
        const uint8_t *a = f + 14;
        if (rd16(a + 6) == 1 && rd32(a + 24) == PEER_ADDR) {
            uint8_t r[28];
            wr16(r, 1), wr16(r + 2, 0x0800), r[4] = 6, r[5] = 4, wr16(r + 6, 2);
            memcpy(r + 8, peer_mac, 6), wr32(r + 14, PEER_ADDR), memcpy(r + 18, a + 8, 10);
            struct pkt *q = pkt_new();
            memcpy(q->data, a + 8, 6), memcpy(q->data + 6, peer_mac, 6), wr16(q->data + 12, 0x0806);
            memcpy(q->data + 14, r, 28);
            q->len = 42;
            to_ap(q);
        }
        free(p);
        return;
    }
    const uint8_t *ip = f + 14;
    size_t ihl = (ip[0] & 15) * 4u, len = rd16(ip + 2) - ihl;
    uint32_t src = rd32(ip + 12), dst = rd32(ip + 16);
    const uint8_t *l4 = ip + ihl;
    if (ip[9] == 17) {
        if (stcp_csum_fold(stcp_csum_add((src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + 17 +
                                             (uint32_t)len, l4, len)) != 0 && rd16(l4 + 6))
            fail("a UDP checksum from the board is wrong");
        uint16_t sport = rd16(l4), dport = rd16(l4 + 2);
        if (dport == 67)
            peer_dhcp(l4 + 8, len - 8);
        else if (dport == 53)
            peer_dns(src, sport, l4 + 8, len - 8);
        else if (dport == ECHO_PORT)
            peer_udp(board_mac, src, ECHO_PORT, sport, l4 + 8, len - 8);
    } else if (ip[9] == 6) {
        if (stcp_checksum(src, dst, l4, len))
            fail("a TCP checksum from the board is wrong");
        if (opt_download && rd16(l4) == BULK_PORT) {
            size_t doff = (l4[12] >> 4) * 4u;
            uint32_t ack = rd32(l4 + 8);
            /* An acknowledgement that does not advance: the window may differ, since the application reads on. */
            if ((l4[13] & 0x17) == 0x10 && len == doff && ack == last_ack && measuring)
                st.dup_acks++;
            /* An acknowledgement with SACK blocks: the board holds data beyond a gap (RFC 2018). */
            for (size_t o = 20; o < doff && measuring;) {
                if (l4[o] == 0 || o + 1 >= doff)
                    break;
                if (l4[o] == 1) {
                    o++;
                    continue;
                }
                if (l4[o] == 5) {
                    st.sack_acks++;
                    break;
                }
                o += l4[o + 1] ? l4[o + 1] : 1;
            }
            last_ack = ack;
        }
        stcp_input(peer, src, dst, l4, len, us());
    }
    free(p);
}

static void peer_step(void)
{
    peer_app();
    stcp_timers(peer, us());
    peer_pull();
    peer_app();
    peer_pull();
    uint64_t d = stcp_timers(peer, us());
    peer_deadline = d == UINT64_MAX ? UINT64_MAX : d * US;
}

/* The chip's releases, towards the air, and the access point's, towards the chip. */
static uint64_t next_gap(void) { return rndf() < PAUSE_P ? rndr(12 * MS, 49 * MS) : RELEASE_GAP; }

static void chip_do_release(void)
{
    unsigned n = (unsigned)rndr(RELEASE_MIN, RELEASE_MAX), have = (unsigned)chip_tx.n;
    unsigned carried = have < n ? have : n;
    if (measuring) {
        st.releases++;
        st.capacity += n;
        st.carried += carried;
        if (have < n)
            st.short_by[cause_now()] += n - have;
    }
    for (unsigned i = 0; i < carried; i++) {
        struct pkt *p = fifo_get(&chip_tx);
        uint64_t acked = p->written + rndr(1100 * US, 1400 * US);
        if (acked < now)
            acked = now;
        if (p->confirm) {
            struct pkt *c = pkt_new();
            c->confirm = true;
            push(c, K_CONFIRM, acked);
        }
        if (measuring)
            st.chip_frames++;
        /* The access point forwards in order. */
        static uint64_t last_at;
        uint64_t at = acked + rndr(1000 * US, 1600 * US);
        last_at = at > last_at ? at : last_at;
        push(p, K_PEER, last_at);
    }
    chip_release = chip_tx.n ? now + next_gap() : UINT64_MAX;
    if (!chip_tx.n && measuring) {
        empty_since = now; /* The chip holds none of the host's frames, and no release is due until one enters. */
        empty_cause = cause_now();
    }
}

static void chip_rx_put(struct pkt *p)
{
    if (!chip_rx.n) {
        request_pass(now + 5 * US); /* The card interrupt, its handler and the task's wake. */
        woken = true;
    }
    fifo_put(&chip_rx, p);
}

static void ap_do_release(void)
{
    unsigned n = (unsigned)rndr(RELEASE_MIN, RELEASE_MAX);
    struct fifo again = {0};
    for (; n && ap_q.n && chip_in_use() < CHIP_BUFFERS; n--) {
        struct pkt *p = fifo_get(&ap_q);
        if (opt_resend > 0 && !p->resent && p->data[0] == board_mac[0] && rndf() < opt_resend) {
            p->resent = true; /* Lost on the air: the access point sends it again in its next release. */
            if (measuring)
                st.resends++;
            fifo_put(&again, p);
            continue;
        }
        p->resent = false;
        chip_rx_put(p);
    }
    while (again.n)
        fifo_front(&ap_q, fifo_get(&again));
    free(again.v);
    ap_release = ap_q.n ? now + next_gap() : UINT64_MAX;
}

static void ap_put(struct pkt *p)
{
    if (ap_q.n >= AP_QUEUE) {
        if (measuring)
            st.ap_drops++;
        free(p);
        return;
    }
    /* Unicast frames carry TID 0's sequence; group frames are not QoS frames and have none. */
    p->seq = p->data[0] & 1 ? 0xffff : (ap_seq++ & 0xfff);
    fifo_put(&ap_q, p);
    if (ap_release == UINT64_MAX)
        ap_release = now + RELEASE_GAP;
}

/* One pass of the board's task: read received records, read the free count, choose frames, write them. */
static void board_pass(void)
{
    wake_at = UINT64_MAX;
    woken = false;
    uint64_t cpu = 16 * US, bus = 0;
    st.passes++;
    reorder_timers(&ro, us());
    unsigned nrx = 0;
    if (chip_rx.n) {
        size_t bytes = 0;
        bus += 1500; /* Receive status. */
        while (chip_rx.n) {
            struct pkt *p = fifo_peek(&chip_rx);
            size_t rec = (RECORD_HEADER + p->len + 3) & ~3u;
            if (bytes + rec > RX_XFER_BYTES)
                break;
            bytes += rec;
            fifo_get(&chip_rx);
            nrx++;
            if (p->confirm) {
                st.confirms++;
            } else if (opt_no_reorder || p->seq == 0xffff) {
                net_rx(net, p->data, p->len, us());
            } else {
                reorder_rx(&ro, 0, p->seq, p->data, p->len, us());
            }
            free(p);
        }
        bus += 3 * US + (bytes + 511) / 512 * 512 * 15 * US / 1536;
        net_rx_end(net, us());
        if (measuring) {
            st.reads++;
            st.per_read[nrx]++;
            st.rx_frames += nrx;
        }
    }
    bus += 1500; /* The free count. */
    xfer_n = 0;
    uint64_t next = net_pass(net, us());
    unsigned ntx = xfer_n;
    writing = ntx;
    if (ntx == room_given && ntx)
        last_stop = ntx == XFER_FRAMES && room_q > XFER_FRAMES && room_buf > XFER_FRAMES ? S_XFER
                    : room_q <= room_buf                                                ? S_Q
                                                                                        : S_BUFFERS;
    else
        last_stop = room_given == 0 ? (room_q == 0 ? S_Q : S_BUFFERS) : S_SENDER;
    cpu += (uint64_t)(4200 * (nrx + ntx));
    if (ntx) {
        size_t bytes = 0;
        for (unsigned i = 0; i < ntx; i++)
            bytes += (RECORD_HEADER + xfer[i]->len + 3) & ~3u;
        bus += 3 * US + (bytes + 511) / 512 * 512 * 15 * US / 1536;
    }
    bus += 1500; /* Receive status after the write. */
    busy_until = now + cpu + bus;
    for (unsigned i = 0; i < ntx; i++) {
        xfer[i]->written = busy_until;
        xfer[i]->confirm = !opt_no_confirm && i == ntx - 1;
        push(xfer[i], K_ENTER, busy_until);
    }
    if (measuring) {
        st.tx_frames += ntx;
        st.busy_ns += cpu + bus;
        st.bus_ns += bus;
        if (last_stop == S_XFER)
            st.write_full++;
    }
    if (last_stop == S_XFER)
        request_pass(busy_until);
    if (next != UINT64_MAX)
        request_pass(next * US);
    uint64_t r = reorder_deadline(&ro);
    if (r != UINT64_MAX)
        request_pass(r * US);
}

/* The board's setup, then its traffic: DHCP, DNS, an idle period, then the flows. */
static int phase;
static uint64_t phase_at = UINT64_MAX, t_dhcp, t_dns, measure_from, idle_from_passes;
static uint32_t resolved;

static void resolved_cb(void *ctx, uint32_t addr)
{
    (void)ctx;
    resolved = addr;
    t_dns = now;
}

static void attach(struct ss_sock *a, struct net_sock *s)
{
    uint8_t *tx, *rx;
    struct ss_shared *sh = net_sock_shared(s, &tx, &rx);
    ss_sock_attach(a, sh, tx, rx, kernel_call, s);
}

static void controller(void)
{
    if (phase == 0 && net_address(net)) {
        if (net_address(net) != BOARD_ADDR)
            fail("DHCP leased the wrong address");
        t_dhcp = now;
        phase = 1;
        net_resolve(net, "peer.example", resolved_cb, NULL, us());
        request_pass(now);
    }
    if (phase == 1 && t_dns) {
        if (resolved != PEER_ADDR)
            fail("DNS resolved the wrong address");
        /* Nothing is due: an idle task must not wake (design 3.6, Idle). */
        phase = 2;
        phase_at = now + 2000 * MS;
        idle_from_passes = st.passes;
    }
    if (phase == 2 && now >= phase_at) {
        st.idle_passes = st.passes - idle_from_passes;
        phase = 3;
        phase_at = UINT64_MAX;
        struct net_sock_opts o = {.nodelay = true};
        udp_s = net_udp_open(net, 0, &o);
        if (!udp_s)
            fail("no UDP socket");
        attach(&udp, udp_s);
        udp_attached = true;
        ping_at = now;
        struct net_sock_opts b = {0};
        if (opt_download) {
            b.rx_size = 4 << 20;
            lst_s = net_tcp_listen(net, BULK_PORT, &b, 4);
            attach(&lst, lst_s);
            lst_attached = true;
            peer_connect_due = true;
            peer_step();
        } else {
            b.tx_size = 4 << 20;
            bulk_s = net_tcp_connect(net, resolved, BULK_PORT, &b, us());
            if (!bulk_s)
                fail("connect");
            attach(&bulk, bulk_s);
            bulk_attached = true;
        }
        app_at = now;
        request_pass(now);
        measure_from = now + 1000 * MS;
    }
}

static int cmp64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--q") && i + 1 < argc)
            opt_q = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--download"))
            opt_download = true;
        else if (!strcmp(argv[i], "--resend") && i + 1 < argc)
            opt_resend = atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-reorder"))
            opt_no_reorder = true;
        else if (!strcmp(argv[i], "--no-confirm"))
            opt_no_confirm = true;
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
            opt_seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            rng ^= strtoull(argv[++i], NULL, 0) * 0x9e3779b97f4a7c15ull;
        else {
            fprintf(stderr, "usage: %s [--q N] [--download] [--resend P] [--no-reorder] [--no-confirm] "
                            "[--seconds S] [--seed N]\n", argv[0]);
            return 2;
        }
    }
    if (opt_q > CHIP_BUFFERS - CHIP_RESERVE)
        opt_q = CHIP_BUFFERS - CHIP_RESERVE; /* No cap: the reserve alone limits. */

    struct net_env env = {.alloc = xalloc, .release = xfree, .wake_app = wake_app, .wake_task = wake_task,
                          .secret = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}};
    dev = (struct net_dev){.ops = &dev_ops, .mtu = 1500, .rx_burst = RX_XFER_BYTES};
    memcpy(dev.mac, board_mac, 6);
    net = net_create(&env, &dev, NULL);
    /* The vendor's window and timeout (vendor:aicwf_txrxif.h:191-193). */
    reorder_init(&ro, 50000, MAXF, deliver, NULL, xalloc, xfree);
    struct stcp_env penv = {.alloc = xalloc, .release = xfree, .secret = {9, 9, 9}};
    /* The peer stands for a wired host with a loss-based congestion control, as the Linux hosts the board was
     * measured against. The download's count of SACKs for each resent frame is compared across runs, and a BBR sender
     * adds SACKs of its own: it loses three to five times the segments at the access point's queue that NewReno does
     * (docs/network-tcp.md). */
    struct stcp_params pparams;
    stcp_params_default(&pparams);
    pparams.cc = STCP_CC_NEWRENO;
    peer = stcp_stack_create(&penv, &pparams);
    struct stcp_open lo = {.local_addr = PEER_ADDR, .local_port = BULK_PORT, .tx_size = 4 << 20, .rx_size = 4 << 20,
                           .mtu = 1500};
    if (!opt_download)
        peer_lst = stcp_listen(peer, &lo, 4);
    net_dhcp_start(net, 0);
    request_pass(0);

    uint64_t end = (uint64_t)((opt_seconds + 3) * 1e9);
    while (now < end) {
        uint64_t pass_at = wake_at == UINT64_MAX ? UINT64_MAX : (wake_at > busy_until ? wake_at : busy_until);
        uint64_t t = heap_n ? heap[0]->at : UINT64_MAX;
        uint64_t cands[] = {chip_release, ap_release, pass_at, app_at, ping_at, peer_deadline, phase_at};
        int which = -1;
        for (int k = 0; k < (int)(sizeof cands / sizeof *cands); k++)
            if (cands[k] < t || (cands[k] == t && which < 0 && !heap_n))
                t = cands[k], which = k;
        if (t == UINT64_MAX)
            fail("nothing left to happen");
        now = t;
        if (!measuring && measure_from && now >= measure_from) {
            measuring = true;
            measured_from_bytes = opt_download ? board_read : peer_read;
        }
        if (which < 0) {
            struct pkt *p = pop();
            switch (p->kind) {
            case K_ENTER:
                fifo_put(&chip_tx, p);
                if (chip_release == UINT64_MAX) {
                    chip_release = now + RELEASE_GAP;
                    if (empty_since)
                        st.empty_ns[empty_cause] += now - empty_since;
                    empty_since = 0;
                }
                break;
            case K_CONFIRM:
                p->seq = 0xffff;
                chip_rx_put(p);
                break;
            case K_PEER:
                peer_rx(p);
                peer_step();
                break;
            case K_AP:
                ap_put(p);
                break;
            }
            continue;
        }
        switch (which) {
        case 0:
            chip_do_release();
            break;
        case 1:
            ap_do_release();
            break;
        case 2:
            board_pass();
            controller();
            break;
        case 3:
            app_run();
            break;
        case 4:
            ping();
            break;
        case 5:
            peer_step();
            break;
        case 6:
            controller();
            break;
        }
    }

    double secs = (double)(now - measure_from) / 1e9;
    uint64_t bytes = (opt_download ? board_read : peer_read) - measured_from_bytes;
    printf("%s, Q %u%s%s, resend %.3g: %.1f Mbit/s over %.1f s, verified\n", opt_download ? "download" : "upload",
           opt_q, opt_no_confirm ? ", no confirmations" : "", opt_no_reorder ? ", no reordering" : "", opt_resend,
           (double)bytes * 8 / secs / 1e6, secs);
    printf("setup: DHCP lease at %.1f ms, DNS answer at %.1f ms, %" PRIu64 " passes in 2 s idle\n",
           (double)t_dhcp / 1e6, (double)t_dns / 1e6, st.idle_passes);
    if (!opt_download) {
        printf("chip: %.0f frames/s sent; releases could free %.0f frames/s and freed %.1f%% of that\n",
               (double)st.chip_frames / secs, (double)st.capacity / secs,
               st.capacity ? 100.0 * (double)st.carried / (double)st.capacity : 0);
        uint64_t lost = st.capacity - st.carried;
        printf("release capacity unused, by cause:");
        for (int c = 0; c < C_COUNT; c++)
            if (st.short_by[c])
                printf(" %s %.1f%%;", cause_name[c], 100.0 * (double)st.short_by[c] / (double)st.capacity);
        printf(" total %.1f%%\n", st.capacity ? 100.0 * (double)lost / (double)st.capacity : 0);
        uint64_t empty = 0;
        printf("chip empty of the host's frames, by cause:");
        for (int c = 0; c < C_COUNT; c++)
            if (st.empty_ns[c]) {
                empty += st.empty_ns[c];
                printf(" %s %.1f%%;", cause_name[c], 100.0 * (double)st.empty_ns[c] / 1e9 / secs);
            }
        printf(" total %.1f%% of the time\n", 100.0 * (double)empty / 1e9 / secs);
    } else {
        size_t med = 0;
        uint64_t half = (st.reads + 1) / 2, acc = 0;
        for (; med < sizeof st.per_read / sizeof *st.per_read && acc + st.per_read[med] < half; med++)
            acc += st.per_read[med];
        printf("receive: %.0f frames/s, %.0f reads/s, %zu records per read at the median; access point drops %" PRIu64
               "\n", (double)st.rx_frames / secs, (double)st.reads / secs, med, st.ap_drops);
        printf("reordering: %" PRIu64 " frames resent; the board sent %" PRIu64 " duplicate ACKs and %" PRIu64
               " ACKs with SACK blocks (%.2f per resend); store held %" PRIu64 ", late %" PRIu64 ", gaps skipped %" PRIu64
               "\n", st.resends, st.dup_acks, st.sack_acks, st.resends ? (double)st.sack_acks / (double)st.resends : 0,
               ro.held_frames, ro.late_frames, ro.skipped_gaps);
        struct stcp_info pi;
        stcp_info(peer_bulk, &pi);
        printf("peer's TCP: %" PRIu64 " segments retransmitted, %" PRIu64 " fast recoveries (%" PRIu64 " undone), %" PRIu64
               " timeouts\n", pi.retransmits, pi.fast_recoveries, pi.undone, pi.rto_events);
    }
    printf("task: %.0f passes/s, %.2f frames written and %.2f read per pass, busy %.1f%% (bus %.1f%%); "
           "%" PRIu64 " writes of 64 frames; %" PRIu64 " confirmations\n",
           (double)st.passes / ((double)now / 1e9), st.passes ? (double)st.tx_frames / (double)st.passes : 0,
           st.passes ? (double)st.rx_frames / (double)st.passes : 0, 100.0 * (double)st.busy_ns / 1e9 / secs,
           100.0 * (double)st.bus_ns / 1e9 / secs, st.write_full, st.confirms);
    qsort(rtt, rtt_n, sizeof *rtt, cmp64);
    if (!rtt_n)
        fail("no echo replies");
    printf("UDP echo beside the bulk flow: %zu replies, round trip p50 %.2f ms, p99 %.2f ms\n", rtt_n,
           (double)rtt[rtt_n / 2] / 1e6, (double)rtt[(rtt_n - 1) * 99 / 100] / 1e6);
    struct net_stats ns;
    net_stats(net, &ns);
    printf("net: %" PRIu64 " frames to lwIP, %" PRIu64 " from lwIP, %" PRIu64 " control drops, %" PRIu64
           " ARP waits, %" PRIu64 " unroutable\n", ns.to_lwip, ns.from_lwip, ns.control_dropped, ns.arp_waits,
           ns.unroutable);

    net_destroy(net);
    reorder_fini(&ro);
    stcp_stack_destroy(peer);
    while (heap_n)
        free(pop());
    free(heap);
    for (struct fifo *f = &chip_tx; f; f = f == &chip_tx ? &chip_rx : f == &chip_rx ? &ap_q : NULL)
        while (f->n)
            free(fifo_get(f));
    free(chip_tx.v), free(chip_rx.v), free(ap_q.v), free(rtt), free(reserved);
    return 0;
}
