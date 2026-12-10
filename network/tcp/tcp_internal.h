/* State shared by the files of the SunstoneOS TCP (network/tcp/tcp.h). */
#ifndef SUNSTONE_TCP_INTERNAL_H
#define SUNSTONE_TCP_INTERNAL_H

#include "tcp.h"

#define SEQ_LT(a, b) ((int32_t)((uint32_t)(a) - (uint32_t)(b)) < 0)
#define SEQ_LEQ(a, b) ((int32_t)((uint32_t)(a) - (uint32_t)(b)) <= 0)
#define SEQ_GT(a, b) SEQ_LT(b, a)
#define SEQ_GEQ(a, b) SEQ_LEQ(b, a)
#define SEQ_MAX(a, b) (SEQ_GT(a, b) ? (a) : (b))
#define SEQ_MIN(a, b) (SEQ_LT(a, b) ? (a) : (b))

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10
#define TH_URG 0x20

#define TCP_HEADER 20u
#define TCP_OPTIONS_MAX 40u
#define TS_OPTION_SPACE 12u     /* NOP, NOP, kind 8, length 10. */
#define DUPTHRESH 3u            /* RFC 6675 section 2, RFC 5681 3.2. */
#define DEFAULT_MSS 536u        /* RFC 9293 3.7.1 (MUST-15): assumed when the peer sends no MSS option. */

/* One transmitted segment: the sender's scoreboard (RFC 6675 section 3) and RACK's per-segment state (RFC 8985 5.2).
 * Records are in sequence order and cover [snd_una, snd_nxt) without gaps. */
struct seg {
    uint32_t seq;
    uint16_t len;               /* Sequence space: data, plus one for a SYN or a FIN. */
    uint8_t flags;
    uint8_t unused;
    uint64_t xmit_us;           /* Most recent transmission. */
};
#define SEG_SYN 0x01
#define SEG_FIN 0x02
#define SEG_SACKED 0x04
#define SEG_LOST 0x08           /* Marked lost; with SEG_RTX, its retransmission is in flight. */
#define SEG_RTX 0x10            /* A retransmission is in flight (counted in pipe). */
#define SEG_EVER_RTX 0x20       /* Retransmitted at least once (RACK's Segment.retransmitted). */

struct range { uint32_t start, end; };

/* Which deadline the retransmission timer stands for. RFC 8985 section 8: the RTO, the RACK reordering timer, the
 * loss probe and the zero-window probe are mutually exclusive, so one timer carries them. */
enum rtx_kind { RTX_NONE, RTX_RTO, RTX_REORDER, RTX_PTO, RTX_PERSIST, RTX_TIME_WAIT };

struct cubic {
    uint32_t w_max;             /* Bytes, at the last reduction. */
    uint32_t k_ms;              /* Time to return to w_max. */
    uint64_t epoch_us;          /* Start of the current congestion-avoidance epoch; 0 when none. */
    uint32_t origin;            /* Window at which the curve plateaus (w_max, or cwnd if above). */
    uint64_t w_est;             /* Reno-friendly estimate (RFC 9438 4.3), bytes scaled by 1024. */
    uint32_t cwnd_prior;
    uint64_t rem;               /* Bytes times bytes, below one increment of cwnd. */
    uint64_t last_us;           /* Last ACK seen, to take application-limited time out of the epoch. */
};

struct stcp_conn {
    struct stcp_stack *stack;
    struct stcp_listener *listener;   /* Until accepted. */
    struct stcp_conn *hash_next, *list_next, *list_prev, *pend_next, *pend_prev, *accept_next, *expired_next;
    bool pending, released, in_table;
    uint32_t heap_i;            /* Position in the stack's deadline heap, or HEAP_NONE. */
    uint64_t heap_key;          /* The deadline the heap holds for this connection. */
    void *context;

    enum stcp_state state;
    enum stcp_error error;
    uint32_t laddr, raddr;
    uint16_t lport, rport;
    bool nodelay, keepalive;
    uint16_t mtu;

    /* Send side. */
    uint32_t iss, snd_una, snd_nxt, snd_wnd, snd_wl1, snd_wl2, max_snd_wnd;
    uint8_t *tx;
    uint32_t tx_size, tx_idx;   /* tx_idx is the ring position of sequence number tx_seq. */
    uint32_t tx_seq, tx_len;    /* Data in the ring: [tx_seq, tx_seq + tx_len). */
    bool fin_queued;            /* stcp_shutdown: a FIN follows the data. */
    bool syn_needed;            /* A SYN or SYN-ACK is to be sent. */
    bool rst_needed;            /* stcp_abort. */
    struct seg *segs;
    uint32_t seg_cap, seg_head, seg_count;
    uint16_t peer_mss;          /* From the peer's MSS option. */
    uint16_t smss;              /* Most data in a segment we send, after the timestamp option. */

    /* Scoreboard totals in bytes of sequence space (RFC 6675 SetPipe, kept incrementally as Linux keeps its
     * sacked_out, lost_out and retrans_out counters). */
    uint32_t sacked_bytes, lost_bytes, rtx_bytes, sacked_segs;
    uint32_t reno_dupacks;      /* Duplicate ACKs from a peer without SACK, counted as one segment delivered each. */

    /* RTT and RTO (RFC 6298). */
    uint32_t srtt_us, rttvar_us, rto_us;
    unsigned rto_backoff;
    uint64_t rtx_first_us;      /* First retransmission of the oldest outstanding data, for data_timeout_us. */

    /* RACK-TLP (RFC 8985 5.3). */
    uint64_t rack_xmit_us;
    uint32_t rack_end_seq, rack_rtt_us, rack_fack;
    uint32_t min_rtt_us;
    uint64_t min_rtt_stamp_us;
    bool rack_reordering_seen, rack_rtt_sampled;
    uint32_t reo_wnd_mult, reo_wnd_persist, dsack_round;
    bool dsack_round_valid;
    uint32_t tlp_end_seq;
    bool tlp_valid, tlp_is_retrans, tlp_needed;

    /* Congestion control. */
    enum stcp_cc cc;
    uint32_t cwnd, ssthresh, ca_acked;
    bool in_recovery, in_rto_recovery, cwnd_limited;
    bool rtx_head_now;
    /* Undo of a reduction that D-SACKs prove spurious (RFC 3708 3; linux:net/ipv4/tcp_input.c:2959-2972). */
    bool undo_valid;
    uint32_t undo_cwnd, undo_ssthresh, undo_retrans;          /* RFC 6675 5 (4.3): the first loss of a recovery goes at once, whatever pipe is. */
    uint32_t recovery_point;
    uint64_t last_send_us;
    struct cubic cubic;

    /* Receive side. */
    uint32_t irs, rcv_nxt, rcv_adv;   /* rcv_adv: the right edge of the window advertised so far, never moved back. */
    uint8_t *rx;
    uint32_t rx_size, rx_idx;   /* rx_idx is the ring position of sequence number rx_seq, the first byte unread. */
    uint32_t rx_seq;
    struct range *ooo;          /* Received ranges above rcv_nxt, in order, disjoint and not adjacent. */
    uint32_t ooo_cap, ooo_count;
    uint32_t sack_recent[3];    /* Sequence numbers in the most recently changed ranges, newest first (RFC 2018 4). */
    unsigned sack_recent_count;
    struct range dsack;         /* A duplicate to report first (RFC 2883); start == end when none. */
    bool fin_received;          /* The peer's FIN is at rcv_fin_seq. */
    bool fin_in_order;          /* rcv_nxt has passed it. */
    uint32_t rcv_fin_seq;
    bool eof_read;
    uint16_t rcv_mss;           /* Largest segment seen, for the acknowledgement rule. */
    uint32_t unacked_bytes;     /* Received since the last ACK we sent. */
    bool ack_now, ack_delayed;  /* An ACK is owed at once, or by the delayed-ACK deadline. */
    unsigned acks_owed;         /* Extra immediate ACKs for a peer without SACK (one per out-of-order segment). */
    uint32_t last_ack_sent;     /* RFC 7323's Last.ACK.sent. */

    /* Options (RFC 7323, RFC 2018). */
    bool sack_ok, ts_ok, ws_ok;
    uint8_t snd_wscale, rcv_wscale;
    uint32_t ts_recent, ts_offset;
    uint64_t ts_recent_us;

    /* Timers: absolute microseconds, 0 when off. */
    enum rtx_kind rtx_kind;
    uint64_t rtx_at, delack_at, keepalive_at;
    uint64_t rto_base_us;       /* When the RTO was last started (RFC 6298 5.1, 5.3); it expires at + rto_us. */
    uint64_t pto_at, reorder_at; /* The loss probe's and the RACK reordering timer's times, 0 when off. */
    unsigned keepalive_sent, persist_backoff;
    bool probe_needed;          /* A window or keepalive probe: SEG.SEQ = SND.UNA - 1, no data. */
    uint64_t last_recv_us;

    struct stcp_info stats;
};

struct stcp_listener {
    struct stcp_stack *stack;
    struct stcp_listener *next;
    struct stcp_open open;
    unsigned backlog, queued, half_open;
    struct stcp_conn *accept_head, *accept_tail;
    bool closed;
};

struct reset {
    uint32_t src, dst;          /* Of the reset we send. */
    uint16_t sport, dport;
    uint32_t seq, ack;
    bool with_ack;
};

struct stcp_stack {
    struct stcp_env env;
    struct stcp_params p;
    struct stcp_conn **table;
    uint32_t table_size, conn_count;
    struct stcp_conn *all;
    struct stcp_conn *pend_head, *pend_tail;
    struct stcp_conn **heap;    /* Connections with a deadline, as a binary min-heap on heap_key. */
    uint32_t heap_n, heap_cap;
    struct stcp_listener *listeners;
    struct reset *resets;        /* Owed resets, served as one flow; dropped and counted when full (design 3.5). */
    uint32_t reset_cap, reset_head, reset_count;
    uint64_t resets_dropped;
    uint64_t sip_k0, sip_k1;
};

/* tcp.c */
void *stcp_alloc(struct stcp_stack *s, size_t bytes);
void stcp_free(struct stcp_stack *s, void *p, size_t bytes);
void stcp_mark_pending(struct stcp_conn *c);
void stcp_deadline_sync(struct stcp_conn *c);
#define HEAP_NONE UINT32_MAX
void stcp_notify(struct stcp_conn *c, unsigned events);
void stcp_set_state(struct stcp_conn *c, enum stcp_state state);
void stcp_close_with(struct stcp_conn *c, enum stcp_error error);
void stcp_enter_time_wait(struct stcp_conn *c, uint64_t now);
struct stcp_conn *stcp_conn_new(struct stcp_stack *s, const struct stcp_open *o, uint64_t now);
void stcp_queue_reset(struct stcp_stack *s, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, uint32_t seq,
                      uint32_t ack, bool with_ack);
uint64_t stcp_siphash(const struct stcp_stack *s, const void *data, size_t n);
uint32_t stcp_ts_now(const struct stcp_conn *c, uint64_t now);
static inline uint32_t seg_end(const struct seg *g) { return g->seq + g->len; }
static inline struct seg *seg_at(struct stcp_conn *c, uint32_t i) { return &c->segs[(c->seg_head + i) % c->seg_cap]; }

/* tcp_in.c */
void stcp_conn_input(struct stcp_conn *c, const uint8_t *seg, size_t len, uint64_t now);

/* tcp_out.c */
uint32_t stcp_window_to_advertise(struct stcp_conn *c);
uint32_t stcp_csum_add(uint32_t sum, const uint8_t *p, size_t n);
uint32_t stcp_csum_copy(uint8_t *dst, const uint8_t *src, size_t n, uint32_t sum, bool odd);
uint16_t stcp_csum_fold(uint32_t sum);

/* tcp_loss.c: scoreboard, RTT, RACK-TLP, RTO. */
struct sack_block { uint32_t start, end; };
void loss_on_ack(struct stcp_conn *c, uint32_t ack, const struct sack_block *blocks, unsigned nblocks, bool has_ts,
                 uint32_t tsecr, bool dupack, uint64_t now);
void loss_on_send(struct stcp_conn *c, struct seg *g, bool retransmission, uint64_t now);
void loss_timer(struct stcp_conn *c, uint64_t now);
void loss_arm(struct stcp_conn *c, uint64_t now);
void rtt_sample(struct stcp_conn *c, uint32_t rtt_us, uint64_t now);
uint32_t loss_pipe(const struct stcp_conn *c);
struct seg *loss_next_retransmit(struct stcp_conn *c);
void seg_mark_lost(struct stcp_conn *c, struct seg *g);

/* tcp_cc.c */
void cc_init(struct stcp_conn *c);
void cc_on_ack(struct stcp_conn *c, uint32_t acked, uint32_t prior_flight, uint64_t now);
void cc_on_loss(struct stcp_conn *c, uint64_t now);
void cc_on_rto(struct stcp_conn *c);
uint32_t cc_flight_size(const struct stcp_conn *c);

#endif
