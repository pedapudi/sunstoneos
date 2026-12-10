/* The sender's scoreboard and loss recovery: RTT and RTO (RFC 6298), SACK (RFC 2018, RFC 2883), SACK-based recovery
 * (RFC 6675), RACK-TLP (RFC 8985), and NewReno for a peer without SACK (RFC 6582). */
#include "tcp_internal.h"

/* RFC 6675 SetPipe, from the incremental totals: every octet not SACKed counts once unless it is lost, and once more
 * if a retransmission of it is in flight. A peer without SACK reports deliveries only as duplicate ACKs, each standing
 * for one segment (as linux:net/ipv4/tcp_input.c:2489 counts them). */
uint32_t loss_pipe(const struct stcp_conn *c)
{
    uint32_t out = c->snd_nxt - c->snd_una;
    uint32_t left = c->sacked_bytes + c->lost_bytes;
    uint32_t pipe = out > left ? out - left : 0;
    pipe += c->rtx_bytes;
    uint32_t dup = c->reno_dupacks * c->smss;
    return pipe > dup ? pipe - dup : 0;
}

void seg_mark_lost(struct stcp_conn *c, struct seg *g, uint64_t now)
{
    if (g->flags & SEG_SACKED)
        return;
    if (g->flags & SEG_RTX) {
        g->flags &= (uint8_t)~SEG_RTX;
        c->rtx_bytes -= g->len;
    }
    if (!(g->flags & SEG_LOST)) {
        g->flags |= SEG_LOST;
        c->lost_bytes += g->len;
        c->lost_total += g->len;
        if (c->cc == STCP_CC_BBR)
            bbr_on_lost(c, g, now);
    }
}

static void seg_unaccount(struct stcp_conn *c, const struct seg *g)
{
    if (g->flags & SEG_SACKED) {
        c->sacked_bytes -= g->len;
        c->sacked_segs--;
    }
    if (g->flags & SEG_LOST)
        c->lost_bytes -= g->len;
    if (g->flags & SEG_RTX)
        c->rtx_bytes -= g->len;
}

/* Index of the first record that ends after seq. */
static uint32_t seg_find(struct stcp_conn *c, uint32_t seq)
{
    uint32_t lo = 0, hi = c->seg_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (SEQ_LEQ(seg_end(seg_at(c, mid)), seq))
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

void rtt_sample(struct stcp_conn *c, uint32_t r, uint64_t now)
{
    const struct stcp_params *p = &c->stack->p;
    if (r == 0)
        r = 1;
    if (c->srtt_us == 0) {
        c->srtt_us = r; /* RFC 6298 (2.2) */
        c->rttvar_us = r / 2;
    } else {
        uint32_t d = c->srtt_us > r ? c->srtt_us - r : r - c->srtt_us;
        c->rttvar_us = c->rttvar_us - c->rttvar_us / 4 + d / 4; /* (2.3), beta = 1/4 */
        c->srtt_us = c->srtt_us - c->srtt_us / 8 + r / 8;      /* alpha = 1/8 */
    }
    uint64_t rto = (uint64_t)c->srtt_us + 4ull * c->rttvar_us;
    if (rto < p->rto_min_us)
        rto = p->rto_min_us;
    if (rto > p->rto_max_us)
        rto = p->rto_max_us;
    c->rto_us = (uint32_t)rto;
    c->rto_backoff = 0;
    /* RACK.min_RTT (RFC 8985 6.2 step 1) as a windowed minimum: a sample older than 10 s gives way to the current
     * one, so a move to a longer path is followed. 10 s is the window of Linux's BBR filter
     * (linux:net/ipv4/tcp_bbr.c:136). */
    if (c->min_rtt_us == 0 || r <= c->min_rtt_us || now - c->min_rtt_stamp_us > 10000000) {
        c->min_rtt_us = r;
        c->min_rtt_stamp_us = now;
    }
}

static bool sent_after(uint64_t t1, uint32_t seq1, uint64_t t2, uint32_t seq2)
{
    return t1 > t2 || (t1 == t2 && SEQ_GT(seq1, seq2));
}

/* RFC 8985 6.2 steps 2 and 3, for one segment newly acknowledged cumulatively or selectively. */
static void rack_deliver(struct stcp_conn *c, const struct seg *g, uint64_t now)
{
    uint32_t end = seg_end(g);
    if (SEQ_GT(end, c->rack_fack))
        c->rack_fack = end;
    else if (SEQ_LT(end, c->rack_fack) && !(g->flags & SEG_EVER_RTX))
        c->rack_reordering_seen = true;
    /* A retransmitted segment's delivery is ambiguous. RFC 8985 also discards it when TSecr predates the last
     * retransmission, but a receiver echoes TS.Recent, which an out-of-order segment does not update (RFC 7323 4.3),
     * so that test would discard the SACK of every retransmission beyond a hole, the loss probe's included. Like Linux
     * (linux:net/ipv4/tcp_input.c:1620-1646), only the second test is applied: delivery sooner than min_RTT after
     * the retransmission is taken to be the original's. */
    uint32_t rtt = (uint32_t)(now - g->xmit_us);
    if ((g->flags & SEG_EVER_RTX) && rtt < c->min_rtt_us)
        return;
    c->rack_rtt_us = rtt;
    c->rack_rtt_sampled = true;
    if (sent_after(g->xmit_us, end, c->rack_xmit_us, c->rack_end_seq)) {
        c->rack_xmit_us = g->xmit_us;
        c->rack_end_seq = end;
    }
}

/* RFC 8985 6.2 step 4. */
static uint32_t rack_reo_wnd(struct stcp_conn *c, bool dsack, bool exiting_recovery)
{
    if (c->dsack_round_valid && SEQ_GEQ(c->snd_una, c->dsack_round))
        c->dsack_round_valid = false;
    if (!c->dsack_round_valid && dsack) {
        c->dsack_round = c->snd_nxt;
        c->dsack_round_valid = true;
        c->reo_wnd_mult++;
        c->reo_wnd_persist = 16;
    } else if (exiting_recovery && c->reo_wnd_persist > 0 && --c->reo_wnd_persist == 0) {
        c->reo_wnd_mult = 1;
    }
    if (!c->rack_reordering_seen && (c->in_recovery || c->in_rto_recovery || c->sacked_segs >= DUPTHRESH))
        return 0;
    uint64_t w = (uint64_t)c->reo_wnd_mult * c->min_rtt_us / 4;
    return w < c->srtt_us ? (uint32_t)w : c->srtt_us;
}

/* RFC 8985 6.2 step 5: a segment is lost once a segment sent after it was delivered and the reordering window has
 * passed. Records not retransmitted are in transmission order, so the scan stops at the first of them that was sent
 * after RACK.segment (the optimisation the RFC describes). Returns whether any segment was newly marked lost. */
static bool rack_detect_loss(struct stcp_conn *c, uint32_t reo_wnd, uint64_t now)
{
    bool lost = false;
    uint64_t timeout = 0;
    if (c->rack_xmit_us == 0)
        return false;
    for (uint32_t i = 0; i < c->seg_count; i++) {
        struct seg *g = seg_at(c, i);
        if (g->flags & SEG_SACKED)
            continue;
        bool before = sent_after(c->rack_xmit_us, c->rack_end_seq, g->xmit_us, seg_end(g));
        if (!before) {
            if (!(g->flags & SEG_EVER_RTX))
                break;
            continue;
        }
        if ((g->flags & SEG_LOST) && !(g->flags & SEG_RTX))
            continue; /* Already waiting for its retransmission. */
        int64_t remaining = (int64_t)(g->xmit_us + c->rack_rtt_us + reo_wnd) - (int64_t)now;
        if (remaining <= 0) {
            seg_mark_lost(c, g, now);
            lost = true;
        } else if ((uint64_t)remaining > timeout) {
            timeout = (uint64_t)remaining;
        }
    }
    c->reorder_at = timeout ? now + timeout : 0;
    return lost;
}

static void tlp_init(struct stcp_conn *c)
{
    c->tlp_valid = false;
    c->tlp_is_retrans = false;
    c->tlp_needed = false;
}

static void enter_recovery(struct stcp_conn *c, uint64_t now)
{
    /* RFC 6675 5 (4) and RFC 8985 3.4: a loss detected outside recovery starts one, which reduces the window once;
     * after an RTO, not before the cumulative ACK passes the recovery point (RFC 6675 5.1). */
    if (c->in_recovery || c->in_rto_recovery)
        return;
    c->in_recovery = true;
    c->recovery_point = c->snd_nxt;
    c->stats.fast_recoveries++;
    c->rtx_head_now = true;
    c->undo_valid = true;
    c->undo_cwnd = c->cwnd;
    c->undo_ssthresh = c->ssthresh;
    c->undo_retrans = 0;
    cc_on_loss(c, now);
    tlp_init(c);
    c->pto_at = 0;
}

static uint32_t pto_us(const struct stcp_conn *c)
{
    /* RFC 8985 7.2: 2 SRTT, plus the peer's delayed ACK when one segment is in flight; 1 s without an SRTT. */
    if (c->srtt_us == 0)
        return 1000000;
    uint32_t pto = 2 * c->srtt_us;
    if (c->seg_count == 1)
        pto += c->stack->p.tlp_max_ack_delay_us;
    return pto;
}

static bool pto_allowed(const struct stcp_conn *c)
{
    return c->sack_ok && !c->in_recovery && !c->in_rto_recovery && c->sacked_segs == 0 &&
           c->state != STCP_SYN_SENT && c->state != STCP_SYN_RECEIVED;
}

/* Choose the one retransmission timer's role (RFC 8985 8): the RACK reordering timer, the loss probe, or the RTO. A
 * window probe or TIME-WAIT keeps the timer while nothing is in flight. */
void loss_arm(struct stcp_conn *c, uint64_t now)
{
    (void)now;
    if (c->rtx_kind == RTX_TIME_WAIT || c->state == STCP_CLOSED)
        return;
    if (c->snd_una == c->snd_nxt) {
        if (c->rtx_kind != RTX_PERSIST) {
            c->rtx_kind = RTX_NONE;
            c->rtx_at = 0;
        }
        return;
    }
    uint64_t rto_at = c->rto_base_us + c->rto_us;
    if (c->reorder_at) {
        c->rtx_kind = RTX_REORDER;
        c->rtx_at = c->reorder_at < rto_at ? c->reorder_at : rto_at;
        if (c->rtx_at == rto_at)
            c->rtx_kind = RTX_RTO;
    } else if (c->pto_at && pto_allowed(c)) {
        c->rtx_kind = c->pto_at < rto_at ? RTX_PTO : RTX_RTO;
        c->rtx_at = c->pto_at < rto_at ? c->pto_at : rto_at;
    } else {
        c->rtx_kind = RTX_RTO;
        c->rtx_at = rto_at;
    }
}

void loss_on_send(struct stcp_conn *c, struct seg *g, bool retransmission, uint64_t now)
{
    /* RFC 8985 6.1. */
    g->xmit_us = now;
    if (retransmission) {
        /* A lost segment's retransmission is back in flight; a probe of one not marked lost is counted once. */
        if ((g->flags & (SEG_LOST | SEG_RTX)) == SEG_LOST) {
            g->flags |= SEG_RTX;
            c->rtx_bytes += g->len;
        }
        g->flags |= SEG_EVER_RTX;
        c->stats.retransmits++;
        c->undo_retrans++;
        if (!c->rtx_first_us)
            c->rtx_first_us = now;
    }
    c->stats.segs_out++;
    rate_on_send(c, g, now);
    /* RFC 6298 5.1: start the RTO if it is not running. */
    if (c->rtx_kind == RTX_NONE || c->rtx_kind == RTX_PERSIST) {
        c->rto_base_us = now;
        c->persist_backoff = 0;
        c->rtx_kind = RTX_RTO;
    }
    /* RFC 8985 7.2: new data that is not itself a probe restarts the probe timer. */
    if (!retransmission && !c->tlp_needed && pto_allowed(c))
        c->pto_at = now + pto_us(c);
    loss_arm(c, now);
}

void loss_on_ack(struct stcp_conn *c, uint32_t ack, const struct sack_block *blocks, unsigned nblocks, bool has_ts,
                 uint32_t tsecr, bool dupack, uint64_t now)
{
    uint32_t prior_flight = c->snd_nxt - c->snd_una;
    uint32_t prior_lost = c->lost_bytes, prior_pipe = loss_pipe(c);
    bool dsack = false, sacked_new = false;
    struct sack_block b[4];
    unsigned n = 0;
    struct rate_sample rs;
    rate_begin(c, &rs);

    /* RFC 2883 4: a first block below the cumulative ACK, or inside the second block, reports a duplicate. */
    for (unsigned i = 0; i < nblocks; i++) {
        struct sack_block x = blocks[i];
        if (!SEQ_LT(x.start, x.end))
            continue;
        if (i == 0 && (SEQ_LEQ(x.end, ack) ||
                       (nblocks > 1 && SEQ_GEQ(x.start, blocks[1].start) && SEQ_LEQ(x.end, blocks[1].end)))) {
            dsack = true;
            c->stats.dsacks_received++;
            /* Each duplicate reported is a retransmission that was not needed. When every retransmission of the
             * recovery is reported so, the loss was reordering, and the window goes back (RFC 3708 3, as Linux's
             * tcp_try_undo_dsack). */
            uint32_t segs = (x.end - x.start + c->smss - 1) / c->smss;
            if (c->undo_valid && c->undo_retrans) {
                c->undo_retrans = c->undo_retrans > segs ? c->undo_retrans - segs : 0;
                if (c->undo_retrans == 0) {
                    c->undo_valid = false;
                    if (c->undo_cwnd > c->cwnd)
                        c->cwnd = c->undo_cwnd;
                    if (c->undo_ssthresh > c->ssthresh)
                        c->ssthresh = c->undo_ssthresh;
                    if (c->cc == STCP_CC_BBR)
                        bbr_on_undo(c);
                    c->stats.undone++;
                }
            }
            if (c->tlp_valid && c->tlp_is_retrans && x.end == c->tlp_end_seq)
                c->tlp_valid = false; /* RFC 8985 7.4.2 case 1: both the segment and its probe arrived. */
            continue;
        }
        /* Blocks outside the data sent are ignored (RFC 2018 gives no meaning to them). */
        if (SEQ_LT(x.start, ack) || SEQ_GT(x.end, c->snd_nxt))
            continue;
        b[n++] = x;
    }
    /* RFC 8985 6.2 step 3 takes segments in ascending order: cumulative first, then blocks by sequence. */
    for (unsigned i = 1; i < n; i++)
        for (unsigned j = i; j > 0 && SEQ_LT(b[j].start, b[j - 1].start); j--) {
            struct sack_block t = b[j];
            b[j] = b[j - 1];
            b[j - 1] = t;
        }

    /* Cumulative acknowledgement. */
    uint32_t acked = ack - c->snd_una;
    uint64_t newest_xmit = 0;
    bool newest_clean = false;
    uint32_t acked_segs = 0;
    while (c->seg_count) {
        struct seg *g = seg_at(c, 0);
        if (SEQ_LEQ(seg_end(g), ack)) {
            if (!(g->flags & SEG_SACKED)) {
                rack_deliver(c, g, now);
                rate_deliver(c, g, &rs, now);
            }
            newest_xmit = g->xmit_us;
            newest_clean = !(g->flags & SEG_EVER_RTX);
            seg_unaccount(c, g);
            c->seg_head = (c->seg_head + 1) % c->seg_cap;
            c->seg_count--;
            acked_segs++;
            continue;
        }
        if (SEQ_GT(ack, g->seq)) {
            /* A partial acknowledgement of one segment: the rest stays as a shorter record. */
            uint32_t d = ack - g->seq;
            if (!(g->flags & SEG_SACKED)) {
                c->delivered += d;
                c->delivered_us = now;
            }
            seg_unaccount(c, g);
            if (g->flags & SEG_SYN) {
                g->flags &= (uint8_t)~SEG_SYN;
            }
            g->seq = ack;
            g->len = (uint16_t)(g->len - d);
            g->flags &= (uint8_t)~(SEG_SACKED | SEG_LOST | SEG_RTX);
        }
        break;
    }
    if (acked) {
        c->snd_una = ack;
        c->stats.bytes_acked += acked;
        /* Release acknowledged data from the TX ring; a SYN and a FIN occupy no ring bytes. */
        uint32_t data_end = c->tx_seq + c->tx_len;
        uint32_t upto = SEQ_LT(ack, data_end) ? ack : data_end;
        if (SEQ_GT(upto, c->tx_seq)) {
            uint32_t d = upto - c->tx_seq;
            c->tx_seq += d;
            c->tx_len -= d;
            c->tx_idx = (uint32_t)(((uint64_t)c->tx_idx + d) % c->tx_size);
            stcp_notify(c, STCP_EV_WRITABLE);
        }
        /* RTT for RFC 6298: from the newest segment acknowledged if it was never retransmitted (Karn), otherwise from
         * the timestamp echo, which RFC 7323 4 makes unambiguous. */
        uint32_t ts_rtt_ms = stcp_ts_now(c, now) - tsecr;
        if (newest_clean)
            rtt_sample(c, (uint32_t)(now - newest_xmit), now);
        else if (has_ts && tsecr && c->ts_ok && ts_rtt_ms < c->stack->p.rto_max_us / 1000)
            rtt_sample(c, ts_rtt_ms * 1000u, now);
        c->rto_base_us = now; /* RFC 6298 5.3 */
        c->rtx_first_us = 0;
        if (!c->sack_ok)
            c->reno_dupacks = c->reno_dupacks > acked_segs ? c->reno_dupacks - acked_segs : 0;
    }

    /* Selective acknowledgements (RFC 2018, RFC 6675 Update ()). */
    for (unsigned k = 0; k < n; k++)
        for (uint32_t i = seg_find(c, b[k].start); i < c->seg_count; i++) {
            struct seg *g = seg_at(c, i);
            if (SEQ_GT(seg_end(g), b[k].end))
                break;
            if (SEQ_LT(g->seq, b[k].start) || (g->flags & SEG_SACKED))
                continue;
            rack_deliver(c, g, now);
            rate_deliver(c, g, &rs, now);
            seg_unaccount(c, g);
            g->flags = (uint8_t)((g->flags & (SEG_SYN | SEG_FIN | SEG_EVER_RTX)) | SEG_SACKED);
            c->sacked_bytes += g->len;
            c->sacked_segs++;
            sacked_new = true;
        }

    /* Recovery exit (RFC 6675 5 and RFC 6582 3.2 step 5): the cumulative ACK passes the recovery point. */
    bool exiting = false;
    if ((c->in_recovery || c->in_rto_recovery) && SEQ_GEQ(c->snd_una, c->recovery_point)) {
        exiting = true;
        c->in_recovery = c->in_rto_recovery = false;
        c->reno_dupacks = 0;
        if (c->cc == STCP_CC_BBR)
            bbr_on_recovery_exit(c);
    }

    if (c->sack_ok) {
        uint32_t reo = rack_reo_wnd(c, dsack, exiting);
        if (rack_detect_loss(c, reo, now))
            enter_recovery(c, now);
    } else if (dupack && c->seg_count) {
        /* RFC 5681 3.2 and RFC 6582: the third duplicate ACK retransmits the first unacknowledged segment. */
        if (c->reno_dupacks < c->seg_count)
            c->reno_dupacks++;
        if (c->reno_dupacks == DUPTHRESH && !c->in_recovery && !c->in_rto_recovery &&
            SEQ_GEQ(c->snd_una, c->recovery_point)) {
            seg_mark_lost(c, seg_at(c, 0), now);
            enter_recovery(c, now);
        }
    } else if (acked && c->in_recovery && c->seg_count) {
        /* RFC 6582 3.2 step 5: a partial ACK retransmits the next unacknowledged segment, at once. */
        seg_mark_lost(c, seg_at(c, 0), now);
        c->rtx_head_now = true;
    }

    /* RFC 8985 7.4: what the ACK says of an outstanding loss probe. */
    if (c->tlp_valid && SEQ_GEQ(ack, c->tlp_end_seq)) {
        if (!c->tlp_is_retrans) {
            c->tlp_valid = false;
        } else if (SEQ_GT(ack, c->tlp_end_seq)) {
            /* The probe repaired a single loss: the window responds as to a fast recovery. */
            c->tlp_valid = false;
            if (!c->in_recovery && !c->in_rto_recovery)
                cc_on_loss(c, now);
        } else if (dupack && nblocks == 0) {
            c->tlp_valid = false;
        }
    }

    /* The delivery-rate sample of this ACK, after its deliveries and the losses it revealed. BBR takes every ACK that
     * delivered data or marked a loss, in recovery too; the window-based algorithms grow outside recovery. */
    rate_generate(c, &rs);
    if (c->cc == STCP_CC_BBR) {
        if (rs.newly_acked || rs.newly_lost)
            bbr_on_ack(c, &rs, now);
    } else if (acked && !c->in_recovery) {
        cc_on_ack(c, acked, prior_flight, now);
    }

    if (acked && pto_allowed(c))
        c->pto_at = now + pto_us(c);
    else if (!pto_allowed(c))
        c->pto_at = 0;
    loss_arm(c, now);
    if (acked || sacked_new || c->lost_bytes != prior_lost || loss_pipe(c) < prior_pipe || dupack)
        stcp_mark_pending(c);
}

/* The first segment marked lost whose retransmission is not in flight (RFC 6675 NextSeg rule 1, in sequence order). */
struct seg *loss_next_retransmit(struct stcp_conn *c)
{
    if (c->lost_bytes == 0)
        return NULL;
    for (uint32_t i = 0; i < c->seg_count; i++) {
        struct seg *g = seg_at(c, i);
        if ((g->flags & (SEG_LOST | SEG_RTX | SEG_SACKED)) == SEG_LOST)
            return g;
    }
    return NULL;
}

void loss_timer(struct stcp_conn *c, uint64_t now)
{
    const struct stcp_params *p = &c->stack->p;
    enum rtx_kind kind = c->rtx_kind;
    c->rtx_at = 0;
    c->rtx_kind = RTX_NONE;
    switch (kind) {
    case RTX_REORDER:
        /* RFC 8985 6.2: the reordering timer runs the loss detection again. */
        if (rack_detect_loss(c, rack_reo_wnd(c, false, false), now)) {
            enter_recovery(c, now);
            stcp_mark_pending(c);
        }
        c->rtx_kind = RTX_RTO;
        loss_arm(c, now);
        return;
    case RTX_PTO:
        /* RFC 8985 7.3: one probe at a time, and only after an RTT sample since the last one. */
        c->pto_at = 0;
        if (!c->tlp_valid && c->rack_rtt_sampled) {
            c->tlp_needed = true;
            stcp_mark_pending(c);
        }
        c->rtx_kind = RTX_RTO;
        loss_arm(c, now);
        return;
    case RTX_PERSIST: {
        /* RFC 9293 3.8.6.1: probe a zero window, backing off as the RTO does, and never give up. */
        c->probe_needed = true;
        stcp_mark_pending(c);
        if (c->persist_backoff < 16)
            c->persist_backoff++;
        uint64_t t = (uint64_t)c->rto_us << c->persist_backoff;
        c->rtx_kind = RTX_PERSIST;
        c->rtx_at = now + (t < p->rto_max_us ? t : p->rto_max_us);
        return;
    }
    case RTX_RTO:
        break;
    default:
        return;
    }
    if (c->snd_una == c->snd_nxt)
        return;
    bool handshake = c->state == STCP_SYN_SENT || c->state == STCP_SYN_RECEIVED;
    uint64_t limit = handshake ? p->syn_timeout_us : p->data_timeout_us;
    if (!c->rtx_first_us)
        c->rtx_first_us = now;
    if (now - c->rtx_first_us >= limit) {
        stcp_close_with(c, STCP_ERR_TIMEOUT);
        return;
    }
    c->stats.rto_events++;
    /* RFC 6298 5.5: back off. */
    uint64_t rto = (uint64_t)c->rto_us * 2;
    c->rto_us = (uint32_t)(rto < p->rto_max_us ? rto : p->rto_max_us);
    c->rto_backoff++;
    c->rto_base_us = now;
    if (handshake) {
        c->syn_needed = true;
        stcp_mark_pending(c);
        c->rtx_kind = RTX_RTO;
        c->rtx_at = now + c->rto_us;
        return;
    }
    /* RFC 2018 8: forget SACK information, since the receiver may have discarded what it reported; every outstanding
     * segment is lost. RFC 6675 5.1: the recovery point becomes HighData. */
    for (uint32_t i = 0; i < c->seg_count; i++) {
        struct seg *g = seg_at(c, i);
        if (g->flags & SEG_SACKED) {
            g->flags &= (uint8_t)~SEG_SACKED;
            c->sacked_bytes -= g->len;
            c->sacked_segs--;
        }
        seg_mark_lost(c, g, now);
    }
    c->reno_dupacks = 0;
    c->undo_valid = false;
    if (!c->in_rto_recovery)
        cc_on_rto(c);
    else
        c->cwnd = c->smss;
    c->in_recovery = false;
    c->in_rto_recovery = true;
    c->recovery_point = c->snd_nxt;
    tlp_init(c);
    c->pto_at = c->reorder_at = 0;
    c->rtx_kind = RTX_RTO;
    c->rtx_at = now + c->rto_us;
    stcp_mark_pending(c);
}
