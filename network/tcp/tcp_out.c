/* Segment output, pulled by the caller: the next segment of a connection is chosen and cut from the TX ring at the
 * moment the device has room for it, and its payload is copied into the frame while the checksum is summed. */
#include "tcp_internal.h"

#include <string.h>

/* The Internet checksum (RFC 1071). Sums are kept as the value of big-endian 16-bit words, folded to 16 bits. */
static uint32_t fold(uint64_t s)
{
    s = (s & 0xffffffffu) + (s >> 32);
    s = (s & 0xffffffffu) + (s >> 32);
    s = (s & 0xffffu) + (s >> 16);
    s = (s & 0xffffu) + (s >> 16);
    s = (s & 0xffffu) + (s >> 16);
    return (uint32_t)s;
}

static uint32_t to_be16_sum(uint32_t native)
{
    /* One's complement sums do not depend on byte order (RFC 1071 2 (B)): a sum of little-endian words is the
     * byte-swapped sum of the big-endian ones. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return native;
#else
    return ((native & 0xff) << 8) | (native >> 8);
#endif
}

static uint64_t tail_bytes(const uint8_t *p, size_t n)
{
    uint64_t acc = 0;
    if (n >= 4) {
        uint32_t w;
        memcpy(&w, p, 4);
        acc += w;
        p += 4, n -= 4;
    }
    if (n >= 2) {
        uint16_t w;
        memcpy(&w, p, 2);
        acc += w;
        p += 2, n -= 2;
    }
    if (n) {
        uint16_t w = 0;
        memcpy(&w, p, 1); /* The odd byte is the first of a word whose second byte is zero. */
        acc += w;
    }
    return acc;
}

static uint64_t tail_copy(uint8_t *dst, const uint8_t *src, size_t n)
{
    uint64_t acc = 0;
    if (n >= 4) {
        uint32_t w;
        memcpy(&w, src, 4);
        memcpy(dst, &w, 4);
        acc += w;
        src += 4, dst += 4, n -= 4;
    }
    if (n >= 2) {
        uint16_t w;
        memcpy(&w, src, 2);
        memcpy(dst, &w, 2);
        acc += w;
        src += 2, dst += 2, n -= 2;
    }
    if (n) {
        uint16_t w = 0;
        dst[0] = src[0];
        memcpy(&w, src, 1); /* The odd byte is the first of a word whose second byte is zero. */
        acc += w;
    }
    return acc;
}

uint32_t stcp_csum_add(uint32_t sum, const uint8_t *p, size_t n)
{
    uint64_t acc0 = 0, acc1 = 0;
    for (; n >= 16; p += 16, n -= 16) {
        uint64_t w0, w1;
        memcpy(&w0, p, 8);
        memcpy(&w1, p + 8, 8);
        acc0 += (uint32_t)w0;
        acc1 += w0 >> 32;
        acc0 += (uint32_t)w1;
        acc1 += w1 >> 32;
    }
    if (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        acc0 += (uint32_t)w;
        acc1 += w >> 32;
        p += 8, n -= 8;
    }
    uint64_t acc = acc0 + acc1 + tail_bytes(p, n);
    return fold((uint64_t)sum + to_be16_sum(fold(acc)));
}

/* Copy n bytes and add them to the sum. odd says the bytes start at an odd offset of the summed stream. */
uint32_t stcp_csum_copy(uint8_t *dst, const uint8_t *src, size_t n, uint32_t sum, bool odd)
{
    uint64_t acc0 = 0, acc1 = 0;
    for (; n >= 16; src += 16, dst += 16, n -= 16) {
        uint64_t w0, w1;
        memcpy(&w0, src, 8);
        memcpy(&w1, src + 8, 8);
        memcpy(dst, &w0, 8);
        memcpy(dst + 8, &w1, 8);
        acc0 += (uint32_t)w0;
        acc1 += w0 >> 32;
        acc0 += (uint32_t)w1;
        acc1 += w1 >> 32;
    }
    if (n >= 8) {
        uint64_t w;
        memcpy(&w, src, 8);
        memcpy(dst, &w, 8);
        acc0 += (uint32_t)w;
        acc1 += w >> 32;
        src += 8, dst += 8, n -= 8;
    }
    uint64_t acc = acc0 + acc1 + tail_copy(dst, src, n);
    uint32_t s = to_be16_sum(fold(acc));
    if (odd)
        s = ((s & 0xff) << 8) | (s >> 8);
    return fold((uint64_t)sum + s);
}

uint16_t stcp_csum_fold(uint32_t sum) { return (uint16_t)~fold(sum); }

uint32_t stcp_pseudo_sum(uint32_t src, uint32_t dst, size_t len)
{
    return (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + 6u + (uint32_t)len;
}

uint16_t stcp_checksum(uint32_t src, uint32_t dst, const uint8_t *seg, size_t len)
{
    return stcp_csum_fold(stcp_csum_add(stcp_pseudo_sum(src, dst, len), seg, len));
}

static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16), wr16(p + 2, v); }

/* The receive window to advertise, in bytes, a multiple of the scale. Its right edge is the end of the RX ring, held
 * back by the receiver's SWS rule (RFC 9293 3.8.6.2.2): the edge moves only by min(RCV.BUFF / 2, MSS) or more. The
 * rounding to the scale can retract the edge by less than one unit, which RFC 7323 2.4 allows; data up to the largest
 * edge advertised (rcv_adv) is still accepted, and fits the ring. */
uint32_t stcp_window_to_advertise(struct stcp_conn *c)
{
    uint32_t edge = c->rx_seq + c->rx_size;
    uint32_t mss = c->mtu - 40u, threshold = c->rx_size / 2 < mss ? c->rx_size / 2 : mss;
    if (SEQ_GEQ(c->rcv_adv, c->rcv_nxt) && SEQ_LT(edge, c->rcv_adv + threshold) && SEQ_LEQ(c->rcv_adv, edge))
        edge = c->rcv_adv;
    uint32_t wnd = SEQ_GT(edge, c->rcv_nxt) ? edge - c->rcv_nxt : 0;
    uint32_t max = 65535u << c->rcv_wscale;
    if (wnd > max)
        wnd = max;
    return wnd >> c->rcv_wscale << c->rcv_wscale;
}

/* SACK blocks for the next ACK (RFC 2018 4): a duplicate first if one is owed (RFC 2883), then the ranges changed
 * most recently, then the others. */
static unsigned sack_blocks(struct stcp_conn *c, struct range *out, unsigned max)
{
    unsigned n = 0;
    if (c->dsack.start != c->dsack.end && n < max)
        out[n++] = c->dsack;
    for (unsigned i = 0; i < c->sack_recent_count && n < max; i++)
        for (uint32_t j = 0; j < c->ooo_count; j++) {
            struct range r = c->ooo[j];
            if (SEQ_LEQ(r.start, c->sack_recent[i]) && SEQ_LT(c->sack_recent[i], r.end)) {
                bool dup = false;
                for (unsigned k = 0; k < n; k++)
                    dup |= out[k].start == r.start && out[k].end == r.end;
                if (!dup)
                    out[n++] = r;
                break;
            }
        }
    for (uint32_t j = c->ooo_count; j-- > 0 && n < max;) {
        bool dup = false;
        for (unsigned k = 0; k < n; k++)
            dup |= out[k].start == c->ooo[j].start && out[k].end == c->ooo[j].end;
        if (!dup)
            out[n++] = c->ooo[j];
    }
    return n;
}

struct out {
    uint32_t seq;
    uint8_t flags;
    const struct seg *g;        /* Data to copy, when the segment carries any. */
    uint32_t datalen;
    bool syn;
};

/* Write the header and options at buf, the payload after them, and the checksum. Returns the segment length. */
static size_t emit(struct stcp_conn *c, uint8_t *buf, size_t room, const struct out *o, uint64_t now)
{
    uint8_t *opt = buf + TCP_HEADER;
    size_t ol = 0;
    uint32_t wnd;
    bool include_sack = false;
    if (o->syn) {
        bool offer_all = c->state == STCP_SYN_SENT;
        wr16(opt, 0x0204), wr16(opt + 2, c->mtu - 40u), ol = 4;
        bool sack = offer_all || c->sack_ok, ts = offer_all || c->ts_ok, ws = offer_all || c->ws_ok;
        if (sack && ts) {
            opt[ol++] = 4, opt[ol++] = 2;
        } else if (sack) {
            opt[ol++] = 1, opt[ol++] = 1, opt[ol++] = 4, opt[ol++] = 2;
        }
        if (ts) {
            if (!sack)
                opt[ol++] = 1, opt[ol++] = 1;
            opt[ol++] = 8, opt[ol++] = 10;
            wr32(opt + ol, stcp_ts_now(c, now)), wr32(opt + ol + 4, c->state == STCP_SYN_SENT ? 0 : c->ts_recent);
            ol += 8;
        }
        if (ws)
            opt[ol++] = 1, opt[ol++] = 3, opt[ol++] = 3, opt[ol++] = c->rcv_wscale;
        /* RFC 7323 2.2: the window of a SYN is not scaled. */
        uint32_t free = c->rx_seq + c->rx_size - c->rcv_nxt;
        wnd = free > 65535 ? 65535 : free;
        if (c->state == STCP_SYN_RECEIVED && SEQ_GT(c->rcv_nxt + wnd, c->rcv_adv))
            c->rcv_adv = c->rcv_nxt + wnd;
    } else {
        if (c->ts_ok) {
            opt[0] = 1, opt[1] = 1, opt[2] = 8, opt[3] = 10;
            wr32(opt + 4, stcp_ts_now(c, now)), wr32(opt + 8, c->ts_recent);
            ol = TS_OPTION_SPACE;
        }
        if (c->sack_ok && (o->flags & TH_ACK) && (c->ooo_count || c->dsack.start != c->dsack.end)) {
            /* Blocks go in what space the payload leaves; a segment with no room for them leaves the ACK owed, so a
             * pure ACK carries them in the same pass. */
            size_t mtu_cap = c->mtu > 40u + ol + o->datalen ? c->mtu - 40u - ol - o->datalen : 0;
            size_t buf_cap = room > TCP_HEADER + ol + o->datalen ? room - TCP_HEADER - ol - o->datalen : 0;
            size_t space = buf_cap < mtu_cap ? buf_cap : mtu_cap;
            if (TCP_OPTIONS_MAX - ol < space)
                space = TCP_OPTIONS_MAX - ol;
            unsigned max = space >= 4 + 8 ? (unsigned)((space - 4) / 8) : 0;
            struct range b[4];
            unsigned n = sack_blocks(c, b, max < 4 ? max : 4);
            if (n) {
                opt[ol] = 1, opt[ol + 1] = 1, opt[ol + 2] = 5, opt[ol + 3] = (uint8_t)(2 + 8 * n);
                for (unsigned i = 0; i < n; i++)
                    wr32(opt + ol + 4 + 8 * i, b[i].start), wr32(opt + ol + 8 + 8 * i, b[i].end);
                ol += 4 + 8 * n;
                include_sack = true;
            }
        }
        wnd = stcp_window_to_advertise(c);
        if (SEQ_GT(c->rcv_nxt + wnd, c->rcv_adv))
            c->rcv_adv = c->rcv_nxt + wnd;
        wnd >>= c->rcv_wscale;
    }
    size_t hl = TCP_HEADER + ol;
    wr16(buf, c->lport), wr16(buf + 2, c->rport);
    wr32(buf + 4, o->seq), wr32(buf + 8, (o->flags & TH_ACK) ? c->rcv_nxt : 0);
    buf[12] = (uint8_t)((hl / 4) << 4);
    buf[13] = o->flags;
    wr16(buf + 14, wnd);
    wr16(buf + 16, 0), wr16(buf + 18, 0);
    uint32_t sum = stcp_csum_add(stcp_pseudo_sum(c->laddr, c->raddr, hl + o->datalen), buf, hl);
    if (o->datalen) {
        uint32_t at = (uint32_t)(((uint64_t)c->tx_idx + (o->g->seq + (o->g->flags & SEG_SYN ? 1 : 0) - c->tx_seq)) %
                                 c->tx_size);
        uint32_t first = c->tx_size - at < o->datalen ? c->tx_size - at : o->datalen;
        sum = stcp_csum_copy(buf + hl, c->tx + at, first, sum, false);
        sum = stcp_csum_copy(buf + hl + first, c->tx, o->datalen - first, sum, first & 1);
    }
    wr16(buf + 16, stcp_csum_fold(sum));
    if (o->flags & TH_ACK) {
        c->last_ack_sent = c->rcv_nxt;
        bool owed = c->sack_ok && (c->ooo_count || c->dsack.start != c->dsack.end) && !include_sack;
        if (!owed) {
            c->ack_now = c->ack_delayed = false;
            c->delack_at = 0;
            c->unacked_bytes = 0;
        }
        if (include_sack)
            c->dsack.start = c->dsack.end = 0;
    }
    c->last_send_us = now;
    return hl + o->datalen;
}

static size_t send_syn(struct stcp_conn *c, uint8_t *buf, size_t room, uint64_t now)
{
    bool retransmission = c->seg_count > 0;
    c->syn_needed = false;
    if (!retransmission) {
        struct seg *g = seg_at(c, 0);
        *g = (struct seg){.seq = c->iss, .len = 1, .flags = SEG_SYN};
        c->seg_count = 1;
        c->snd_nxt = c->iss + 1;
    }
    struct seg *g = seg_at(c, 0);
    struct out o = {.seq = c->iss, .flags = TH_SYN | (c->state == STCP_SYN_RECEIVED ? TH_ACK : 0), .syn = true};
    size_t n = emit(c, buf, room, &o, now);
    if (retransmission)
        seg_mark_lost(c, g, now); /* So the retransmission is counted in flight once, as any other. */
    loss_on_send(c, g, retransmission, now);
    return n;
}

/* Pacing (docs/designs/tcp-bbr.md; draft-ietf-ccwg-bbr-05 5.6.2). pace_next_ns is the earliest departure time of the
 * next data segment; each data segment sent moves it on by its length over the pacing rate. Nanoseconds, because a
 * full segment at 1 Gbit/s takes 11.6 us. */

static uint64_t pace_ns(const struct stcp_conn *c, uint32_t bytes) { return (uint64_t)bytes * 1000000000u / c->pace_rate; }

static bool pace_blocked(const struct stcp_conn *c, uint64_t now) { return c->pace_rate && now * 1000u < c->pace_next_ns; }

/* A data segment of n bytes departs now. A sender pulled later than its departure time catches up by at most one
 * quantum, so its long-run rate stays the pacing rate whenever it is pulled. */
static void pace_charge(struct stcp_conn *c, uint32_t n, uint64_t now)
{
    uint64_t now_ns = now * 1000u, credit = pace_ns(c, pace_quantum(c) - c->smss);
    if (c->pace_next_ns + credit < now_ns)
        c->pace_next_ns = now_ns - credit;
    c->pace_next_ns += pace_ns(c, n);
}

/* Pacing holds data back: set the deadline at which a whole quantum may depart. Waking for each segment would cost
 * a pass of the network task every 39 us at 300 Mbit/s; a quantum is at least 1 ms. ACKs that arrive sooner pull
 * what the credit allows by then. The deadline is later than now, so a caller never spins on it. */
static void pace_wait(struct stcp_conn *c, uint64_t now)
{
    uint64_t at = (c->pace_next_ns + pace_ns(c, pace_quantum(c) - c->smss) + 999u) / 1000u;
    c->pace_at = at > now ? at : now + 1;
    c->stats.pacing_waits++;
}

static size_t send_record(struct stcp_conn *c, uint8_t *buf, size_t room, struct seg *g, bool retransmission,
                          uint64_t now)
{
    uint32_t data_end = c->tx_seq + c->tx_len;
    struct out o = {.seq = g->seq, .flags = TH_ACK, .g = g, .datalen = g->len - !!(g->flags & SEG_FIN)};
    if (g->flags & SEG_FIN)
        o.flags |= TH_FIN;
    if (o.datalen && seg_end(g) - !!(g->flags & SEG_FIN) == data_end)
        o.flags |= TH_PSH;
    size_t n = emit(c, buf, room, &o, now);
    loss_on_send(c, g, retransmission, now);
    c->stats.bytes_sent += o.datalen;
    if (c->pace_rate && o.datalen)
        pace_charge(c, o.datalen, now);
    return n;
}

/* Cut a new segment of n data bytes (and a FIN if fin) at SND.NXT. */
static size_t send_new(struct stcp_conn *c, uint8_t *buf, size_t room, uint32_t n, bool fin, uint64_t now)
{
    struct seg *g = seg_at(c, c->seg_count);
    *g = (struct seg){.seq = c->snd_nxt, .len = (uint16_t)(n + fin), .flags = fin ? SEG_FIN : 0};
    c->seg_count++;
    c->snd_nxt += n + fin;
    if (fin) {
        if (c->state == STCP_ESTABLISHED)
            c->state = STCP_FIN_WAIT_1;
        else if (c->state == STCP_CLOSE_WAIT)
            c->state = STCP_LAST_ACK;
    }
    return send_record(c, buf, room, g, false, now);
}

static size_t send_ack(struct stcp_conn *c, uint8_t *buf, size_t room, uint32_t seq, uint64_t now)
{
    struct out o = {.seq = seq, .flags = TH_ACK};
    c->stats.segs_out++;
    return emit(c, buf, room, &o, now);
}

/* A free scoreboard record for a new segment. The array doubles when full, so the number of segments in flight is
 * bounded by cwnd and the peer's window, and by memory. If the allocation fails, sending waits for an ACK. */
static bool seg_room(struct stcp_conn *c)
{
    if (c->seg_count < c->seg_cap)
        return true;
    uint32_t cap = c->seg_cap * 2;
    struct seg *segs = stcp_alloc(c->stack, cap * sizeof *segs);
    if (!segs)
        return false;
    for (uint32_t k = 0; k < c->seg_count; k++)
        segs[k] = *seg_at(c, k);
    stcp_free(c->stack, c->segs, c->seg_cap * sizeof *c->segs);
    c->segs = segs;
    c->seg_cap = cap;
    c->seg_head = 0;
    return true;
}

size_t stcp_conn_output(struct stcp_conn *c, uint8_t *buf, size_t room, uint64_t now);
size_t stcp_conn_output(struct stcp_conn *c, uint8_t *buf, size_t room, uint64_t now)
{
    if (room > c->mtu - 20u)
        room = c->mtu - 20u;
    if (room < TCP_HEADER + TCP_OPTIONS_MAX)
        return 0;
    if (c->rst_needed) {
        /* RFC 9293 3.10.5 (ABORT): <SEQ=SND.NXT><CTL=RST>. */
        struct out o = {.seq = c->snd_nxt, .flags = TH_RST | TH_ACK};
        c->rst_needed = false;
        size_t n = emit(c, buf, room, &o, now);
        stcp_close_with(c, STCP_ERR_ABORTED);
        return n;
    }
    if (c->state == STCP_CLOSED || c->state == STCP_LISTEN)
        return 0;
    if (c->syn_needed)
        return send_syn(c, buf, room, now);
    if (c->state == STCP_SYN_SENT)
        return 0;
    bool synced = c->state != STCP_SYN_RECEIVED && c->state != STCP_TIME_WAIT;
    uint32_t payload = c->smss;
    if (payload > room - TCP_HEADER - (c->ts_ok ? TS_OPTION_SPACE : 0))
        payload = (uint32_t)(room - TCP_HEADER - (c->ts_ok ? TS_OPTION_SPACE : 0));
    uint32_t wnd_end = c->snd_una + c->snd_wnd;
    /* Data segments wait for their pacing departure time; everything else below goes at once. */
    bool paced_out = pace_blocked(c, now), pace_waiting = false;
    c->pace_at = 0;

    /* 1. Retransmit the first lost segment while the window allows (RFC 6675 NextSeg (1), 5 (C)). As Linux, a segment
     * that starts beyond a shrunken peer window waits, unless it is the first unacknowledged one
     * (linux:net/ipv4/tcp_output.c:3657-3666). */
    struct seg *g = synced ? loss_next_retransmit(c) : NULL;
    if (g && (SEQ_LT(g->seq, wnd_end) || g->seq == c->snd_una)) {
        uint32_t pipe = loss_pipe(c);
        if (pipe + g->len <= c->cwnd || pipe == 0 || c->rtx_head_now) {
            if (!paced_out) {
                c->rtx_head_now = false;
                return send_record(c, buf, room, g, true, now);
            }
            pace_waiting = true;
        } else {
            c->cwnd_limited = true;
        }
    }

    /* 2. A loss probe (RFC 8985 7.3): new data if the peer's window allows, else the last segment again. */
    uint32_t data_end = c->tx_seq + c->tx_len;
    uint32_t avail = synced && SEQ_GT(data_end, c->snd_nxt) ? data_end - c->snd_nxt : 0;
    if (c->tlp_needed) {
        c->tlp_needed = false;
        size_t n = 0;
        uint32_t wnd_room = SEQ_GT(wnd_end, c->snd_nxt) ? wnd_end - c->snd_nxt : 0;
        uint32_t take = avail < payload ? avail : payload;
        if (take > wnd_room)
            take = wnd_room;
        if (take && seg_room(c)) {
            c->tlp_is_retrans = false;
            n = send_new(c, buf, room, take, false, now);
        } else if (c->seg_count) {
            c->tlp_is_retrans = true;
            n = send_record(c, buf, room, seg_at(c, c->seg_count - 1), true, now);
        }
        if (n) {
            c->tlp_valid = true;
            c->tlp_end_seq = c->snd_nxt;
            c->rack_rtt_sampled = false;
            c->stats.tlp_probes++;
            c->pto_at = 0; /* After a probe the RTO, not another probe, is armed, from now. */
            c->rto_base_us = now;
            loss_arm(c, now);
            return n;
        }
    }

    /* The sender is application-limited when it could send a full segment and has none (draft-ietf-ccwg-bbr-05
     * 4.1.2.4): delivery-rate samples of what is now in flight then say what the application offered, not what the
     * path can carry. A sender held by the peer's window or by the device is limited by the path. */
    if (synced && avail < payload && !paced_out && !pace_waiting && c->lost_bytes == c->rtx_bytes &&
        c->state >= STCP_ESTABLISHED && loss_pipe(c) < c->cwnd)
        rate_app_limited(c);

    /* 3. New data, and the FIN after it. */
    bool fin_pending = c->fin_queued && c->snd_nxt == data_end && synced &&
                       (c->state == STCP_ESTABLISHED || c->state == STCP_CLOSE_WAIT);
    if ((avail || fin_pending) && seg_room(c)) {
        if (c->cc == STCP_CC_BBR) {
            /* BBR keeps its window over an idle period and restarts at the estimated bandwidth. */
            if (c->snd_una == c->snd_nxt && c->app_limited)
                bbr_on_idle_restart(c, now);
        } else if (c->snd_una == c->snd_nxt && c->last_send_us && now - c->last_send_us > c->rto_us) {
            /* RFC 5681 4.1: after an idle period longer than the RTO, restart from the initial window. */
            uint32_t iw = c->stack->p.initial_window * c->smss;
            if (c->cwnd > iw)
                c->cwnd = iw;
        }
        uint32_t wnd_room = SEQ_GT(wnd_end, c->snd_nxt) ? wnd_end - c->snd_nxt : 0;
        uint32_t pipe = loss_pipe(c), cw_room = c->cwnd > pipe ? c->cwnd - pipe : 0;
        uint32_t n = avail < payload ? avail : payload;
        uint32_t limit = wnd_room < cw_room ? wnd_room : cw_room;
        if (n > limit)
            n = limit;
        bool fin = fin_pending || (c->fin_queued && n == avail && n > 0 && n < limit);
        bool idle = c->snd_una == c->snd_nxt;
        /* The sender's SWS rule and Nagle (RFC 9293 3.8.6.2.1 and 3.7.4): send a full segment; or all the data
         * waiting when nothing is in flight or Nagle is off; or at least half the largest window the peer offered. */
        bool send = n > 0 && (n == payload || (n == avail && (idle || c->nodelay || fin)) ||
                              (c->max_snd_wnd && n >= c->max_snd_wnd / 2));
        if (n == 0 && fin_pending && wnd_room >= 1 && (cw_room > 0 || pipe == 0))
            return send_new(c, buf, room, 0, true, now);
        if (send && !paced_out)
            return send_new(c, buf, room, n, fin, now);
        if (send)
            pace_waiting = true;
        uint32_t want = avail < payload ? avail : payload;
        if (cw_room < want && cw_room <= wnd_room)
            c->cwnd_limited = true;
        if (wnd_room < (want ? want : 1) && idle && c->rtx_kind == RTX_NONE) {
            /* RFC 9293 3.8.6.1: a zero (or too small) window with nothing in flight starts the persist timer. */
            c->rtx_kind = RTX_PERSIST;
            c->rtx_at = now + c->rto_us;
        }
    }

    if (pace_waiting)
        pace_wait(c, now);

    /* 4. A window or keepalive probe: an ACK one below SND.UNA, which the peer must answer (RFC 9293 3.8.4); Linux
     * probes a zero window the same way (linux:net/ipv4/tcp_output.c:4599). */
    if (c->probe_needed && synced) {
        c->probe_needed = false;
        return send_ack(c, buf, room, c->snd_una - 1, now);
    }

    /* 5. An acknowledgement owed (immediate, delayed-ACK deadline reached, window update or challenge). */
    if (c->ack_now || c->acks_owed) {
        if (c->acks_owed)
            c->acks_owed--;
        size_t n = send_ack(c, buf, room, c->snd_nxt, now);
        if (c->acks_owed)
            c->ack_now = true;
        return n;
    }
    return 0;
}
