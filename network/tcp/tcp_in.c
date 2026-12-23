/* Segment arrival (RFC 9293 3.10.7), with the timestamp checks of RFC 7323, the reset and SYN checks of RFC 5961, and
 * received data written straight to its place in the RX ring. */
#include "tcp_internal.h"

#include <string.h>

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

struct opts {
    bool mss_ok, ws_ok, sack_perm, ts;
    uint16_t mss;
    uint8_t ws;
    uint32_t tsval, tsecr;
    unsigned nsack;
    struct sack_block sack[4];
};

/* RFC 9293 3.1 (MUST-6, MUST-7): any option, unknown ones skipped by their length; a malformed list ends parsing. */
static void parse_options(const uint8_t *p, size_t n, bool syn, struct opts *o)
{
    memset(o, 0, sizeof *o);
    for (size_t i = 0; i < n;) {
        uint8_t kind = p[i];
        if (kind == 0)
            break;
        if (kind == 1) {
            i++;
            continue;
        }
        if (i + 1 >= n || p[i + 1] < 2 || i + p[i + 1] > n)
            break;
        uint8_t len = p[i + 1];
        const uint8_t *v = p + i + 2;
        if (kind == 2 && len == 4 && syn) {
            o->mss_ok = true;
            o->mss = rd16(v);
        } else if (kind == 3 && len == 3 && syn) {
            o->ws_ok = true;
            o->ws = v[0] > 14 ? 14 : v[0]; /* RFC 7323 2.3: use 14 for anything larger. */
        } else if (kind == 4 && len == 2 && syn) {
            o->sack_perm = true;
        } else if (kind == 8 && len == 10) {
            o->ts = true;
            o->tsval = rd32(v);
            o->tsecr = rd32(v + 4);
        } else if (kind == 5 && len >= 10 && (len - 2) % 8 == 0) {
            for (unsigned b = 0; b < (unsigned)(len - 2) / 8 && o->nsack < 4; b++, o->nsack++) {
                o->sack[o->nsack].start = rd32(v + 8 * b);
                o->sack[o->nsack].end = rd32(v + 8 * b + 4);
            }
        }
        i += len;
    }
}

/* Options from the peer's SYN (RFC 7323 1.3 and 2.2, RFC 2018 2): each extension is used only when both sides sent it. */
static void take_syn_options(struct stcp_conn *c, const struct opts *o)
{
    c->peer_mss = o->mss_ok ? (o->mss ? o->mss : 1) : DEFAULT_MSS;
    c->ws_ok = o->ws_ok;
    if (o->ws_ok)
        c->snd_wscale = o->ws;
    else
        c->snd_wscale = c->rcv_wscale = 0;
    c->sack_ok = o->sack_perm;
    c->ts_ok = o->ts;
    if (o->ts)
        c->ts_recent = o->tsval;
    /* RFC 9293 3.7.1: Eff.snd.MSS = min(SendMSS + 20, MMS_S) - TCPhdrsize - IPoptionsize, with the timestamp option
     * counted in the header because every segment carries it. */
    uint32_t mss = c->peer_mss < c->mtu - 40u ? c->peer_mss : c->mtu - 40u;
    if (c->ts_ok)
        mss -= TS_OPTION_SPACE;
    c->smss = (uint16_t)(mss > 64 ? mss : 64);
    if (c->rcv_mss == 0)
        c->rcv_mss = c->smss;
}

static void ack_now(struct stcp_conn *c)
{
    c->ack_now = true;
    stcp_mark_pending(c);
}

static void set_established(struct stcp_conn *c, uint64_t now)
{
    c->state = STCP_ESTABLISHED;
    c->rtx_first_us = 0;
    cc_init(c, now);
    if (c->keepalive)
        c->keepalive_at = now + c->stack->p.keepalive_idle_us;
    void stcp_listener_queue(struct stcp_conn *c);
    if (c->listener)
        stcp_listener_queue(c);
    stcp_notify(c, STCP_EV_CONNECTED | (c->tx_len ? 0 : STCP_EV_WRITABLE));
    if (c->tx_len || c->fin_queued)
        stcp_mark_pending(c);
}

/* Remember a sequence number in the range it just changed, for the SACK option's first block (RFC 2018 4). */
static void sack_note(struct stcp_conn *c, uint32_t seq)
{
    unsigned n = c->sack_recent_count < 3 ? c->sack_recent_count + 1 : 3;
    memmove(c->sack_recent + 1, c->sack_recent, (n - 1) * sizeof c->sack_recent[0]);
    c->sack_recent[0] = seq;
    c->sack_recent_count = n;
}

static void dsack_note(struct stcp_conn *c, uint32_t start, uint32_t end)
{
    /* RFC 2883 4: the first block of the next ACK reports the duplicate. */
    if (c->sack_ok && c->dsack.start == c->dsack.end)
        c->dsack = (struct range){start, end};
}

/* Record [start, end) as received above rcv_nxt. Returns false when it needs a range beyond the table. */
static bool ooo_insert(struct stcp_conn *c, uint32_t start, uint32_t end)
{
    struct range *r = c->ooo;
    uint32_t n = c->ooo_count, i = n;
    /* Most arrivals extend the last range, so search from the end. */
    while (i > 0 && SEQ_GT(r[i - 1].start, start))
        i--;
    /* r[i - 1].start <= start < r[i].start. */
    if (i > 0 && SEQ_LEQ(end, r[i - 1].end)) {
        dsack_note(c, start, end);
        return true;
    }
    if (i > 0 && SEQ_GEQ(r[i - 1].end, start)) {
        if (SEQ_LT(start, r[i - 1].end))
            dsack_note(c, start, r[i - 1].end);
        i--;
        r[i].end = end;
    } else {
        if (n == c->ooo_cap)
            return false;
        memmove(r + i + 1, r + i, (n - i) * sizeof *r);
        r[i] = (struct range){start, end};
        n++;
    }
    /* Absorb the ranges that the new one reaches. */
    uint32_t j = i + 1;
    while (j < n && SEQ_LEQ(r[j].start, r[i].end)) {
        if (SEQ_GT(r[j].end, r[i].end))
            r[i].end = r[j].end;
        j++;
    }
    memmove(r + i + 1, r + j, (n - j) * sizeof *r);
    c->ooo_count = n - (j - i - 1);
    return true;
}

static void fin_reached(struct stcp_conn *c, uint64_t now)
{
    if (!c->fin_received || c->rcv_nxt != c->rcv_fin_seq)
        return;
    c->rcv_nxt++;
    c->fin_in_order = true;
    ack_now(c);
    stcp_notify(c, STCP_EV_READABLE);
    switch (c->state) {
    case STCP_SYN_RECEIVED:
    case STCP_ESTABLISHED:
        c->state = STCP_CLOSE_WAIT;
        break;
    case STCP_FIN_WAIT_1:
        c->state = STCP_CLOSING; /* Our FIN is not yet acknowledged; the ACK step moves on. */
        break;
    case STCP_FIN_WAIT_2:
        stcp_enter_time_wait(c, now);
        break;
    default:
        break;
    }
}

static void write_ring(struct stcp_conn *c, uint32_t seq, const uint8_t *data, uint32_t n)
{
    uint32_t at = (uint32_t)(((uint64_t)c->rx_idx + (seq - c->rx_seq)) % c->rx_size);
    uint32_t first = c->rx_size - at < n ? c->rx_size - at : n;
    memcpy(c->rx + at, data, first);
    memcpy(c->rx, data + first, n - first);
}

/* RFC 9293 3.10.7.4, step 7: data goes to its place in the ring whether or not it is in order. */
static void receive_data(struct stcp_conn *c, uint32_t seq, const uint8_t *data, uint32_t n, uint64_t now,
                         bool pre_copied)
{
    uint32_t orig_seq = seq;
    if (SEQ_LT(seq, c->rcv_nxt)) {
        uint32_t d = c->rcv_nxt - seq;
        dsack_note(c, seq, SEQ_MIN(seq + n, c->rcv_nxt));
        if (d >= n) {
            ack_now(c);
            return;
        }
        seq += d, data += d, n -= d;
    }
    if (SEQ_GT(seq + n, c->rcv_adv)) {
        ack_now(c); /* RFC 9293 3.10.7.4: data beyond the window is trimmed, and the ACK tells the window. */
        if (SEQ_GEQ(seq, c->rcv_adv))
            return;
        n = c->rcv_adv - seq;
    }
    if (n == 0)
        return;
    c->stats.bytes_received += n;
    if (n > c->rcv_mss)
        c->rcv_mss = (uint16_t)(n < c->mtu - 40u ? n : c->mtu - 40u);
    if (seq == c->rcv_nxt) {
        if (!pre_copied || seq != orig_seq)
            write_ring(c, seq, data, n);
        c->rcv_nxt += n;
        bool filled = false;
        while (c->ooo_count && SEQ_LEQ(c->ooo[0].start, c->rcv_nxt)) {
            c->rcv_nxt = SEQ_MAX(c->rcv_nxt, c->ooo[0].end);
            memmove(c->ooo, c->ooo + 1, (c->ooo_count - 1) * sizeof *c->ooo);
            c->ooo_count--;
            filled = true;
        }
        c->unacked_bytes += n;
        /* RFC 5681 4.2: acknowledge at once when a segment fills a gap; otherwise at least every second full-size
         * segment (RFC 9293 3.8.6.3, SHLD-19), counted over the batch, or by the delayed-ACK deadline. */
        if (filled || c->ooo_count || c->unacked_bytes >= 2u * c->rcv_mss)
            ack_now(c);
        else if (!c->ack_now) {
            c->ack_delayed = true;
            if (!c->delack_at)
                c->delack_at = now + c->stack->p.delack_us;
        }
        stcp_notify(c, STCP_EV_READABLE);
    } else {
        /* RFC 5681 4.2: an out-of-order segment is acknowledged at once. A peer without SACK counts duplicate ACKs, so
         * it gets one per such segment; with SACK the batch's one ACK carries every new block, as Linux compresses
         * them (linux:net/ipv4/tcp_input.c:6254-6290). */
        if (!ooo_insert(c, seq, seq + n))
            return;
        write_ring(c, seq, data, n);
        sack_note(c, seq);
        c->stats.ooo_segments++;
        if (!c->sack_ok)
            c->acks_owed++;
        ack_now(c);
    }
}

/* RFC 9293 3.10.7.4, first check: is the segment in the receive window? */
static bool acceptable(const struct stcp_conn *c, uint32_t seq, uint32_t seglen)
{
    uint32_t wnd = c->rcv_adv - c->rcv_nxt;
    if (seglen == 0) {
        if (wnd == 0)
            return seq == c->rcv_nxt;
        return SEQ_LEQ(c->rcv_nxt, seq) && SEQ_LT(seq, c->rcv_nxt + wnd);
    }
    if (wnd == 0)
        return false;
    return (SEQ_LEQ(c->rcv_nxt, seq) && SEQ_LT(seq, c->rcv_nxt + wnd)) ||
           (SEQ_LEQ(c->rcv_nxt, seq + seglen - 1) && SEQ_LT(seq + seglen - 1, c->rcv_nxt + wnd));
}

static void send_reset_for(struct stcp_conn *c, uint32_t seq)
{
    stcp_queue_reset(c->stack, c->laddr, c->raddr, c->lport, c->rport, seq, 0, false);
}

static void syn_sent(struct stcp_conn *c, const uint8_t *seg, size_t len, const struct opts *o, uint64_t now)
{
    uint8_t flags = seg[13];
    uint32_t seq = rd32(seg + 4), ack = rd32(seg + 8);
    bool ack_ok = false;
    if (flags & TH_ACK) {
        /* RFC 9293 3.10.7.3: an ACK outside (ISS, SND.NXT] is answered with a reset, unless it is one. */
        if (SEQ_LEQ(ack, c->iss) || SEQ_GT(ack, c->snd_nxt)) {
            if (!(flags & TH_RST))
                send_reset_for(c, ack);
            return;
        }
        ack_ok = true;
    }
    if (flags & TH_RST) {
        if (ack_ok)
            stcp_close_with(c, STCP_ERR_REFUSED);
        return;
    }
    if (!(flags & TH_SYN))
        return;
    c->irs = seq;
    c->rcv_nxt = c->rx_seq = seq + 1;
    take_syn_options(c, o);
    c->rcv_adv = c->rcv_nxt + stcp_window_to_advertise(c);
    c->snd_wnd = rd16(seg + 14); /* RFC 7323 2.2: the window of a SYN is never scaled. */
    c->max_snd_wnd = c->snd_wnd;
    c->snd_wl1 = seq;
    c->snd_wl2 = ack;
    c->last_recv_us = now;
    if (ack_ok) {
        loss_on_ack(c, ack, NULL, 0, o->ts, o->tsecr, false, now);
        set_established(c, now);
        ack_now(c);
    } else {
        /* Simultaneous open (RFC 9293 3.5): answer with a SYN-ACK. */
        c->state = STCP_SYN_RECEIVED;
        c->syn_needed = true;
        stcp_mark_pending(c);
    }
    uint32_t hl = (seg[12] >> 4) * 4u;
    if (len > hl)
        receive_data(c, seq + 1, seg + hl, (uint32_t)(len - hl), now, false);
    if (flags & TH_FIN) {
        c->fin_received = true;
        c->rcv_fin_seq = seq + 1 + (uint32_t)(len - hl);
        fin_reached(c, now);
    }
}

void stcp_conn_input(struct stcp_conn *c, const uint8_t *seg, size_t len, uint64_t now, bool pre_copied)
{
    uint8_t flags = seg[13];
    uint32_t seq = rd32(seg + 4), ack = rd32(seg + 8);
    uint32_t hl = (seg[12] >> 4) * 4u;
    uint32_t datalen = (uint32_t)(len - hl);
    uint32_t seglen = datalen + !!(flags & TH_SYN) + !!(flags & TH_FIN);
    struct opts o;
    parse_options(seg + TCP_HEADER, hl - TCP_HEADER, flags & TH_SYN, &o);
    c->stats.segs_in++;

    if (c->state == STCP_CLOSED)
        return;
    if (c->state == STCP_LISTEN) {
        /* A new connection from a listener (RFC 9293 3.10.7.2). */
        c->irs = seq;
        c->rcv_nxt = c->rx_seq = seq + 1;
        take_syn_options(c, &o);
        c->rcv_adv = c->rcv_nxt + stcp_window_to_advertise(c);
        c->snd_wnd = rd16(seg + 14);
        c->max_snd_wnd = c->snd_wnd;
        c->snd_wl1 = seq;
        c->state = STCP_SYN_RECEIVED;
        c->syn_needed = true;
        c->rtx_first_us = now;
        c->last_recv_us = now;
        stcp_mark_pending(c);
        return;
    }
    if (c->state == STCP_SYN_SENT) {
        syn_sent(c, seg, len, &o, now);
        return;
    }

    /* RFC 7323 3.2: once negotiated, a segment without a timestamp is dropped, unless it is a reset. */
    if (c->ts_ok && !o.ts && !(flags & TH_RST))
        return;
    /* PAWS (RFC 7323 5.3, R1 and R2): a timestamp older than TS.Recent marks an old duplicate, unless TS.Recent is
     * itself over 24 days old. */
    if (c->ts_ok && o.ts && !(flags & TH_RST) && SEQ_LT(o.tsval, c->ts_recent) &&
        now - c->ts_recent_us < 24ull * 86400 * 1000000) {
        ack_now(c);
        return;
    }
    if (c->state == STCP_TIME_WAIT && !(flags & TH_RST) && (flags & TH_FIN) && seq + datalen + 1 == c->rcv_nxt) {
        /* A retransmitted FIN: acknowledge it and restart the 2 MSL wait (RFC 9293 3.10.7.4, TIME-WAIT). */
        c->rtx_at = now + c->stack->p.time_wait_us;
        ack_now(c);
        return;
    }
    bool in_window = acceptable(c, seq, seglen);
    /* With a zero window, a segment at RCV.NXT still carries a valid ACK (RFC 9293 3.10.7.4 note). */
    bool zero_window_ack = !in_window && seglen > 0 && c->rcv_adv == c->rcv_nxt && seq == c->rcv_nxt;
    if (!in_window && !zero_window_ack) {
        if (!(flags & TH_RST)) {
            if (seglen > 0 && SEQ_LT(seq, c->rcv_nxt))
                dsack_note(c, seq, SEQ_MIN(seq + seglen, c->rcv_nxt));
            ack_now(c);
        }
        return;
    }
    /* RFC 7323 4.3: TS.Recent follows SEG.TSval when the segment covers Last.ACK.sent. */
    if (c->ts_ok && o.ts && SEQ_GEQ(o.tsval, c->ts_recent) && SEQ_LEQ(seq, c->last_ack_sent)) {
        c->ts_recent = o.tsval;
        c->ts_recent_us = now;
    }
    if (flags & TH_RST) {
        /* RFC 5961 3.2: a reset closes only at exactly RCV.NXT; elsewhere in the window it earns a challenge ACK. */
        if (seq != c->rcv_nxt) {
            ack_now(c);
            return;
        }
        if (c->state == STCP_SYN_RECEIVED && c->listener) {
            stcp_close_with(c, STCP_ERR_RESET); /* Back to listening: the listener drops the half-open entry. */
            return;
        }
        stcp_close_with(c, c->state == STCP_SYN_RECEIVED ? STCP_ERR_REFUSED : STCP_ERR_RESET);
        return;
    }
    if (flags & TH_SYN) {
        /* RFC 5961 4.2: a SYN in a synchronized state earns a challenge ACK. */
        ack_now(c);
        return;
    }
    if (!(flags & TH_ACK))
        return;
    c->last_recv_us = now;
    c->keepalive_sent = 0;

    uint32_t wnd = (uint32_t)rd16(seg + 14) << c->snd_wscale;
    if (c->state == STCP_SYN_RECEIVED) {
        if (SEQ_LEQ(ack, c->snd_una) || SEQ_GT(ack, c->snd_nxt)) {
            send_reset_for(c, ack);
            return;
        }
        c->snd_wnd = wnd;
        c->snd_wl1 = seq;
        c->snd_wl2 = ack;
        set_established(c, now);
    }
    /* RFC 5961 5.2: an ACK must lie in [SND.UNA - MAX.SND.WND, SND.NXT]. One beyond SND.NXT is answered and dropped
     * (RFC 9293 3.10.7.4); one too old earns a challenge ACK. */
    if (SEQ_GT(ack, c->snd_nxt)) {
        ack_now(c);
        return;
    }
    if (SEQ_LT(ack, c->snd_una - c->max_snd_wnd)) {
        ack_now(c);
        return;
    }
    bool dupack = ack == c->snd_una && seglen == 0 && wnd == c->snd_wnd && c->snd_nxt != c->snd_una;
    if (SEQ_GEQ(ack, c->snd_una))
        loss_on_ack(c, ack, o.sack, c->sack_ok ? o.nsack : 0, o.ts, o.tsecr, dupack, now);
    /* RFC 9293 3.10.7.4: the send window follows segments that are newer by (SEG.SEQ, SEG.ACK). */
    if (SEQ_LEQ(c->snd_una, ack) &&
        (SEQ_LT(c->snd_wl1, seq) || (c->snd_wl1 == seq && SEQ_LEQ(c->snd_wl2, ack)))) {
        if (wnd != c->snd_wnd)
            stcp_mark_pending(c);
        c->snd_wnd = wnd;
        c->snd_wl1 = seq;
        c->snd_wl2 = ack;
        if (wnd > c->max_snd_wnd)
            c->max_snd_wnd = wnd;
        if (wnd && c->rtx_kind == RTX_PERSIST) {
            c->rtx_kind = RTX_NONE;
            c->rtx_at = 0;
            c->persist_backoff = 0;
        }
    }
    bool fin_acked = c->fin_queued && c->tx_seq + c->tx_len + 1 == c->snd_una;
    switch (c->state) {
    case STCP_FIN_WAIT_1:
        if (fin_acked) {
            c->state = STCP_FIN_WAIT_2;
            /* No keepalive probes in FIN-WAIT-2. Save a fixed deadline here, armed only after release. */
            c->keepalive_at = now + c->stack->p.time_wait_us;
        }
        break;
    case STCP_CLOSING:
        if (fin_acked) {
            stcp_enter_time_wait(c, now);
            return;
        }
        break;
    case STCP_LAST_ACK:
        if (fin_acked) {
            stcp_close_with(c, STCP_OK);
            return;
        }
        break;
    default:
        break;
    }
    if (datalen && (c->state == STCP_ESTABLISHED || c->state == STCP_FIN_WAIT_1 || c->state == STCP_FIN_WAIT_2))
        receive_data(c, seq, seg + hl, datalen, now, pre_copied);
    if (flags & TH_FIN) {
        if (!c->fin_received && (c->state == STCP_ESTABLISHED || c->state == STCP_FIN_WAIT_1 ||
                                 c->state == STCP_FIN_WAIT_2)) {
            c->fin_received = true;
            c->rcv_fin_seq = seq + datalen;
        }
        if (SEQ_GT(seq + datalen, c->rcv_nxt))
            ack_now(c); /* A FIN beyond a gap is acknowledged like out-of-order data. */
    }
    fin_reached(c, now);
    if (c->state == STCP_CLOSING && fin_acked)
        stcp_enter_time_wait(c, now);
}
