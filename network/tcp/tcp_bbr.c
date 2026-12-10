/* BBR congestion control, version 3 (draft-ietf-ccwg-bbr-05; docs/designs/tcp-bbr.md). The connection sends at the
 * rate the path was measured to deliver and keeps about two round trips of data in flight. It reduces when the loss
 * rate of a round exceeds 2% or a loss shows that the delivery rate fell, so random loss well under 2% does not hold
 * it down. Section numbers and function names in the comments are the draft's. Volumes are bytes, rates are bytes per
 * second, times are microseconds, and gains are hundredths.
 *
 * This file sets cwnd and the pacing rate. The scoreboard (tcp_loss.c) gives it a delivery-rate sample on every ACK
 * and every segment marked lost; the output path (tcp_out.c) enforces both limits. */
#include "tcp_internal.h"

#define INF32 UINT32_MAX
#define INF64 UINT64_MAX

/* Every constant below is the draft's default (2.4 to 2.13). */
#define STARTUP_PACING_GAIN 277u /* 4 ln 2: the least gain that doubles the sending rate each round. */
#define DRAIN_PACING_GAIN 50u    /* Removes Startup's queue, at most one bandwidth-delay product, in about a round. */
#define DOWN_PACING_GAIN 90u
#define UP_PACING_GAIN 125u
#define CWND_GAIN 200u           /* Lets the rate double in a round; covers delayed and aggregated ACKs. */
#define UP_CWND_GAIN 225u
#define PROBE_RTT_CWND_GAIN 50u
#define LOSS_THRESH_PCT 2u       /* The largest loss rate of a round that a bandwidth probe accepts. */
#define BETA_PCT 70u             /* No single reduction is stronger than CUBIC's. */
#define HEADROOM_PCT 15u         /* Left under inflight_hi for other flows while cruising. */
#define MIN_PIPE_SEGS 4u         /* Two segments and their ACKs in flight with a delayed-ACK receiver. */
#define PACING_MARGIN_PCT 1u
#define FULL_BW_GROWTH_PCT 125u
#define FULL_BW_ROUNDS 3u        /* Gives a receiver time to open its window before the pipe is called full. */
#define STARTUP_FULL_LOSS_EVENTS 6u
#define PROBE_RTT_INTERVAL_US 5000000u
#define PROBE_RTT_DURATION_US 200000u
#define MIN_RTT_FILTER_US 10000000u
#define PROBE_WAIT_BASE_US 2000000u /* Plus up to 1 s at random. */
#define RENO_ROUNDS_MAX 63u
#define EXTRA_ACKED_SLOT_ROUNDS 5u /* Two slots: the aggregation allowance remembers 10 rounds (ExtraAckedFilterLen). */
#define OFFLOAD_QUANTA 3u        /* A quantum in the device, one in transit, one the receiver has not acknowledged. */

enum { ACKS_INIT, ACKS_REFILLING, ACKS_PROBE_STARTING, ACKS_PROBE_FEEDBACK, ACKS_PROBE_STOPPING };

static uint32_t clamp32(uint64_t v) { return v > INF32 - 1 ? INF32 - 1 : (uint32_t)v; }
static uint32_t min_pipe_cwnd(const struct stcp_conn *c) { return MIN_PIPE_SEGS * c->smss; }

static bool in_probe_bw(const struct bbr *b)
{
    return b->state >= STCP_BBR_PROBE_DOWN && b->state <= STCP_BBR_PROBE_UP;
}

static uint32_t initial_cwnd(const struct stcp_conn *c)
{
    uint32_t iw = c->stack->p.initial_window * c->smss, cap = 2u * c->smss > 14600 ? 2u * c->smss : 14600;
    return c->stack->p.initial_window <= 10 && iw > cap ? cap : iw;
}

static uint32_t random32(struct bbr *b)
{
    b->rng ^= b->rng << 13;
    b->rng ^= b->rng >> 17;
    b->rng ^= b->rng << 5;
    return b->rng;
}

/* 5.6.4.2 BBRBDPMultiple. */
static uint32_t bdp_multiple(const struct stcp_conn *c, uint64_t bw, unsigned gain)
{
    const struct bbr *b = &c->bbr;
    if (b->min_rtt_us == INF32)
        return initial_cwnd(c);
    return clamp32(bw * b->min_rtt_us / 1000000u * gain / 100u);
}

/* 5.6.4.2 BBRQuantizationBudget, with the offload budget of 5.5.8.1. */
static uint32_t quantization_budget(const struct stcp_conn *c, uint32_t cap)
{
    uint64_t budget = (uint64_t)OFFLOAD_QUANTA * pace_quantum(c);
    if (cap < budget)
        cap = clamp32(budget);
    if (cap < min_pipe_cwnd(c))
        cap = min_pipe_cwnd(c);
    if (c->bbr.state == STCP_BBR_PROBE_UP)
        cap += 2u * c->smss;
    return cap;
}

static uint32_t bbr_inflight(const struct stcp_conn *c, uint64_t bw, unsigned gain)
{
    return quantization_budget(c, bdp_multiple(c, bw, gain));
}

/* 5.3.3.5.3 BBRTargetInflight. */
static uint32_t target_inflight(const struct stcp_conn *c)
{
    uint32_t bdp = bdp_multiple(c, c->bbr.bw, 100);
    return bdp < c->cwnd ? bdp : c->cwnd;
}

static uint32_t inflight_with_headroom(const struct stcp_conn *c)
{
    const struct bbr *b = &c->bbr;
    if (b->inflight_hi == INF32)
        return INF32;
    uint32_t headroom = (uint32_t)((uint64_t)b->inflight_hi * HEADROOM_PCT / 100u);
    if (headroom < c->smss)
        headroom = c->smss;
    uint32_t left = b->inflight_hi > headroom ? b->inflight_hi - headroom : 0;
    return left > min_pipe_cwnd(c) ? left : min_pipe_cwnd(c);
}

static bool inflight_too_high(const struct stcp_conn *c, uint32_t lost, uint32_t tx_in_flight)
{
    return (uint64_t)lost * 100u > (uint64_t)tx_in_flight * LOSS_THRESH_PCT || (lost > 0 && !c->sack_ok);
}

/* 5.6.2 BBRSetPacingRateWithGain. Until the pipe has been filled once the rate only rises, so application-limited
 * samples cannot slow Startup. */
static void set_pacing_rate(struct stcp_conn *c, unsigned gain)
{
    uint64_t rate = c->bbr.bw * gain / 100u * (100u - PACING_MARGIN_PCT) / 100u;
    if (rate && (c->bbr.full_bw_reached || rate > c->pace_rate))
        c->pace_rate = rate;
}

static void reset_congestion_signals(struct bbr *b)
{
    b->loss_in_round = false;
    b->bw_latest = 0;
    b->inflight_latest = 0;
}

static void reset_short_term_model(struct bbr *b)
{
    b->bw_lo = INF64;
    b->inflight_lo = INF32;
}

static void reset_full_bw(struct bbr *b)
{
    b->full_bw = 0;
    b->full_bw_count = 0;
    b->full_bw_now = false;
}

static void start_round(struct stcp_conn *c) { c->bbr.next_round_delivered = c->delivered; }

static void enter_startup(struct bbr *b)
{
    b->state = STCP_BBR_STARTUP;
    b->pacing_gain = STARTUP_PACING_GAIN;
    b->cwnd_gain = CWND_GAIN;
}

/* 5.5.11.1 BBRSaveStateUponLoss. */
static void save_state(struct bbr *b)
{
    b->undo_state = b->state;
    b->undo_bw_lo = b->bw_lo;
    b->undo_inflight_lo = b->inflight_lo;
    b->undo_inflight_hi = b->inflight_hi;
}

/* 5.6.4.4 BBRSaveCwnd. */
static void save_cwnd(struct stcp_conn *c)
{
    struct bbr *b = &c->bbr;
    if (!c->in_recovery && !c->in_rto_recovery && b->state != STCP_BBR_PROBE_RTT)
        b->prior_cwnd = c->cwnd;
    else if (c->cwnd > b->prior_cwnd)
        b->prior_cwnd = c->cwnd;
}

static void restore_cwnd(struct stcp_conn *c)
{
    if (c->bbr.prior_cwnd > c->cwnd)
        c->cwnd = c->bbr.prior_cwnd;
}

/* The ProbeBW cycle (5.3.3.6). */

static void start_probe_down(struct stcp_conn *c, uint64_t now)
{
    struct bbr *b = &c->bbr;
    reset_congestion_signals(b);
    b->probe_up_cnt = INF32;
    /* BBRPickProbeWait: 2 to 3 s, and zero or one round ahead, so flows that share a queue do not probe together. */
    b->rounds_since_probe = random32(b) & 1u;
    b->bw_probe_wait_us = PROBE_WAIT_BASE_US + random32(b) % 1000000u;
    b->cycle_stamp = now;
    b->ack_phase = ACKS_PROBE_STOPPING;
    start_round(c);
    b->state = STCP_BBR_PROBE_DOWN;
    b->pacing_gain = DOWN_PACING_GAIN;
    b->cwnd_gain = CWND_GAIN;
}

static void start_probe_cruise(struct bbr *b)
{
    b->state = STCP_BBR_PROBE_CRUISE;
    b->pacing_gain = 100;
    b->cwnd_gain = CWND_GAIN;
}

static void start_probe_refill(struct stcp_conn *c)
{
    struct bbr *b = &c->bbr;
    reset_short_term_model(b);
    b->bw_probe_up_rounds = 0;
    b->bw_probe_up_acks = 0;
    b->ack_phase = ACKS_REFILLING;
    start_round(c);
    b->state = STCP_BBR_PROBE_REFILL;
    b->pacing_gain = 100;
    b->cwnd_gain = CWND_GAIN;
}

/* BBRRaiseInflightLongtermSlope: inflight_hi grows by 1, 2, 4, ... segments in successive rounds of a probe. */
static void raise_inflight_hi_slope(struct stcp_conn *c)
{
    struct bbr *b = &c->bbr;
    uint64_t growth = (uint64_t)c->smss << b->bw_probe_up_rounds;
    if (b->bw_probe_up_rounds < 30)
        b->bw_probe_up_rounds++;
    uint64_t cnt = c->cwnd / growth;
    b->probe_up_cnt = cnt ? (uint32_t)cnt : 1;
}

static void start_probe_up(struct stcp_conn *c, uint64_t delivery_rate)
{
    struct bbr *b = &c->bbr;
    b->ack_phase = ACKS_PROBE_STARTING;
    start_round(c);
    reset_full_bw(b);
    b->full_bw = delivery_rate;
    b->state = STCP_BBR_PROBE_UP;
    b->pacing_gain = UP_PACING_GAIN;
    b->cwnd_gain = UP_CWND_GAIN;
    raise_inflight_hi_slope(c);
}

/* 5.3.3.5.3 BBRIsTimeToProbeBW: the wall-clock wait has passed, or as many rounds as a Reno flow of this window
 * would need to regain it, at most 63. */
static bool time_to_probe_bw(struct stcp_conn *c, uint64_t now)
{
    struct bbr *b = &c->bbr;
    uint32_t rounds = target_inflight(c) / c->smss;
    if (rounds > RENO_ROUNDS_MAX)
        rounds = RENO_ROUNDS_MAX;
    if (now > b->cycle_stamp + b->bw_probe_wait_us || b->rounds_since_probe >= rounds) {
        start_probe_refill(c);
        return true;
    }
    return false;
}

static bool time_to_cruise(const struct stcp_conn *c)
{
    uint32_t inflight = loss_pipe(c);
    return inflight <= inflight_with_headroom(c) && inflight <= bbr_inflight(c, c->bbr.max_bw, 100);
}

static bool is_cwnd_limited(const struct bbr *b) { return b->cwnd_limited_round || b->cwnd_limited_prev; }

static bool time_to_go_down(struct stcp_conn *c, const struct rate_sample *rs)
{
    struct bbr *b = &c->bbr;
    if (is_cwnd_limited(b) && c->cwnd >= b->inflight_hi) {
        /* inflight_hi, not the path, limits the rate: the plateau test would be meaningless. */
        reset_full_bw(b);
        b->full_bw = rs->delivery_rate;
    } else if (b->full_bw_now) {
        return true;
    }
    return false;
}

/* BBRProbeInflightLongtermUpward. */
static void probe_inflight_hi_upward(struct stcp_conn *c, const struct rate_sample *rs)
{
    struct bbr *b = &c->bbr;
    if (!is_cwnd_limited(b) || c->cwnd < b->inflight_hi)
        return;
    b->bw_probe_up_acks += rs->newly_acked;
    if (b->bw_probe_up_acks >= b->probe_up_cnt) {
        uint32_t delta = b->bw_probe_up_acks / b->probe_up_cnt;
        b->bw_probe_up_acks -= delta * b->probe_up_cnt;
        b->inflight_hi = clamp32((uint64_t)b->inflight_hi + delta);
    }
    if (b->round_start)
        raise_inflight_hi_slope(c);
}

/* 5.5.6 BBRAdvanceMaxBwFilter: the slot of the cycle before the previous one is dropped. */
static void advance_max_bw_filter(struct bbr *b)
{
    if (!b->bw_hi[1])
        return; /* No sample in this cycle yet: keep the previous cycle's. */
    b->bw_hi[0] = b->bw_hi[1];
    b->bw_hi[1] = 0;
    b->max_bw = b->bw_hi[0];
}

/* BBRAdaptLongTermModel. */
static void adapt_long_term_model(struct stcp_conn *c, const struct rate_sample *rs)
{
    struct bbr *b = &c->bbr;
    if (b->ack_phase == ACKS_PROBE_STARTING && b->round_start)
        b->ack_phase = ACKS_PROBE_FEEDBACK;
    if (b->ack_phase == ACKS_PROBE_STOPPING && b->round_start) {
        /* One round after the probe stopped, its samples have all arrived. This is the one point of the cycle at
         * which the filter moves on (5.5.6); the draft's pseudocode omits leaving the phase, without which the filter
         * would advance every round and forget the probe's samples. Linux's BBRv3 leaves it here as well. */
        b->bw_probe_samples = false;
        b->ack_phase = ACKS_INIT;
        if (in_probe_bw(b) && !rs->app_limited)
            advance_max_bw_filter(b);
    }
    if (!rs->has_data || inflight_too_high(c, rs->lost, rs->tx_in_flight))
        return;
    /* The loss rate is acceptable: raise the bound to what was in flight, and further while probing. */
    if (b->inflight_hi == INF32)
        return;
    if (rs->tx_in_flight > b->inflight_hi)
        b->inflight_hi = rs->tx_in_flight;
    if (b->state == STCP_BBR_PROBE_UP)
        probe_inflight_hi_upward(c, rs);
}

/* BBRUpdateProbeBWCyclePhase. */
static void update_probe_bw_cycle(struct stcp_conn *c, const struct rate_sample *rs, uint64_t now)
{
    struct bbr *b = &c->bbr;
    if (!b->full_bw_reached)
        return;
    adapt_long_term_model(c, rs);
    switch (b->state) {
    case STCP_BBR_PROBE_DOWN:
        if (time_to_probe_bw(c, now))
            return;
        if (time_to_cruise(c))
            start_probe_cruise(b);
        break;
    case STCP_BBR_PROBE_CRUISE:
        time_to_probe_bw(c, now);
        break;
    case STCP_BBR_PROBE_REFILL:
        if (b->round_start) {
            b->bw_probe_samples = true;
            start_probe_up(c, rs->delivery_rate);
        }
        break;
    case STCP_BBR_PROBE_UP:
        if (time_to_go_down(c, rs))
            start_probe_down(c, now);
        break;
    default:
        break;
    }
}

/* Loss (5.5.10). */

/* BBRHandleLostPacket: g was just marked lost and counted in lost_total. During a bandwidth probe, a loss rate above
 * the threshold over the flight of this segment sets inflight_hi to the volume at which the rate crossed it. */
void bbr_on_lost(struct stcp_conn *c, const struct seg *g, uint64_t now)
{
    struct bbr *b = &c->bbr;
    if (!b->ready)
        return;
    if (!b->loss_in_round) {
        b->loss_round_delivered = c->delivered;
        save_state(b);
    }
    b->loss_in_round = true;
    if (!b->bw_probe_samples)
        return;
    uint32_t lost = (uint32_t)c->lost_total - g->lost, tx = g->tx_in_flight;
    if (!inflight_too_high(c, lost, tx))
        return;
    /* BBRInflightAtLoss: solve (lost_prev + x) / (inflight_prev + x) = threshold for the part x of this segment. */
    uint64_t inflight_prev = tx > g->len ? tx - g->len : 0, lost_prev = lost > g->len ? lost - g->len : 0;
    uint64_t allowed = LOSS_THRESH_PCT * inflight_prev, had = 100u * lost_prev;
    uint64_t prefix = allowed > had ? (allowed - had) / (100u - LOSS_THRESH_PCT) : 0;
    /* BBRHandleInflightTooHigh: react once for each probe. */
    b->bw_probe_samples = false;
    if (!(g->flags & SEG_APP_LIMITED)) {
        uint32_t at_loss = clamp32(inflight_prev + prefix);
        uint32_t floor = (uint32_t)((uint64_t)target_inflight(c) * BETA_PCT / 100u);
        b->inflight_hi = at_loss > floor ? at_loss : floor;
    }
    if (b->state == STCP_BBR_PROBE_UP)
        start_probe_down(c, now);
}

/* 5.5.10.3 BBRAdaptLowerBoundsFromCongestion: at the end of a round with a loss, outside a probe, the short-term
 * bounds follow what the path delivered in that round. */
static void adapt_lower_bounds(struct stcp_conn *c)
{
    struct bbr *b = &c->bbr;
    if (b->state == STCP_BBR_STARTUP || b->state == STCP_BBR_PROBE_REFILL || b->state == STCP_BBR_PROBE_UP)
        return;
    if (!b->loss_in_round)
        return;
    if (b->bw_lo == INF64)
        b->bw_lo = b->max_bw;
    if (b->inflight_lo == INF32)
        b->inflight_lo = c->cwnd;
    uint64_t bw = b->bw_lo * BETA_PCT / 100u;
    b->bw_lo = b->bw_latest > bw ? b->bw_latest : bw;
    uint32_t inflight = (uint32_t)((uint64_t)b->inflight_lo * BETA_PCT / 100u);
    b->inflight_lo = b->inflight_latest > inflight ? b->inflight_latest : inflight;
}

/* The model, on every ACK (5.2.3). */

static void update_latest_delivery_signals(struct stcp_conn *c, const struct rate_sample *rs)
{
    struct bbr *b = &c->bbr;
    b->loss_round_start = false;
    if (rs->delivery_rate > b->bw_latest)
        b->bw_latest = rs->delivery_rate;
    if (rs->delivered > b->inflight_latest)
        b->inflight_latest = rs->delivered;
    if (rs->has_data && rs->prior_delivered >= b->loss_round_delivered) {
        b->loss_round_delivered = c->delivered;
        b->loss_round_start = true;
    }
}

/* 5.5.1 BBRUpdateRound and 5.5.5 BBRUpdateMaxBw. */
static void update_max_bw(struct stcp_conn *c, const struct rate_sample *rs)
{
    struct bbr *b = &c->bbr;
    b->round_start = false;
    if (rs->has_data && rs->prior_delivered >= b->next_round_delivered) {
        start_round(c);
        b->round_count++;
        b->rounds_since_probe++;
        b->round_start = true;
        b->cwnd_limited_prev = b->cwnd_limited_round;
        b->cwnd_limited_round = false;
    }
    /* An application-limited sample counts only when it exceeds the estimate. */
    if (rs->delivery_rate && (rs->delivery_rate >= b->max_bw || !rs->app_limited)) {
        if (rs->delivery_rate > b->bw_hi[1])
            b->bw_hi[1] = rs->delivery_rate;
        b->max_bw = b->bw_hi[0] > b->bw_hi[1] ? b->bw_hi[0] : b->bw_hi[1];
    }
}

/* 5.5.9 BBRUpdateACKAggregation: how far the bytes acknowledged ran ahead of the bytes expected at the estimated
 * bandwidth since the ACK rate last fell below it. The largest excess of the last 10 rounds, one round in Startup, is
 * added to cwnd, so the sender keeps sending through the silence before an aggregated ACK. Without it a link whose
 * ACKs arrive further apart than cwnd / bw holds the flow at whatever rate it has: the probes cannot put more in
 * flight, so the bandwidth estimate never rises. The filter is two slots of five rounds, as Linux's
 * (linux:net/ipv4/tcp_bbr.c bbr_update_ack_aggregation). */
static void update_ack_aggregation(struct stcp_conn *c, const struct rate_sample *rs, uint64_t now)
{
    struct bbr *b = &c->bbr;
    uint64_t expected = b->bw * (now - b->extra_acked_start) / 1000000u;
    if (b->extra_acked_delivered <= expected) {
        b->extra_acked_delivered = 0;
        b->extra_acked_start = now;
        expected = 0;
    }
    b->extra_acked_delivered += rs->newly_acked;
    uint64_t extra = b->extra_acked_delivered - expected;
    if (extra > c->cwnd)
        extra = c->cwnd;
    if (b->round_start && ++b->extra_acked_rounds >= (b->full_bw_reached ? EXTRA_ACKED_SLOT_ROUNDS : 1u)) {
        b->extra_acked_rounds = 0;
        b->extra_acked_slot ^= 1;
        b->extra_acked[b->extra_acked_slot] = 0;
    }
    if (extra > b->extra_acked[b->extra_acked_slot])
        b->extra_acked[b->extra_acked_slot] = (uint32_t)extra;
}

static uint32_t extra_acked(const struct bbr *b)
{
    return b->extra_acked[0] > b->extra_acked[1] ? b->extra_acked[0] : b->extra_acked[1];
}

/* 5.3.1.2 BBRCheckFullBWReached: three rounds without 25% growth of the delivery rate. A round whose first ACK gave
 * no sample is not counted. */
static void check_full_bw_reached(struct bbr *b, const struct rate_sample *rs)
{
    if (b->full_bw_now || !b->round_start || rs->app_limited || !rs->delivery_rate)
        return;
    if (rs->delivery_rate * 100u >= b->full_bw * FULL_BW_GROWTH_PCT) {
        reset_full_bw(b);
        b->full_bw = rs->delivery_rate;
        return;
    }
    b->full_bw_count++;
    b->full_bw_now = b->full_bw_count >= FULL_BW_ROUNDS;
    if (b->full_bw_now)
        b->full_bw_reached = true;
}

/* 5.3.1.3 BBRCheckStartupHighLoss and BBRCheckStartupDone. As Linux's BBRv3, a loss event is an ACK that marked a
 * loss. */
static void check_startup_done(struct stcp_conn *c, const struct rate_sample *rs)
{
    struct bbr *b = &c->bbr;
    if (b->state != STCP_BBR_STARTUP)
        return;
    if (!b->full_bw_reached && b->loss_round_start && (c->in_recovery || c->in_rto_recovery) && rs->has_data &&
        (c->sack_ok ? b->loss_events_in_round >= STARTUP_FULL_LOSS_EVENTS &&
                          inflight_too_high(c, rs->lost, rs->tx_in_flight)
                    : b->loss_events_in_round > 0)) {
        uint32_t bdp = bdp_multiple(c, b->max_bw, 100);
        b->full_bw_reached = true;
        b->inflight_hi = bdp > b->inflight_latest ? bdp : b->inflight_latest;
    }
    if (b->full_bw_reached) {
        b->state = STCP_BBR_DRAIN;
        b->pacing_gain = DRAIN_PACING_GAIN;
        b->cwnd_gain = CWND_GAIN;
        b->drain_start_round = b->round_count;
    }
}

/* 5.3.2 BBRCheckDrainDone. */
static void check_drain_done(struct stcp_conn *c, uint64_t now)
{
    struct bbr *b = &c->bbr;
    if (b->state == STCP_BBR_DRAIN &&
        (loss_pipe(c) <= bbr_inflight(c, b->bw, 100) || b->round_count > b->drain_start_round + 3))
        start_probe_down(c, now);
}

/* 5.3.4.3 BBRUpdateMinRTT: a 5 s minimum that schedules ProbeRTT feeds the 10 s minimum that the model uses. */
static void update_min_rtt(struct bbr *b, const struct rate_sample *rs, uint64_t now)
{
    b->probe_rtt_expired = now > b->probe_rtt_min_stamp + PROBE_RTT_INTERVAL_US;
    if (rs->rtt_us != INF32 && (rs->rtt_us < b->probe_rtt_min_us || b->probe_rtt_expired)) {
        b->probe_rtt_min_us = rs->rtt_us;
        b->probe_rtt_min_stamp = now;
    }
    if (b->probe_rtt_min_us < b->min_rtt_us || now > b->min_rtt_stamp + MIN_RTT_FILTER_US) {
        b->min_rtt_us = b->probe_rtt_min_us;
        b->min_rtt_stamp = b->probe_rtt_min_stamp;
    }
}

static uint32_t probe_rtt_cwnd(const struct stcp_conn *c)
{
    uint32_t w = bdp_multiple(c, c->bbr.bw, PROBE_RTT_CWND_GAIN);
    return w > min_pipe_cwnd(c) ? w : min_pipe_cwnd(c);
}

static void check_probe_rtt_done(struct stcp_conn *c, uint64_t now)
{
    struct bbr *b = &c->bbr;
    if (!b->probe_rtt_done_stamp || now <= b->probe_rtt_done_stamp)
        return;
    b->probe_rtt_min_stamp = now; /* Schedules the next ProbeRTT. */
    restore_cwnd(c);
    /* BBRExitProbeRTT: inflight is below the bandwidth-delay product, so the cycle resumes at cruise. */
    reset_short_term_model(b);
    if (b->full_bw_reached) {
        start_probe_down(c, now);
        start_probe_cruise(b);
    } else {
        enter_startup(b);
    }
}

/* 5.3.4.3 BBRCheckProbeRTT. */
static void check_probe_rtt(struct stcp_conn *c, const struct rate_sample *rs, uint64_t now)
{
    struct bbr *b = &c->bbr;
    if (b->state != STCP_BBR_PROBE_RTT && b->probe_rtt_expired && !b->idle_restart) {
        b->state = STCP_BBR_PROBE_RTT;
        b->pacing_gain = 100;
        b->cwnd_gain = PROBE_RTT_CWND_GAIN;
        save_cwnd(c);
        b->probe_rtt_done_stamp = 0;
        b->ack_phase = ACKS_PROBE_STOPPING;
        start_round(c);
        b->probe_rtts++;
    }
    if (b->state == STCP_BBR_PROBE_RTT) {
        rate_app_limited(c); /* The samples of ProbeRTT are low by design. */
        if (!b->probe_rtt_done_stamp && loss_pipe(c) <= probe_rtt_cwnd(c)) {
            b->probe_rtt_done_stamp = now + PROBE_RTT_DURATION_US;
            b->probe_rtt_round_done = false;
            start_round(c);
        } else if (b->probe_rtt_done_stamp) {
            if (b->round_start)
                b->probe_rtt_round_done = true;
            if (b->probe_rtt_round_done)
                check_probe_rtt_done(c, now);
        }
    }
    if (rs->delivered > 0)
        b->idle_restart = false;
}

/* 5.6.4.6 BBRSetCwnd, with the bounds of 5.6.4.5 and 5.6.4.7. */
static void set_cwnd(struct stcp_conn *c, const struct rate_sample *rs)
{
    struct bbr *b = &c->bbr;
    /* BBRUpdateMaxInflight: the window gain's multiple of the bandwidth-delay product, plus the aggregation allowance. */
    uint32_t max_inflight =
        quantization_budget(c, clamp32((uint64_t)bdp_multiple(c, b->bw, b->cwnd_gain) + extra_acked(b)));
    uint64_t cwnd = c->cwnd;
    if (b->full_bw_reached) {
        cwnd += rs->newly_acked;
        if (cwnd > max_inflight)
            cwnd = max_inflight;
    } else if (cwnd < max_inflight || c->delivered < initial_cwnd(c)) {
        cwnd += rs->newly_acked;
    }
    if (cwnd < min_pipe_cwnd(c))
        cwnd = min_pipe_cwnd(c);
    if (b->state == STCP_BBR_PROBE_RTT && cwnd > probe_rtt_cwnd(c))
        cwnd = probe_rtt_cwnd(c);
    /* BBRBoundCwndForModel: the volume caps of the table in 5.6.1. */
    uint32_t cap = INF32;
    if (in_probe_bw(b) && b->state != STCP_BBR_PROBE_CRUISE)
        cap = b->inflight_hi;
    else if (b->state == STCP_BBR_PROBE_RTT || b->state == STCP_BBR_PROBE_CRUISE)
        cap = inflight_with_headroom(c);
    if (cap > b->inflight_lo)
        cap = b->inflight_lo;
    if (cap < min_pipe_cwnd(c))
        cap = min_pipe_cwnd(c);
    c->cwnd = cwnd < cap ? clamp32(cwnd) : cap;
}

/* BBRUpdateOnACK, for an ACK that delivered data or revealed a loss. */
void bbr_on_ack(struct stcp_conn *c, const struct rate_sample *rs, uint64_t now)
{
    struct bbr *b = &c->bbr;
    if (!b->ready)
        return;
    /* C.is_cwnd_limited: the output path found cwnd in its way since the last ACK. */
    if (c->cwnd_limited) {
        b->cwnd_limited_round = true;
        c->cwnd_limited = false;
    }
    if (rs->newly_lost && b->loss_events_in_round < UINT8_MAX)
        b->loss_events_in_round++;
    /* BBRUpdateModelAndState. */
    update_latest_delivery_signals(c, rs);
    update_max_bw(c, rs);
    if (b->loss_round_start) {
        adapt_lower_bounds(c);
        b->loss_in_round = false;
    }
    update_ack_aggregation(c, rs, now);
    check_full_bw_reached(b, rs);
    check_startup_done(c, rs);
    check_drain_done(c, now);
    update_probe_bw_cycle(c, rs, now);
    update_min_rtt(b, rs, now);
    check_probe_rtt(c, rs, now);
    if (b->loss_round_start) {
        b->bw_latest = rs->delivery_rate;
        b->inflight_latest = rs->delivered;
        b->loss_events_in_round = 0;
    }
    b->bw = b->max_bw < b->bw_lo ? b->max_bw : b->bw_lo;
    /* BBRUpdateControlParameters. */
    set_pacing_rate(c, b->pacing_gain);
    set_cwnd(c, rs);
}

/* 5.2.1 BBROnInit, when the handshake completes and the segment size is known. */
void bbr_init(struct stcp_conn *c, uint64_t now)
{
    struct bbr *b = &c->bbr;
    /* The handshake's RTT counts only when it was measured from the one transmission of the SYN. After a
     * retransmitted SYN the smoothed RTT comes from the timestamp echo, whose 1 ms clock can read 0, and a minimum
     * RTT that low would hold the window at its floor until the 10 s filter expired. */
    uint32_t rtt = c->stats.retransmits == 0 ? c->srtt_us : 0;
    *b = (struct bbr){.ready = true, .inflight_hi = INF32, .min_rtt_us = rtt ? rtt : INF32,
                      .min_rtt_stamp = now, .probe_rtt_min_stamp = now, .extra_acked_start = now};
    b->probe_rtt_min_us = b->min_rtt_us;
    b->rng = c->iss ^ ((uint32_t)c->lport << 16 | c->rport);
    if (!b->rng)
        b->rng = 1;
    reset_short_term_model(b);
    /* BBRInitPacingRate: the initial window in one RTT, or in 1 ms without an RTT sample. */
    c->pace_rate = (uint64_t)initial_cwnd(c) * 1000000u / (rtt ? rtt : 1000u) * STARTUP_PACING_GAIN / 100u;
    c->pace_next_ns = 0;
    enter_startup(b);
}

/* 5.6.4.4: entering fast recovery saves the state for an undo and reduces nothing. */
void bbr_on_recovery(struct stcp_conn *c)
{
    struct bbr *b = &c->bbr;
    /* BBRSaveCwnd, for a caller that has already set its recovery flag. */
    if (b->state != STCP_BBR_PROBE_RTT || c->cwnd > b->prior_cwnd)
        b->prior_cwnd = c->cwnd;
    save_state(b);
}

/* BBROnEnterRTO: every outstanding segment has been marked lost, so one segment may be sent. */
void bbr_on_rto(struct stcp_conn *c)
{
    save_cwnd(c);
    save_state(&c->bbr);
    c->cwnd = loss_pipe(c) + c->smss;
}

void bbr_on_recovery_exit(struct stcp_conn *c)
{
    if (c->bbr.ready)
        restore_cwnd(c);
}

/* 5.5.11.2 BBRHandleSpuriousLossDetection: the bounds return to their values from before the recovery. The caller
 * restores cwnd. */
void bbr_on_undo(struct stcp_conn *c)
{
    struct bbr *b = &c->bbr;
    if (!b->ready)
        return;
    b->loss_in_round = false;
    reset_full_bw(b);
    if (b->undo_bw_lo > b->bw_lo)
        b->bw_lo = b->undo_bw_lo;
    if (b->undo_inflight_lo > b->inflight_lo)
        b->inflight_lo = b->undo_inflight_lo;
    if (b->undo_inflight_hi > b->inflight_hi)
        b->inflight_hi = b->undo_inflight_hi;
    if (b->state != STCP_BBR_PROBE_RTT && b->state != b->undo_state) {
        if (b->undo_state == STCP_BBR_STARTUP)
            enter_startup(b);
        else if (b->undo_state == STCP_BBR_PROBE_UP)
            start_probe_up(c, c->delivery_rate);
    }
}

/* 5.4.1 BBRHandleRestartFromIdle, before the first segment after an idle period: the window stays, and the pacing
 * rate is the estimated bandwidth. */
void bbr_on_idle_restart(struct stcp_conn *c, uint64_t now)
{
    struct bbr *b = &c->bbr;
    if (!b->ready)
        return;
    b->idle_restart = true;
    b->extra_acked_start = now;
    if (in_probe_bw(b))
        set_pacing_rate(c, 100);
    else if (b->state == STCP_BBR_PROBE_RTT)
        check_probe_rtt_done(c, now);
}

void bbr_info(const struct stcp_conn *c, struct stcp_info *o)
{
    const struct bbr *b = &c->bbr;
    if (!b->ready)
        return;
    o->bbr_state = b->state;
    o->bbr_bw = b->bw;
    o->bbr_max_bw = b->max_bw;
    o->bbr_min_rtt_us = b->min_rtt_us == INF32 ? 0 : b->min_rtt_us;
    o->bbr_inflight_hi = b->inflight_hi;
    o->bbr_inflight_lo = b->inflight_lo;
    o->bbr_extra_acked = extra_acked(b);
    o->bbr_rounds = b->round_count;
    o->bbr_probe_rtts = b->probe_rtts;
}
