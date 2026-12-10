/* Bottleneck simulation of the SunstoneOS TCP's congestion control (network/tcp, docs/designs/tcp-bbr.md).
 *
 * One host sends bulk data on one or more connections to another host through a single bottleneck:
 *
 *   sender -> FIFO queue of a fixed number of packets, drained at a fixed bit rate -> random loss -> delay -> receiver
 *   sender <- delay <- receiver
 *
 * The queue drops arrivals when it is full. The rate counts IPv4 packet bytes, so a connection with 1,448-byte
 * segments can carry at most 96.5% of it as data. Each connection has its own congestion control. Both hosts process
 * a frame when it arrives and take no time to do it; --aggregate-us delivers frames only at multiples of an interval,
 * which stands for a link that aggregates. The sender's application keeps every TX ring full, and every delivered byte
 * is checked against the pattern sent.
 *
 * The run is split into phases at the times --phases gives. For each phase it reports each connection's goodput, the
 * time packets spent in the queue, and the drops. A queue that never empties shows as a 10th percentile of queue time
 * well above the time to send one packet. --rate-change changes the bottleneck rate during the run. --trace-ms prints
 * the first connection's state at intervals. --cost measures the host time the sender spends in stcp_input for each
 * ACK and in stcp_output for each data segment. */
#define _POSIX_C_SOURCE 200809L
#include "../network/tcp/tcp.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAXF 1500
#define MAXFLOWS 8
#define MAXPHASES 8
#define IP_HEADER 20

struct frame {
    uint64_t at_ns, order, enq_ns;
    bool to_receiver;
    uint16_t len;
    uint8_t data[MAXF];
};

static uint64_t rng = 88172645463325252ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static double rndf(void) { return (double)(rnd() >> 11) / 9007199254740992.0; }

/* Frames in flight: a binary heap by arrival time, then by the order sent. */
static struct frame **air;
static size_t air_n, air_cap;
static uint64_t air_order;
static bool before(const struct frame *a, const struct frame *b)
{
    return a->at_ns < b->at_ns || (a->at_ns == b->at_ns && a->order < b->order);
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

struct u32s { uint32_t *v; size_t n, cap; };
static void u32s_add(struct u32s *a, uint32_t x)
{
    if (a->n == a->cap)
        a->v = realloc(a->v, (a->cap = a->cap ? 2 * a->cap : 4096) * sizeof *a->v);
    a->v[a->n++] = x;
}
static int cmp32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
static double pct(const struct u32s *a, double p) { return a->n ? a->v[(size_t)((double)(a->n - 1) * p)] / 1e3 : 0; }

struct phase {
    uint64_t start_ns, end_ns;
    uint64_t read0[MAXFLOWS], read1[MAXFLOWS];
    struct stcp_info i0[MAXFLOWS], i1[MAXFLOWS];
    struct u32s queue_us;       /* Time each packet spent in the queue, service included. */
    uint64_t drops, lost, packets, bytes, capacity_bits;
    bool begun, ended;
};

#define SENDER 0x0a000001u
#define RECEIVER 0x0a000002u

static uint64_t now_ns;
static struct stcp_stack *S, *R;
static struct stcp_conn *sc[MAXFLOWS], *rc[MAXFLOWS];
static struct stcp_listener *lis[MAXFLOWS];
static enum stcp_cc flow_cc[MAXFLOWS];
static const char *flow_name[MAXFLOWS];
static unsigned nflows;
static uint64_t flow_start_ns[MAXFLOWS];
static uint64_t written[MAXFLOWS], read_bytes[MAXFLOWS];

/* The bottleneck. */
static struct frame **queue;
static unsigned q_cap, q_head, q_count;
static uint64_t rate_bps, next_depart_ns = UINT64_MAX;
static uint64_t fwd_delay_ns, rev_delay_ns, aggregate_ns;
static double loss;
static struct phase phases[MAXPHASES];
static unsigned nphases;
static struct phase *cur;
static uint64_t interval_drops, interval_queue_us, interval_packets;

/* Cost of the sender's TCP calls. */
static bool cost;
static uint64_t ack_ns, ack_n, seg_ns, seg_n, out_calls, clock_ns;
static uint64_t host_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void *xalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void xfree(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static void no_event(void *ctx, struct stcp_conn *c, unsigned ev) { (void)ctx, (void)c, (void)ev; }

static uint8_t pattern(unsigned flow, uint64_t off) { return (uint8_t)(((off + flow) * 2654435761u) >> 13 ^ off >> 9); }

static uint64_t aggregated(uint64_t at_ns)
{
    return aggregate_ns ? (at_ns + aggregate_ns - 1) / aggregate_ns * aggregate_ns : at_ns;
}

static uint64_t service_ns(const struct frame *f) { return (uint64_t)(f->len + IP_HEADER) * 8u * 1000000000u / rate_bps; }

static void bottleneck_put(struct frame *f)
{
    if (q_count >= q_cap) {
        if (cur)
            cur->drops++;
        interval_drops++;
        free(f);
        return;
    }
    f->enq_ns = now_ns;
    queue[(q_head + q_count++) % q_cap] = f;
    if (q_count == 1)
        next_depart_ns = now_ns + service_ns(f);
}

static void bottleneck_depart(void)
{
    struct frame *f = queue[q_head];
    q_head = (q_head + 1) % q_cap;
    q_count--;
    uint32_t us = (uint32_t)((now_ns - f->enq_ns) / 1000u);
    if (cur) {
        u32s_add(&cur->queue_us, us);
        cur->packets++;
        cur->bytes += f->len + IP_HEADER;
    }
    interval_queue_us += us;
    interval_packets++;
    next_depart_ns = q_count ? now_ns + service_ns(queue[q_head]) : UINT64_MAX;
    if (rndf() < loss) {
        if (cur)
            cur->lost++;
        free(f);
        return;
    }
    f->at_ns = aggregated(now_ns + fwd_delay_ns);
    air_push(f);
}

static void app(void)
{
    for (unsigned i = 0; i < nflows; i++) {
        if (sc[i] && stcp_state(sc[i]) == STCP_ESTABLISHED) {
            uint8_t *p1, *p2;
            size_t n1, n2;
            size_t free_bytes = stcp_tx_reserve(sc[i], &p1, &n1, &p2, &n2);
            for (size_t k = 0; k < n1; k++)
                p1[k] = pattern(i, written[i] + k);
            for (size_t k = 0; k < n2; k++)
                p2[k] = pattern(i, written[i] + n1 + k);
            stcp_tx_commit(sc[i], free_bytes);
            written[i] += free_bytes;
        }
        if (!rc[i] && lis[i])
            rc[i] = stcp_accept(lis[i]);
        if (rc[i]) {
            const uint8_t *p1, *p2;
            size_t n1, n2;
            size_t n = stcp_rx_peek(rc[i], &p1, &n1, &p2, &n2);
            for (size_t k = 0; k < n; k++)
                if ((k < n1 ? p1[k] : p2[k - n1]) != pattern(i, read_bytes[i] + k)) {
                    printf("FAIL: flow %u byte %" PRIu64 " differs\n", i, read_bytes[i] + k);
                    exit(1);
                }
            stcp_rx_consume(rc[i], n);
            read_bytes[i] += n;
        }
    }
}

static void pull(struct stcp_stack *s, bool to_receiver)
{
    uint8_t buf[MAXF];
    for (;;) {
        uint32_t src, dst;
        size_t n = stcp_output_reset(s, buf, sizeof buf - IP_HEADER, &src, &dst);
        if (!n) {
            struct stcp_conn *c = stcp_pending(s);
            if (!c)
                return;
            uint64_t t0 = cost && to_receiver ? host_ns() : 0;
            n = stcp_output(c, buf, sizeof buf - IP_HEADER, now_ns / 1000u);
            if (cost && to_receiver) {
                /* Calls that return nothing, such as one that pacing stops, are charged to the segments sent. */
                seg_ns += host_ns() - t0, out_calls++;
                seg_n += n > 60;
            }
            if (!n)
                continue;
        }
        struct frame *f = calloc(1, sizeof *f);
        f->to_receiver = to_receiver;
        f->len = (uint16_t)n;
        memcpy(f->data, buf, n);
        if (to_receiver) {
            bottleneck_put(f);
        } else {
            f->at_ns = aggregated(now_ns + rev_delay_ns);
            air_push(f);
        }
    }
}

static enum stcp_cc cc_of(const char *name)
{
    if (!strcmp(name, "bbr")) return STCP_CC_BBR;
    if (!strcmp(name, "cubic")) return STCP_CC_CUBIC;
    if (!strcmp(name, "newreno")) return STCP_CC_NEWRENO;
    fprintf(stderr, "unknown congestion control %s\n", name);
    exit(2);
}

static const char *bbr_state_name(unsigned s)
{
    static const char *names[] = {"startup", "drain", "down", "cruise", "refill", "up", "probe-rtt"};
    return s < 7 ? names[s] : "?";
}

static void phase_edges(void)
{
    for (unsigned k = 0; k < nphases; k++) {
        struct phase *p = &phases[k];
        if (!p->begun && now_ns >= p->start_ns) {
            p->begun = true;
            for (unsigned i = 0; i < nflows; i++) {
                p->read0[i] = read_bytes[i];
                if (sc[i])
                    stcp_info(sc[i], &p->i0[i]);
            }
            cur = p;
        }
        if (p->begun && !p->ended && now_ns >= p->end_ns) {
            p->ended = true;
            for (unsigned i = 0; i < nflows; i++) {
                p->read1[i] = read_bytes[i];
                if (sc[i])
                    stcp_info(sc[i], &p->i1[i]);
            }
            if (cur == p)
                cur = NULL;
        }
    }
}

int main(int argc, char **argv)
{
    double seconds = 20, rate_mbit = 300, rtt_ms = 7, stagger = 0, change_at = 0, change_mbit = 0, trace_ms = 0;
    unsigned ring = 4u << 20;
    const char *flows = "bbr", *phase_arg = "2";
    q_cap = 256;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds")) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--rate")) rate_mbit = atof(argv[++i]);
        else if (!strcmp(argv[i], "--rtt-ms")) rtt_ms = atof(argv[++i]);
        else if (!strcmp(argv[i], "--loss")) loss = atof(argv[++i]);
        else if (!strcmp(argv[i], "--queue")) q_cap = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--flows")) flows = argv[++i];
        else if (!strcmp(argv[i], "--stagger")) stagger = atof(argv[++i]);
        else if (!strcmp(argv[i], "--phases")) phase_arg = argv[++i];
        else if (!strcmp(argv[i], "--rate-change")) change_at = atof(argv[++i]), change_mbit = atof(argv[++i]);
        else if (!strcmp(argv[i], "--aggregate-us")) aggregate_ns = (uint64_t)atoi(argv[++i]) * 1000u;
        else if (!strcmp(argv[i], "--trace-ms")) trace_ms = atof(argv[++i]);
        else if (!strcmp(argv[i], "--ring")) ring = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cost")) cost = true;
        else if (!strcmp(argv[i], "--seed")) rng = strtoull(argv[++i], NULL, 0);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    rate_bps = (uint64_t)(rate_mbit * 1e6);
    fwd_delay_ns = rev_delay_ns = (uint64_t)(rtt_ms * 1e6 / 2);
    queue = calloc(q_cap, sizeof *queue);
    uint64_t end_ns = (uint64_t)(seconds * 1e9);

    char *list = strdup(flows);
    for (char *t = strtok(list, ","); t && nflows < MAXFLOWS; t = strtok(NULL, ",")) {
        flow_name[nflows] = t;
        flow_cc[nflows] = cc_of(t);
        flow_start_ns[nflows] = (uint64_t)(stagger * 1e9) * nflows;
        nflows++;
    }
    char *plist = strdup(phase_arg);
    for (char *t = strtok(plist, ","); t && nphases < MAXPHASES; t = strtok(NULL, ",")) {
        phases[nphases].start_ns = (uint64_t)(atof(t) * 1e9);
        if (nphases)
            phases[nphases - 1].end_ns = phases[nphases].start_ns;
        nphases++;
    }
    phases[nphases - 1].end_ns = end_ns;

    struct stcp_params p;
    stcp_params_default(&p);
    struct stcp_env env = {.alloc = xalloc, .release = xfree, .event = no_event};
    memcpy(env.secret, "bottleneck-key!!", 16);
    S = stcp_stack_create(&env, &p);
    env.secret[0] ^= 1;
    R = stcp_stack_create(&env, &p);
    for (unsigned i = 0; i < nflows; i++) {
        struct stcp_open lo = {.local_addr = RECEIVER, .local_port = (uint16_t)(5000 + i), .tx_size = 65536,
                               .rx_size = ring, .mtu = 1500};
        lis[i] = stcp_listen(R, &lo, 4);
    }
    if (cost) {
        uint64_t t0 = host_ns();
        for (int k = 0; k < 100000; k++)
            (void)host_ns();
        clock_ns = (host_ns() - t0) / 100000;
    }

    uint64_t next_trace_ns = trace_ms > 0 ? (uint64_t)(trace_ms * 1e6) : UINT64_MAX;
    uint64_t trace_read[MAXFLOWS] = {0};
    bool changed = false;
    unsigned stuck = 0;
    while (now_ns < end_ns) {
        uint64_t t = UINT64_MAX;
        if (air_n)
            t = air[0]->at_ns;
        if (next_depart_ns < t) t = next_depart_ns;
        for (unsigned i = 0; i < nflows; i++)
            if (!sc[i] && flow_start_ns[i] < t)
                t = flow_start_ns[i];
        uint64_t ds = stcp_timers(S, now_ns / 1000u), dr = stcp_timers(R, now_ns / 1000u);
        if (ds != UINT64_MAX && ds * 1000u < t) t = ds * 1000u;
        if (dr != UINT64_MAX && dr * 1000u < t) t = dr * 1000u;
        if (next_trace_ns < t) t = next_trace_ns;
        if (change_at > 0 && !changed && (uint64_t)(change_at * 1e9) < t) t = (uint64_t)(change_at * 1e9);
        for (unsigned k = 0; k < nphases; k++) {
            if (!phases[k].begun && phases[k].start_ns < t) t = phases[k].start_ns;
            if (!phases[k].ended && phases[k].end_ns < t) t = phases[k].end_ns;
        }
        if (t == UINT64_MAX || t > end_ns)
            t = end_ns;
        if (t > now_ns) {
            now_ns = t;
            stuck = 0;
        } else if (++stuck > 1000000) {
            printf("FAIL: no progress at %" PRIu64 " ns\n", now_ns);
            return 1;
        }
        if (change_at > 0 && !changed && now_ns >= (uint64_t)(change_at * 1e9)) {
            changed = true;
            rate_bps = (uint64_t)(change_mbit * 1e6);
        }
        for (unsigned i = 0; i < nflows; i++)
            if (!sc[i] && now_ns >= flow_start_ns[i]) {
                struct stcp_open co = {.local_addr = SENDER, .remote_addr = RECEIVER, .local_port = (uint16_t)(40000 + i),
                                       .remote_port = (uint16_t)(5000 + i), .tx_size = ring, .rx_size = 65536,
                                       .mtu = 1500};
                sc[i] = stcp_connect(S, &co, now_ns / 1000u);
                stcp_set_cc(sc[i], flow_cc[i]);
            }
        if (next_depart_ns <= now_ns)
            bottleneck_depart();
        while (air_n && air[0]->at_ns <= now_ns) {
            struct frame *f = air_pop();
            if (f->to_receiver) {
                stcp_input(R, SENDER, RECEIVER, f->data, f->len, now_ns / 1000u);
            } else {
                uint64_t t0 = cost ? host_ns() : 0;
                stcp_input(S, RECEIVER, SENDER, f->data, f->len, now_ns / 1000u);
                if (cost)
                    ack_ns += host_ns() - t0, ack_n++;
            }
            free(f);
        }
        stcp_timers(S, now_ns / 1000u);
        stcp_timers(R, now_ns / 1000u);
        app();
        pull(S, true);
        pull(R, false);
        phase_edges();
        if (now_ns >= next_trace_ns) {
            struct stcp_info si;
            stcp_info(sc[0], &si);
            printf("t %.2f", now_ns / 1e9);
            for (unsigned i = 0; i < nflows; i++) {
                printf(" %s %.1f", flow_name[i], (double)(read_bytes[i] - trace_read[i]) * 8 / (trace_ms * 1e3));
                trace_read[i] = read_bytes[i];
            }
            printf(" Mbit/s; queue %.2f ms, drops %" PRIu64 "; flow 0: cwnd %u, in flight %u segments",
                   interval_packets ? (double)interval_queue_us / (double)interval_packets / 1e3 : 0.0, interval_drops,
                   si.cwnd / si.mss, si.in_flight / si.mss);
            if (flow_cc[0] == STCP_CC_BBR)
                printf(", %s, bw %.1f, max %.1f, pacing %.1f Mbit/s, min_rtt %.2f ms, hi %d, lo %d segments",
                       bbr_state_name(si.bbr_state), si.bbr_bw * 8 / 1e6, si.bbr_max_bw * 8 / 1e6,
                       si.pacing_rate * 8 / 1e6, si.bbr_min_rtt_us / 1e3,
                       si.bbr_inflight_hi == UINT32_MAX ? -1 : (int)(si.bbr_inflight_hi / si.mss),
                       si.bbr_inflight_lo == UINT32_MAX ? -1 : (int)(si.bbr_inflight_lo / si.mss));
            printf("\n");
            interval_drops = interval_queue_us = interval_packets = 0;
            next_trace_ns += (uint64_t)(trace_ms * 1e6);
        }
    }
    phase_edges();

    printf("bottleneck %.0f Mbit/s", rate_mbit);
    if (change_at > 0)
        printf(" (%.0f Mbit/s from %.1f s)", change_mbit, change_at);
    printf(", round trip %.1f ms, queue %u packets, random loss %.2f%%, flows %s", rtt_ms, q_cap, loss * 100, flows);
    if (aggregate_ns)
        printf(", delivery every %" PRIu64 " us", aggregate_ns / 1000u);
    printf("\n");
    for (unsigned k = 0; k < nphases; k++) {
        struct phase *ph = &phases[k];
        double secs = (double)(ph->end_ns - ph->start_ns) / 1e9, total = 0;
        qsort(ph->queue_us.v, ph->queue_us.n, sizeof(uint32_t), cmp32);
        for (unsigned i = 0; i < nflows; i++)
            total += (double)(ph->read1[i] - ph->read0[i]) * 8 / secs / 1e6;
        printf("phase %.1f to %.1f s: goodput %.1f Mbit/s; queue time p10 %.2f, p50 %.2f, p99 %.2f ms; "
               "%" PRIu64 " packets, %" PRIu64 " dropped at the queue (%.3f%%), %" PRIu64 " lost at random\n",
               ph->start_ns / 1e9, ph->end_ns / 1e9, total, pct(&ph->queue_us, 0.10), pct(&ph->queue_us, 0.50),
               pct(&ph->queue_us, 0.99), ph->packets, ph->drops,
               ph->packets + ph->drops ? 100.0 * (double)ph->drops / (double)(ph->packets + ph->drops) : 0.0, ph->lost);
        for (unsigned i = 0; i < nflows; i++) {
            const struct stcp_info *a = &ph->i0[i], *b = &ph->i1[i];
            double mbit = (double)(ph->read1[i] - ph->read0[i]) * 8 / secs / 1e6;
            uint64_t segs = b->segs_out - a->segs_out;
            printf("  flow %u %-7s %.1f Mbit/s (%.0f%%), retransmitted %.2f%%, timeouts %" PRIu64 ", recoveries %" PRIu64
                   ", pacing waits %" PRIu64 "\n", i, flow_name[i], mbit, total > 0 ? 100 * mbit / total : 0.0,
                   segs ? 100.0 * (double)(b->retransmits - a->retransmits) / (double)segs : 0.0,
                   b->rto_events - a->rto_events, b->fast_recoveries - a->fast_recoveries,
                   b->pacing_waits - a->pacing_waits);
        }
    }
    for (unsigned i = 0; i < nflows; i++) {
        if (!sc[i] || !rc[i] || stcp_state(sc[i]) != STCP_ESTABLISHED) {
            printf("FAIL: flow %u is not established\n", i);
            return 1;
        }
        struct stcp_info si;
        stcp_info(sc[i], &si);
        if (flow_cc[i] == STCP_CC_BBR)
            printf("  flow %u at the end: %s, bw %.1f Mbit/s, min_rtt %.2f ms, cwnd %u segments, %" PRIu64 " rounds, %"
                   PRIu64 " ProbeRTT\n", i, bbr_state_name(si.bbr_state), si.bbr_bw * 8 / 1e6, si.bbr_min_rtt_us / 1e3,
                   si.cwnd / si.mss, si.bbr_rounds, si.bbr_probe_rtts);
    }
    if (cost && ack_n && seg_n)
        printf("host cost: %.0f ns per ACK processed (%" PRIu64 " ACKs), %.0f ns of stcp_output per data segment sent (%"
               PRIu64 " segments); %" PRIu64 " ns of clock reads taken out of each call\n",
               (double)ack_ns / (double)ack_n - (double)clock_ns, ack_n,
               ((double)seg_ns - (double)(out_calls * clock_ns)) / (double)seg_n, seg_n, clock_ns);
    uint64_t all = 0;
    for (unsigned i = 0; i < nflows; i++)
        all += read_bytes[i];
    printf("delivered %" PRIu64 " bytes, verified\n", all);
    return 0;
}
