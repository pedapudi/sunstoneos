/* Congestion control: NewReno (RFC 5681, RFC 6582) and CUBIC (RFC 9438) behind one interface, which also dispatches
 * to BBR (tcp_bbr.c). Windows are in bytes. Loss recovery itself (which segment to send, and when) is RFC 6675's and
 * RACK-TLP's, in tcp_loss.c; these functions only set cwnd and ssthresh. */
#include "tcp_internal.h"

uint32_t cc_flight_size(const struct stcp_conn *c) { return c->snd_nxt - c->snd_una; }

void cc_init(struct stcp_conn *c, uint64_t now)
{
    /* RFC 6928: IW = min(10 * MSS, max(2 * MSS, 14600)), with the segment count a stack parameter. */
    uint32_t smss = c->smss, iw = c->stack->p.initial_window * smss, cap = 2 * smss > 14600 ? 2 * smss : 14600;
    if (c->stack->p.initial_window <= 10 && iw > cap)
        iw = cap;
    c->cwnd = iw;
    c->ssthresh = UINT32_MAX; /* RFC 5681 3.1: arbitrarily high. */
    c->ca_acked = 0;
    c->cubic = (struct cubic){0};
    /* Only BBR paces; the others send as the window opens. */
    c->bbr = (struct bbr){0};
    c->pace_rate = 0;
    c->pace_at = 0;
    if (c->cc == STCP_CC_BBR)
        bbr_init(c, now);
}

static uint64_t cube_root(uint64_t x)
{
    uint64_t lo = 0, hi = 2097152; /* 2^21 cubed exceeds 2^63. */
    while (lo < hi) {
        uint64_t mid = (lo + hi + 1) / 2;
        if (mid * mid * mid <= x)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}

/* RFC 9438 constants: C = 0.4 segments/s^3, beta = 0.7, alpha = 3 (1 - beta) / (1 + beta) = 0.529 (542/1024). */
#define CUBIC_BETA_1024 717u
#define CUBIC_ALPHA_1024 542u

/* W_cubic(t) in bytes, t and K in ms (RFC 9438 figure 1). */
static uint64_t w_cubic(const struct stcp_conn *c, int64_t t_ms)
{
    int64_t d = t_ms - (int64_t)c->cubic.k_ms;
    if (d > 100000)
        d = 100000; /* 100 s from K is far past any window; the bound keeps d^3 within 64 bits. */
    if (d < -100000)
        d = -100000;
    /* 0.4 * d^3 segments with d in ms: 4 * d^3 / 10^10. */
    int64_t segs_1000 = 4 * d * d * d / 10000000; /* thousandths of a segment */
    int64_t w = (int64_t)c->cubic.origin + segs_1000 * (int64_t)c->smss / 1000;
    return w < (int64_t)c->smss ? c->smss : (uint64_t)w;
}

static void cubic_ack(struct stcp_conn *c, uint32_t acked, uint64_t now)
{
    struct cubic *k = &c->cubic;
    uint32_t smss = c->smss;
    if (k->epoch_us == 0) {
        /* Start of a congestion-avoidance stage (RFC 9438 4.2 and 4.8). */
        k->epoch_us = now;
        if (k->w_max > c->cwnd) {
            k->origin = k->w_max;
            /* K = cbrt((W_max - cwnd_epoch) / C), in ms: cbrt(segments * 2.5 * 10^9). */
            k->k_ms = (uint32_t)cube_root((uint64_t)(k->w_max - c->cwnd) * 2500000000ull / smss);
        } else {
            k->origin = c->cwnd;
            k->k_ms = 0;
        }
        k->w_est = (uint64_t)c->cwnd << 10;
        k->rem = 0;
    }
    uint64_t t_ms = (now - k->epoch_us) / 1000;
    uint64_t target = w_cubic(c, (int64_t)(t_ms + c->srtt_us / 1000));
    if (target < c->cwnd)
        target = c->cwnd;
    if (target > c->cwnd + c->cwnd / 2)
        target = c->cwnd + c->cwnd / 2;
    /* Reno-friendly estimate (RFC 9438 4.3, figure 4), alpha 1 once W_est reaches cwnd_prior. */
    uint32_t alpha = (k->w_est >> 10) >= k->cwnd_prior ? 1024u : CUBIC_ALPHA_1024;
    k->w_est += (uint64_t)alpha * acked * smss / c->cwnd;
    if (w_cubic(c, (int64_t)t_ms) < (k->w_est >> 10)) {
        if ((k->w_est >> 10) > c->cwnd)
            c->cwnd = (uint32_t)(k->w_est >> 10);
        return;
    }
    /* Concave and convex regions (RFC 9438 4.4, 4.5): (target - cwnd) / cwnd per SMSS acknowledged. */
    k->rem += (target - c->cwnd) * acked;
    uint64_t inc = k->rem / c->cwnd;
    k->rem -= inc * c->cwnd;
    c->cwnd += (uint32_t)inc;
}

void cc_on_ack(struct stcp_conn *c, uint32_t acked, uint32_t prior_flight, uint64_t now)
{
    /* Grow only while the window limits the sender (RFC 7661 4; RFC 9438 4.6 asks the same of implementations that
     * reduce from cwnd). In slow start, as Linux, the window may reach twice what was in flight
     * (linux:include/net/tcp.h:1658-1670). */
    bool slow = c->cwnd < c->ssthresh;
    bool limited = c->cwnd_limited || (slow && c->cwnd < 2 * prior_flight);
    c->cwnd_limited = false;
    if (!limited) {
        /* RFC 9438 4.2: CUBIC's time excludes periods that the application limited. */
        if (c->cubic.epoch_us)
            c->cubic.epoch_us += now - c->cubic.last_us;
        c->cubic.last_us = now;
        return;
    }
    c->cubic.last_us = now;
    if (slow) {
        /* Slow start counts every byte acknowledged, as Linux (linux:net/ipv4/tcp_cong.c:459-466), because a
         * stretch ACK (one per receive batch, or one per GRO segment) stands for many segments. */
        uint32_t room = c->ssthresh - c->cwnd;
        uint32_t add = acked < room ? acked : room;
        c->cwnd += add;
        acked -= add;
        if (acked == 0)
            return;
    }
    if (c->cc == STCP_CC_CUBIC) {
        cubic_ack(c, acked, now);
        return;
    }
    /* Congestion avoidance by byte counting: one SMSS per cwnd of bytes acknowledged (RFC 5681 3.1, RFC 3465 2.1). */
    c->ca_acked += acked;
    while (c->ca_acked >= c->cwnd) {
        c->ca_acked -= c->cwnd;
        c->cwnd += c->smss;
    }
}

static uint32_t reduced_ssthresh(const struct stcp_conn *c)
{
    /* RFC 5681 (4) reduces from FlightSize, which counts the SACKed bytes beyond a hole. With a hole that stays open
     * while the peer's window is large, FlightSize can be several times cwnd, and the reduction would raise cwnd and
     * burst into the queue that dropped the segment. Linux reduces from cwnd (linux:net/ipv4/tcp_cong.c:518-523,
     * tcp_cubic.c:352). The smaller of the two keeps RFC 5681's rule for a sender the application limits and never
     * raises the window. */
    uint32_t flight = cc_flight_size(c);
    if (flight > c->cwnd)
        flight = c->cwnd;
    uint32_t s = c->cc == STCP_CC_CUBIC ? (uint32_t)((uint64_t)flight * CUBIC_BETA_1024 / 1024) : flight / 2;
    return s > 2u * c->smss ? s : 2u * c->smss;
}

static void cubic_reduce(struct stcp_conn *c)
{
    struct cubic *k = &c->cubic;
    /* Fast convergence (RFC 9438 4.7): with several flows on one link, a window below the last W_max lowers it. */
    if (c->cwnd < k->w_max)
        k->w_max = (uint32_t)((uint64_t)c->cwnd * (1024 + CUBIC_BETA_1024) / 2048);
    else
        k->w_max = c->cwnd;
    k->cwnd_prior = c->cwnd;
    k->epoch_us = 0;
}

void cc_on_loss(struct stcp_conn *c, uint64_t now)
{
    (void)now;
    if (c->cc == STCP_CC_BBR) {
        bbr_on_recovery(c);
        return;
    }
    if (c->cc == STCP_CC_CUBIC)
        cubic_reduce(c);
    /* RFC 5681 (4) and RFC 6675 5 step (4.2): ssthresh = cwnd = max(FlightSize / 2, 2 SMSS); CUBIC uses beta 0.7
     * (RFC 9438 figure 5). */
    c->ssthresh = reduced_ssthresh(c);
    c->cwnd = c->ssthresh;
    c->ca_acked = 0;
}

void cc_on_rto(struct stcp_conn *c)
{
    if (c->cc == STCP_CC_BBR) {
        bbr_on_rto(c);
        return;
    }
    if (c->cc == STCP_CC_CUBIC) {
        cubic_reduce(c);
        c->cubic.w_max = 0; /* RFC 9438 4.8: K = 0 and W_max = cwnd at the start of the next stage. */
    }
    /* RFC 5681 (4) and the loss window of one SMSS. */
    c->ssthresh = reduced_ssthresh(c);
    c->cwnd = c->smss;
    c->ca_acked = 0;
}
