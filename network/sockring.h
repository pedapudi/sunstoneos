/* The rings a socket shares between an application and the network task (docs/designs/network-stack.md 3.2).
 *
 * A socket has a TX ring, which the application fills and the kernel empties, and an RX ring, which the kernel fills
 * and the application empties. Both live in memory the two sides share, with a page of indices and flags:
 *
 *  1. Each side owns one index of each ring and publishes it in the page. Indices count bytes from the socket's start
 *     and never wrap in practice (64 bits); the byte with index k is at k modulo the ring's size. The kernel keeps its
 *     own indices in private memory and never reads them back from the page.
 *  2. The kernel reads the application's indices once per pass (ss_kernel_read). An index that moves backwards, or
 *     past what the other index allows, puts the socket in error: the application may be buggy or hostile.
 *  3. To sleep, a side sets its flag, executes a full memory barrier, and checks the ring once more. To publish, a
 *     side writes its index, executes a full barrier, and reads the other side's flag. The barriers order each write
 *     before the following read on both sides, so either the sleeper sees the new index or the publisher sees the
 *     flag: a wake is never lost. A side wakes the other, by a kernel call or a notification, only when it finds the
 *     flag set.
 *  4. Copies are made in at most two parts, split where the ring wraps.
 *
 * A stream socket's rings hold bytes. A datagram socket's rings hold records: an 8-byte header (length and port as
 * little-endian 16-bit values, then the IPv4 address as a little-endian 32-bit value) and the payload, with no
 * padding. A record may wrap. */
#ifndef SUNSTONE_SOCKRING_H
#define SUNSTONE_SOCKRING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SS_WAIT_TX 1u           /* The application sleeps until the TX ring has space. */
#define SS_WAIT_RX 2u           /* The application sleeps until the RX ring has data, or the socket ends. */

#define SS_REQ_SHUTDOWN 1u      /* The application has no more to send (shutdown(SHUT_WR); close sends it too). */

#define SS_ST_CONNECTED 1u      /* A stream socket's handshake completed. */
#define SS_ST_EOF 2u            /* The peer's FIN: after the RX ring's last byte, recv returns 0. */
#define SS_ST_ERROR 4u          /* The socket failed; ss_sock_error gives the reason in the status's high bits. */
#define SS_ST_ERROR_SHIFT 8

#define SS_RECORD_HEADER 8u
/* RFC 791 §3.1 and RFC 768. SunstoneOS emits the base IPv4 header. */
#define SS_IPV4_HEADER_BYTES 20u
#define SS_UDP_HEADER_BYTES 8u
#define SS_IPV4_UDP_MAX_BYTES (UINT16_MAX - SS_IPV4_HEADER_BYTES - SS_UDP_HEADER_BYTES)

/* The shared page. The application writes the first cache line and the kernel the second, so neither side's writes
 * take the other's line. */
struct ss_shared {
    _Alignas(64) _Atomic uint64_t tx_prod;  /* Application: bytes written to the TX ring. */
    _Atomic uint64_t rx_cons;               /* Application: bytes read from the RX ring. */
    _Atomic uint32_t app_wait;              /* Application: wait flags and, for UDP, the needed TX record size. */
    _Atomic uint32_t app_request;           /* Application: SS_REQ_*. */
    _Alignas(64) _Atomic uint64_t tx_cons;  /* Kernel: TX ring bytes it has taken (freed, for a stream socket). */
    _Atomic uint64_t rx_prod;               /* Kernel: bytes written to the RX ring. */
    _Atomic uint32_t kernel_sleeping;       /* Kernel: set while it does not read this socket's indices. */
    _Atomic uint32_t status;                /* Kernel: SS_ST_*. */
    _Atomic uint32_t rto_us;                /* Kernel: a stream socket's current retransmission timeout; 0 before it has
                                               a connection. How long an acknowledgement of sent bytes may take. */
    uint32_t tx_size, rx_size;              /* Written by the kernel before the application sees the page. */
    uint32_t peer_address;                  /* TCP endpoints in host byte order, set when the rings are mapped. */
    uint16_t peer_port, local_port;
};

/* The application's side. Its own indices are kept here as well as published, as the kernel keeps its own. */
struct ss_sock {
    struct ss_shared *sh;
    uint8_t *tx, *rx;
    uint32_t tx_size, rx_size;
    uint64_t tx_prod, rx_cons;
    void (*kernel_call)(void *ctx);         /* Wakes the network task for this socket. */
    void *ctx;
};

void ss_sock_attach(struct ss_sock *s, struct ss_shared *sh, uint8_t *tx, uint8_t *rx, void (*kernel_call)(void *),
                    void *ctx);
size_t ss_sock_tx_reserve(struct ss_sock *s, uint8_t **p1, size_t *n1, uint8_t **p2, size_t *n2);
void ss_sock_tx_commit(struct ss_sock *s, size_t n);
size_t ss_sock_rx_peek(struct ss_sock *s, const uint8_t **p1, size_t *n1, const uint8_t **p2, size_t *n2);
void ss_sock_rx_consume(struct ss_sock *s, size_t n);
size_t ss_sock_send(struct ss_sock *s, const void *data, size_t n);
size_t ss_sock_recv(struct ss_sock *s, void *data, size_t n);
/* A datagram: returns n, or 0 if n exceeds the IPv4 limit or the TX ring lacks space. */
size_t ss_sock_sendto(struct ss_sock *s, uint32_t addr, uint16_t port, const void *data, size_t n);
/* The next datagram, truncated to n: its length, or -1 when none waits. */
long ss_sock_recvfrom(struct ss_sock *s, void *data, size_t n, uint32_t *addr, uint16_t *port);
void ss_sock_shutdown(struct ss_sock *s);
uint32_t ss_sock_status(const struct ss_sock *s);
/* Before sleeping: sets the flags of what, then checks again. True when the caller should sleep until woken; false
 * when what it waits for is already there (the flags are then clear). */
bool ss_sock_wait_prepare(struct ss_sock *s, unsigned what);
/* Sets both datagram wait interests and rechecks them after a barrier. tx_bytes includes the record header and is 0
 * when TX is not armed. Returns the ready SS_WAIT_* directions, keeping both interests armed until the next update. */
unsigned ss_sock_wait_datagram(struct ss_sock *s, bool rx, uint16_t tx_bytes);
void ss_sock_wait_done(struct ss_sock *s);

/* The kernel's side. */
struct ss_kernel {
    struct ss_shared *sh;
    uint8_t *tx, *rx;
    uint32_t tx_size, rx_size;
    uint64_t tx_seen;           /* The application's tx_prod as last read and accepted. */
    uint64_t tx_cons;           /* Published. */
    uint64_t rx_prod;           /* Published. */
    uint64_t rx_seen;           /* The application's rx_cons as last read and accepted. */
    uint32_t request_seen;
    uint32_t status;            /* Published. */
    uint32_t rto_us;            /* Published. */
};

void ss_kernel_init(struct ss_kernel *k, struct ss_shared *sh, uint8_t *tx, uint32_t tx_size, uint8_t *rx,
                    uint32_t rx_size);
/* Reads the application's indices and request once. False when an index is impossible. */
bool ss_kernel_read(struct ss_kernel *k);
/* Publishes the kernel's indices and status; true when the application waits and must be woken. */
bool ss_kernel_publish(struct ss_kernel *k);
/* Sets the sleeping flag and checks once more: true when the kernel may stop reading this socket. */
bool ss_kernel_sleep(struct ss_kernel *k);
void ss_kernel_awake(struct ss_kernel *k);
/* Copies between a ring and linear memory, in at most two parts. */
void ss_ring_read(const uint8_t *ring, uint32_t size, uint64_t at, void *out, size_t n);
void ss_ring_write(uint8_t *ring, uint32_t size, uint64_t at, const void *in, size_t n);

#endif
