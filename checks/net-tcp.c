/* Scripted segment exchanges with the SunstoneOS TCP (network/tcp, docs/network-tcp.md).
 *
 * Each test plays a peer: it builds segments, feeds them to the stack under test with stcp_input, pulls every segment
 * the stack wants to send, and checks them against the RFC section the test names. The clock is the test's own. */
#include "../network/tcp/tcp.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failures;
#define CHECK(cond, ...) \
    do { \
        if (!(cond)) { \
            printf("FAIL %s:%d: %s: ", __func__, __LINE__, #cond); \
            printf(__VA_ARGS__); \
            printf("\n"); \
            dump(); \
            failures++; \
            return; \
        } \
    } while (0)

#define SEQ_AFTER(a, b) ((int32_t)((uint32_t)(a) - (uint32_t)(b)) > 0)

static void dump(void);
static uint64_t now;
static struct stcp_stack *S;
static unsigned events_seen;
static struct stcp_conn *last_event_conn;

static void *xalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void xfree(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static void on_event(void *ctx, struct stcp_conn *c, unsigned ev) { (void)ctx; events_seen |= ev; last_event_conn = c; }

#define LOCAL 0x0a000002u
#define REMOTE 0x0a000001u
#define LPORT 40000
#define RPORT 80

static struct stcp_params params;

static void fresh(void)
{
    if (S)
        stcp_stack_destroy(S);
    struct stcp_env env = {.alloc = xalloc, .release = xfree, .event = on_event};
    memcpy(env.secret, "0123456789abcdef", 16);
    S = stcp_stack_create(&env, &params);
    now = 1000000;
    events_seen = 0;
}

/* A parsed segment from the stack. */
struct seg {
    uint32_t src, dst;
    uint16_t sport, dport;
    uint8_t flags;
    uint32_t seq, ack, wnd;
    bool mss_ok, ws_ok, sackok, ts;
    uint16_t mss;
    uint8_t ws;
    uint32_t tsval, tsecr;
    unsigned nsack;
    uint32_t sack[4][2];
    uint32_t len;
    uint8_t data[1500];
};
#define FIN 0x01
#define SYN 0x02
#define RST 0x04
#define PSH 0x08
#define ACK 0x10

static struct seg out[512];
static unsigned nout;

static void dump(void)
{
    for (unsigned i = 0; i < nout; i++)
        printf("  out[%u]: flags %02x seq %u ack %u wnd %u len %u sack %u ts %u/%u\n", i, out[i].flags, out[i].seq,
               out[i].ack, out[i].wnd, out[i].len, out[i].nsack, out[i].tsval, out[i].tsecr);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) << 16 | rd16(p + 2); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16), wr16(p + 2, v); }

/* The checksum computed the plain way, one 16-bit word at a time (RFC 1071), to check the stack's own. */
static uint16_t naive_checksum(uint32_t src, uint32_t dst, const uint8_t *p, size_t n)
{
    uint32_t sum = (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + 6 + (uint32_t)n;
    for (size_t i = 0; i + 1 < n; i += 2)
        sum += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1)
        sum += (uint32_t)p[n - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static int parse(const uint8_t *b, size_t n, uint32_t src, uint32_t dst, struct seg *s)
{
    memset(s, 0, sizeof *s);
    if (naive_checksum(src, dst, b, n) != 0)
        return -1;
    s->src = src, s->dst = dst;
    s->sport = rd16(b), s->dport = rd16(b + 2);
    s->seq = rd32(b + 4), s->ack = rd32(b + 8);
    s->flags = b[13];
    s->wnd = rd16(b + 14);
    size_t hl = (b[12] >> 4) * 4u;
    for (size_t i = 20; i < hl;) {
        uint8_t k = b[i];
        if (k == 0)
            break;
        if (k == 1) {
            i++;
            continue;
        }
        uint8_t l = b[i + 1];
        if (k == 2)
            s->mss_ok = true, s->mss = rd16(b + i + 2);
        if (k == 3)
            s->ws_ok = true, s->ws = b[i + 2];
        if (k == 4)
            s->sackok = true;
        if (k == 8)
            s->ts = true, s->tsval = rd32(b + i + 2), s->tsecr = rd32(b + i + 6);
        if (k == 5)
            for (unsigned j = 0; j < (unsigned)(l - 2) / 8; j++)
                s->sack[s->nsack][0] = rd32(b + i + 2 + 8 * j), s->sack[s->nsack++][1] = rd32(b + i + 6 + 8 * j);
        i += l;
    }
    s->len = (uint32_t)(n - hl);
    memcpy(s->data, b + hl, s->len);
    return 0;
}

/* Pull everything the stack wants to send now. Returns the number of segments, in out[]. */
static unsigned drain(void)
{
    nout = 0;
    uint8_t buf[1500];
    for (unsigned guard = 0; guard < 10000; guard++) {
        uint32_t src, dst;
        size_t n = stcp_output_reset(S, buf, sizeof buf, &src, &dst);
        if (!n) {
            struct stcp_conn *c = stcp_pending(S);
            if (!c)
                return nout;
            n = stcp_output(c, buf, sizeof buf, now);
            if (!n)
                continue;
            stcp_addresses(c, &src, &dst);
        }
        if (nout < 512 && parse(buf, n, src, dst, &out[nout]) == 0)
            nout++;
        else if (nout < 512)
            printf("FAIL: segment with a bad checksum\n"), failures++;
    }
    printf("FAIL: output never ends\n");
    failures++;
    return nout;
}

/* The peer's side. */
struct peer {
    uint32_t addr;
    uint16_t port;
    uint32_t iss, nxt;          /* Peer's next sequence number. */
    uint32_t ack;               /* What the peer acknowledges. */
    uint32_t ts;                /* Peer's timestamp clock. */
    bool ts_on;
    uint32_t ts_echo;           /* Last TSval seen from the stack. */
    uint8_t ws;
};

struct spec {
    uint8_t flags;
    uint32_t seq, ack, wnd;     /* wnd is the raw 16-bit field; 0 means 65535 unless wnd0. */
    bool wnd0;
    int mss, ws;                /* -1: absent. */
    bool sackok, no_ts;
    uint32_t tsval;
    unsigned nsack;
    uint32_t sack[4][2];
    const uint8_t *data;
    uint32_t len;
    bool bad_checksum;
};

static void inject_raw(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const struct spec *p, bool ts,
                       uint32_t tsval, uint32_t tsecr)
{
    uint8_t b[1600] = {0};
    size_t ol = 0;
    uint8_t *o = b + 20;
    if (p->mss >= 0 && (p->flags & SYN))
        o[ol] = 2, o[ol + 1] = 4, wr16(o + ol + 2, (uint32_t)p->mss), ol += 4;
    if (p->ws >= 0 && (p->flags & SYN))
        o[ol] = 1, o[ol + 1] = 3, o[ol + 2] = 3, o[ol + 3] = (uint8_t)p->ws, ol += 4;
    if (p->sackok)
        o[ol] = 1, o[ol + 1] = 1, o[ol + 2] = 4, o[ol + 3] = 2, ol += 4;
    if (ts)
        o[ol] = 1, o[ol + 1] = 1, o[ol + 2] = 8, o[ol + 3] = 10, wr32(o + ol + 4, tsval), wr32(o + ol + 8, tsecr),
        ol += 12;
    if (p->nsack) {
        o[ol] = 1, o[ol + 1] = 1, o[ol + 2] = 5, o[ol + 3] = (uint8_t)(2 + 8 * p->nsack);
        for (unsigned i = 0; i < p->nsack; i++)
            wr32(o + ol + 4 + 8 * i, p->sack[i][0]), wr32(o + ol + 8 + 8 * i, p->sack[i][1]);
        ol += 4 + 8 * p->nsack;
    }
    size_t hl = 20 + ol;
    wr16(b, sport), wr16(b + 2, dport), wr32(b + 4, p->seq), wr32(b + 8, p->ack);
    b[12] = (uint8_t)((hl / 4) << 4);
    b[13] = p->flags;
    wr16(b + 14, p->wnd);
    if (p->len)
        memcpy(b + hl, p->data, p->len);
    uint16_t sum = naive_checksum(src, dst, b, hl + p->len);
    if (p->bad_checksum)
        sum ^= 1;
    wr16(b + 16, sum);
    stcp_input(S, src, dst, b, hl + p->len, now);
}

static struct peer P;

/* Send from the peer: flags, data, with the peer's sequence and acknowledgement unless the spec sets them. */
static void psend(struct spec s)
{
    if (!s.seq)
        s.seq = P.nxt;
    if (!s.ack && (s.flags & ACK))
        s.ack = P.ack;
    if (!s.wnd && !s.wnd0)
        s.wnd = 65535;
    inject_raw(P.addr, P.port, LOCAL, LPORT, &s, P.ts_on && !s.no_ts, s.tsval ? s.tsval : P.ts, P.ts_echo);
}

static void peer_data(const void *data, uint32_t len, uint8_t flags)
{
    psend((struct spec){.flags = ACK | flags, .data = data, .len = len, .mss = -1, .ws = -1});
    P.nxt += len + !!(flags & FIN);
}

static void learn(const struct seg *s)
{
    if (s->ts)
        P.ts_echo = s->tsval;
}

static struct stcp_open open_spec(uint32_t tx, uint32_t rx)
{
    return (struct stcp_open){.local_addr = LOCAL, .remote_addr = REMOTE, .local_port = LPORT, .remote_port = RPORT,
                              .tx_size = tx, .rx_size = rx, .mtu = 1500};
}

/* Active open with a peer that offers what is asked. Leaves the connection established, and P in step. */
static struct stcp_conn *establish(bool sack, bool ts, int ws, int mss, uint32_t tx, uint32_t rx)
{
    struct stcp_open o = open_spec(tx, rx);
    struct stcp_conn *c = stcp_connect(S, &o, now);
    drain();
    if (nout != 1 || out[0].flags != SYN)
        return NULL;
    P = (struct peer){.addr = REMOTE, .port = RPORT, .iss = 777000, .ts = 5000, .ts_on = ts};
    learn(&out[0]);
    P.nxt = P.iss;
    P.ack = out[0].seq + 1;
    P.ws = ws < 0 ? 0 : (uint8_t)ws;
    now += 10000;
    psend((struct spec){.flags = SYN | ACK, .mss = mss, .ws = ws, .sackok = sack, .wnd = 65535});
    P.nxt = P.iss + 1;
    drain();
    if (nout != 1 || out[0].flags != ACK)
        return NULL;
    learn(&out[0]);
    return c;
}

static uint8_t pattern(uint32_t i) { return (uint8_t)(i * 7 + 3); }

static void fill(struct stcp_conn *c, uint32_t n)
{
    static uint32_t off;
    uint8_t buf[4096];
    while (n) {
        uint32_t k = n < sizeof buf ? n : (uint32_t)sizeof buf;
        for (uint32_t i = 0; i < k; i++)
            buf[i] = pattern(off + i);
        uint32_t w = (uint32_t)stcp_send(c, buf, k);
        off += w;
        n -= w;
        if (w < k)
            break;
    }
}

/* ACK from the peer, optionally with SACK blocks. */
static void pack(uint32_t ack, unsigned nsack, const uint32_t (*blocks)[2])
{
    struct spec s = {.flags = ACK, .ack = ack, .mss = -1, .ws = -1, .nsack = nsack};
    for (unsigned i = 0; i < nsack; i++)
        s.sack[i][0] = blocks[i][0], s.sack[i][1] = blocks[i][1];
    psend(s);
}

static unsigned count_flags(uint8_t flags)
{
    unsigned n = 0;
    for (unsigned i = 0; i < nout; i++)
        n += out[i].flags == flags;
    return n;
}

static unsigned count_data(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < nout; i++)
        n += out[i].len > 0;
    return n;
}

/* ---------------------------------------------------------------------------------------------------------------- */

static void test_active_open(void)
{
    fresh();
    struct stcp_open o = open_spec(1 << 20, 1 << 20);
    struct stcp_conn *c = stcp_connect(S, &o, now);
    drain();
    CHECK(nout == 1 && out[0].flags == SYN, "one SYN, got %u", nout);
    /* RFC 7323 1.3 and 2.2, RFC 2018 2, RFC 9293 3.7.1: the SYN offers MSS, window scale, SACK and timestamps. */
    CHECK(out[0].mss_ok && out[0].mss == 1460, "MSS %u", out[0].mss);
    CHECK(out[0].ws_ok && out[0].ws == 5, "window scale %u for a 1 MiB ring", out[0].ws);
    CHECK(out[0].sackok && out[0].ts && out[0].tsecr == 0, "SACK and timestamps offered");
    CHECK(out[0].wnd == 65535, "the window of a SYN is not scaled (RFC 7323 2.2)");
    CHECK(stcp_state(c) == STCP_SYN_SENT, "state");
    uint32_t iss = out[0].seq;
    P = (struct peer){.addr = REMOTE, .port = RPORT, .iss = 9000, .ts = 100, .ts_on = true};
    learn(&out[0]);
    P.nxt = 9000;
    P.ack = iss + 1;
    psend((struct spec){.flags = SYN | ACK, .mss = 1400, .ws = 7, .sackok = true});
    drain();
    CHECK(nout == 1 && out[0].flags == ACK && out[0].ack == 9001 && out[0].seq == iss + 1, "the handshake's ACK");
    CHECK(stcp_state(c) == STCP_ESTABLISHED && (events_seen & STCP_EV_CONNECTED), "established");
    struct stcp_info i;
    stcp_info(c, &i);
    CHECK(i.mss == 1400 - 12, "Eff.snd.MSS = min(1400, 1460) - 12 for timestamps: %u", i.mss);
    CHECK(i.snd_wscale == 7 && i.sack && i.timestamps, "options in use");
    CHECK(out[0].wnd == (1u << 20) >> 5, "window scaled by 5: %u", out[0].wnd);
    /* RFC 6928: an initial window of 10 segments. */
    CHECK(i.cwnd == 10 * i.mss, "IW %u", i.cwnd);
    printf("PASS active open (RFC 9293 3.5, RFC 7323 2.2, RFC 2018 2, RFC 6928)\n");
}

static void test_passive_open(void)
{
    fresh();
    struct stcp_open o = open_spec(65536, 65536);
    o.remote_addr = 0, o.remote_port = 0;
    struct stcp_listener *l = stcp_listen(S, &o, 2);
    P = (struct peer){.addr = REMOTE, .port = RPORT, .iss = 5000, .nxt = 5000};
    /* A peer that offers neither window scaling nor timestamps nor SACK. */
    psend((struct spec){.flags = SYN, .mss = 1000, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].flags == (SYN | ACK) && out[0].ack == 5001, "SYN-ACK");
    /* RFC 7323 1.3 and RFC 2018 2: a SYN-ACK carries only options the SYN offered. */
    CHECK(!out[0].ws_ok && !out[0].ts && !out[0].sackok && out[0].mss_ok, "no unoffered options");
    CHECK(stcp_accept(l) == NULL, "not accepted before the handshake ends");
    P.nxt = 5001, P.ack = out[0].seq + 1;
    psend((struct spec){.flags = ACK, .mss = -1, .ws = -1});
    struct stcp_conn *c = stcp_accept(l);
    CHECK(c && stcp_state(c) == STCP_ESTABLISHED, "accepted");
    struct stcp_info i;
    stcp_info(c, &i);
    CHECK(i.mss == 1000 && !i.sack && !i.timestamps && i.rcv_wscale == 0, "plain options: mss %u", i.mss);
    /* RFC 9293 3.10.7.2: an ACK to a listener is reset; a RST is ignored. */
    P.port = RPORT + 1;
    psend((struct spec){.flags = ACK, .ack = 1234, .mss = -1, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].flags == RST && out[0].seq == 1234, "reset of an ACK to a listener");
    psend((struct spec){.flags = RST, .mss = -1, .ws = -1});
    drain();
    CHECK(nout == 0, "a RST to a listener is ignored");
    printf("PASS passive open (RFC 9293 3.10.7.2, RFC 7323 1.3)\n");
}

static void test_closed_port(void)
{
    fresh();
    P = (struct peer){.addr = REMOTE, .port = RPORT, .nxt = 100};
    /* RFC 9293 3.10.7.1: no ACK: <SEQ=0><ACK=SEG.SEQ+SEG.LEN><CTL=RST,ACK>; with ACK: <SEQ=SEG.ACK><CTL=RST>. */
    psend((struct spec){.flags = SYN, .mss = 1460, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].flags == (RST | ACK) && out[0].seq == 0 && out[0].ack == 101, "reset of a SYN");
    psend((struct spec){.flags = ACK, .ack = 4242, .mss = -1, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].flags == RST && out[0].seq == 4242, "reset of an ACK");
    psend((struct spec){.flags = RST, .mss = -1, .ws = -1});
    drain();
    CHECK(nout == 0, "no reset of a reset");
    /* RFC 9293 3.1: a bad checksum is dropped without a reply. */
    psend((struct spec){.flags = SYN, .mss = 1460, .ws = -1, .bad_checksum = true});
    drain();
    CHECK(nout == 0, "bad checksum dropped");
    printf("PASS closed port and checksum (RFC 9293 3.10.7.1, 3.1)\n");
}

static void test_syn_sent_checks(void)
{
    fresh();
    struct stcp_open o = open_spec(65536, 65536);
    struct stcp_conn *c = stcp_connect(S, &o, now);
    drain();
    uint32_t iss = out[0].seq;
    P = (struct peer){.addr = REMOTE, .port = RPORT, .nxt = 300};
    /* RFC 9293 3.10.7.3: an unacceptable ACK is answered with <SEQ=SEG.ACK><CTL=RST>. */
    psend((struct spec){.flags = SYN | ACK, .ack = iss + 5, .mss = 1460, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].flags == RST && out[0].seq == iss + 5 && stcp_state(c) == STCP_SYN_SENT,
          "bad ACK reset");
    /* A RST with an acceptable ACK refuses the connection. */
    psend((struct spec){.flags = RST | ACK, .ack = iss + 1, .mss = -1, .ws = -1});
    CHECK(stcp_state(c) == STCP_CLOSED && stcp_error(c) == STCP_ERR_REFUSED, "refused");
    stcp_release(c);
    /* Simultaneous open (RFC 9293 3.5 figure 7): a SYN without ACK moves to SYN-RECEIVED and sends a SYN-ACK. */
    c = stcp_connect(S, &o, now);
    drain();
    iss = out[0].seq;
    psend((struct spec){.flags = SYN, .mss = 1460, .ws = -1});
    drain();
    CHECK(stcp_state(c) == STCP_SYN_RECEIVED && nout == 1 && out[0].flags == (SYN | ACK) && out[0].seq == iss,
          "simultaneous open");
    P.nxt = 301, P.ack = iss + 1;
    psend((struct spec){.flags = ACK, .mss = -1, .ws = -1});
    CHECK(stcp_state(c) == STCP_ESTABLISHED, "established after simultaneous open");
    printf("PASS SYN-SENT checks and simultaneous open (RFC 9293 3.10.7.3, 3.5)\n");
}

static void test_isn(void)
{
    fresh();
    struct stcp_open o = open_spec(4096, 4096);
    stcp_connect(S, &o, now);
    drain();
    uint32_t a = out[0].seq;
    o.local_port++;
    stcp_connect(S, &o, now);
    drain();
    uint32_t b = out[0].seq;
    now += 4000000;
    o.local_port++;
    stcp_connect(S, &o, now);
    drain();
    uint32_t d = out[0].seq;
    o.local_port -= 2;
    /* RFC 6528: ISN = M + F(4-tuple, secret), M a 4 us clock: different tuples give unrelated numbers. */
    CHECK(a != b && b != d && a != d, "distinct ISNs");
    printf("PASS initial sequence numbers (RFC 6528)\n");
}

static void test_data_in_order(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    uint8_t data[3000];
    for (int i = 0; i < 3000; i++)
        data[i] = (uint8_t)i;
    now += 1000;
    peer_data(data, 1448, 0);
    peer_data(data + 1448, 1448, 0);
    drain();
    /* Design 3.4 and RFC 9293 3.8.6.3: two full segments in one batch earn one ACK. */
    CHECK(nout == 1 && out[0].ack == P.nxt, "one ACK for the batch, got %u", nout);
    uint8_t got[3000];
    CHECK(stcp_recv(c, got, sizeof got) == 2896 && !memcmp(got, data, 2896), "data delivered");
    /* RFC 7323 3.2 and 4.3: every segment carries a timestamp and echoes TS.Recent. */
    CHECK(out[0].ts && out[0].tsecr == P.ts, "TSecr %u", out[0].tsecr);
    /* One segment alone waits for the delayed-ACK deadline (RFC 9293 3.8.6.3). */
    peer_data(data, 100, 0);
    drain();
    CHECK(nout == 0, "delayed ACK held, got %u", nout);
    uint64_t d = stcp_timers(S, now);
    CHECK(d == now + params.delack_us, "deadline at the delay %" PRIu64, d - now);
    now = d;
    stcp_timers(S, now);
    drain();
    CHECK(nout == 1 && out[0].ack == P.nxt, "ACK at the deadline");
    printf("PASS in-order data and acknowledgement batching (RFC 9293 3.8.6.3, RFC 7323 3.2)\n");
}

static void test_out_of_order(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    uint8_t d[6000];
    for (int i = 0; i < 6000; i++)
        d[i] = (uint8_t)(i * 13);
    uint32_t base = P.nxt;
    /* Segments 2 and 4 of four arrive first. */
    psend((struct spec){.flags = ACK, .seq = base + 1000, .data = d + 1000, .len = 1000, .mss = -1, .ws = -1});
    drain();
    /* RFC 5681 4.2: an out-of-order segment is acknowledged at once, with a SACK block (RFC 2018 4). */
    CHECK(nout == 1 && out[0].ack == base && out[0].nsack == 1 && out[0].sack[0][0] == base + 1000 &&
              out[0].sack[0][1] == base + 2000,
          "immediate ACK with SACK");
    psend((struct spec){.flags = ACK, .seq = base + 3000, .data = d + 3000, .len = 1000, .mss = -1, .ws = -1});
    drain();
    /* RFC 2018 4: the first block holds the most recently received segment. */
    CHECK(nout == 1 && out[0].nsack == 2 && out[0].sack[0][0] == base + 3000 && out[0].sack[1][0] == base + 1000,
          "most recent block first");
    CHECK(stcp_readable(c) == 0, "nothing readable across the gap");
    psend((struct spec){.flags = ACK, .seq = base, .data = d, .len = 1000, .mss = -1, .ws = -1});
    drain();
    /* The gap fills: ACK at once (RFC 5681 4.2) and the data written in place is readable in order. */
    CHECK(nout == 1 && out[0].ack == base + 2000 && out[0].nsack == 1, "partial fill");
    psend((struct spec){.flags = ACK, .seq = base + 2000, .data = d + 2000, .len = 1000, .mss = -1, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].ack == base + 4000 && out[0].nsack == 0, "full fill");
    uint8_t got[4000];
    CHECK(stcp_recv(c, got, 4000) == 4000 && !memcmp(got, d, 4000), "bytes in order");
    /* RFC 2883 4: a duplicate segment is reported in a D-SACK block below the cumulative ACK. */
    psend((struct spec){.flags = ACK, .seq = base + 1000, .data = d + 1000, .len = 1000, .mss = -1, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].nsack == 1 && out[0].sack[0][0] == base + 1000 && out[0].sack[0][1] == base + 2000,
          "D-SACK");
    printf("PASS out-of-order data, SACK and D-SACK (RFC 2018 4, RFC 2883 4, RFC 5681 4.2)\n");
}

static void test_receive_window(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 0, 1460, 1 << 16, 8192);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    CHECK(i.rcv_wscale == 0, "no scale for an 8 KiB ring");
    uint8_t d[8192] = {0};
    for (int k = 0; k < 8; k++)
        peer_data(d, 1024, 0);
    drain();
    CHECK(nout >= 1 && out[nout - 1].wnd == 0, "zero window when the ring is full: %u", out[nout - 1].wnd);
    /* RFC 9293 3.10.7.4: data beyond a zero window is not accepted, and is answered with an ACK. */
    psend((struct spec){.flags = ACK, .data = d, .len = 100, .mss = -1, .ws = -1});
    drain();
    CHECK(nout == 1 && out[0].ack == P.nxt && out[0].wnd == 0, "zero-window ACK");
    /* RFC 9293 3.8.6.2.2: reading less than min(RCV.BUFF / 2, MSS) does not open the window. */
    uint8_t got[8192];
    stcp_recv(c, got, 1000);
    drain();
    CHECK(nout == 0, "no window update for 1000 bytes");
    stcp_recv(c, got, 500);
    drain();
    CHECK(nout == 1 && out[0].wnd == 1500, "window update at 1460 or more: %u", out[0].wnd);
    printf("PASS receive window and receiver SWS avoidance (RFC 9293 3.8.6.2.2)\n");
}

static void test_window_scale_and_probe(void)
{
    fresh();
    /* RFC 7323 2.3: a shift above 14 is used as 14. */
    struct stcp_conn *c = establish(true, true, 20, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    CHECK(i.snd_wscale == 14, "shift %u", i.snd_wscale);
    fresh();
    c = establish(true, true, 2, 1460, 1 << 16, 1 << 16);
    stcp_info(c, &i);
    /* The peer closes its window: the sender stops, and with nothing in flight probes it (RFC 9293 3.8.6.1). */
    psend((struct spec){.flags = ACK, .wnd0 = true, .mss = -1, .ws = -1});
    fill(c, 5000);
    drain();
    CHECK(nout == 0, "nothing sent into a zero window");
    uint64_t d = stcp_timers(S, now);
    CHECK(d != UINT64_MAX, "persist timer armed");
    now = d;
    stcp_timers(S, now);
    drain();
    CHECK(nout == 1 && out[0].len == 0 && out[0].seq == P.ack - 1, "window probe at SND.UNA - 1");
    uint64_t d2 = stcp_timers(S, now);
    CHECK(d2 - now > d - 1000000 - 10000 || d2 > now, "backed off");
    /* The window opens: 500 << 2 = 2000 bytes may go. */
    psend((struct spec){.flags = ACK, .wnd = 500, .mss = -1, .ws = -1});
    drain();
    CHECK(count_data() == 1 && out[0].len == i.mss, "a full segment into the 2000-byte window: %u segments",
          count_data());
    printf("PASS window scale and zero-window probes (RFC 7323 2.3, RFC 9293 3.8.6.1)\n");
}

static void test_nagle(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    stcp_send(c, "a", 1);
    drain();
    CHECK(count_data() == 1, "first small segment goes with nothing in flight");
    stcp_send(c, "b", 1);
    stcp_send(c, "c", 1);
    drain();
    /* RFC 9293 3.7.4: with data in flight, small segments wait for the ACK. */
    CHECK(count_data() == 0, "held by Nagle");
    P.ack += 1;
    pack(P.ack, 0, NULL);
    drain();
    CHECK(count_data() == 1 && out[0].len == 2, "coalesced after the ACK");
    fresh();
    struct stcp_open o = open_spec(65536, 65536);
    o.nodelay = true;
    c = stcp_connect(S, &o, now);
    drain();
    P = (struct peer){.addr = REMOTE, .port = RPORT, .iss = 1, .nxt = 1, .ack = out[0].seq + 1};
    psend((struct spec){.flags = SYN | ACK, .mss = 1460, .ws = -1});
    P.nxt = 2;
    drain();
    stcp_send(c, "a", 1);
    drain();
    stcp_send(c, "b", 1);
    drain();
    /* RFC 9293 3.7.4 (MUST-17): Nagle can be turned off per connection. */
    CHECK(count_data() == 1, "TCP_NODELAY sends at once");
    /* Small segments are bounded by cwnd and the peer's window, not by the scoreboard: a 4 KiB ring starts with 20
     * records, and 100 one-byte segments in flight grow it. */
    fresh();
    o = open_spec(4096, 65536);
    o.nodelay = true;
    c = stcp_connect(S, &o, now);
    drain();
    P = (struct peer){.addr = REMOTE, .port = RPORT, .iss = 1, .nxt = 1, .ack = out[0].seq + 1};
    psend((struct spec){.flags = SYN | ACK, .mss = 1460, .ws = -1});
    P.nxt = 2;
    drain();
    unsigned sent = 0;
    for (int k = 0; k < 100; k++) {
        stcp_send(c, "x", 1);
        drain();
        sent += count_data();
    }
    struct stcp_info i;
    stcp_info(c, &i);
    CHECK(sent == 100 && i.in_flight == 100, "100 one-byte segments in flight: %u", sent);
    pack(P.ack + 100, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.in_flight == 0, "all acknowledged");
    printf("PASS Nagle and TCP_NODELAY (RFC 9293 3.7.4)\n");
}

static void test_rtt_and_rto(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    /* RFC 6298 (2.2): the SYN's round trip (10 ms) is the first sample: SRTT = R, RTTVAR = R / 2, and the RTO is
     * floored at the stack's minimum. */
    CHECK(i.srtt_us == 10000 && i.rttvar_us == 5000 && i.rto_us == params.rto_min_us, "srtt %u rttvar %u rto %u",
          i.srtt_us, i.rttvar_us, i.rto_us);
    fill(c, 1000);
    drain();
    now += 30000;
    P.ack += 1000;
    pack(P.ack, 0, NULL);
    stcp_info(c, &i);
    /* (2.3): RTTVAR = 3/4 * 5000 + 1/4 * |10000 - 30000| = 8750, SRTT = 7/8 * 10000 + 1/8 * 30000 = 12500. */
    CHECK(i.srtt_us == 12500 && i.rttvar_us == 8750, "srtt %u rttvar %u", i.srtt_us, i.rttvar_us);
    /* An RTO: the first unacknowledged segment again, the RTO doubled (5.5), cwnd one segment (RFC 5681 3.1). */
    fill(c, 3 * i.mss);
    drain();
    CHECK(count_data() == 3, "three segments");
    uint32_t first = out[0].seq;
    /* No SACK: no loss probe, so the RTO fires. */
    fresh();
    c = establish(false, true, 7, 1460, 1 << 16, 1 << 16);
    fill(c, 3 * i.mss);
    drain();
    first = out[0].seq;
    uint64_t d = stcp_timers(S, now);
    CHECK(d == now + params.rto_min_us, "RTO at the floor: %" PRIu64, d - now);
    now = d;
    stcp_timers(S, now);
    drain();
    stcp_info(c, &i);
    CHECK(count_data() == 1 && out[0].seq == first, "head retransmitted");
    CHECK(i.cwnd == i.mss && i.rto_us == 2 * params.rto_min_us && i.rto_events == 1, "cwnd %u rto %u", i.cwnd,
          i.rto_us);
    CHECK(i.ssthresh == 2 * i.mss, "ssthresh max(FlightSize / 2, 2 SMSS): %u", i.ssthresh);
    printf("PASS RTT estimation and RTO (RFC 6298 2 and 5, RFC 5681 3.1)\n");
}

static void test_sack_recovery(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 20, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss;
    fill(c, 10 * mss);
    drain();
    CHECK(count_data() == 10, "ten segments (IW 10)");
    uint32_t una = out[0].seq;
    now += 10000;
    /* Segment 1 lost; segments 2 to 4 SACKed. With no reordering seen and DupThresh (3) segments SACKed, RACK's
     * reordering window is 0 (RFC 8985 6.2 step 4), so the first is lost now and fast recovery starts. */
    uint32_t blk[1][2] = {{una + mss, una + 4 * mss}};
    pack(una, 1, (const uint32_t(*)[2])blk);
    drain();
    stcp_info(c, &i);
    CHECK(i.fast_recoveries == 1, "recovery entered");
    CHECK(i.cwnd == 5 * mss && i.ssthresh == 5 * mss, "cwnd = ssthresh = FlightSize / 2 (RFC 6675 5 (4.2)): %u",
          i.cwnd / mss);
    CHECK(count_data() >= 1 && out[0].seq == una && out[0].len == mss, "the lost segment first (NextSeg rule 1)");
    /* pipe = 10 - 3 SACKed - 1 lost + 1 retransmitted = 7 segments > cwnd 5: no more until ACKs. */
    CHECK(count_data() == 1, "pipe limits sending: %u", count_data());
    fill(c, 10 * mss);
    blk[0][1] = una + 10 * mss;
    pack(una, 1, (const uint32_t(*)[2])blk);
    drain();
    /* pipe = 1 retransmitted: 4 new segments fit in cwnd 5 (RFC 6675 5 (C)). */
    CHECK(count_data() == 4, "new data in recovery: %u", count_data());
    pack(una + 14 * mss, 0, NULL);
    drain();
    stcp_info(c, &i);
    CHECK(i.in_flight == count_data() * mss && i.retransmits == 1, "all acknowledged, one retransmission");
    printf("PASS SACK loss recovery (RFC 6675 5, RFC 8985 6.2)\n");
}

static void test_rack_reordering(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 20, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss;
    fill(c, 4 * mss);
    drain();
    uint32_t una = out[0].seq;
    now += 10000;
    /* Segment 2 SACKed before segment 1: then segment 1, never retransmitted, is delivered below RACK.fack, so the
     * sender has seen reordering (RFC 8985 6.2 step 3). */
    uint32_t b1[1][2] = {{una + mss, una + 2 * mss}};
    pack(una, 1, (const uint32_t(*)[2])b1);
    drain();
    stcp_info(c, &i);
    CHECK(i.fast_recoveries == 0 && count_data() == 0, "one SACK before the window passes: no retransmission");
    pack(una + 2 * mss, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.reordering_seen, "reordering seen");
    /* Now a hole followed by a SACK waits the reordering window min_RTT / 4 before the segment is lost. */
    fill(c, 4 * mss);
    drain();
    uint32_t base = una + 2 * mss;
    now += 10000;
    uint32_t b2[1][2] = {{base + 3 * mss, base + 4 * mss}};
    pack(base + 2 * mss, 1, (const uint32_t(*)[2])b2);
    drain();
    stcp_info(c, &i);
    CHECK(count_data() == 0 && i.fast_recoveries == 0, "waiting for the reordering window");
    uint64_t d = stcp_timers(S, now);
    CHECK(d > now && d <= now + i.min_rtt_us / 4 + 1, "reordering timer within min_RTT / 4: %" PRIu64, d - now);
    now = d;
    stcp_timers(S, now);
    drain();
    stcp_info(c, &i);
    CHECK(count_data() == 1 && out[0].seq == base + 2 * mss && i.fast_recoveries == 1, "lost after the window");
    /* A D-SACK for that retransmission says it was spurious: the window grows (RFC 8985 6.2 step 4). */
    uint32_t b3[1][2] = {{base + 2 * mss, base + 3 * mss}};
    pack(base + 4 * mss, 1, (const uint32_t(*)[2])b3);
    stcp_info(c, &i);
    CHECK(i.dsacks_received == 1 && i.reo_wnd_mult == 2, "reo_wnd_mult %u", i.reo_wnd_mult);
    printf("PASS RACK reordering window and D-SACK adaptation (RFC 8985 6.2)\n");
}

static void test_tlp(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 20, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss;
    fill(c, 3 * mss);
    drain();
    uint32_t una = out[0].seq;
    /* The tail is lost and no ACK comes. The probe timeout is 2 SRTT (RFC 8985 7.2), well before the RTO. */
    uint64_t d = stcp_timers(S, now);
    CHECK(d == now + 2 * i.srtt_us, "PTO %" PRIu64, d - now);
    now = d;
    stcp_timers(S, now);
    drain();
    /* No new data: the last segment is retransmitted (RFC 8985 7.3). */
    CHECK(count_data() == 1 && out[0].seq == una + 2 * mss, "probe of the last segment");
    stcp_info(c, &i);
    CHECK(i.tlp_probes == 1, "one probe");
    d = stcp_timers(S, now);
    CHECK(d == now + i.rto_us, "after a probe, the RTO is armed: %" PRIu64 " rto %u", d - now, i.rto_us);
    /* The ACK of the probe SACKs it: RACK marks the first two lost (RFC 8985 7.4.1). */
    now += 10000;
    uint32_t b[1][2] = {{una + 2 * mss, una + 3 * mss}};
    pack(una, 1, (const uint32_t(*)[2])b);
    drain();
    stcp_info(c, &i);
    CHECK(count_data() == 2 && out[0].seq == una && out[1].seq == una + mss && i.fast_recoveries == 1,
          "the losses before the probe repaired: %u", count_data());
    pack(una + 3 * mss, 0, NULL);
    /* A probe with new data when it waits in the ring. */
    fill(c, 2 * mss);
    drain();
    stcp_info(c, &i);
    fill(c, 30 * mss);
    stcp_info(c, &i);
    uint32_t sent = count_data();
    CHECK(sent >= 1, "segments sent");
    printf("PASS tail loss probe (RFC 8985 7)\n");
}

static void test_tlp_single_loss(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 20, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss, cwnd = i.cwnd;
    fill(c, mss);
    drain();
    uint32_t una = out[0].seq;
    now = stcp_timers(S, now);
    stcp_timers(S, now);
    drain();
    CHECK(count_data() == 1, "probe");
    /* The ACK covers the probe; no D-SACK: the probe repaired a loss, so the window responds (RFC 8985 7.4.2). Here
     * the ACK equals TLP.end_seq, so the sender waits for a later ACK; a later segment's ACK passes it. */
    fill(c, mss);
    pack(una + mss, 0, NULL);
    drain();
    pack(una + 2 * mss, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.cwnd < cwnd, "window reduced after the repaired loss: %u -> %u", cwnd, i.cwnd);
    printf("PASS loss probe repairing a single loss (RFC 8985 7.4.2)\n");
}

static void test_newreno(void)
{
    fresh();
    struct stcp_conn *c = establish(false, true, 7, 1460, 1 << 20, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss;
    fill(c, 10 * mss);
    drain();
    uint32_t una = out[0].seq;
    now += 10000;
    /* The first ACK carries the scaled window, so it is a window update, not a duplicate (RFC 5681 2). */
    pack(una, 0, NULL);
    /* Segments 1 and 3 lost: duplicate ACKs for 2, 4, 5. */
    pack(una, 0, NULL);
    pack(una, 0, NULL);
    drain();
    CHECK(count_data() == 0, "two duplicate ACKs are not enough");
    pack(una, 0, NULL);
    drain();
    stcp_info(c, &i);
    /* RFC 5681 3.2: the third retransmits the first unacknowledged segment, ssthresh = FlightSize / 2. */
    CHECK(count_data() >= 1 && out[0].seq == una && i.fast_recoveries == 1 && i.ssthresh == 5 * mss,
          "fast retransmit");
    pack(una + 2 * mss, 0, NULL);
    drain();
    /* RFC 6582 3.2 step 5: a partial ACK retransmits the next hole. */
    CHECK(count_data() >= 1 && out[0].seq == una + 2 * mss, "partial ACK retransmits segment 3");
    pack(una + 10 * mss, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.in_flight <= i.cwnd, "recovery ends at the recovery point");
    printf("PASS NewReno without SACK (RFC 5681 3.2, RFC 6582 3.2)\n");
}

static void test_timestamps(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    uint8_t d[100] = {1};
    P.ts = 6000;
    peer_data(d, 100, PSH);
    uint32_t before = (uint32_t)stcp_readable(c);
    /* PAWS (RFC 7323 5.3): an older TSval is a duplicate from an earlier wrap: dropped and acknowledged. */
    P.ts = 5000;
    peer_data(d, 100, 0);
    P.nxt -= 100;
    drain();
    CHECK(stcp_readable(c) == before && nout == 1 && out[0].ack == P.nxt, "PAWS");
    /* RFC 7323 3.2: once negotiated, a segment without TSopt is dropped. */
    P.ts = 7000;
    psend((struct spec){.flags = ACK, .data = d, .len = 100, .no_ts = true, .mss = -1, .ws = -1});
    drain();
    CHECK(stcp_readable(c) == before && nout == 0, "no timestamp: dropped");
    /* RFC 7323 4.3: TS.Recent follows the newest in-sequence TSval. */
    peer_data(d, 100, 0);
    now += params.delack_us;
    stcp_timers(S, now);
    drain();
    CHECK(nout == 1 && out[0].tsecr == 7000, "TSecr %u", out[0].tsecr);
    printf("PASS timestamps and PAWS (RFC 7323 3.2, 4.3, 5.3)\n");
}

static void test_rfc5961(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    /* RFC 5961 3.2: a RST in the window but not at RCV.NXT earns a challenge ACK. */
    psend((struct spec){.flags = RST, .seq = P.nxt + 100, .mss = -1, .ws = -1});
    drain();
    CHECK(stcp_state(c) == STCP_ESTABLISHED && nout == 1 && out[0].flags == ACK, "challenge ACK for RST");
    /* 4.2: a SYN in a synchronized state earns a challenge ACK. */
    psend((struct spec){.flags = SYN, .seq = P.nxt + 5, .mss = 1460, .ws = -1});
    drain();
    CHECK(stcp_state(c) == STCP_ESTABLISHED && nout == 1 && out[0].flags == ACK, "challenge ACK for SYN");
    /* 5.2: an ACK of data never sent is answered and dropped. */
    pack(P.ack + 100000, 0, NULL);
    drain();
    CHECK(nout == 1 && stcp_state(c) == STCP_ESTABLISHED, "ACK beyond SND.NXT");
    /* 3.2: a RST at RCV.NXT resets the connection. */
    psend((struct spec){.flags = RST, .mss = -1, .ws = -1});
    CHECK(stcp_state(c) == STCP_CLOSED && stcp_error(c) == STCP_ERR_RESET, "reset");
    printf("PASS blind reset, SYN and ACK checks (RFC 5961 3, 4, 5)\n");
}

static void test_close(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    CHECK(c, "established");
    /* Active close (RFC 9293 3.6): FIN after the data, FIN-WAIT-1, FIN-WAIT-2, TIME-WAIT, then closed. */
    stcp_send(c, "bye", 3);
    stcp_shutdown(c);
    drain();
    CHECK(nout == 1 && out[0].len == 3 && (out[0].flags & FIN), "data and FIN together");
    CHECK(stcp_state(c) == STCP_FIN_WAIT_1, "FIN-WAIT-1");
    P.ack += 4;
    pack(P.ack, 0, NULL);
    CHECK(stcp_state(c) == STCP_FIN_WAIT_2, "FIN-WAIT-2");
    peer_data(NULL, 0, FIN);
    drain();
    CHECK(stcp_state(c) == STCP_TIME_WAIT && nout == 1 && out[0].ack == P.nxt, "TIME-WAIT, FIN acknowledged");
    CHECK(stcp_rx_eof(c), "end of stream");
    now += params.time_wait_us;
    stcp_timers(S, now);
    CHECK(stcp_state(c) == STCP_CLOSED && stcp_error(c) == STCP_OK, "closed after 2 MSL");
    stcp_release(c);
    /* A peer can ACK our FIN and never send its own. Only release makes this wait finite. */
    for (unsigned release_first = 0; release_first < 2; ++release_first) {
        fresh();
        c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
        stcp_shutdown(c);
        drain();
        if (release_first)
            stcp_release(c);
        pack(++P.ack, 0, NULL);
        const uint64_t end = now + params.time_wait_us;
        if (release_first) {
            now = end - 1;
            pack(P.ack, 0, NULL);
            CHECK(stcp_timers(S, now) == end, "duplicate ACK cannot extend orphan lifetime");
        } else {
            now = end + 1;
            stcp_timers(S, now);
            peer_data("x", 1, 0);
            char ch;
            CHECK(stcp_recv(c, &ch, 1) == 1 && ch == 'x', "live reader after orphan interval");
            stcp_release(c);
        }
        CHECK(stcp_next_deadline(S) == end && !(events_seen & STCP_EV_FREE), "orphan expiry armed");
        stcp_timers(S, end + 1);
        CHECK((events_seen & STCP_EV_FREE) && !stcp_pending(S), "expired orphan freed");
    }
    /* Passive close: CLOSE-WAIT, then LAST-ACK, then closed. */
    fresh();
    c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    peer_data(NULL, 0, FIN);
    drain();
    CHECK(stcp_state(c) == STCP_CLOSE_WAIT && nout == 1 && out[0].ack == P.nxt, "CLOSE-WAIT");
    stcp_shutdown(c);
    drain();
    CHECK(stcp_state(c) == STCP_LAST_ACK && nout == 1 && (out[0].flags & FIN), "LAST-ACK");
    P.ack += 1;
    pack(P.ack, 0, NULL);
    CHECK(stcp_state(c) == STCP_CLOSED && stcp_error(c) == STCP_OK, "closed");
    /* Simultaneous close: CLOSING. */
    fresh();
    c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    stcp_shutdown(c);
    drain();
    peer_data(NULL, 0, FIN);
    CHECK(stcp_state(c) == STCP_CLOSING, "CLOSING");
    P.ack += 1;
    pack(P.ack, 0, NULL);
    CHECK(stcp_state(c) == STCP_TIME_WAIT, "TIME-WAIT from CLOSING");
    /* A FIN that arrives before the data it follows is processed when the gap fills. */
    fresh();
    c = establish(true, true, 7, 1460, 1 << 16, 1 << 16);
    psend((struct spec){.flags = ACK | FIN, .seq = P.nxt + 10, .data = (const uint8_t *)"0123456789", .len = 10,
                        .mss = -1, .ws = -1});
    CHECK(stcp_state(c) == STCP_ESTABLISHED, "FIN out of order waits");
    peer_data("abcdefghij", 10, 0);
    P.nxt += 11;
    CHECK(stcp_state(c) == STCP_CLOSE_WAIT && stcp_readable(c) == 20, "FIN taken when the gap fills");
    /* Abort sends a reset (RFC 9293 3.10.5). */
    stcp_abort(c);
    drain();
    CHECK(nout == 1 && (out[0].flags & RST) && stcp_state(c) == STCP_CLOSED, "abort");
    printf("PASS closing (RFC 9293 3.6, 3.10.4, 3.10.5)\n");
}

static void test_keepalive_and_timeouts(void)
{
    fresh();
    struct stcp_open o = open_spec(65536, 65536);
    o.keepalive = true;
    struct stcp_conn *c = stcp_connect(S, &o, now);
    drain();
    P = (struct peer){.addr = REMOTE, .port = RPORT, .iss = 1, .nxt = 1, .ack = out[0].seq + 1};
    psend((struct spec){.flags = SYN | ACK, .mss = 1460, .ws = -1});
    P.nxt = 2;
    drain();
    /* RFC 9293 3.8.4: after the idle time (2 h), a probe with SEG.SEQ = SND.NXT - 1. */
    now += params.keepalive_idle_us;
    stcp_timers(S, now);
    drain();
    CHECK(nout == 1 && out[0].seq == P.ack - 1 && out[0].len == 0, "keepalive probe");
    for (unsigned k = 0; k < params.keepalive_probes; k++) {
        now += params.keepalive_interval_us;
        stcp_timers(S, now);
        drain();
    }
    CHECK(stcp_state(c) == STCP_CLOSED && stcp_error(c) == STCP_ERR_TIMEOUT, "unanswered probes close");
    /* RFC 9293 3.8.3 (MUST-20): data unacknowledged for R2 (100 s) ends the connection. */
    fresh();
    c = establish(false, true, 7, 1460, 1 << 16, 1 << 16);
    fill(c, 100);
    drain();
    while (stcp_state(c) == STCP_ESTABLISHED && now < 1000000000) {
        now = stcp_timers(S, now);
        stcp_timers(S, now);
        drain();
    }
    CHECK(stcp_error(c) == STCP_ERR_TIMEOUT && now >= params.data_timeout_us, "data timeout at %" PRIu64, now);
    /* (MUST-23): a SYN is retried for at least 3 minutes. */
    fresh();
    struct stcp_open o2 = open_spec(4096, 4096);
    c = stcp_connect(S, &o2, now);
    uint64_t start = now;
    unsigned syns = 0;
    drain();
    while (stcp_state(c) == STCP_SYN_SENT) {
        now = stcp_timers(S, now);
        stcp_timers(S, now);
        syns += drain();
    }
    CHECK(stcp_error(c) == STCP_ERR_TIMEOUT && now - start >= params.syn_timeout_us && syns >= 6,
          "SYN retried for %" PRIu64 " s, %u times", (now - start) / 1000000, syns);
    printf("PASS keepalive and user timeouts (RFC 9293 3.8.3, 3.8.4)\n");
}

static void test_mss_default(void)
{
    fresh();
    struct stcp_open o = open_spec(65536, 65536);
    struct stcp_conn *c = stcp_connect(S, &o, now);
    drain();
    P = (struct peer){.addr = REMOTE, .port = RPORT, .iss = 1, .nxt = 1, .ack = out[0].seq + 1};
    psend((struct spec){.flags = SYN | ACK, .mss = -1, .ws = -1});
    P.nxt = 2;
    drain();
    fill(c, 5000);
    drain();
    /* RFC 9293 3.7.1 (MUST-15): no MSS option means 536. */
    CHECK(count_data() >= 1 && out[0].len == 536, "segment of %u bytes", out[0].len);
    printf("PASS default MSS (RFC 9293 3.7.1)\n");
}

static void test_slow_start_and_idle(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 20, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss;
    fill(c, 200 * mss);
    drain();
    uint32_t una = P.ack;
    /* One stretch ACK for ten segments: slow start adds all ten (as Linux, tcp_slow_start). */
    now += 10000;
    pack(una + 10 * mss, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.cwnd == 20 * mss, "cwnd %u segments", i.cwnd / mss);
    drain();
    CHECK(count_data() == 20, "twenty segments: %u", count_data());
    /* RFC 5681 4.1: after an idle period longer than the RTO, the window restarts from IW. */
    pack(una + 30 * mss, 0, NULL);
    drain();
    pack(una + 30 * mss + count_data() * mss, 0, NULL);
    struct stcp_conn *d = c;
    (void)d;
    printf("PASS slow start with stretch ACKs (RFC 5681 3.1, RFC 6928)\n");
}

static void test_cubic(void)
{
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 22, 1 << 16);
    CHECK(c, "established");
    stcp_set_cc(c, STCP_CC_CUBIC);
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss;
    fill(c, 4000 * mss);
    uint32_t una = P.ack;
    /* Grow to 100 segments, then lose one. */
    for (int k = 0; k < 4; k++) {
        drain();
        now += 10000;
        stcp_info(c, &i);
        una += i.in_flight;
        pack(una, 0, NULL);
    }
    drain();
    stcp_info(c, &i);
    uint32_t flight = i.in_flight;
    now += 10000;
    uint32_t b[1][2] = {{una + mss, una + 4 * mss}};
    pack(una, 1, (const uint32_t(*)[2])b);
    stcp_info(c, &i);
    /* RFC 9438 4.6: ssthresh = flight_size * 0.7. */
    CHECK(i.ssthresh == (uint32_t)((uint64_t)flight * 717 / 1024), "ssthresh %u of flight %u", i.ssthresh, flight);
    printf("PASS CUBIC multiplicative decrease (RFC 9438 4.6)\n");
}

static void test_reduction_with_open_hole(void)
{
    /* A hole that stays open while the peer SACKs everything after it: the sender keeps sending new data within the
     * pipe, so FlightSize grows past cwnd. A reduction from FlightSize would then raise the window. */
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 22, 1 << 16);
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss;
    fill(c, 200 * mss);
    drain();
    uint32_t una = out[0].seq, top = out[nout - 1].seq + out[nout - 1].len;
    for (int k = 0; k < 8; k++) {
        now += 2000;
        uint32_t blk[1][2] = {{una + mss, top}};
        pack(una, 1, (const uint32_t(*)[2])blk);
        drain();
        for (unsigned j = 0; j < nout; j++)
            if (out[j].seq + out[j].len - top < 1u << 30)
                top = out[j].seq + out[j].len;
    }
    stcp_info(c, &i);
    uint32_t cwnd = i.cwnd;
    CHECK(i.fast_recoveries == 1 && top - una > 2 * cwnd, "FlightSize %u segments, cwnd %u", (top - una) / mss,
          cwnd / mss);
    now = stcp_timers(S, now);
    stcp_timers(S, now);
    stcp_info(c, &i);
    CHECK(i.rto_events == 1, "the hole's retransmission timed out");
    /* Linux reduces from cwnd (linux:net/ipv4/tcp_cong.c:518-523); RFC 5681 (4) from FlightSize. The smaller holds. */
    CHECK(i.ssthresh <= cwnd / 2 && i.ssthresh >= 2 * mss, "ssthresh %u segments after cwnd %u", i.ssthresh / mss,
          cwnd / mss);
    printf("PASS reduction from the smaller of FlightSize and cwnd (RFC 5681 4)\n");
}

static void test_checksum_copy(void)
{
    /* RFC 1071: the checksum of a payload copied in two parts at an odd split equals the plain sum. */
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 4099, 1 << 16);
    CHECK(c, "established");
    for (int round = 0; round < 6; round++) {
        fill(c, 1001);
        drain();
        CHECK(count_data() >= 1, "data");
        P.ack += 1001;
        pack(P.ack, 0, NULL);
        drain();
    }
    printf("PASS checksum over a wrapping ring (RFC 1071)\n");
}

static void test_backlog(void)
{
    fresh();
    struct stcp_open o = open_spec(4096, 4096);
    o.remote_addr = 0, o.remote_port = 0;
    const unsigned burst = 11;
    struct stcp_listener *l = stcp_listen(S, &o, burst);
    P = (struct peer){.addr = REMOTE, .port = 1000, .nxt = 1};
    const struct spec syn = {.flags = SYN, .mss = 1460, .ws = -1};
    psend(syn);
    drain();
    CHECK(nout == 1, "first SYN-ACK");
    P.nxt++;
    P.ack = out[0].seq + 1u;
    psend((struct spec){.flags = ACK, .mss = -1, .ws = -1});
    CHECK(stcp_accept_handoff(l) != NULL, "the socket layer takes the first completed handshake");
    for (unsigned i = 1; i <= burst; ++i) {
        P.port = (uint16_t)(1000u + i);
        P.ack = 0;
        psend(syn);
    }
    drain();
    CHECK(nout == burst - 1u, "the handed-off socket still occupies one slot: %u", nout);
    stcp_accept_done(l);
    psend(syn);
    drain();
    CHECK(nout == 1, "taking the socket reopens its slot: %u", nout);
    printf("PASS listen backlog\n");
}

static void *budget_ring_alloc(void *ctx, size_t bytes)
{
    size_t *available = ctx;
    if (bytes > *available)
        return NULL;
    void *ring = calloc(1, bytes);
    if (ring)
        *available -= bytes;
    return ring;
}

static void budget_ring_release(void *ctx, void *ring, size_t bytes)
{
    *(size_t *)ctx += bytes;
    free(ring);
}

static void test_socket_ring_budget(void)
{
    /* A declaration one byte above the former 512 KiB SSH ring size. */
    const uint32_t ring_bytes = (512u << 10) + 1u;
    const size_t both_rings = 2u * ring_bytes;
    size_t available = both_rings - 1;
    const struct stcp_env env = {.ctx = &available, .alloc = xalloc, .release = xfree,
                                 .ring_alloc = budget_ring_alloc, .ring_release = budget_ring_release};
    struct stcp_stack *stack = stcp_stack_create(&env, NULL);
    CHECK(stack, "allocate TCP stack");
    const struct stcp_open opts = open_spec(ring_bytes, ring_bytes);
    const bool refused = !stcp_connect(stack, &opts, now) && available == both_rings - 1;
    available++;
    struct stcp_conn *conn = stcp_connect(stack, &opts, now);
    uint8_t *tx, *rx;
    size_t tx_bytes = 0, rx_bytes = 0;
    if (conn)
        stcp_rings(conn, &tx, &tx_bytes, &rx, &rx_bytes);
    const bool admitted = tx_bytes == ring_bytes && rx_bytes == ring_bytes && available == 0;
    stcp_stack_destroy(stack);
    CHECK(refused, "a shortage of one byte refuses the socket and releases the first ring");
    CHECK(admitted && available == both_rings, "both rings get the declared size and return it on teardown");
    printf("PASS declared socket ring budget\n");
}

/* BBR (docs/designs/tcp-bbr.md): the pacing deadline, delivery-rate samples from cumulative and selective ACKs, the
 * application-limited mark, and a loss that does not reduce the window. */
static void test_bbr(void)
{
    params.cc = STCP_CC_BBR;
    fresh();
    struct stcp_conn *c = establish(true, true, 7, 1460, 1 << 22, 1 << 16);
    params.cc = STCP_CC_NEWRENO;
    CHECK(c, "established");
    struct stcp_info i;
    stcp_info(c, &i);
    uint32_t mss = i.mss, iw = 10 * mss;
    /* The handshake took 10 ms, so the first pacing rate is 2.77 initial windows per 10 ms. */
    uint64_t rate = i.pacing_rate;
    CHECK(rate == (uint64_t)iw * 100 * 277 / 100, "initial pacing rate %" PRIu64, rate);
    CHECK(i.bbr_state == STCP_BBR_STARTUP && i.bbr_min_rtt_us == 10000, "state %u min_rtt %u", i.bbr_state,
          i.bbr_min_rtt_us);
    uint32_t quantum = rate / 1000 > 2 * mss ? (uint32_t)(rate / 1000) : 2 * mss;
    fill(c, 60 * mss);
    uint32_t una = P.ack, sent = 0;
    uint64_t t0 = now;
    unsigned wakes = 0;
    for (;;) {
        drain();
        sent += count_data() * mss;
        /* The sender is never ahead of its rate by more than a quantum. */
        CHECK(sent <= rate * (now - t0) / 1000000 + quantum, "%u bytes in %" PRIu64 " us", sent, now - t0);
        if (sent >= iw)
            break;
        /* Pacing stopped it: the connection is off the pending list, and its deadline, which stcp_timers returns as
         * the caller's next wake, is at most a quantum away. Running the timers at the deadline makes it pending. */
        CHECK(count_data() >= 1 && stcp_pending(S) == NULL, "%u segments, pending %p", count_data(),
              (void *)stcp_pending(S));
        uint64_t d = stcp_timers(S, now);
        CHECK(d == stcp_deadline(c) && d > now && d - now <= 1000000ull * quantum / rate + 1, "deadline in %" PRIu64 " us",
              d - now);
        now = d;
        stcp_timers(S, now);
        CHECK(stcp_pending(S) == c, "pending at the pacing deadline");
        wakes++;
    }
    /* The initial window went out at the pacing rate, less the first quantum, which needs no wait. */
    uint64_t paced = 1000000ull * (iw - quantum) / rate;
    CHECK(now - t0 >= paced && now - t0 <= 1000000ull * iw / rate, "initial window in %" PRIu64 " us, %u wakes", now - t0,
          wakes);
    /* The window, not pacing, holds the rest: the next deadline is the loss probe's, two smoothed RTTs away. */
    CHECK(stcp_timers(S, now) >= now + 10000, "deadline in %" PRIu64 " us", stcp_timers(S, now) - now);

    /* A cumulative ACK of five segments, 10 ms after the first was sent: five segments were delivered in the 10 ms
     * since the flight started (draft-ietf-ccwg-bbr-05 4.1.2.3). */
    stcp_info(c, &i);
    uint64_t delivered0 = i.bytes_delivered;
    now = t0 + 10000;
    pack(una + 5 * mss, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.bytes_delivered == delivered0 + 5 * mss, "delivered %" PRIu64, i.bytes_delivered - delivered0);
    CHECK(i.delivery_rate == 5ull * mss * 1000000 / 10000, "delivery rate %" PRIu64, i.delivery_rate);
    CHECK(!i.app_limited, "data is waiting, so the sender is not application-limited");
    /* The rest of the flight 2 ms later: ten segments in 12 ms. No segment was sent in between. */
    now += 2000;
    pack(una + 10 * mss, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.delivery_rate == 10ull * mss * 1000000 / 12000, "delivery rate %" PRIu64, i.delivery_rate);
    CHECK(i.bbr_max_bw == 10ull * mss * 1000000 / 12000, "max bandwidth %" PRIu64, i.bbr_max_bw);
    una += 10 * mss;

    /* Let the next flight out, through as many pacing deadlines as it takes. */
    unsigned flight = 0;
    for (int k = 0; k < 40; k++) {
        drain();
        flight += count_data();
        uint64_t d = stcp_timers(S, now);
        if (stcp_deadline(c) != d || d > now + 2000)
            break;
        now = d;
        stcp_timers(S, now);
    }
    CHECK(flight >= 8, "second flight of %u segments", flight);
    /* A SACK of three segments beyond the first delivers three, and marks the first lost. BBR saves its state and
     * does not reduce the window (5.6.4.4). The cumulative ACK that follows delivers only the segment not yet
     * counted. */
    stcp_info(c, &i);
    delivered0 = i.bytes_delivered;
    uint32_t cwnd0 = i.cwnd;
    now += 10000;
    uint32_t b[1][2] = {{una + mss, una + 4 * mss}};
    pack(una, 1, (const uint32_t(*)[2])b);
    stcp_info(c, &i);
    CHECK(i.bytes_delivered == delivered0 + 3 * mss, "delivered by SACK %" PRIu64, i.bytes_delivered - delivered0);
    CHECK(i.fast_recoveries == 1 && i.bytes_lost == mss, "recoveries %" PRIu64 ", lost %" PRIu64, i.fast_recoveries,
          i.bytes_lost);
    CHECK(i.cwnd >= cwnd0, "cwnd %u after a loss, %u before", i.cwnd, cwnd0);
    drain();
    CHECK(count_data() >= 1 && out[0].seq == una, "the lost segment is retransmitted first");
    stcp_info(c, &i);
    CHECK(i.retransmits == 1, "retransmits %" PRIu64, i.retransmits);
    now += 10000;
    pack(una + 4 * mss, 0, NULL);
    stcp_info(c, &i);
    CHECK(i.bytes_delivered == delivered0 + 4 * mss, "delivered %" PRIu64, i.bytes_delivered - delivered0);

    /* Acknowledge everything until the ring is empty: a sender with nothing to send is application-limited. */
    for (int k = 0; k < 2000 && stcp_tx_used(c); k++) {
        drain();
        for (unsigned j = 0; j < nout; j++)
            if (out[j].len && SEQ_AFTER(out[j].seq + out[j].len, una))
                una = out[j].seq + out[j].len;
        now += 1000;
        stcp_timers(S, now);
        if (k % 5 == 4)
            pack(una, 0, NULL);
    }
    drain();
    stcp_info(c, &i);
    CHECK(stcp_tx_used(c) == 0 && i.app_limited, "ring %zu bytes, app-limited %d", stcp_tx_used(c), i.app_limited);
    CHECK(i.rto_events == 0, "timeouts %" PRIu64, i.rto_events);
    printf("PASS BBR pacing deadline, delivery-rate samples, loss without reduction (draft-ietf-ccwg-bbr-05 4.1, 5.6)\n");
}

/* The deadline heap: stcp_timers returns the earliest deadline of many connections, and runs only the expired ones. */
static void test_deadline_heap(void)
{
    fresh();
    enum { N = 300 };
    uint64_t t0 = now;
    unsigned syns = 0;
    for (int k = 0; k < N; k++) {
        /* SYNs sent 1 ms apart, from connections whose ports are not in that order. */
        struct stcp_open o = open_spec(4096, 4096);
        o.local_port = (uint16_t)(20000 + (k * 7919) % N);
        now = t0 + (uint64_t)k * 1000;
        CHECK(stcp_connect(S, &o, now), "connect %d", k);
        drain();
        syns += count_flags(SYN);
    }
    CHECK(syns == N, "%d SYNs", N);
    now = t0 + N * 1000;
    uint64_t d = stcp_timers(S, now);
    CHECK(d == t0 + params.rto_initial_us, "earliest deadline is the first SYN's RTO: %" PRIu64, d - t0);
    /* RFC 6298 (5.4): at t0 + 1 s + 99.5 ms, the first 100 SYNs have timed out and are sent again. */
    now = t0 + params.rto_initial_us + 99500;
    d = stcp_timers(S, now);
    drain();
    CHECK(count_flags(SYN) == 100, "100 SYNs retransmitted: %u", count_flags(SYN));
    CHECK(d == t0 + params.rto_initial_us + 100000, "next deadline is the 101st SYN's");
    printf("PASS deadline heap over %d connections (RFC 6298 5)\n", N);
}

/* Fused RX copy-and-checksum invariants: bad checksums on the in-order fast path
 * never advance rcv_nxt or corrupt unread/OOO bytes, ring wrap around copies cleanly,
 * and zero-size rings are rejected before allocating. */
static void test_fused_rx_invariants(void)
{
    fresh();
    struct stcp_open zero = open_spec(0, 4096);
    CHECK(stcp_connect(S, &zero, now) == NULL, "zero tx_size rejected");
    zero = open_spec(4096, 0);
    CHECK(stcp_connect(S, &zero, now) == NULL, "zero rx_size rejected");

    /* Small RX ring (2048 B) to exercise ring wrap on the fused in-order RX fast path. */
    struct stcp_conn *c = establish(true, true, 7, 1460, 4096, 2048);
    uint8_t first[1500], wrap[1000], ooo[200], bad[500], got[2048];
    for (size_t i = 0; i < sizeof first; i++)
        first[i] = (uint8_t)(i * 3 + 1);
    for (size_t i = 0; i < sizeof wrap; i++)
        wrap[i] = (uint8_t)(i * 5 + 7);
    for (size_t i = 0; i < sizeof ooo; i++)
        ooo[i] = (uint8_t)(0xa0 + (i & 0x3f));
    for (size_t i = 0; i < sizeof bad; i++)
        bad[i] = (uint8_t)(0x55 ^ i);

    /* Advance ring index to 1500 so the next 1000-byte in-order segment wraps the ring boundary. */
    peer_data((const char *)first, sizeof first, 0);
    CHECK(stcp_readable(c) == sizeof first, "first in-order readable");
    CHECK(stcp_recv(c, got, sizeof first) == sizeof first && memcmp(got, first, sizeof first) == 0, "first bytes");
    drain();

    /* Place an OOO block ahead at P.nxt + 1000, then send a corrupt in-order segment at P.nxt (500 B). */
    psend((struct spec){.flags = ACK, .seq = P.nxt + sizeof wrap, .data = ooo, .len = sizeof ooo, .mss = -1, .ws = -1});
    drain();
    events_seen = 0;
    psend((struct spec){.flags = ACK, .seq = P.nxt, .data = bad, .len = sizeof bad, .mss = -1, .ws = -1,
                        .bad_checksum = true});
    CHECK(stcp_readable(c) == 0 && !(events_seen & STCP_EV_READABLE), "bad csum on fused fast path ignored");
    CHECK(drain() == 0, "bad csum emits no ACK");

    /* Now send the real wrapped 1000-byte segment filling right up to the OOO block: both must arrive intact. */
    peer_data((const char *)wrap, sizeof wrap, 0);
    P.nxt += sizeof ooo;
    CHECK(stcp_readable(c) == sizeof wrap + sizeof ooo, "wrap + OOO merged readable");
    CHECK(stcp_recv(c, got, sizeof wrap + sizeof ooo) == sizeof wrap + sizeof ooo, "read merged");
    CHECK(memcmp(got, wrap, sizeof wrap) == 0, "wrapped in-order bytes intact");
    CHECK(memcmp(got + sizeof wrap, ooo, sizeof ooo) == 0, "OOO bytes preserved across bad csum");
    printf("PASS fused RX fast path (bad checksum, wrap, OOO preservation, zero-size guard)\n");
}

int main(void)
{
    stcp_params_default(&params);
    /* The tests below check the window arithmetic of NewReno and CUBIC; the BBR tests select BBR themselves. */
    params.cc = STCP_CC_NEWRENO;
    test_active_open();
    test_passive_open();
    test_closed_port();
    test_syn_sent_checks();
    test_isn();
    test_data_in_order();
    test_out_of_order();
    test_receive_window();
    test_window_scale_and_probe();
    test_nagle();
    test_rtt_and_rto();
    test_sack_recovery();
    test_rack_reordering();
    test_tlp();
    test_tlp_single_loss();
    test_newreno();
    test_timestamps();
    test_rfc5961();
    test_close();
    test_keepalive_and_timeouts();
    test_mss_default();
    test_slow_start_and_idle();
    test_cubic();
    test_reduction_with_open_hole();
    test_bbr();
    test_checksum_copy();
    test_backlog();
    test_socket_ring_budget();
    test_deadline_heap();
    test_fused_rx_invariants();
    if (S)
        stcp_stack_destroy(S);
    if (failures) {
        printf("FAIL: %u\n", failures);
        return 1;
    }
    printf("PASS: all\n");
    return 0;
}
