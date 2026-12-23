/* The shared socket rings (sockring.h). */
#include "sockring.h"

#include <string.h>

/* Publish both interests and the TX threshold together, so a publisher sees one complete wait request. */
enum { WAIT_DATAGRAM = 4u, WAIT_TX_BYTES_SHIFT = 3 };

void ss_ring_read(const uint8_t *ring, uint32_t size, uint64_t at, void *out, size_t n)
{
    if (!n)
        return;
    size_t pos = (size_t)(at % size), first = size - pos < n ? size - pos : n;
    memcpy(out, ring + pos, first);
    memcpy((uint8_t *)out + first, ring, n - first);
}

void ss_ring_write(uint8_t *ring, uint32_t size, uint64_t at, const void *in, size_t n)
{
    if (!n)
        return;
    size_t pos = (size_t)(at % size), first = size - pos < n ? size - pos : n;
    memcpy(ring + pos, in, first);
    memcpy(ring, (const uint8_t *)in + first, n - first);
}

static void two_parts(uint8_t *ring, uint32_t size, uint64_t at, size_t n, uint8_t **p1, size_t *n1, uint8_t **p2,
                      size_t *n2)
{
    if (!size) { /* A listener's: its RX index counts queued connections, with no ring behind it. */
        *p1 = *p2 = ring;
        *n1 = n, *n2 = 0;
        return;
    }
    size_t pos = (size_t)(at % size), first = size - pos < n ? size - pos : n;
    *p1 = ring + pos;
    *n1 = first;
    *p2 = ring;
    *n2 = n - first;
}

/* Application side. */

void ss_sock_attach(struct ss_sock *s, struct ss_shared *sh, uint8_t *tx, uint8_t *rx, void (*kernel_call)(void *),
                    void *ctx)
{
    *s = (struct ss_sock){.sh = sh, .tx = tx, .rx = rx, .tx_size = sh->tx_size, .rx_size = sh->rx_size,
                          .tx_prod = atomic_load_explicit(&sh->tx_prod, memory_order_relaxed),
                          .rx_cons = atomic_load_explicit(&sh->rx_cons, memory_order_relaxed),
                          .kernel_call = kernel_call, .ctx = ctx};
}

/* Rule 3: publish, full barrier, then read the kernel's flag. */
static void app_publish(struct ss_sock *s)
{
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&s->sh->kernel_sleeping, memory_order_relaxed) && s->kernel_call)
        s->kernel_call(s->ctx);
}

size_t ss_sock_tx_reserve(struct ss_sock *s, uint8_t **p1, size_t *n1, uint8_t **p2, size_t *n2)
{
    uint64_t cons = atomic_load_explicit(&s->sh->tx_cons, memory_order_acquire);
    size_t room = s->tx_size - (size_t)(s->tx_prod - cons);
    two_parts(s->tx, s->tx_size, s->tx_prod, room, p1, n1, p2, n2);
    return room;
}

void ss_sock_tx_commit(struct ss_sock *s, size_t n)
{
    if (!n)
        return;
    s->tx_prod += n;
    atomic_store_explicit(&s->sh->tx_prod, s->tx_prod, memory_order_release);
    app_publish(s);
}

size_t ss_sock_rx_peek(struct ss_sock *s, const uint8_t **p1, size_t *n1, const uint8_t **p2, size_t *n2)
{
    uint64_t prod = atomic_load_explicit(&s->sh->rx_prod, memory_order_acquire);
    size_t avail = (size_t)(prod - s->rx_cons);
    two_parts(s->rx, s->rx_size, s->rx_cons, avail, (uint8_t **)p1, n1, (uint8_t **)p2, n2);
    return avail;
}

void ss_sock_rx_consume(struct ss_sock *s, size_t n)
{
    if (!n)
        return;
    s->rx_cons += n;
    atomic_store_explicit(&s->sh->rx_cons, s->rx_cons, memory_order_release);
    app_publish(s);
}

size_t ss_sock_send(struct ss_sock *s, const void *data, size_t n)
{
    uint8_t *p1, *p2;
    size_t n1, n2, room = ss_sock_tx_reserve(s, &p1, &n1, &p2, &n2);
    if (n > room)
        n = room;
    ss_ring_write(s->tx, s->tx_size, s->tx_prod, data, n);
    ss_sock_tx_commit(s, n);
    return n;
}

size_t ss_sock_recv(struct ss_sock *s, void *data, size_t n)
{
    const uint8_t *p1, *p2;
    size_t n1, n2, avail = ss_sock_rx_peek(s, &p1, &n1, &p2, &n2);
    if (n > avail)
        n = avail;
    ss_ring_read(s->rx, s->rx_size, s->rx_cons, data, n);
    ss_sock_rx_consume(s, n);
    return n;
}

size_t ss_sock_sendto(struct ss_sock *s, uint32_t addr, uint16_t port, const void *data, size_t n)
{
    uint8_t *p1, *p2;
    size_t n1, n2;
    if (n > SS_IPV4_UDP_MAX_BYTES || ss_sock_tx_reserve(s, &p1, &n1, &p2, &n2) < SS_RECORD_HEADER + n)
        return 0;
    uint8_t h[SS_RECORD_HEADER] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)port, (uint8_t)(port >> 8),
                                   (uint8_t)addr, (uint8_t)(addr >> 8), (uint8_t)(addr >> 16), (uint8_t)(addr >> 24)};
    ss_ring_write(s->tx, s->tx_size, s->tx_prod, h, sizeof h);
    ss_ring_write(s->tx, s->tx_size, s->tx_prod + sizeof h, data, n);
    ss_sock_tx_commit(s, sizeof h + n);
    return n;
}

long ss_sock_recvfrom(struct ss_sock *s, void *data, size_t n, uint32_t *addr, uint16_t *port)
{
    const uint8_t *p1, *p2;
    size_t n1, n2;
    if (ss_sock_rx_peek(s, &p1, &n1, &p2, &n2) < SS_RECORD_HEADER)
        return -1;
    uint8_t h[SS_RECORD_HEADER];
    ss_ring_read(s->rx, s->rx_size, s->rx_cons, h, sizeof h);
    size_t len = (size_t)(h[0] | h[1] << 8);
    if (addr)
        *addr = (uint32_t)h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
    if (port)
        *port = (uint16_t)(h[2] | h[3] << 8);
    ss_ring_read(s->rx, s->rx_size, s->rx_cons + sizeof h, data, len < n ? len : n);
    ss_sock_rx_consume(s, sizeof h + len);
    return (long)len;
}

void ss_sock_shutdown(struct ss_sock *s)
{
    atomic_fetch_or_explicit(&s->sh->app_request, SS_REQ_SHUTDOWN, memory_order_release);
    app_publish(s);
}

uint32_t ss_sock_status(const struct ss_sock *s) { return atomic_load_explicit(&s->sh->status, memory_order_acquire); }

bool ss_sock_wait_prepare(struct ss_sock *s, unsigned what)
{
    atomic_store_explicit(&s->sh->app_wait, what, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    uint32_t st = atomic_load_explicit(&s->sh->status, memory_order_acquire);
    bool ready = (st & SS_ST_ERROR) != 0;
    if (what & SS_WAIT_TX)
        ready |= s->tx_prod - atomic_load_explicit(&s->sh->tx_cons, memory_order_acquire) < s->tx_size;
    if (what & SS_WAIT_RX)
        ready |= atomic_load_explicit(&s->sh->rx_prod, memory_order_acquire) != s->rx_cons || (st & SS_ST_EOF);
    if (ready)
        atomic_store_explicit(&s->sh->app_wait, 0, memory_order_relaxed);
    return !ready;
}

void ss_sock_wait_done(struct ss_sock *s) { atomic_store_explicit(&s->sh->app_wait, 0, memory_order_relaxed); }

static bool datagram_tx_ready(uint32_t size, uint64_t prod, uint64_t cons, uint32_t bytes)
{
    return bytes <= size && prod - cons <= size - bytes;
}

unsigned ss_sock_wait_datagram(struct ss_sock *s, bool rx, uint16_t tx_bytes)
{
    const unsigned what = (rx ? SS_WAIT_RX : 0) | (tx_bytes ? SS_WAIT_TX : 0);
    if (!what) {
        ss_sock_wait_done(s);
        return 0;
    }
    atomic_store_explicit(&s->sh->app_wait, WAIT_DATAGRAM | what | (uint32_t)tx_bytes << WAIT_TX_BYTES_SHIFT,
                          memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    if (ss_sock_status(s) & SS_ST_ERROR)
        return what;
    unsigned ready = 0;
    if (tx_bytes && datagram_tx_ready(s->tx_size, s->tx_prod,
                                     atomic_load_explicit(&s->sh->tx_cons, memory_order_acquire), tx_bytes))
        ready |= SS_WAIT_TX;
    if (rx && atomic_load_explicit(&s->sh->rx_prod, memory_order_acquire) != s->rx_cons)
        ready |= SS_WAIT_RX;
    return ready;
}

/* Kernel side. */

void ss_kernel_init(struct ss_kernel *k, struct ss_shared *sh, uint8_t *tx, uint32_t tx_size, uint8_t *rx,
                    uint32_t rx_size)
{
    *k = (struct ss_kernel){.sh = sh, .tx = tx, .rx = rx, .tx_size = tx_size, .rx_size = rx_size};
    sh->tx_size = tx_size;
    sh->rx_size = rx_size;
}

bool ss_kernel_read(struct ss_kernel *k)
{
    /* Acquire shutdown first so the TX index includes every write that preceded it. */
    k->request_seen = atomic_load_explicit(&k->sh->app_request, memory_order_acquire);
    uint64_t tx = atomic_load_explicit(&k->sh->tx_prod, memory_order_acquire);
    uint64_t rx = atomic_load_explicit(&k->sh->rx_cons, memory_order_acquire);
    /* Rule 2: the TX producer may run at most a ring ahead of what the kernel has taken, and never backwards; the RX
     * consumer may not pass what the kernel has written, nor go backwards. Unsigned differences test both. */
    if (tx - k->tx_seen > (uint64_t)k->tx_size - (k->tx_seen - k->tx_cons) || rx - k->rx_seen > k->rx_prod - k->rx_seen)
        return false;
    k->tx_seen = tx;
    k->rx_seen = rx;
    return true;
}

bool ss_kernel_publish(struct ss_kernel *k)
{
    atomic_store_explicit(&k->sh->tx_cons, k->tx_cons, memory_order_release);
    atomic_store_explicit(&k->sh->rx_prod, k->rx_prod, memory_order_release);
    atomic_store_explicit(&k->sh->status, k->status, memory_order_release);
    atomic_store_explicit(&k->sh->rto_us, k->rto_us, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    const uint32_t wait = atomic_load_explicit(&k->sh->app_wait, memory_order_relaxed);
    if (!(wait & WAIT_DATAGRAM))
        return wait != 0;
    if (k->status & SS_ST_ERROR)
        return true;
    if ((wait & SS_WAIT_TX) &&
        datagram_tx_ready(k->tx_size, atomic_load_explicit(&k->sh->tx_prod, memory_order_acquire), k->tx_cons,
                          wait >> WAIT_TX_BYTES_SHIFT))
        return true;
    return (wait & SS_WAIT_RX) && k->rx_prod != atomic_load_explicit(&k->sh->rx_cons, memory_order_acquire);
}

bool ss_kernel_sleep(struct ss_kernel *k)
{
    atomic_store_explicit(&k->sh->kernel_sleeping, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&k->sh->tx_prod, memory_order_relaxed) != k->tx_seen ||
        atomic_load_explicit(&k->sh->rx_cons, memory_order_relaxed) != k->rx_seen ||
        atomic_load_explicit(&k->sh->app_request, memory_order_relaxed) != k->request_seen) {
        atomic_store_explicit(&k->sh->kernel_sleeping, 0, memory_order_relaxed);
        return false;
    }
    return true;
}

void ss_kernel_awake(struct ss_kernel *k) { atomic_store_explicit(&k->sh->kernel_sleeping, 0, memory_order_relaxed); }
