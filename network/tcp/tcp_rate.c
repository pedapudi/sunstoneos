/* Delivery-rate samples (draft-ietf-ccwg-bbr-05 section 4.1, from draft-cheng-iccrg-delivery-rate-estimation). Each
 * ACK that delivers data gives one sample: the bytes delivered between the transmission of a segment and its
 * acknowledgement, over the longer of the time those bytes took to be acknowledged and the time the flight before the
 * segment took to be sent. The state per segment is in its scoreboard record. */
#include "tcp_internal.h"

/* 4.1.2.2: a segment is sent, for the first time or again. */
void rate_on_send(struct stcp_conn *c, struct seg *g, uint64_t now)
{
    uint32_t inflight = loss_pipe(c);
    /* Nothing else in flight: the sampling interval starts now, so idle time does not count as delivery time. */
    if (inflight <= g->len)
        c->first_send_us = c->delivered_us = now;
    g->delivered = c->delivered;
    g->delivered_us = c->delivered_us;
    g->first_send_us = c->first_send_us;
    g->tx_in_flight = inflight;
    g->lost = (uint32_t)c->lost_total;
    if (c->app_limited)
        g->flags |= SEG_APP_LIMITED;
    else
        g->flags &= (uint8_t)~SEG_APP_LIMITED;
}

void rate_begin(const struct stcp_conn *c, struct rate_sample *rs)
{
    *rs = (struct rate_sample){.rtt_us = UINT32_MAX, .delivered_before = c->delivered, .lost_before = c->lost_total};
}

/* 4.1.2.3 UpdateRateSample: g is newly acknowledged, cumulatively or selectively. The caller clears or removes the
 * record, so no segment is counted twice. */
void rate_deliver(struct stcp_conn *c, const struct seg *g, struct rate_sample *rs, uint64_t now)
{
    c->delivered += g->len;
    c->delivered_us = now;
    /* The RTT of the newest segment is the least the ACK shows (5.5.7.1); a retransmitted one is ambiguous. */
    if (!(g->flags & SEG_EVER_RTX) && now - g->xmit_us < rs->rtt_us)
        rs->rtt_us = (uint32_t)(now - g->xmit_us);
    /* The sample comes from the segment sent most recently. */
    if (rs->has_data && !(g->xmit_us > c->first_send_us ||
                          (g->xmit_us == c->first_send_us && SEQ_GT(seg_end(g), rs->last_end_seq))))
        return;
    rs->has_data = true;
    rs->prior_delivered = g->delivered;
    rs->prior_us = g->delivered_us;
    rs->app_limited = g->flags & SEG_APP_LIMITED;
    rs->send_elapsed_us = g->xmit_us - g->first_send_us;
    rs->ack_elapsed_us = now - g->delivered_us;
    rs->last_xmit_us = g->xmit_us;
    rs->last_end_seq = seg_end(g);
    rs->tx_in_flight = g->tx_in_flight;
    rs->prior_lost = g->lost;
    c->first_send_us = g->xmit_us;
}

/* 4.1.2.3 GenerateRateSample, after every segment the ACK delivers and every loss it reveals. */
void rate_generate(struct stcp_conn *c, struct rate_sample *rs)
{
    rs->newly_acked = (uint32_t)(c->delivered - rs->delivered_before);
    rs->newly_lost = (uint32_t)(c->lost_total - rs->lost_before);
    /* The application-limited period ends when the data sent before it has been delivered. */
    if (c->app_limited && c->delivered > c->app_limited)
        c->app_limited = 0;
    if (!rs->has_data)
        return;
    rs->lost = (uint32_t)c->lost_total - rs->prior_lost;
    rs->delivered = (uint32_t)(c->delivered - rs->prior_delivered);
    uint64_t interval = rs->send_elapsed_us > rs->ack_elapsed_us ? rs->send_elapsed_us : rs->ack_elapsed_us;
    rs->interval_us = interval > UINT32_MAX ? UINT32_MAX : (uint32_t)interval;
    /* An interval below the minimum RTT cannot have delivered what it claims: the ACK was for an earlier
     * transmission of a retransmitted segment (4.1.3.4). */
    if (interval == 0 || interval < c->min_rtt_us)
        return;
    rs->delivery_rate = (uint64_t)rs->delivered * 1000000u / interval;
    c->delivery_rate = rs->delivery_rate;
}

/* 4.1.2.4 MarkConnectionAppLimited: the sender could have sent and had no data. Samples are marked until everything
 * now in flight has been delivered. */
void rate_app_limited(struct stcp_conn *c)
{
    uint64_t until = c->delivered + loss_pipe(c);
    c->app_limited = until ? until : 1;
}
