/* Two-endpoint simulation of the SunstoneOS TCP (network/tcp, docs/network-tcp.md).
 *
 * Endpoint A is the board: a network task that takes every frame that arrived during its previous pass as one batch,
 * then pulls segments while its device has room. Endpoint B is a host on the wired side of the access point. Each
 * direction is a chain: the sender's device, a queue served in bursts, then the air (loss, reordering, delay).
 *
 *  - The board's device is the Wi-Fi chip: the host keeps at most Q frames in it, and the chip frees them in bursts
 *    of 16 to 32 frames, 0.54 ms apart, with occasional freezes of 12 to 49 ms (docs/radio-data.md,
 *    docs/designs/radio-service-stages.md).
 *  - Towards the board, the access point's queue is the bottleneck: it holds a fixed number of frames, drops on
 *    overflow, and sends in the same bursts.
 *
 * The run reports throughput, retransmissions, the latency of a control flow beside the bulk flow, drops at the
 * bottleneck, and how many data segments the sender emits per pass that processed an ACK: the bursts that the
 * receiver's ACK policy shapes. --ack-per-segment pulls output after every input segment instead of after the batch,
 * so the receiver acknowledges every second segment, for comparison with one ACK per batch (design 3.4). */
#include "../network/tcp/tcp.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXF 1500

struct frame {
    uint64_t at, order;         /* order keeps frames of one instant in the order they were sent. */
    uint32_t src, dst;
    uint16_t len;
    uint8_t data[MAXF];
};

struct dir {
    /* Device and bottleneck queue. gate > 0: the sender keeps at most gate frames in it (the chip); otherwise it
     * holds cap frames and drops on overflow (the access point). */
    unsigned gate, cap;
    unsigned burst_min, burst_max;
    uint64_t gap_us, freeze_min_us, freeze_max_us;
    double freeze_p;
    /* Air. */
    uint64_t delay_us, reorder_min_us, reorder_max_us;
    double loss, reorder_p;
    /* State. */
    struct frame **q;
    unsigned qhead, qcount;
    uint64_t next_release;
    uint64_t drops, lost, reordered, frames;
    uint64_t releases, short_releases; /* Releases, and those that found fewer frames than the burst allowed. */
    uint64_t capacity;                 /* Frames the releases could have carried. */
};

static uint64_t rng = 88172645463325252ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static double rndf(void) { return (double)(rnd() >> 11) / 9007199254740992.0; }
static uint64_t rndr(uint64_t a, uint64_t b) { return b > a ? a + rnd() % (b - a + 1) : a; }

/* Frames in the air: a binary heap by arrival time. */
static struct frame **air;
static size_t air_n, air_cap;
static uint64_t air_order;
static bool before(const struct frame *a, const struct frame *b)
{
    return a->at < b->at || (a->at == b->at && a->order < b->order);
}
static void air_push(struct frame *f)
{
    if (air_n == air_cap) {
        air_cap = air_cap ? air_cap * 2 : 1024;
        air = realloc(air, air_cap * sizeof *air);
    }
    size_t i = air_n++;
    f->order = air_order++;
    while (i && before(f, air[(i - 1) / 2])) {
        air[i] = air[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    air[i] = f;
}
static struct frame *air_pop(void)
{
    struct frame *top = air[0], *last = air[--air_n];
    size_t i = 0;
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        struct frame *mf = last;
        if (l < air_n && before(air[l], mf))
            m = l, mf = air[l];
        if (l + 1 < air_n && before(air[l + 1], mf))
            m = l + 1;
        if (m == i)
            break;
        air[i] = air[m];
        i = m;
    }
    if (air_n)
        air[i] = last;
    return top;
}

struct ep {
    const char *name;
    uint32_t addr;
    struct stcp_stack *s;
    struct dir *out;
    struct frame **rx;          /* Arrived, not yet processed. */
    size_t rx_n, rx_cap;
    uint64_t busy_until;
    struct stcp_conn *bulk, *ctl;
    struct stcp_listener *lb, *lc;
};

static struct dir up, down;  /* up: A (board) to B; down: B to A. */
static struct ep A, B;
static uint64_t now;
static bool ack_per_segment;

static void *xalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void xfree(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }

static void air_send(struct dir *d, struct frame *f)
{
    d->frames++;
    if (rndf() < d->loss) {
        d->lost++;
        free(f);
        return;
    }
    f->at = now + d->delay_us;
    if (rndf() < d->reorder_p) {
        f->at += rndr(d->reorder_min_us, d->reorder_max_us);
        d->reordered++;
    }
    air_push(f);
}

static bool dev_room(const struct dir *d) { return d->gate ? d->qcount < d->gate : true; }

static void dev_put(struct dir *d, struct frame *f)
{
    unsigned cap = d->gate ? d->gate : d->cap;
    if (!d->burst_max) {
        air_send(d, f);
        return;
    }
    if (d->qcount >= cap) {
        d->drops++;
        free(f);
        return;
    }
    d->q[(d->qhead + d->qcount++) % cap] = f;
    if (d->next_release == UINT64_MAX)
        d->next_release = now + d->gap_us;
}

static void dev_release(struct dir *d)
{
    unsigned cap = d->gate ? d->gate : d->cap;
    unsigned n = (unsigned)rndr(d->burst_min, d->burst_max);
    d->releases++;
    d->capacity += n;
    if (d->qcount < n)
        d->short_releases++;
    for (; n && d->qcount; n--, d->qcount--) {
        air_send(d, d->q[d->qhead]);
        d->qhead = (d->qhead + 1) % cap;
    }
    uint64_t gap = d->gap_us;
    if (rndf() < d->freeze_p)
        gap = rndr(d->freeze_min_us, d->freeze_max_us);
    d->next_release = d->qcount ? now + gap : UINT64_MAX;
}

/* Application state. */
static uint64_t bulk_written, bulk_read, ctl_sent, ctl_recv;
static uint64_t *lat;
static size_t lat_n, lat_cap;
static uint64_t next_ctl;
static uint8_t ctl_partial[64];
static size_t ctl_have;
static bool bulk_from_a = true;
static uint64_t bursts[65], burst_max;

static uint8_t pattern(uint64_t off) { return (uint8_t)((off * 2654435761u) >> 13 ^ off >> 9); }

static void app(struct ep *sender, struct ep *receiver)
{
    if (sender->bulk && stcp_state(sender->bulk) == STCP_ESTABLISHED) {
        uint8_t *p1, *p2;
        size_t n1, n2;
        size_t free = stcp_tx_reserve(sender->bulk, &p1, &n1, &p2, &n2);
        for (size_t i = 0; i < n1; i++)
            p1[i] = pattern(bulk_written + i);
        for (size_t i = 0; i < n2; i++)
            p2[i] = pattern(bulk_written + n1 + i);
        stcp_tx_commit(sender->bulk, free);
        bulk_written += free;
    }
    if (sender->ctl && stcp_state(sender->ctl) == STCP_ESTABLISHED) {
        if (now >= next_ctl) {
            uint8_t m[64] = {0};
            memcpy(m, &now, 8);
            if (stcp_send(sender->ctl, m, 64) == 64)
                ctl_sent++;
            next_ctl = now + 10000;
        }
    }
    if (receiver->bulk) {
        const uint8_t *p1, *p2;
        size_t n1, n2;
        size_t n = stcp_rx_peek(receiver->bulk, &p1, &n1, &p2, &n2);
        for (size_t i = 0; i < n; i++) {
            uint8_t b = i < n1 ? p1[i] : p2[i - n1];
            if (b != pattern(bulk_read + i)) {
                printf("FAIL: byte %" PRIu64 " differs\n", bulk_read + i);
                exit(1);
            }
        }
        stcp_rx_consume(receiver->bulk, n);
        bulk_read += n;
    }
    if (receiver->ctl) {
        size_t n;
        while ((n = stcp_recv(receiver->ctl, ctl_partial + ctl_have, 64 - ctl_have)) > 0) {
            ctl_have += n;
            if (ctl_have == 64) {
                uint64_t t;
                memcpy(&t, ctl_partial, 8);
                if (lat_n == lat_cap)
                    lat = realloc(lat, (lat_cap = lat_cap ? 2 * lat_cap : 1024) * sizeof *lat);
                lat[lat_n++] = now - t;
                ctl_recv++;
                ctl_have = 0;
            }
        }
    }
}

static struct frame *new_frame(void) { return calloc(1, sizeof(struct frame)); }

/* Pull segments while the device has room: the control flow first (it had nothing in the previous round, design 3.5),
 * then the others in turn. Returns the number of data segments the bulk connection sent. */
static unsigned pull(struct ep *e)
{
    unsigned bulk_data = 0;
    uint8_t buf[MAXF];
    for (;;) {
        if (!dev_room(e->out))
            return bulk_data;
        uint32_t src, dst;
        size_t n = stcp_output_reset(e->s, buf, sizeof buf - 20, &src, &dst);
        struct stcp_conn *c = NULL;
        if (!n) {
            c = e->ctl && stcp_pending(e->s) ? e->ctl : NULL;
            if (c) {
                n = stcp_output(c, buf, sizeof buf - 20, now);
                if (!n)
                    c = NULL;
            }
            if (!n) {
                c = stcp_pending(e->s);
                if (!c)
                    return bulk_data;
                n = stcp_output(c, buf, sizeof buf - 20, now);
                if (!n)
                    continue;
            }
            stcp_addresses(c, &src, &dst);
        }
        if (c == e->bulk && n > 52)
            bulk_data++;
        struct frame *f = new_frame();
        f->src = src, f->dst = dst, f->len = (uint16_t)n;
        memcpy(f->data, buf, n);
        dev_put(e->out, f);
    }
}

static bool is_data_sender(const struct ep *e) { return bulk_from_a ? e == &A : e == &B; }

static void note_burst(unsigned sent)
{
    bursts[sent < 64 ? sent : 64]++;
    if (sent > burst_max)
        burst_max = sent;
}

static void pass(struct ep *e)
{
    size_t batch = e->rx_n;
    bool acks = false;
    unsigned sent = 0;
    for (size_t i = 0; i < batch; i++) {
        struct frame *f = e->rx[i];
        bool pure_ack = (f->data[13] & 0x10) && f->len == (f->data[12] >> 4) * 4;
        acks |= pure_ack;
        stcp_input(e->s, f->src, f->dst, f->data, f->len, now);
        free(f);
        if (ack_per_segment) {
            unsigned n = pull(e);
            sent += n;
            if (pure_ack && is_data_sender(e))
                note_burst(n);
        }
    }
    e->rx_n = 0;
    if (e == &B && !B.bulk)
        B.bulk = stcp_accept(B.lb);
    if (e == &B && !B.ctl)
        B.ctl = stcp_accept(B.lc);
    stcp_timers(e->s, now);
    app(bulk_from_a ? &A : &B, bulk_from_a ? &B : &A);
    unsigned n = pull(e);
    sent += n;
    if (acks && !ack_per_segment && is_data_sender(e))
        note_burst(n);
    /* A pass costs 16 us and 4.2 us per frame (design section 7). */
    e->busy_until = now + 16 + (uint64_t)(4.2 * (double)(batch + sent));
}

static void accept_events(void *ctx, struct stcp_conn *c, unsigned ev)
{
    (void)ctx, (void)c, (void)ev;
}

static uint64_t pct(uint64_t *v, size_t n, double p)
{
    if (!n)
        return 0;
    return v[(size_t)((double)(n - 1) * p)];
}
static int cmp64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void set_chip(struct dir *d, unsigned gate)
{
    *d = (struct dir){.gate = gate, .burst_min = 16, .burst_max = 32, .gap_us = 540, .freeze_p = 0.01,
                      .freeze_min_us = 12000, .freeze_max_us = 49000, .delay_us = 1000};
}

int main(int argc, char **argv)
{
    double loss = 0, reorder = 0, seconds = 10;
    unsigned q = 64, ap_cap = 256;
    const char *cc = "newreno";
    bool download = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--loss")) loss = atof(argv[++i]);
        else if (!strcmp(argv[i], "--reorder")) reorder = atof(argv[++i]);
        else if (!strcmp(argv[i], "--seconds")) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--q")) q = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ap-queue")) ap_cap = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cc")) cc = argv[++i];
        else if (!strcmp(argv[i], "--download")) download = true;
        else if (!strcmp(argv[i], "--ack-per-segment")) ack_per_segment = true;
        else if (!strcmp(argv[i], "--seed")) rng = strtoull(argv[++i], NULL, 0);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    bulk_from_a = !download;
    /* Up: the board's chip, then the air to the access point and the wire to B. Down: the access point's queue, which
     * drops on overflow, served in the chip's bursts, then the air to the board. */
    set_chip(&up, q);
    set_chip(&down, 0);
    down.cap = ap_cap;
    struct dir *data_dir = download ? &down : &up;
    data_dir->loss = loss;
    data_dir->reorder_p = reorder;
    data_dir->reorder_min_us = 200, data_dir->reorder_max_us = 3000;
    up.q = calloc(q ? q : 1, sizeof *up.q);
    down.q = calloc(ap_cap, sizeof *down.q);
    up.next_release = down.next_release = UINT64_MAX;

    struct stcp_params p;
    stcp_params_default(&p);
    p.cc = !strcmp(cc, "cubic") ? STCP_CC_CUBIC : !strcmp(cc, "bbr") ? STCP_CC_BBR : STCP_CC_NEWRENO;
    struct stcp_env env = {.alloc = xalloc, .release = xfree, .event = accept_events};
    memcpy(env.secret, "simulation-key!!", 16);
    A = (struct ep){.name = "A", .addr = 0x0a000002, .out = &up};
    B = (struct ep){.name = "B", .addr = 0x0a000001, .out = &down};
    A.s = stcp_stack_create(&env, &p);
    env.secret[0] ^= 1;
    B.s = stcp_stack_create(&env, &p);
    struct stcp_open lo = {.local_addr = B.addr, .local_port = 5001, .tx_size = 1 << 20, .rx_size = 1 << 20,
                           .mtu = 1500};
    B.lb = stcp_listen(B.s, &lo, 4);
    lo.local_port = 5002, lo.nodelay = true;
    B.lc = stcp_listen(B.s, &lo, 4);
    struct stcp_open co = {.local_addr = A.addr, .remote_addr = B.addr, .local_port = 40001, .remote_port = 5001,
                           .tx_size = 1 << 20, .rx_size = 1 << 20, .mtu = 1500};
    A.bulk = stcp_connect(A.s, &co, now);
    co.local_port = 40002, co.remote_port = 5002, co.nodelay = true;
    A.ctl = stcp_connect(A.s, &co, now);
    pull(&A);

    uint64_t end = (uint64_t)(seconds * 1e6), warm = 1000000, read_at_warm = 0;
    struct stcp_info i0 = {0};
    bool warmed = false;
    unsigned stuck = 0;
    while (now < end) {
        /* Next event: an arrival, a release, a timer or a pass of a busy endpoint. */
        uint64_t t = UINT64_MAX;
        if (air_n)
            t = air[0]->at;
        if (up.next_release < t) t = up.next_release;
        if (down.next_release < t) t = down.next_release;
        for (int k = 0; k < 2; k++) {
            struct ep *e = k ? &B : &A;
            uint64_t d = stcp_timers(e->s, now);
            if (d < t) t = d;
            /* The task runs when its previous pass ends if it has frames, output and device room, or a control
             * message due. */
            struct stcp_conn *ctl = e == (download ? &B : &A) ? e->ctl : NULL;
            uint64_t want = UINT64_MAX;
            if (e->rx_n || ((stcp_pending(e->s) || e->s == NULL) && dev_room(e->out)))
                want = now;
            if (ctl && stcp_state(ctl) == STCP_ESTABLISHED && next_ctl < want)
                want = next_ctl;
            if (want != UINT64_MAX) {
                uint64_t r = e->busy_until > want ? e->busy_until : want;
                if (r < t) t = r;
            }
        }
        if (t == UINT64_MAX)
            break;
        if (t > now) {
            now = t;
            stuck = 0;
        } else if (++stuck > 1000000) {
            /* Events at one instant forever: a livelock in the TCP or the model. */
            printf("FAIL: no progress at %" PRIu64 " us (A rx %zu, B rx %zu, up %" PRIu64 ", down %" PRIu64
                   ", air %zu, A deadline %" PRIu64 ", B deadline %" PRIu64 ")\n", now, A.rx_n, B.rx_n,
                   up.next_release, down.next_release, air_n, stcp_timers(A.s, now), stcp_timers(B.s, now));
            return 1;
        }
        while (air_n && air[0]->at <= now) {
            struct frame *f = air_pop();
            struct ep *e = f->dst == A.addr ? &A : &B;
            if (e->rx_n == e->rx_cap)
                e->rx = realloc(e->rx, (e->rx_cap = e->rx_cap ? 2 * e->rx_cap : 256) * sizeof *e->rx);
            e->rx[e->rx_n++] = f;
        }
        if (up.next_release <= now)
            dev_release(&up);
        if (down.next_release <= now)
            dev_release(&down);
        for (int k = 0; k < 2; k++) {
            struct ep *e = k ? &B : &A;
            /* Arrivals, timers and freed device room (design 3.5 step 5) wake an idle task. */
            if (e->busy_until <= now)
                pass(e);
        }
        if (!warmed && now >= warm) {
            warmed = true;
            read_at_warm = bulk_read;
            stcp_info(bulk_from_a ? A.bulk : B.bulk, &i0);
        }
    }
    struct stcp_conn *snd = bulk_from_a ? A.bulk : B.bulk;
    if (!A.bulk || !B.bulk || stcp_state(A.bulk) != STCP_ESTABLISHED) {
        printf("FAIL: the bulk connection is not established (A %d, B %d) at %" PRIu64 " us\n",
               A.bulk ? (int)stcp_state(A.bulk) : -1, B.bulk ? (int)stcp_state(B.bulk) : -1, now);
        return 1;
    }
    struct stcp_info si, ri;
    stcp_info(snd, &si);
    stcp_info(bulk_from_a ? B.bulk : A.bulk, &ri);
    double secs = (double)(now - warm) / 1e6;
    double mbit = (double)(bulk_read - read_at_warm) * 8 / secs / 1e6;
    struct dir *dd = data_dir;
    double rtx_pct = 100.0 * (double)(si.retransmits - i0.retransmits) / (double)(si.segs_out - i0.segs_out);
    qsort(lat, lat_n, sizeof *lat, cmp64);
    uint64_t bn = 0, bsum = 0, b50 = UINT64_MAX, b99 = UINT64_MAX, acc = 0;
    for (int k = 0; k <= 64; k++) bn += bursts[k], bsum += bursts[k] * (uint64_t)k;
    for (int k = 0; k <= 64; k++) {
        acc += bursts[k];
        if (b50 == UINT64_MAX && acc * 2 >= bn) b50 = (uint64_t)k;
        if (b99 == UINT64_MAX && acc * 100 >= bn * 99) b99 = (uint64_t)k;
    }
    if (!bn)
        b50 = b99 = 0;
    printf("%s %s cc=%s loss=%.3f reorder=%.3f q=%u ap_queue=%u ack=%s\n", download ? "download" : "upload",
           "sim", cc, loss, reorder, q, ap_cap, ack_per_segment ? "per-segment" : "per-batch");
    printf("  throughput %.1f Mbit/s over %.1f s; delivered %" PRIu64 " bytes, verified\n", mbit, secs, bulk_read);
    printf("  sender: segments %" PRIu64 ", retransmitted %.2f%%, rto %" PRIu64 ", tlp %" PRIu64
           ", recoveries %" PRIu64 " (%" PRIu64 " undone), dsack %" PRIu64 ", reordering_seen %d reo_mult %u\n",
           si.segs_out - i0.segs_out, rtx_pct, si.rto_events, si.tlp_probes, si.fast_recoveries, si.undone, si.dsacks_received,
           si.reordering_seen, si.reo_wnd_mult);
    printf("  sender: srtt %.1f ms, min_rtt %.1f ms, rto %.0f ms, cwnd %u segments, ssthresh %u\n",
           si.srtt_us / 1e3, si.min_rtt_us / 1e3, si.rto_us / 1e3, si.cwnd / (si.mss ? si.mss : 1),
           si.ssthresh == UINT32_MAX ? 0 : si.ssthresh / (si.mss ? si.mss : 1));
    printf("  path: %" PRIu64 " frames, %" PRIu64 " lost on air, %" PRIu64 " reordered, %" PRIu64
           " dropped at the bottleneck queue; receiver out-of-order segments %" PRIu64 "\n",
           dd->frames, dd->lost, dd->reordered, dd->drops, ri.ooo_segments);
    printf("  bottleneck: %" PRIu64 " releases, %.1f%% found fewer frames than they could carry\n", dd->releases,
           dd->releases ? 100.0 * (double)dd->short_releases / (double)dd->releases : 0.0);
    printf("  data segments sent per ACK processed: mean %.1f, p50 %" PRIu64 ", p99 %" PRIu64 ", max %" PRIu64 " segments\n",
           bn ? (double)bsum / (double)bn : 0.0, b50, b99, burst_max);
    printf("  control flow: %" PRIu64 " sent, %" PRIu64 " received, latency p50 %.1f ms, p99 %.1f ms, max %.1f ms\n",
           ctl_sent, ctl_recv, pct(lat, lat_n, 0.5) / 1e3, pct(lat, lat_n, 0.99) / 1e3,
           lat_n ? lat[lat_n - 1] / 1e3 : 0.0);
    return 0;
}
