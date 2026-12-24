/* SunstoneOS TCP (docs/designs/network-stack.md sections 3.2 to 3.5 and 4; docs/network-tcp.md).
 *
 * A TCP whose sockets are two byte rings indexed by sequence number. It knows nothing of the operating system, the IP
 * layer or the device: the caller passes it TCP segments with their IPv4 pseudo-header addresses and a monotonic clock
 * in microseconds, and pulls segments from it into frame buffers when the device has room. Every connection's state is
 * in its own object; a stack object holds the connection table, the parameters and the allocator. Nothing here keeps
 * global state or a periodic timer.
 *
 * Addresses and ports are in host byte order. Segments are in network byte order, starting at the TCP header. */
#ifndef SUNSTONE_TCP_H
#define SUNSTONE_TCP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct stcp_stack;
struct stcp_conn;
struct stcp_listener;

enum stcp_cc { STCP_CC_NEWRENO, STCP_CC_CUBIC, STCP_CC_BBR };

/* Parameters of a stack. stcp_params_default fills each with the value its comment gives. */
struct stcp_params {
    uint32_t rto_min_us;        /* 200 ms: Linux's floor (linux:include/net/tcp.h:162), above the chip's 12 to 49 ms
                                   release gaps. RFC 6298 (2.4) asks for 1 s; Linux and this stack use less. */
    uint32_t rto_max_us;        /* 60 s, the least RFC 6298 (2.5) allows as a maximum. */
    uint32_t rto_initial_us;    /* 1 s, RFC 6298 (2.1). */
    uint32_t delack_us;         /* 40 ms: longest delay of an acknowledgement, Linux's TCP_DELACK_MIN
                                   (linux:include/net/tcp.h:154); RFC 9293 3.8.6.3 allows up to 500 ms. */
    uint32_t tlp_max_ack_delay_us; /* 200 ms: added to the loss probe's timeout with one segment in flight (RFC 8985
                                   7.2); Linux adds its minimum RTO (linux:net/ipv4/tcp_output.c:3189-3194). */
    uint32_t time_wait_us;      /* 60 s, Linux's TIME-WAIT (linux:include/net/tcp.h:140); RFC 9293 says 2 MSL. */
    uint32_t syn_timeout_us;    /* 180 s: give up on a handshake. RFC 9293 3.8.3 (MUST-23) asks for at least 3 min. */
    uint32_t data_timeout_us;   /* 100 s: give up when data stays unacknowledged. RFC 9293 3.8.3 (MUST-20), at least
                                   100 s. */
    uint64_t keepalive_idle_us; /* 2 h, RFC 9293 3.8.4 (MUST-26). Used only on sockets that enable keepalive. */
    uint32_t keepalive_interval_us; /* 75 s, as Linux. */
    uint32_t keepalive_probes;  /* 9, as Linux. */
    uint32_t initial_window;    /* 10 segments, RFC 6928. */
    enum stcp_cc cc;            /* BBR (docs/designs/tcp-bbr.md). NewReno and CUBIC reduce at every loss, so random
                                   loss on a radio link holds them far below the link's rate. */
    uint32_t reset_ring;        /* Owed resets held between output calls: the most TCP segments one batch of input can
                                   carry, so a batch never drops one. The network task sets it from its device's receive
                                   burst; the default of 128 serves the TCP's own host checks. A reset dropped beyond that is sent again when the peer
                                   retransmits the segment (RFC 9293 3.10.7.1). */
};

void stcp_params_default(struct stcp_params *p);

/* What a stack needs from its environment. alloc returns zeroed memory or NULL. event, which may be NULL, reports
 * STCP_EV_* changes of a connection, once per change. pending, which may be NULL, is called when a connection gains
 * something to send, so a caller that schedules output itself need not poll stcp_pending. Return false if the first
 * send cannot allocate the socket. TCP closes the connection and releases any listener slot. ring_alloc and ring_release,
 * which may be NULL, allocate the TX and RX rings, for a caller that shares them with an application; without them
 * the rings come from alloc. */
struct stcp_env {
    void *(*alloc)(void *ctx, size_t bytes);
    void (*release)(void *ctx, void *memory, size_t bytes);
    void (*event)(void *ctx, struct stcp_conn *c, unsigned events);
    bool (*pending)(void *ctx, struct stcp_conn *c);
    void *(*ring_alloc)(void *ctx, size_t bytes);
    void (*ring_release)(void *ctx, void *memory, size_t bytes);
    void *ctx;
    uint8_t secret[16];         /* Key of the initial sequence numbers and timestamp offsets (RFC 6528), from entropy. */
};

#define STCP_EV_READABLE  1u    /* New data, or the peer's FIN, in the RX ring. */
#define STCP_EV_WRITABLE  2u    /* Space freed in the TX ring. */
#define STCP_EV_CONNECTED 4u    /* The handshake completed. */
#define STCP_EV_CLOSED    8u    /* The connection ended; stcp_error says how. */
#define STCP_EV_ACCEPT    16u   /* A listener has a connection to accept (reported for the listener's first conn). */
#define STCP_EV_FREE      32u   /* The connection's memory is about to be freed: drop every reference to it. */

/* A connection's addresses, ring sizes and options. */
struct stcp_open {
    uint32_t local_addr, remote_addr;
    uint16_t local_port, remote_port;
    uint32_t tx_size, rx_size;  /* Ring sizes in bytes (SO_SNDBUF, SO_RCVBUF); memory is the only bound. */
    uint16_t mtu;               /* Of the route: the MSS offered is mtu - 40. */
    bool nodelay;               /* TCP_NODELAY: no Nagle algorithm (RFC 9293 3.7.4, MUST-17). */
    bool keepalive;             /* SO_KEEPALIVE (RFC 9293 3.8.4). */
};

enum stcp_state {
    STCP_CLOSED, STCP_LISTEN, STCP_SYN_SENT, STCP_SYN_RECEIVED, STCP_ESTABLISHED, STCP_FIN_WAIT_1, STCP_FIN_WAIT_2,
    STCP_CLOSE_WAIT, STCP_CLOSING, STCP_LAST_ACK, STCP_TIME_WAIT
};

enum stcp_error { STCP_OK, STCP_ERR_RESET, STCP_ERR_TIMEOUT, STCP_ERR_REFUSED, STCP_ERR_ABORTED, STCP_ERR_MEMORY,
                  STCP_ERR_LINK_LOST };

struct stcp_stack *stcp_stack_create(const struct stcp_env *env, const struct stcp_params *params);
void stcp_stack_destroy(struct stcp_stack *s);
void stcp_stack_params(struct stcp_stack *s, struct stcp_params *out);

/* Opening and closing. */
/* Whether a connection has o's addresses and ports. stcp_connect() returns NULL then, and when memory is short. */
bool stcp_in_use(struct stcp_stack *s, const struct stcp_open *o);
struct stcp_conn *stcp_connect(struct stcp_stack *s, const struct stcp_open *o, uint64_t now_us);
struct stcp_listener *stcp_listen(struct stcp_stack *s, const struct stcp_open *o, unsigned backlog);
struct stcp_conn *stcp_accept(struct stcp_listener *l);
/* Move a completed handshake to the socket layer's accept queue. Its backlog slot stays occupied until
 * the application takes the socket or the socket layer discards it. */
struct stcp_conn *stcp_accept_handoff(struct stcp_listener *l);
void stcp_accept_done(struct stcp_listener *l);
void stcp_listener_close(struct stcp_listener *l);
void stcp_set_cc(struct stcp_conn *c, enum stcp_cc cc);   /* Before any data is sent. */
void stcp_shutdown(struct stcp_conn *c);                   /* Send a FIN after the data in the TX ring. */
void stcp_abort(struct stcp_conn *c);                      /* Send a RST and close at once. */
void stcp_drop(struct stcp_conn *c, enum stcp_error e);    /* Close at once and send nothing: the link is gone. */
void stcp_release(struct stcp_conn *c);                    /* The owner's last use: freed once closed. */
void stcp_set_context(struct stcp_conn *c, void *context);  /* The caller's pointer for this connection. */
void *stcp_context(const struct stcp_conn *c);

/* The rings. send and recv copy; the reserve, commit, peek and consume calls give direct access in at most two parts,
 * split where the ring wraps. */
size_t stcp_send(struct stcp_conn *c, const void *data, size_t n);
size_t stcp_tx_reserve(struct stcp_conn *c, uint8_t **p1, size_t *n1, uint8_t **p2, size_t *n2);
void stcp_tx_commit(struct stcp_conn *c, size_t n);
size_t stcp_recv(struct stcp_conn *c, void *data, size_t n);
size_t stcp_rx_peek(struct stcp_conn *c, const uint8_t **p1, size_t *n1, const uint8_t **p2, size_t *n2);
void stcp_rx_consume(struct stcp_conn *c, size_t n);
bool stcp_rx_eof(const struct stcp_conn *c);                /* The peer's FIN was read past. */
size_t stcp_tx_used(const struct stcp_conn *c);             /* Bytes in the TX ring not yet acknowledged. */
bool stcp_peer_fin(const struct stcp_conn *c);              /* The peer's FIN arrived in order, after the readable data. */
/* The rings: the byte at offset k of the stream sent, or received, is at index k modulo the ring's size. */
void stcp_rings(const struct stcp_conn *c, uint8_t **tx, size_t *tx_size, uint8_t **rx, size_t *rx_size);

/* Input: one TCP segment, src and dst from its IPv4 header. The checksum is verified here. */
void stcp_input(struct stcp_stack *s, uint32_t src, uint32_t dst, const uint8_t *seg, size_t len, uint64_t now_us);

/* Output is pulled. stcp_pending returns a connection with something to send, or NULL; stcp_output writes its next
 * segment at buf (at most room bytes, which must hold a header and 40 bytes of options) and returns its length, or 0
 * when it has nothing to send now, which also takes it off the pending list. The caller adds the IPv4 header with the
 * connection's addresses. stcp_output_reset does the same for resets owed to segments that matched no connection. */
struct stcp_conn *stcp_pending(struct stcp_stack *s);
size_t stcp_output(struct stcp_conn *c, uint8_t *buf, size_t room, uint64_t now_us);
size_t stcp_output_reset(struct stcp_stack *s, uint8_t *buf, size_t room, uint32_t *src, uint32_t *dst);
bool stcp_resets_pending(const struct stcp_stack *s);
void stcp_addresses(const struct stcp_conn *c, uint32_t *local, uint32_t *remote);
void stcp_peer(const struct stcp_conn *c, uint32_t *address, uint16_t *port, uint16_t *local_port);

/* Timers: runs every expired deadline and returns the earliest one left, or UINT64_MAX. The connections are kept in a
 * heap ordered by their earliest deadline, so the call costs time in proportion to the deadlines that expired, plus
 * a logarithm of the number of connections for each. A connection's own earliest deadline is stcp_deadline. A paced
 * connection that stcp_output stopped has a pacing deadline among them: when it expires the connection is pending
 * again, so a caller that sleeps until the time returned here and then pulls output needs nothing else for pacing. */
uint64_t stcp_timers(struct stcp_stack *s, uint64_t now_us);
uint64_t stcp_next_deadline(const struct stcp_stack *s);
uint64_t stcp_deadline(const struct stcp_conn *c);

enum stcp_state stcp_state(const struct stcp_conn *c);
enum stcp_error stcp_error(const struct stcp_conn *c);
size_t stcp_readable(const struct stcp_conn *c);
size_t stcp_writable(const struct stcp_conn *c);

/* Counters and estimates, as Linux's TCP_INFO. */
struct stcp_info {
    enum stcp_state state;
    uint32_t mss;               /* Payload of a full segment we send. */
    uint32_t cwnd, ssthresh;    /* Bytes. */
    uint32_t srtt_us, rttvar_us, rto_us, min_rtt_us;
    uint32_t snd_wnd, rcv_wnd;
    uint32_t in_flight;         /* Bytes sent and not acknowledged, cumulatively or selectively. */
    uint32_t snd_wscale, rcv_wscale;
    bool sack, timestamps;
    bool reordering_seen;       /* RACK has seen data delivered out of order. */
    uint32_t reo_wnd_mult;
    uint64_t segs_out, segs_in, bytes_sent, bytes_acked, bytes_received;
    uint64_t retransmits;       /* Segments sent again, for any reason. */
    uint64_t rto_events, tlp_probes, fast_recoveries, dsacks_received;
    uint64_t undone;            /* Recoveries whose reduction D-SACKs proved spurious and undid. */
    uint64_t ooo_segments;      /* Received beyond a gap. */
    uint64_t bytes_delivered;   /* Acknowledged cumulatively or selectively. */
    uint64_t bytes_lost;        /* Marked lost, whether or not the loss was real. */
    uint64_t delivery_rate;     /* Latest delivery-rate sample, bytes per second. */
    bool app_limited;           /* The sender ran out of data; samples are marked until that point is acknowledged. */
    uint64_t pacing_rate;       /* Bytes per second; 0 when the connection is not paced. */
    uint64_t pacing_waits;      /* Times stcp_output held data back for the pacing deadline. */
    /* BBR's model (docs/designs/tcp-bbr.md); zero for the other algorithms. */
    unsigned bbr_state;         /* enum stcp_bbr_state. */
    uint64_t bbr_bw, bbr_max_bw; /* Bandwidth used for control, and the filtered maximum, bytes per second. */
    uint32_t bbr_min_rtt_us;
    uint32_t bbr_inflight_hi, bbr_inflight_lo; /* Long-term and short-term inflight bounds; UINT32_MAX when unset. */
    uint32_t bbr_extra_acked;   /* Aggregation allowance, bytes. */
    uint64_t bbr_rounds, bbr_probe_rtts;
};
enum stcp_bbr_state {
    STCP_BBR_STARTUP, STCP_BBR_DRAIN, STCP_BBR_PROBE_DOWN, STCP_BBR_PROBE_CRUISE, STCP_BBR_PROBE_REFILL,
    STCP_BBR_PROBE_UP, STCP_BBR_PROBE_RTT
};
void stcp_info(const struct stcp_conn *c, struct stcp_info *out);
/* The connection's current retransmission timeout (RFC 6298), between rto_min_us and rto_max_us. */
uint32_t stcp_rto_us(const struct stcp_conn *c);

/* The Internet checksum (RFC 1071) of the IPv4 pseudo-header and a TCP segment; 0 means valid. */
uint16_t stcp_checksum(uint32_t src, uint32_t dst, const uint8_t *seg, size_t len);

/* The Internet checksum's parts, for other protocols. A sum is the one's complement sum of big-endian 16-bit words,
 * folded to 16 bits. stcp_csum_copy copies n bytes while it adds them; odd says they start at an odd offset of the
 * summed stream. stcp_csum_fold gives the checksum field's value. */
uint32_t stcp_csum_add(uint32_t sum, const uint8_t *p, size_t n);
uint32_t stcp_csum_copy(uint8_t *dst, const uint8_t *src, size_t n, uint32_t sum, bool odd);
uint16_t stcp_csum_fold(uint32_t sum);

#endif
