/* Tests of the network task's parts (docs/network-task.md): receive reordering, the shared-ring protocol (including a
 * threaded test for lost wakes, run under ThreadSanitizer), and the task itself with a scripted device: ARP and the
 * flows that wait for it, UDP in both directions with checksums and fragments, the order of output, DHCP's one-shot
 * deadlines, and an application that publishes an impossible index. */
#define _GNU_SOURCE
#include "../network/net_internal.h"
#include "../network/reorder.h"
#include "lwip/dns.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip.h"
#include "lwip/udp.h"

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                                                     \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

static void *xalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void xfree(void *ctx, void *p, size_t n) { (void)ctx, (void)n; free(p); }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16), wr16(p + 2, v); }

/* Reordering. */

static uint16_t got[256];
static unsigned got_n;
static void collect(void *ctx, const uint8_t *f, size_t len)
{
    (void)ctx;
    CHECK(len == 2);
    got[got_n++] = (uint16_t)(f[0] | f[1] << 8);
}
static void rx(struct reorder *r, unsigned tid, uint16_t seq, uint64_t now)
{
    uint8_t f[2] = {(uint8_t)seq, (uint8_t)(seq >> 8)};
    reorder_rx(r, tid, seq, f, 2, now);
}
static bool got_is(const uint16_t *want, unsigned n)
{
    if (got_n != n)
        return false;
    for (unsigned i = 0; i < n; i++)
        if (got[i] != want[i])
            return false;
    return true;
}

static void test_reorder(void)
{
    struct reorder r;
    reorder_init(&r, 50000, 64, collect, NULL, xalloc, xfree);
    /* In order, across the 12-bit wrap. */
    rx(&r, 0, 4094, 0), rx(&r, 0, 4095, 0), rx(&r, 0, 0, 0);
    CHECK(got_is((uint16_t[]){4094, 4095, 0}, 3));
    CHECK(r.tid[0].store == NULL); /* No gap yet, so no store. */
    /* A gap is held until it fills; a duplicate of a held frame is dropped. */
    got_n = 0;
    rx(&r, 0, 2, 10), rx(&r, 0, 3, 11), rx(&r, 0, 3, 12);
    CHECK(got_n == 0 && r.duplicates == 1);
    CHECK(reorder_deadline(&r) == 10 + 50000);
    rx(&r, 0, 1, 20);
    CHECK(got_is((uint16_t[]){1, 2, 3}, 3));
    CHECK(reorder_deadline(&r) == UINT64_MAX);
    CHECK(r.fill_wait_max_us == 10); /* The gap opened at 10 and filled at 20. */
    CHECK(r.filled_gaps == 1 && r.fill_wait_us == 10);
    /* A copy of a delivered frame, as the access point resends after a lost block acknowledgement, is dropped, across
     * the 12-bit wrap too. */
    got_n = 0;
    rx(&r, 0, 1, 30), rx(&r, 0, 0, 31), rx(&r, 0, 4095, 32);
    CHECK(got_n == 0 && r.delivered_duplicates == 3 && r.late_frames == 0);
    /* The hold runs out: the window skips to the first held frame and releases what follows it. */
    got_n = 0;
    rx(&r, 0, 6, 100), rx(&r, 0, 7, 100), rx(&r, 0, 9, 100);
    reorder_timers(&r, 100 + 49999);
    CHECK(got_n == 0);
    reorder_timers(&r, 100 + 50000);
    CHECK(got_is((uint16_t[]){6, 7}, 2) && r.skipped_gaps == 2 && r.expired_holds == 1); /* Numbers 4 and 5. */
    CHECK(reorder_deadline(&r) == 100 + 50000 + 50000); /* The gap before 9 waits from the skip, as the vendor's. */
    /* A skipped number that arrives late, a resend after its gap was given up, is delivered once; a second copy, like
     * a copy of a frame the hold released, is a duplicate. */
    got_n = 0;
    rx(&r, 0, 4, 150), rx(&r, 0, 4, 151), rx(&r, 0, 7, 152);
    CHECK(got_is((uint16_t[]){4}, 1) && r.late_frames == 1 && r.delivered_duplicates == 5);
    /* A frame beyond the window moves it so that the frame is its last number, releasing the held frames below. */
    got_n = 0;
    rx(&r, 0, (uint16_t)(9 + 70), 200);
    CHECK(got_is((uint16_t[]){9}, 1) && r.tid[0].start == (uint16_t)(9 + 70 - 63));
    rx(&r, 0, (uint16_t)(9 + 70 - 63), 210); /* The new start is delivered; 79 waits for the numbers between. */
    CHECK(got_n == 2 && got[1] == 9 + 70 - 63 && r.tid[0].held == 1);
    /* The numbers the window jumped over were never received: one arriving late is delivered; 9 was delivered. */
    got_n = 0;
    rx(&r, 0, 12, 220), rx(&r, 0, 9, 221);
    CHECK(got_is((uint16_t[]){12}, 1) && r.late_frames == 2 && r.delivered_duplicates == 6);
    /* Other TIDs are independent, and a frame with no TID passes straight through. */
    got_n = 0;
    rx(&r, 5, 100, 0), rx(&r, 5, 102, 0), rx(&r, REORDER_NO_TID, 7, 0);
    CHECK(got_is((uint16_t[]){100, 7}, 2));
    /* An unmarked frame ends TID 5's agreement: its held frame is delivered, and the window starts again at the next
     * marked frame, whatever its number. A TID with no window has nothing to flush. */
    got_n = 0;
    reorder_flush(&r, 5);
    reorder_flush(&r, 6);
    CHECK(got_is((uint16_t[]){102}, 1) && r.flushes == 1 && r.tid[5].held == 0);
    rx(&r, 5, 900, 300);
    CHECK(got_is((uint16_t[]){102, 900}, 2) && reorder_deadline(&r) == 210 + 50000);
    reorder_fini(&r);
}

/* An MPDU with subframes `parts` (each a 2-byte frame holding its value). */
static void mpdu(struct reorder *r, unsigned tid, uint16_t seq, const uint16_t *parts, unsigned count, uint64_t now)
{
    reorder_begin(r, tid, seq, now);
    for (unsigned i = 0; i < count; i++) {
        uint8_t f[2] = {(uint8_t)parts[i], (uint8_t)(parts[i] >> 8)};
        reorder_add(r, f, 2);
    }
    reorder_end(r, now);
}

/* An A-MSDU is one MPDU: its subframes are held, released and dropped together under its one sequence number. */
static void test_reorder_amsdu(void)
{
    struct reorder r;
    reorder_init(&r, 50000, 64, collect, NULL, xalloc, xfree);
    got_n = 0;
    mpdu(&r, 0, 10, (uint16_t[]){100, 101}, 2, 0); /* In order: delivered as the subframes are added. */
    CHECK(got_is((uint16_t[]){100, 101}, 2));
    /* MPDU 12 arrives before 11: both its subframes wait, then follow 11's. */
    got_n = 0;
    mpdu(&r, 0, 12, (uint16_t[]){120, 121, 122}, 3, 5);
    CHECK(got_n == 0 && r.tid[0].held == 1 && r.held_frames == 1);
    mpdu(&r, 0, 12, (uint16_t[]){120, 121, 122}, 3, 6); /* A copy of the held A-MSDU: all of it dropped. */
    CHECK(got_n == 0 && r.duplicates == 1);
    mpdu(&r, 0, 11, (uint16_t[]){110, 111}, 2, 9);
    CHECK(got_is((uint16_t[]){110, 111, 120, 121, 122}, 5) && r.tid[0].held == 0);
    CHECK(r.filled_gaps == 1 && r.fill_wait_us == 4);
    /* A copy of a delivered A-MSDU, resent after a lost block acknowledgement: all of it dropped. */
    got_n = 0;
    mpdu(&r, 0, 11, (uint16_t[]){110, 111}, 2, 20), mpdu(&r, 0, 12, (uint16_t[]){120, 121, 122}, 3, 21);
    CHECK(got_n == 0 && r.delivered_duplicates == 2);
    /* An MPDU larger than a slot (64 bytes, 16 subframes of 4) goes at once, its number left a gap. */
    got_n = 0;
    uint16_t big[17];
    for (unsigned i = 0; i < 17; i++)
        big[i] = (uint16_t)(150 + i);
    mpdu(&r, 0, 15, big, 17, 30);
    CHECK(got_n == 17 && got[0] == 150 && got[16] == 166 && r.overflows == 1 && r.tid[0].held == 0);
    /* A begin with an MPDU still open ends it: 13 held at the first begin is complete when 14 begins. */
    got_n = 0;
    reorder_begin(&r, 0, 14, 40);
    reorder_add(&r, (uint8_t[]){140, 0}, 2);
    reorder_begin(&r, 0, 13, 41);
    reorder_add(&r, (uint8_t[]){130, 0}, 2);
    reorder_end(&r, 41);
    CHECK(got_is((uint16_t[]){130, 140}, 2));
    reorder_fini(&r);
}

/* The shared-ring protocol. */

static void test_ring_indices(void)
{
    static struct ss_shared sh;
    static uint8_t tx[64], rx[64];
    struct ss_kernel k;
    ss_kernel_init(&k, &sh, tx, 64, rx, 64);
    atomic_store(&sh.tx_prod, 64);
    CHECK(ss_kernel_read(&k) && k.tx_seen == 64); /* A full ring is allowed. */
    atomic_store(&sh.tx_prod, 65);
    CHECK(!ss_kernel_read(&k)); /* Past what the kernel has taken. */
    atomic_store(&sh.tx_prod, 63);
    CHECK(!ss_kernel_read(&k)); /* Backwards. */
    atomic_store(&sh.tx_prod, 64);
    k.tx_cons = 10, k.rx_prod = 5;
    atomic_store(&sh.tx_prod, 74);
    atomic_store(&sh.rx_cons, 6);
    CHECK(!ss_kernel_read(&k)); /* Reads past what the kernel wrote. */
    atomic_store(&sh.rx_cons, 5);
    CHECK(ss_kernel_read(&k) && k.tx_seen == 74 && k.rx_seen == 5);
    /* Records wrap. */
    struct ss_sock a;
    static struct ss_shared sh2;
    struct ss_kernel k2;
    ss_kernel_init(&k2, &sh2, tx, 64, rx, 64);
    ss_sock_attach(&a, &sh2, tx, rx, NULL, NULL);
    uint8_t m[40] = {1, 2, 3}, out[40];
    CHECK(ss_sock_sendto(&a, 0x01020304, 99, m, 40) == 40);
    CHECK(ss_sock_sendto(&a, 0x01020304, 99, m, 40) == 0); /* 96 bytes do not fit in 64. */
    k2.rx_prod = 0;
    ss_ring_write(rx, 64, 60, (uint8_t[]){5, 0, 7, 0, 4, 3, 2, 1}, 8);
    ss_ring_write(rx, 64, 68, "hello", 5);
    k2.rx_prod = 73;
    a.rx_cons = 60;
    ss_kernel_publish(&k2);
    uint32_t addr;
    uint16_t port;
    CHECK(ss_sock_recvfrom(&a, out, sizeof out, &addr, &port) == 5 && !memcmp(out, "hello", 5) &&
          addr == 0x01020304 && port == 7);
}

/* Two threads run the protocol of sockring.h rule 3: an application sends a pattern through the TX ring and reads it
 * back from the RX ring; the kernel copies one to the other. Each side sleeps on a semaphore when it has nothing to
 * do, and is posted only when the other finds its flag set. A lost wake leaves both asleep: the wait times out. */
#define STRESS_BYTES (8u << 20)
static struct ss_shared stress_sh;
static uint8_t stress_tx[4096], stress_rx[1024];
static sem_t kernel_sem, app_sem;
static atomic_bool stress_lost;

static bool sleep_on(sem_t *s)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += 10;
    while (sem_timedwait(s, &t))
        if (errno == ETIMEDOUT) {
            atomic_store(&stress_lost, true);
            return false;
        }
    return true;
}

static void post_kernel(void *ctx) { (void)ctx; sem_post(&kernel_sem); }

static struct ss_kernel k;

static void *stress_kernel(void *arg)
{
    (void)arg;
    while (k.rx_prod < STRESS_BYTES && !atomic_load(&stress_lost)) {
        if (!ss_kernel_read(&k)) {
            atomic_store(&stress_lost, true);
            break;
        }
        uint64_t n = k.tx_seen - k.tx_cons, room = sizeof stress_rx - (k.rx_prod - k.rx_seen);
        if (n > room)
            n = room;
        uint8_t buf[4096];
        ss_ring_read(stress_tx, sizeof stress_tx, k.tx_cons, buf, n);
        ss_ring_write(stress_rx, sizeof stress_rx, k.rx_prod, buf, n);
        k.tx_cons += n, k.rx_prod += n;
        if (ss_kernel_publish(&k))
            sem_post(&app_sem);
        if (!n && ss_kernel_sleep(&k)) {
            if (!sleep_on(&kernel_sem))
                break;
            ss_kernel_awake(&k);
        }
    }
    return NULL;
}

static void test_ring_threads(void)
{
    sem_init(&kernel_sem, 0, 0);
    sem_init(&app_sem, 0, 0);
    /* The kernel writes the sizes before the application sees the page (sockring.h). */
    ss_kernel_init(&k, &stress_sh, stress_tx, sizeof stress_tx, stress_rx, sizeof stress_rx);
    struct ss_sock a;
    ss_sock_attach(&a, &stress_sh, stress_tx, stress_rx, post_kernel, NULL);
    pthread_t t;
    pthread_create(&t, NULL, stress_kernel, NULL);
    uint64_t sent = 0, read = 0;
    unsigned seed = 1;
    while (read < STRESS_BYTES && !atomic_load(&stress_lost)) {
        uint8_t buf[700];
        size_t want = (size_t)(rand_r(&seed) % sizeof buf) + 1;
        if (want > STRESS_BYTES - sent)
            want = (size_t)(STRESS_BYTES - sent);
        for (size_t i = 0; i < want; i++)
            buf[i] = (uint8_t)((sent + i) * 7);
        size_t s = want ? ss_sock_send(&a, buf, want) : 0;
        sent += s;
        size_t r = ss_sock_recv(&a, buf, (size_t)(rand_r(&seed) % sizeof buf) + 1);
        for (size_t i = 0; i < r; i++)
            if (buf[i] != (uint8_t)((read + i) * 7)) {
                printf("FAIL ring byte %llu\n", (unsigned long long)(read + i));
                failures++;
                atomic_store(&stress_lost, true);
            }
        read += r;
        if (!s && !r) {
            if (ss_sock_wait_prepare(&a, (sent < STRESS_BYTES ? SS_WAIT_TX : 0) | SS_WAIT_RX) && !sleep_on(&app_sem))
                break;
            ss_sock_wait_done(&a);
        }
    }
    sem_post(&kernel_sem);
    pthread_join(t, NULL);
    CHECK(!atomic_load(&stress_lost));
    CHECK(read == STRESS_BYTES);
    sem_destroy(&kernel_sem);
    sem_destroy(&app_sem);
}

/* The task, with a scripted device. */

static const uint8_t mac[6] = {2, 0, 0, 0, 0, 2}, gw_mac[6] = {2, 0, 0, 0, 0, 1};
#define ADDR 0xc000020au
#define GW 0xc0000201u
static struct net *net;
static uint8_t frames[64][1536];
static size_t frame_len[64];
static unsigned frame_prio[64], nframes, room = 64, wakes;
static uint8_t staging[1536];

static unsigned d_room(void *c) { (void)c; return room - nframes; }
static uint8_t *d_reserve(void *c, size_t b) { (void)c, (void)b; return staging; }
static void d_commit(void *c, size_t b, unsigned prio)
{
    (void)c;
    memcpy(frames[nframes], staging, b);
    frame_len[nframes] = b;
    frame_prio[nframes++] = prio;
}
static void d_flush(void *c) { (void)c; }
static const struct net_dev_ops ops = {d_room, d_reserve, d_commit, d_flush};
static void wake_app(void *ctx, struct net_sock *s) { (void)ctx, (void)s; wakes++; }

static void ip_frame(uint8_t *f, size_t *len, uint32_t src, uint32_t dst, uint8_t proto, uint16_t frag,
                     const uint8_t *payload, size_t n)
{
    memcpy(f, mac, 6), memcpy(f + 6, gw_mac, 6), wr16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45, wr16(ip + 2, (uint32_t)(20 + n)), wr16(ip + 4, 77), wr16(ip + 6, frag), ip[8] = 64, ip[9] = proto;
    wr32(ip + 12, src), wr32(ip + 16, dst);
    wr16(ip + 10, stcp_csum_fold(stcp_csum_add(0, ip, 20)));
    memcpy(ip + 20, payload, n);
    *len = 34 + n;
}

static size_t udp_dgram(uint8_t *u, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, const void *d,
                        size_t n)
{
    wr16(u, sport), wr16(u + 2, dport), wr16(u + 4, (uint32_t)(8 + n)), wr16(u + 6, 0);
    memcpy(u + 8, d, n);
    uint32_t sum = (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + 17 + (uint32_t)(8 + n);
    uint16_t c = stcp_csum_fold(stcp_csum_add(sum, u, 8 + n));
    wr16(u + 6, c ? c : 0xffff);
    return 8 + n;
}

static void arp_reply_from(uint32_t peer, uint64_t now)
{
    uint8_t f[42];
    memcpy(f, mac, 6), memcpy(f + 6, gw_mac, 6), wr16(f + 12, 0x0806);
    uint8_t *a = f + 14;
    wr16(a, 1), wr16(a + 2, 0x0800), a[4] = 6, a[5] = 4, wr16(a + 6, 2);
    memcpy(a + 8, gw_mac, 6), wr32(a + 14, peer), memcpy(a + 18, mac, 6), wr32(a + 24, ADDR);
    net_rx(net, f, sizeof f, now);
    net_rx_end(net, now);
}

static void arp_reply(uint64_t now) { arp_reply_from(GW, now); }

static void notify(void *s) { net_notify(net, s); }

static void attach(struct ss_sock *a, struct net_sock *s)
{
    uint8_t *tx, *rx;
    struct ss_shared *sh = net_sock_shared(s, &tx, &rx);
    ss_sock_attach(a, sh, tx, rx, notify, s);
}

static void query_done(void *ctx, uint32_t addr) { *(uint32_t *)ctx = addr; }

static void test_owner_echo(void)
{
    uint32_t received = 0, canceled = 0;
    net_echo(net, GW, query_done, &received, 2000);
    net_echo(net, GW, query_done, &canceled, 2000);
    net_pass(net, 2000);
    CHECK(nframes == 2);
    net_query_cancel(net, &canceled);
    for (int i = 1; i >= 0; --i) {
        uint8_t reply[1536], payload[16];
        size_t len;
        CHECK(frames[i][23] == 1 && frames[i][34] == 8 && frame_len[i] == 34 + sizeof payload);
        memcpy(payload, frames[i] + 34, sizeof payload);
        CHECK(stcp_csum_fold(stcp_csum_add(0, payload, sizeof payload)) == 0);
        payload[0] = 0;
        wr16(payload + 2, 0);
        wr16(payload + 2, stcp_csum_fold(stcp_csum_add(0, payload, sizeof payload)));
        ip_frame(reply, &len, GW, ADDR, 1, 0, payload, sizeof payload);
        net_rx(net, reply, len, 2001);
        CHECK(!canceled && received == (i ? 0 : GW));
    }
    nframes = 0;
}

static void test_task(void)
{
    struct net_env env = {.alloc = xalloc, .release = xfree, .wake_app = wake_app, .secret = {7}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 57344};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);

    /* DHCP's one-shot deadlines: the first request goes at once, the next when its timeout runs out, and nothing
     * wakes the task in between. */
    net_dhcp_start(net, 0);
    uint64_t next = net_pass(net, 0);
    CHECK(nframes == 1 && frame_len[0] > 280 && rd16(frames[0] + 34) == 68 && rd16(frames[0] + 36) == 67);
    CHECK(next > 0 && next != UINT64_MAX && next % 125000 == 0);
    nframes = 0;
    net_pass(net, next - 1);
    CHECK(nframes == 0);
    net_pass(net, next);
    CHECK(nframes == 1); /* The DISCOVER again. */
    nframes = 0;

    net_set_address(net, ADDR, 0xffffff00u, GW);
    CHECK(net_address(net) == ADDR);

    /* UDP out: the first datagram waits for ARP; the request goes out and the datagram follows the reply. */
    struct net_sock_opts o = {.tx_size = 4096, .rx_size = 4096};
    struct net_sock *u = net_udp_open(net, 5000, &o);
    CHECK(u && net_sock_port(u) == 5000);
    CHECK(net_udp_open(net, 5000, &o) == NULL); /* The port is taken, in lwIP's table too. */
    struct ss_sock a;
    attach(&a, u);
    CHECK(ss_sock_sendto(&a, 0xc6336401u, 53, "query", 5) == 5); /* Off the subnet: through the gateway. */
    net_pass(net, 1000);
    /* Setting the address announced it (a gratuitous ARP); then the request for the gateway. */
    CHECK(nframes == 2 && rd32(frames[0] + 38) == ADDR && rd16(frames[1] + 12) == 0x0806 && rd32(frames[1] + 38) == GW);
    nframes = 0;
    arp_reply(2000);
    net_pass(net, 2000);
    CHECK(nframes == 1 && !memcmp(frames[0], gw_mac, 6) && frames[0][23] == 17);
    CHECK(rd32(frames[0] + 30) == 0xc6336401u && rd16(frames[0] + 34) == 5000 && rd16(frames[0] + 36) == 53);
    CHECK(stcp_csum_fold(stcp_csum_add((ADDR >> 16) + (ADDR & 0xffff) + 0xc633 + 0x6401 + 17 + 13, frames[0] + 34,
                                       13)) == 0);
    CHECK(atomic_load(&a.sh->tx_cons) == 13);
    nframes = 0;

    /* A multicast group has its own link address: no address request, and not through the gateway. */
    static const uint8_t group[6] = {0x01, 0x00, 0x5e, 0x7f, 0x01, 0x02};
    CHECK(ss_sock_sendto(&a, 0xefff0102u, 5353, "query", 5) == 5);
    net_pass(net, 2000);
    CHECK(nframes == 1 && !memcmp(frames[0], group, 6) && rd32(frames[0] + 30) == 0xefff0102u);
    nframes = 0;

    test_owner_echo();

    /* UDP in: a good datagram becomes a record; a bad checksum is dropped; no checksum is accepted. */
    uint8_t u8[1600], f[1600];
    size_t n, len;
    n = udp_dgram(u8, GW, ADDR, 53, 5000, "answer", 6);
    ip_frame(f, &len, GW, ADDR, 17, 0, u8, n);
    net_rx(net, f, len, 3000);
    u8[9] ^= 1;
    ip_frame(f, &len, GW, ADDR, 17, 0, u8, n);
    net_rx(net, f, len, 3000);
    n = udp_dgram(u8, GW, ADDR, 54, 5000, "nosum", 5);
    wr16(u8 + 6, 0);
    ip_frame(f, &len, GW, ADDR, 17, 0, u8, n);
    net_rx(net, f, len, 3000);
    net_rx_end(net, 3000);
    net_pass(net, 3000);
    uint8_t m[2000];
    uint32_t from;
    uint16_t port;
    CHECK(ss_sock_recvfrom(&a, m, sizeof m, &from, &port) == 6 && !memcmp(m, "answer", 6) && from == GW && port == 53);
    CHECK(ss_sock_recvfrom(&a, m, sizeof m, &from, &port) == 5 && !memcmp(m, "nosum", 5) && port == 54);
    CHECK(ss_sock_recvfrom(&a, m, sizeof m, &from, &port) == -1);

    /* A fragmented datagram: lwIP reassembles it and hands it to the socket. */
    uint8_t big[1800];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 13);
    n = udp_dgram(u8, GW, ADDR, 55, 5000, big, 1400);
    uint8_t whole[1500];
    memcpy(whole, u8, n);
    ip_frame(f, &len, GW, ADDR, 17, 0x2000, whole, 1000);       /* More fragments, offset 0. */
    net_rx(net, f, len, 4000);
    ip_frame(f, &len, GW, ADDR, 17, 1000 / 8, whole + 1000, n - 1000);
    net_rx(net, f, len, 4000);
    net_rx_end(net, 4000);
    net_pass(net, 4000);
    CHECK(ss_sock_recvfrom(&a, m, sizeof m, &from, &port) == 1400 && !memcmp(m, big, 1400) && port == 55);

    /* Output order: a higher priority first; within a priority, a flow that was idle before one that is busy. */
    struct net_sock_opts hi = {.tx_size = 1 << 16, .rx_size = 4096, .priority = 6};
    struct net_sock_opts lo = {.tx_size = 1 << 16, .rx_size = 4096};
    struct net_sock *bulk = net_udp_open(net, 6000, &lo), *ctl = net_udp_open(net, 6001, &lo),
                    *urgent = net_udp_open(net, 6002, &hi);
    struct ss_sock b, c, h;
    attach(&b, bulk), attach(&c, ctl), attach(&h, urgent);
    room = 2;
    for (int i = 0; i < 20; i++)
        ss_sock_sendto(&b, GW, 9, big, 1400);
    net_pass(net, 5000);
    CHECK(nframes == 2);
    nframes = 0;
    ss_sock_sendto(&c, GW, 9, "ctl", 3);
    ss_sock_sendto(&h, GW, 9, "hi", 2);
    net_pass(net, 6000);
    CHECK(nframes == 2 && rd16(frames[0] + 34) == 6002 && frame_prio[0] == 6 && rd16(frames[1] + 34) == 6001);
    nframes = 0;
    room = 64;
    net_pass(net, 7000);
    CHECK(nframes == 18);
    nframes = 0;

    /* An impossible index puts the socket in error and nothing more is taken from it. */
    atomic_store(&b.sh->tx_prod, atomic_load(&b.sh->tx_prod) + (1u << 17));
    net_notify(net, bulk);
    net_pass(net, 8000);
    CHECK((ss_sock_status(&b) & SS_ST_ERROR) && nframes == 0);

    /* A TCP connect that waits for no ARP (the gateway is known) sends its SYN in the next pass. */
    struct net_sock_opts t = {0};
    struct net_sock *tc = net_tcp_connect(net, GW, 80, &t, 9000);
    CHECK(tc != NULL);
    next = net_pass(net, 9000);
    CHECK(nframes == 1 && frames[0][23] == 6 && (frames[0][47] & 0x02) && next == 9000 + 1000000);
    nframes = 0;

    /* The control ring holds the replies to one receive transfer: with the device taking nothing, a transfer full of
     * echo requests is answered in full later, and a second transfer before then loses replies, which are counted. */
    struct net_stats st0, st1;
    net_stats(net, &st0);
    uint8_t echo[1480] = {8};
    size_t per = dev.rx_burst / (1514 + 32), elen;
    room = 0;
    for (int burst = 0; burst < 2; burst++) {
        for (size_t i = 0; i < per; i++) {
            wr16(echo + 2, 0), wr16(echo + 6, (uint32_t)i);
            wr16(echo + 2, stcp_csum_fold(stcp_csum_add(0, echo, sizeof echo)));
            ip_frame(f, &elen, GW, ADDR, 1, 0, echo, sizeof echo);
            net_rx(net, f, elen, 11000);
        }
        net_rx_end(net, 11000);
        net_pass(net, 11000);
        net_stats(net, &st1);
        CHECK(burst ? st1.control_dropped > st0.control_dropped : st1.control_dropped == st0.control_dropped);
    }
    room = 64;
    net_pass(net, 12000);
    /* The first transfer's replies, and those of the second that fit in the room left. */
    CHECK(nframes >= per && nframes < 2 * per && frame_len[0] == 1514 && frames[0][34] == 0);
    nframes = 0;
    net_sock_close(tc);
    net_sock_close(u), net_sock_close(bulk), net_sock_close(ctl), net_sock_close(urgent);
    net_pass(net, 10000);
    net_destroy(net);
}

static void test_lwip_fragment_release(void)
{
    struct net_env env = {.alloc = xalloc, .release = xfree, .secret = {7}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 57344};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    net_pass(net, 0);
    nframes = 0;

    ip4_addr_t src, dest;
    ip4_addr_set_u32(&src, lwip_htonl(ADDR));
    ip4_addr_set_u32(&dest, lwip_htonl(GW));
    uint8_t payload[2000] = {0};
    for (unsigned resolved = 0; resolved < 2; ++resolved) {
        struct pbuf *packet = pbuf_alloc(PBUF_IP, sizeof payload, PBUF_RAM);
        CHECK(packet != NULL);
        if (!packet)
            break;
        CHECK(pbuf_take(packet, payload, sizeof payload) == ERR_OK);
        CHECK(ip4_output_if(packet, &src, &dest, 64, 0, IP_PROTO_UDP, netif_default) == ERR_OK);
        CHECK(packet->ref == 1);
        CHECK(pbuf_free(packet) == 1);
        net_pass(net, resolved ? 3000 : 1000);
        if (resolved) {
            CHECK(nframes == 2 && rd16(frames[0] + 12) == 0x0800 && rd16(frames[1] + 12) == 0x0800);
            CHECK(rd16(frames[0] + 20) == 0x2000 && rd16(frames[1] + 20) != 0);
        } else {
            CHECK(nframes == 1 && rd16(frames[0] + 12) == 0x0806);
            nframes = 0;
            arp_reply(2000);
            net_pass(net, 2000);
            /* With ARP_QUEUEING 1 both fragments stay queued until ARP resolves and then flush in order. */
            CHECK(nframes == 2 && rd16(frames[0] + 12) == 0x0800 && rd16(frames[1] + 12) == 0x0800);
            CHECK(rd16(frames[0] + 20) == 0x2000 && rd16(frames[1] + 20) != 0);
        }
        nframes = 0;
    }
    net_destroy(net);
}

static void test_udp_fragments(void)
{
    static uint8_t payload[SS_IPV4_UDP_MAX_BYTES], dgram[SS_IPV4_UDP_MAX_BYTES + 8];
    struct net_env env = {.alloc = xalloc, .release = xfree, .secret = {7}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 57344};
    memcpy(dev.mac, mac, 6);
    dev.mtu = 67;
    CHECK(net_create(&env, &dev, NULL) == NULL);
    dev.mtu = 1500;
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    net_pass(net, 0); /* Gratuitous ARP. */
    nframes = 0;
    arp_reply(1000);

    /* One byte moves the following payload across an odd ring boundary. */
    struct net_sock_opts o = {.tx_size = sizeof payload + SS_RECORD_HEADER + 1, .rx_size = sizeof dgram};
    struct net_sock *u = net_udp_open(net, 5000, &o);
    struct ss_sock a;
    attach(&a, u);
    CHECK(ss_sock_sendto(&a, GW, 5001, "x", 1) == 1);
    net_pass(net, 1000);
    CHECK(nframes == 1 && atomic_load(&a.sh->tx_cons) == SS_RECORD_HEADER + 1);
    nframes = 0;

    for (size_t i = 0; i < sizeof payload; i++)
        payload[i] = (uint8_t)(i * 13);
    CHECK(ss_sock_sendto(&a, GW, 5001, payload, sizeof payload + 1) == 0);
    CHECK(ss_sock_sendto(&a, GW, 5001, payload, sizeof payload) == sizeof payload);
    room = 1;
    net_pass(net, 1001);
    CHECK(nframes == 1 && atomic_load(&a.sh->tx_cons) == SS_RECORD_HEADER + 1);
    room = 64;
    net_pass(net, 1002);
    CHECK(nframes == (sizeof dgram + 1479) / 1480);
    CHECK(atomic_load(&a.sh->tx_cons) == sizeof payload + 2 * SS_RECORD_HEADER + 1);

    size_t offset = 0;
    uint16_t id = rd16(frames[0] + 18);
    for (unsigned i = 0; i < nframes; ++i) {
        const uint8_t *ip = frames[i] + 14;
        size_t bytes = rd16(ip + 2) - 20;
        uint16_t flags = rd16(ip + 6);
        CHECK(rd16(ip + 4) == id && (flags & 0x1fff) * 8 == offset && bytes <= 1480 &&
              offset + bytes <= sizeof dgram && frame_len[i] == 34 + bytes);
        CHECK((i + 1 < nframes) ? (flags & 0x2000) && bytes % 8 == 0 : !(flags & 0x2000));
        CHECK(stcp_csum_fold(stcp_csum_add(0, ip, 20)) == 0);
        if (offset + bytes <= sizeof dgram)
            memcpy(dgram + offset, ip + 20, bytes);
        offset += bytes;
    }
    CHECK(offset == sizeof dgram);
    CHECK(rd16(dgram) == 5000 && rd16(dgram + 2) == 5001 && rd16(dgram + 4) == sizeof dgram);
    CHECK(memcmp(payload, dgram + 8, sizeof payload) == 0);
    uint32_t pseudo = (ADDR >> 16) + (ADDR & 0xffff) + (GW >> 16) + (GW & 0xffff) + 17 + sizeof dgram;
    CHECK(stcp_csum_fold(stcp_csum_add(pseudo, dgram, sizeof dgram)) == 0);

    /* A new gateway takes over while the device is full. Resolve it before sending the tail. */
    nframes = 0;
    room = 1;
    CHECK(ss_sock_sendto(&a, 0xc6336401u, 5001, payload, 1500) == 1500);
    net_pass(net, 1002);
    CHECK(nframes == 1 && rd16(frames[0] + 20) == 0x2000);
    id = rd16(frames[0] + 18);
    net_set_address(net, ADDR, 0xffffff00u, GW + 1);
    nframes = 0;
    room = 64;
    net_pass(net, 1002);
    CHECK(nframes == 1 && rd16(frames[0] + 12) == 0x0806 && rd32(frames[0] + 38) == GW + 1);
    arp_reply_from(GW + 1, 1002);
    net_pass(net, 1002);
    CHECK(nframes == 2 && rd16(frames[1] + 18) == id && rd16(frames[1] + 20) == 1480 / 8);

    /* The device stalls after one fragment. The address returns before output resumes. */
    nframes = 0;
    room = 1;
    CHECK(ss_sock_sendto(&a, GW, 5001, payload, 1500) == 1500);
    net_pass(net, 1003);
    CHECK(nframes == 1 && rd16(frames[0] + 20) == 0x2000);
    net_set_address(net, 0, 0, 0);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    CHECK(ss_sock_sendto(&a, 0xffffffffu, 5001, "new", 3) == 3);
    nframes = 0;
    room = 64;
    net_pass(net, 1004);
    CHECK(nframes == 2 && rd16(frames[0] + 12) == 0x0806 &&
          frame_len[1] == 45 && !memcmp(frames[1] + 42, "new", 3));

    nframes = 0;
    net_sock_close(u);
    net_pass(net, 1005);
    net_destroy(net);
}

struct memory_budget { size_t bytes, limit; unsigned refused; bool refuse_socket; };

static void *budget_alloc(void *ctx, size_t n)
{
    struct memory_budget *m = ctx;
    if ((m->refuse_socket && n == sizeof(struct net_sock)) || m->bytes > m->limit || n > m->limit - m->bytes) {
        m->refused++;
        return NULL;
    }
    void *p = calloc(1, n);
    if (p)
        m->bytes += n;
    return p;
}

static void budget_release(void *ctx, void *p, size_t n)
{
    struct memory_budget *m = ctx;
    m->bytes -= n;
    free(p);
}

static bool refuse_time_bind;
err_t __real_udp_bind(struct udp_pcb *, const ip_addr_t *, u16_t);
err_t __wrap_udp_bind(struct udp_pcb *pcb, const ip_addr_t *address, u16_t port)
{
    if (refuse_time_bind && !port) {
        refuse_time_bind = false;
        return ERR_USE;
    }
    return __real_udp_bind(pcb, address, port);
}

/* No other traffic or timers can wake the owner for the first ARP retry. */
static void test_idle_link(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory, .secret = {12}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 16384};
    memcpy(dev.mac, mac, 6);
    refuse_time_bind = true;
    net = net_create(&env, &dev, NULL);
    CHECK(net && !refuse_time_bind);
    net_time_server(net, GW, 123);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    net_pass(net, 0);
    const uint64_t now = 5000000;
    CHECK(net_pass(net, now) == UINT64_MAX); /* The unavailable time client has no deadline. */
    const size_t before = memory.bytes;
    nframes = 0;
    struct net_sock_opts so = {.tx_size = 4096, .rx_size = 4096};
    struct net_sock *s = net_tcp_connect(net, GW, 80, &so, now);
    CHECK(s);
    uint64_t next = net_pass(net, now);
    CHECK(net->parked == s && nframes == 1 && rd16(frames[0] + 12) == 0x0806 && rd32(frames[0] + 38) == GW);
    CHECK(next > now && next <= now + 1000000);
    if (next > now && next <= now + 1000000) {
        net_pass(net, next);
        CHECK(nframes == 2 && rd16(frames[1] + 12) == 0x0806 && rd32(frames[1] + 38) == GW);
    }
    net_sock_close(s);
    CHECK(net_pass(net, now + 1000001) == UINT64_MAX);
    CHECK(net_address(net) == ADDR && !net->parked && !stcp_pending(net->tcp) && memory.bytes == before);
    net_destroy(net);
    CHECK(!memory.bytes);
    nframes = 0;
}

static void test_udp_reassembly(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory, .secret = {7}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    struct net_sock_opts o = {.tx_size = 4096, .rx_size = 4096};
    struct net_sock *u = net_udp_open(net, 5000, &o);
    struct ss_sock a;
    attach(&a, u);
    net_pass(net, 0);
    nframes = 0;

    uint8_t payload[599], packet[sizeof payload + 8], received[sizeof payload], f[42];
    for (size_t i = 0; i < sizeof payload; ++i)
        payload[i] = (uint8_t)(i * 13);
    size_t n = udp_dgram(packet, GW, ADDR, 5001, 5000, payload, sizeof payload), len = 0;
    size_t baseline = memory.bytes;
    /* Two concurrent datagrams, each split into 76 fragments. The odd
     * fragments arrive first and each stream includes its own final fragment. */
    for (size_t parity = 0; parity < 2; ++parity) {
        for (size_t i = 8 * (1 - parity); i < n; i += 16) {
            size_t bytes = n - i < 8 ? n - i : 8;
            uint16_t flags = (uint16_t)(i / 8) | (i + bytes < n ? 0x2000 : 0);
            ip_frame(f, &len, GW, ADDR, 17, flags, packet + i, bytes);
            net_rx(net, f, len, 1000);
            ip_frame(f, &len, GW + 1, ADDR, 17, flags, packet + i, bytes);
            if (i == 0)
                wr16(f + 40, 0); /* UDP checksum optional for IPv4. */
            net_rx(net, f, len, 1000);
        }
    }
    net_pass(net, 1000);
    uint32_t from;
    CHECK(ss_sock_recvfrom(&a, received, sizeof received, &from, NULL) == sizeof received &&
          from == GW && !memcmp(received, payload, sizeof received));
    CHECK(ss_sock_recvfrom(&a, received, sizeof received, &from, NULL) == sizeof received &&
          from == GW + 1 && !memcmp(received, payload, sizeof received));
    CHECK(memory.bytes == baseline);

    /* A shorter inconsistent final range must not truncate queued data. A
     * farther range must not extend it after the genuine final range. */
    for (size_t i = 0; i < n; i += 8) {
        size_t bytes = n - i < 8 ? n - i : 8;
        if (i == 8)
            continue;
        uint16_t flags = (uint16_t)(i / 8) | (i + bytes < n ? 0x2000 : 0);
        ip_frame(f, &len, GW, ADDR, 17, flags, packet + i, bytes);
        net_rx(net, f, len, 1001);
        if (i == 16 || i + bytes == n) {
            uint16_t conflicting = i == 16 ? 1 : (uint16_t)((n + 7) / 8);
            ip_frame(f, &len, GW, ADDR, 17, conflicting, packet + 8, 8);
            net_rx(net, f, len, 1001);
        }
    }
    ip_frame(f, &len, GW, ADDR, 17, 0x2001, packet + 8, 8);
    net_rx(net, f, len, 1001);
    net_pass(net, 1001);
    CHECK(ss_sock_recvfrom(&a, received, sizeof received, &from, NULL) == sizeof received &&
          from == GW && !memcmp(received, payload, sizeof received));
    CHECK(memory.bytes == baseline);

    /* Allocation refusal drops only the incoming fragment. The incomplete
     * datagram releases its held bytes on the next scheduled expiration. */
    ip_frame(f, &len, GW, ADDR, 17, 0x2000, packet, 8);
    net_rx(net, f, len, 1001);
    CHECK(memory.bytes > baseline);
    memory.limit = memory.bytes;
    ip_frame(f, &len, GW, ADDR, 17, 0x2001, packet + 8, 8);
    net_rx(net, f, len, 1001);
    CHECK(memory.bytes == memory.limit);
    memory.limit = SIZE_MAX;
    uint64_t expiration = net_pass(net, 1001);
    CHECK(expiration > 1001 && expiration != UINT64_MAX);
    net_pass(net, expiration);
    CHECK(memory.bytes == baseline);
    nframes = 0;

    ip_frame(f, &len, GW, ADDR, 17, 0x2000, packet, 8);
    net_rx(net, f, len, expiration + 1);
    ip_frame(f, &len, GW, ADDR, 17, 0x2001, packet + 8, 8);
    net_rx(net, f, len, expiration + 1);
    CHECK(memory.bytes > baseline);
    memory.limit = memory.bytes;
    /* A nonfragment packet can reclaim an old incomplete datagram. */
    memset(f, 0, sizeof f);
    memcpy(f, mac, 6), memcpy(f + 6, gw_mac, 6), wr16(f + 12, 0x0806);
    wr16(f + 14, 1), wr16(f + 16, 0x0800), f[18] = 6, f[19] = 4, wr16(f + 20, 1);
    memcpy(f + 22, gw_mac, 6), wr32(f + 28, GW), wr32(f + 38, ADDR);
    net_rx(net, f, sizeof f, expiration + 2);
    memory.limit = SIZE_MAX;
    net_pass(net, expiration + 2);
    CHECK(nframes == 1 && rd16(frames[0] + 20) == 2 && memory.bytes == baseline);
    nframes = 0;

    ip_frame(f, &len, GW, ADDR, 17, 0x2000, packet, 8);
    net_rx(net, f, len, expiration + 3);
    CHECK(memory.bytes > baseline);
    net_destroy(net);
    CHECK(memory.bytes == 0);
}

static unsigned find_udp_frame(uint16_t dport)
{
    for (unsigned i = 0; i < nframes; ++i)
        if (frames[i][23] == 17 && rd16(frames[i] + 36) == dport)
            return i;
    CHECK(false);
    return 0;
}

static void dhcp_answer_route(unsigned type, const uint32_t *servers, size_t count, uint64_t now,
                              uint32_t mask, uint32_t gateway, uint32_t server)
{
    const uint8_t *request = frames[find_udp_frame(67)] + 42;
    uint8_t message[300] = {2, 1, 6}, wire[320], frame[360];
    memcpy(message + 4, request + 4, 4);
    memcpy(message + 28, request + 28, 16);
    wr32(message + 16, ADDR);
    wr32(message + 236, 0x63825363);
    uint8_t *o = message + 240;
    *o++ = 53, *o++ = 1, *o++ = (uint8_t)type;
    *o++ = 54, *o++ = 4, wr32(o, server), o += 4;
    *o++ = 51, *o++ = 4, wr32(o, 7200), o += 4;
    *o++ = 58, *o++ = 4, wr32(o, 60), o += 4;
    *o++ = 1, *o++ = 4, wr32(o, mask), o += 4;
    *o++ = 3, *o++ = 4, wr32(o, gateway), o += 4;
    if (count) {
        uint8_t addresses[12];
        CHECK(count <= sizeof addresses / 4);
        for (size_t i = 0; i < count; ++i)
            wr32(addresses + i * 4, servers[i]);
        /* Concatenate repeats even when a server spans option boundaries. */
        *o++ = 6, *o++ = 2, memcpy(o, addresses, 2), o += 2;
        *o++ = 6, *o++ = (uint8_t)(4 * count - 2);
        memcpy(o, addresses + 2, 4 * count - 2), o += 4 * count - 2;
    }
    *o++ = 255;
    size_t len = udp_dgram(wire, server, UINT32_MAX, 67, 68, message, (size_t)(o - message)), frame_bytes;
    ip_frame(frame, &frame_bytes, server, UINT32_MAX, 17, 0, wire, len);
    nframes = 0;
    net_rx(net, frame, frame_bytes, now);
}

static void dhcp_answer(unsigned type, const uint32_t *servers, size_t count, uint64_t now)
{
    dhcp_answer_route(type, servers, count, now, 0xffffff00u, GW, GW);
}

struct dns_result { unsigned calls; uint32_t answer; };

static void got_dns(void *ctx, uint32_t answer)
{
    struct dns_result *r = ctx;
    ++r->calls;
    r->answer = answer;
}

static void dns_answer(uint32_t server, uint32_t ttl, unsigned rcode, uint64_t now)
{
    const unsigned i = find_udp_frame(53);
    const uint8_t *query = frames[i];
    CHECK(rd32(query + 30) == server);
    uint16_t port = rd16(query + 34);
    uint8_t message[300], packet[320], frame[360];
    size_t n = frame_len[i] - 42;
    CHECK(n < sizeof message - 16);
    memcpy(message, query + 42, n);
    message[2] = 0x81;
    message[3] = (uint8_t)(0x80 | rcode);
    wr16(message + 6, !rcode);
    if (!rcode) {
        uint8_t *a = message + n;
        wr16(a, 0xc00c), wr16(a + 2, 1), wr16(a + 4, 1);
        wr32(a + 6, ttl), wr16(a + 10, 4), wr32(a + 12, GW);
        n += 16;
    }
    size_t len = udp_dgram(packet, server, ADDR, 53, port, message, n), frame_bytes;
    ip_frame(frame, &frame_bytes, server, ADDR, 17, 0, packet, len);
    nframes = 0;
    net_rx(net, frame, frame_bytes, now);
}

static void test_dns_config_and_expiry(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory, .secret = {7}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    const uint32_t servers[] = {0xc6336401u, 0xc6336402u, 0xc6336403u};
    net_dhcp_start(net, 0);
    net_pass(net, 0);
    dhcp_answer(2, servers, 3, 1000);
    net_pass(net, 1000);
    dhcp_answer(5, servers, 3, 2000);
    net_pass(net, 2000);
    CHECK(net_address(net) == ADDR && lwip_ntohl(ip4_addr_get_u32(dns_getserver(2))) == servers[2]);
    nframes = 0;
    arp_reply(2000);

    struct dns_result r = {0};
    net_resolve(net, "long.example", got_dns, &r, 2000);
    net_pass(net, 2000);
    uint16_t query_id = rd16(frames[find_udp_frame(53)] + 18);
    struct net_sock_opts opts = {.tx_size = 4096, .rx_size = 4096};
    struct net_sock *socket = net_udp_open(net, 5000, &opts);
    struct ss_sock client;
    attach(&client, socket);
    CHECK(ss_sock_sendto(&client, servers[0], 5001, "x", 1) == 1);
    net_pass(net, 2001);
    CHECK(rd16(frames[find_udp_frame(5001)] + 18) == (uint16_t)(query_id + 1));
    net_sock_close(socket);
    dns_answer(servers[0], 0, 2, 3000);
    net_pass(net, 3000);
    dns_answer(servers[1], 0, 2, 4000);
    net_pass(net, 4000);
    dns_answer(servers[2], 0x7fffffffu, 0, 5000);
    CHECK(r.calls == 1 && r.answer == GW);

    net_resolve(net, "uncached.example", got_dns, &r, 6000);
    net_pass(net, 6000);
    dns_answer(servers[0], 0x80000001u, 0, 7000);
    CHECK(r.calls == 2 && r.answer == GW);
    net_resolve(net, "uncached.example", got_dns, &r, 7000);
    net_pass(net, 7000);
    CHECK(r.calls == 2);
    dns_answer(servers[0], 0, 0, 8000);
    CHECK(r.calls == 3 && r.answer == GW);

    net_pass(net, 60000000);
    arp_reply(60000001);
    net_pass(net, 60000001);
    dhcp_answer(5, servers + 1, 1, 60000002);
    net_pass(net, 60000002);
    CHECK(lwip_ntohl(ip4_addr_get_u32(dns_getserver(0))) == servers[1] && ip_addr_isany(dns_getserver(1)));
    nframes = 0;
    net_pass(net, 120000000);
    dhcp_answer(5, NULL, 0, 120000001);
    net_pass(net, 120000001);
    CHECK(ip_addr_isany(dns_getserver(0)));
    net_resolve(net, "missing.example", got_dns, &r, 120000002);
    CHECK(r.calls == 4 && r.answer == 0);

    net_pass(net, 180000000);
    dhcp_answer(5, servers, 3, 180000001);
    net_pass(net, 180000001);
    CHECK(lwip_ntohl(ip4_addr_get_u32(dns_getserver(0))) == servers[0]);
    nframes = 0;
    net_pass(net, 240000000);
    dhcp_answer(6, NULL, 0, 240000001);
    net_pass(net, 240000001);
    CHECK(net_address(net) == 0 && ip_addr_isany(dns_getserver(0)));

    /* Stop DHCP's lease timers before advancing to the 31-bit TTL boundary. */
    net_set_address(net, ADDR, 0xffffff00u, GW);
    const uint64_t expiry = 5000 + UINT64_C(0x7fffffff) * 1000000;
    net_resolve(net, "long.example", got_dns, &r, expiry - 1);
    CHECK(r.calls == 5 && r.answer == GW);
    net_resolve(net, "long.example", got_dns, &r, expiry);
    CHECK(r.calls == 6 && r.answer == 0);
    net_destroy(net);
    CHECK(memory.bytes == 0);
    nframes = 0;
}

/* The value of DHCP option code in the DHCP message of frame i; its length in *len, NULL when absent. */
static const uint8_t *dhcp_option_of(unsigned i, uint8_t code, uint8_t *len)
{
    const uint8_t *o = frames[i] + 42 + 240;
    while (o < frames[i] + frame_len[i] && *o != 255) {
        if (*o == 0) { ++o; continue; }
        if (*o == code) { *len = o[1]; return o + 2; }
        o += 2 + o[1];
    }
    return NULL;
}

static uint32_t dhcp_request_destination(uint64_t at)
{
    /* Drain earlier retries, including ARP for the missing server, before this lease timer fires. */
    net_pass(net, at - 1);
    nframes = 0;
    net_pass(net, at);
    if (nframes && rd16(frames[0] + 12) == 0x0806) {
        arp_reply_from(rd32(frames[0] + 38), at);
        net_pass(net, at);
    }
    unsigned i = find_udp_frame(67);
    uint8_t len;
    const uint8_t *type = dhcp_option_of(i, 53, &len);
    CHECK(type && *type == 3 && rd32(frames[i] + 42 + 12) == ADDR);
    return rd32(frames[i] + 30);
}

/* INIT-REBOOT (RFC 2131 4.3.2): the first message asks for the remembered address with a REQUEST that names no server
 * and carries no client address; an ACK binds it; a NAK sends the client to discovery; and no answer repeats the REQUEST
 * on the retransmission schedule (test_dhcp_schedule) before discovery. */
static void test_dhcp_init_reboot(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory, .secret = {5}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500};
    memcpy(dev.mac, mac, 6);
    uint8_t len;
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_dhcp_start_reboot(net, 0, ADDR);
    nframes = 0;
    net_pass(net, 0);
    CHECK(nframes == 1);
    unsigned i = find_udp_frame(67);
    const uint8_t *type = dhcp_option_of(i, 53, &len);
    const uint8_t *want = dhcp_option_of(i, 50, &len);
    CHECK(type && *type == 3 && want && len == 4 && rd32(want) == ADDR && !dhcp_option_of(i, 54, &len));
    CHECK(rd32(frames[i] + 42 + 12) == 0); /* ciaddr stays zero in INIT-REBOOT */
    dhcp_answer(5, NULL, 0, 20000);
    net_pass(net, 20000);
    CHECK(net_address(net) == ADDR);
    /* INIT-REBOOT learns the server from the ACK. Leave its unicast renewals unanswered
     * until T2 (7/8 of the two-hour lease), when any server can renew the lease. */
    const uint64_t t1 = 60000000, t2 = UINT64_C(7200) * 7 / 8 * 1000000;
    CHECK(dhcp_request_destination(t1) == GW);
    CHECK(dhcp_request_destination(t2) == UINT32_MAX);
    dhcp_answer_route(5, NULL, 0, t2 + 1, 0xffffff00u, GW, GW + 1);
    net_pass(net, t2 + 1);
    CHECK(dhcp_request_destination(t2 + t1) == GW + 1);
    net_destroy(net);
    CHECK(memory.bytes == 0);

    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_dhcp_start_reboot(net, 0, ADDR);
    nframes = 0;
    net_pass(net, 0);
    dhcp_answer(6, NULL, 0, 10000); /* NAK: that address is not offered here */
    net_pass(net, 10000);
    CHECK(net_address(net) == 0);
    for (uint64_t at = 10000; at < 3000000 && !nframes; at += 100000)
        net_pass(net, at);
    CHECK(nframes >= 1);
    type = dhcp_option_of(find_udp_frame(67), 53, &len);
    CHECK(type && *type == 1);
    net_destroy(net);

    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_dhcp_start_reboot(net, 0, ADDR);
    nframes = 0;
    net_pass(net, 0);
    unsigned requests = 1, discovers = 0;
    for (uint64_t at = 100000; at <= 8000000; at += 100000) {
        nframes = 0;
        net_pass(net, at);
        for (unsigned f = 0; f < nframes; ++f) {
            if (frames[f][23] != 17 || rd16(frames[f] + 36) != 67) continue;
            type = dhcp_option_of(f, 53, &len);
            if (type && *type == 3 && !discovers) ++requests;
            else if (type && *type == 1) ++discovers;
        }
    }
    CHECK(requests == 5 && discovers >= 1); /* SUNSTONE_DHCP_REBOOT_TRIES transmissions, then discovery */
    net_destroy(net);
    nframes = 0;
}

/* The type of the DHCP message the task sent in the last pass (1 DISCOVER, 3 REQUEST), or 0. */
static unsigned dhcp_sent_type(void)
{
    uint8_t len;
    for (unsigned i = 0; i < nframes; ++i) {
        if (frames[i][23] != 17 || rd16(frames[i] + 36) != 67) continue;
        const uint8_t *type = dhcp_option_of(i, 53, &len);
        if (type) return *type;
    }
    return 0;
}

/* The task's wake for DHCP is a one-shot deadline per transmission, and the wait after the n-th transmission is
 * 125 ms * 2^(n-1) up to lwIP's 60 s (sunstone_lwip_port.h): so a server that ignores the first frames after the
 * handshake is asked again within twice its blackout, and the lease timers do not move. */
static void test_dhcp_schedule(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory, .secret = {6}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500};
    memcpy(dev.mac, mac, 6);
    static const uint64_t waits_ms[] = {125, 250, 500, 1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000};

    /* A failed first allocation needs a deadline even without a DHCP client.
     * Link loss and static configuration both cancel the scheduled restart. */
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    memory.limit = memory.bytes;
    nframes = 0;
    net_dhcp_start_reboot(net, 0, ADDR);
    CHECK(net_pass(net, 0) == 125000 && memory.refused == 1);
    net_link_down(net, 1);
    CHECK(net_pass(net, 125000) == UINT64_MAX && memory.refused == 1);
    net_link_up(net, 125001);
    net_dhcp_start(net, 125001);
    CHECK(net_pass(net, 125001) == 250001 && memory.refused == 2);
    memory.limit = SIZE_MAX;
    net_set_address(net, ADDR + 1, 0xffffff00u, GW);
    CHECK(net_pass(net, 250001) == UINT64_MAX && !dhcp_sent_type() && net_address(net) == ADDR + 1);

    /* Switching back leaves the static address usable until the lease arrives. */
    memory.limit = 0;
    net_dhcp_start(net, 250002);
    CHECK(net_pass(net, 250002) == 375002 && memory.refused == 3 && net_address(net) == ADDR + 1);
    memory.limit = SIZE_MAX;
    CHECK(net_pass(net, 375002) == 500002 && dhcp_sent_type() == 1);
    dhcp_answer(2, NULL, 0, 376002);
    net_pass(net, 376002);
    CHECK(net_address(net) == ADDR + 1);
    dhcp_answer(5, NULL, 0, 377002);
    CHECK(net_pass(net, 377002) == 60375002 && net_address(net) == ADDR);
    CHECK(nframes == 1 && rd16(frames[0] + 12) == 0x0806 && rd32(frames[0] + 28) == ADDR &&
          rd32(frames[0] + 38) == ADDR);
    nframes = 0;
    net_destroy(net);
    CHECK(memory.bytes == 0);

    /* DISCOVER: 0 ms, then each wait in turn, to the cap. The task is woken only at those instants. */
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_dhcp_start(net, 0);
    nframes = 0;
    uint64_t now = 0, next = net_pass(net, 0);
    CHECK(dhcp_sent_type() == 1);
    for (unsigned n = 0; n < sizeof waits_ms / sizeof *waits_ms; ++n) {
        CHECK(next == now + waits_ms[n] * 1000);
        nframes = 0;
        net_pass(net, next - 1);
        CHECK(nframes == 0);
        now = next;
        next = net_pass(net, now);
        CHECK(dhcp_sent_type() == 1);
    }
    net_destroy(net);

    /* REQUEST, after an OFFER: the same schedule; with no answer for 10 transmissions (about 2 min) the client starts
     * again from DISCOVER. */
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_dhcp_start(net, 0);
    nframes = 0;
    net_pass(net, 0);
    dhcp_answer(2, NULL, 0, 1000);
    now = 1000;
    next = net_pass(net, now);
    CHECK(dhcp_sent_type() == 3);
    unsigned requests = 1;
    for (unsigned n = 0; n < 12 && dhcp_sent_type() != 1; ++n) {
        if (n < 9)
            CHECK(next == now + waits_ms[n] * 1000);
        now = next;
        nframes = 0;
        next = net_pass(net, now);
        requests += dhcp_sent_type() == 3;
    }
    CHECK(requests == 10 && dhcp_sent_type() != 3);
    net_destroy(net);

    /* INIT-REBOOT: 5 transmissions in 3.875 s, then DISCOVER. */
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_dhcp_start_reboot(net, 0, ADDR);
    nframes = 0;
    now = 0;
    next = net_pass(net, 0);
    CHECK(dhcp_sent_type() == 3);
    for (unsigned n = 0; n < 5; ++n) {
        CHECK(next == now + waits_ms[n] * 1000);
        now = next;
        nframes = 0;
        next = net_pass(net, now);
        CHECK(dhcp_sent_type() == (n < 4 ? 3u : 1u));
    }
    CHECK(now == 3875000);
    net_destroy(net);

    /* A lease is untouched: ACKed at 2 ms with T1 = 60 s, nothing is sent until the renewal at the first coarse tick
     * (60 s); no retransmission timer runs in between. */
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_dhcp_start(net, 0);
    nframes = 0;
    net_pass(net, 0);
    dhcp_answer(2, NULL, 0, 1000);
    net_pass(net, 1000);
    dhcp_answer(5, NULL, 0, 2000);
    net_pass(net, 2000);
    CHECK(net_address(net) == ADDR);
    /* The wake that follows is the renewal's, at 60 s (the gateway's address is asked for first, as in
     * test_dhcp_init_reboot); a retransmission tick would show as an earlier wake. */
    nframes = 0;
    CHECK(net_pass(net, 2000) == 60000000);
    CHECK(nframes == 0);
    nframes = 0;
    net_pass(net, 60000000);
    CHECK(nframes == 1 && rd16(frames[0] + 12) == 0x0806);

    /* At expiry lwIP starts the client internally. A failed allocation there
     * needs the same recovery even though the owner never called start again. */
    const uint64_t expiry = UINT64_C(7200) * 1000000;
    net_pass(net, expiry - 1);
    CHECK(net_address(net) == ADDR);
    const unsigned refused = memory.refused;
    memory.limit = 0;
    nframes = 0;
    CHECK(net_pass(net, expiry) == expiry + 125000);
    CHECK(memory.refused > refused && !net_address(net) && !dhcp_sent_type());
    memory.limit = SIZE_MAX;
    CHECK(net_pass(net, expiry + 125000) == expiry + 250000 && dhcp_sent_type() == 1);
    net_destroy(net);
    CHECK(memory.bytes == 0);
    nframes = 0;
}

static void test_first_dns_after_lease(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory, .secret = {9}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 16384};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    const uint32_t dns_srv = 0xc6336401u, ntp_srv = 0xc6336402u;
    net_time_server(net, ntp_srv, 123);
    net_dhcp_start(net, 0);
    net_pass(net, 0);
    dhcp_answer(2, &dns_srv, 1, 1000000);
    net_pass(net, 1000000);
    /* Lease arrives 50 ms before a 1 s wall-clock boundary, with an empty ARP cache. */
    dhcp_answer(5, &dns_srv, 1, 2950000);
    CHECK(net_address(net) == ADDR);
    nframes = 0;

    /* Start two DNS lookups before the pass where SNTP also transmits through the unresolved gateway. */
    struct dns_result r1 = {0}, r2 = {0};
    net_resolve(net, "first.example", got_dns, &r1, 2950000);
    net_resolve(net, "second.example", got_dns, &r2, 2950000);
    uint64_t next = net_pass(net, 2950000);
    /* Only ARP requests may leave before the gateway MAC is known; DNS must not schedule a 50 ms retry. */
    CHECK(next == 2950000 + 1000000);
    unsigned arp_reqs = 0, udp_sent = 0;
    for (unsigned i = 0; i < nframes; ++i) {
        if (rd16(frames[i] + 12) == 0x0806 && rd16(frames[i] + 20) == 1)
            ++arp_reqs;
        if (rd16(frames[i] + 12) == 0x0800 && frames[i][23] == 17 && rd16(frames[i] + 36) != 67) /* DHCP's retry is not DNS */
            ++udp_sent;
    }
    CHECK(arp_reqs >= 1 && udp_sent == 0);
    nframes = 0;
    /* At t = 3,000,000 (50 ms later), neither DNS lookup has retried yet (only T_ARP may tick on its 1 s grid). */
    net_pass(net, 3000000);
    for (unsigned i = 0; i < nframes; ++i)
        CHECK(!(rd16(frames[i] + 12) == 0x0800 && frames[i][23] == 17 && rd16(frames[i] + 36) != 67));
    nframes = 0;

    /* ARP reply flushes every queued client packet in one pass: both DNS queries and the SNTP request. */
    arp_reply(3010000);
    net_pass(net, 3010000);
    unsigned dns_frames = 0, ntp_frames = 0;
    unsigned dns_idx[2] = {0, 0};
    for (unsigned i = 0; i < nframes; ++i) {
        if (rd16(frames[i] + 12) == 0x0800 && frames[i][23] == 17) {
            uint16_t dport = rd16(frames[i] + 36);
            if (dport == 53 && dns_frames < 2)
                dns_idx[dns_frames++] = i;
            else if (dport == 123)
                ++ntp_frames;
        }
    }
    CHECK(dns_frames == 2 && ntp_frames == 1);
    /* Save both queries before dns_answer clears nframes, then answer both. */
    uint8_t saved[2][360];
    size_t saved_len[2];
    for (unsigned k = 0; k < 2; ++k) {
        saved_len[k] = frame_len[dns_idx[k]];
        CHECK(saved_len[k] <= sizeof saved[k]);
        memcpy(saved[k], frames[dns_idx[k]], saved_len[k]);
    }
    for (unsigned k = 0; k < 2; ++k) {
        memcpy(frames[0], saved[k], saved_len[k]);
        frame_len[0] = saved_len[k];
        nframes = 1;
        dns_answer(dns_srv, 60, 0, 3020000 + k * 1000);
    }
    CHECK(r1.calls == 1 && r1.answer == GW && r2.calls == 1 && r2.answer == GW);

    /* A dropped query started 50 ms before a 1 s grid tick waits the full 1 s before retrying. */
    nframes = 0;
    struct dns_result r3 = {0};
    net_resolve(net, "retry.example", got_dns, &r3, 4950000);
    next = net_pass(net, 4950000);
    CHECK(find_udp_frame(53) < nframes);
    CHECK(next == 4950000 + 1000000);
    nframes = 0;
    net_pass(net, 5000000);
    CHECK(nframes == 0);
    net_pass(net, 5950000);
    CHECK(find_udp_frame(53) < nframes);
    dns_answer(dns_srv, 60, 0, 5960000);
    CHECK(r3.calls == 1 && r3.answer == GW);

    net_destroy(net);
    CHECK(memory.bytes == 0);
    nframes = 0;
}

static void gateway_tcp(uint16_t src, uint16_t dst, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window, uint64_t now)
{
    uint8_t seg[20] = {0}, f[64];
    size_t len;
    wr16(seg, src), wr16(seg + 2, dst);
    wr32(seg + 4, seq), wr32(seg + 8, ack);
    seg[12] = 5 << 4, seg[13] = flags;
    wr16(seg + 14, window);
    wr16(seg + 16, stcp_csum_fold(stcp_csum_add(0, seg, sizeof seg) + (GW >> 16) + (GW & 0xffff) + (ADDR >> 16) +
                                  (ADDR & 0xffff) + 6 + sizeof seg));
    ip_frame(f, &len, GW, ADDR, 6, 0, seg, sizeof seg);
    net_rx(net, f, len, now);
    net_rx_end(net, now);
}

/* Answers the SYN in frames[at] with a SYN-ACK from the gateway. */
static void syn_ack(unsigned at, uint64_t now)
{
    const uint8_t *syn = frames[at] + 34;
    gateway_tcp(rd16(syn + 2), rd16(syn), 65536, rd32(syn + 4) + 1, 0x12, 65535, now);
}

/* Leave the last ACK in TCP's accept queue until the owner takes its next pass. */
static void incoming_handshake(uint64_t now)
{
    const unsigned at = nframes;
    gateway_tcp(50000, 2222, 123, 0, 0x02, 65535, now);
    net_pass(net, now);
    CHECK(nframes == at + 1 && frames[at][23] == 6 && frames[at][47] == 0x12 && rd32(frames[at] + 42) == 124);
    gateway_tcp(50000, 2222, 124, rd32(frames[at] + 38) + 1, 0x10, 65535, now + 1);
}

/* A lost link frees every connection once its owner has closed it, whether or not it was waiting to send. No reset can
 * reach the peer; a segment the peer sends later is answered with one. */
static void test_link_loss_frees_connections(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory, .secret = {12}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 16384};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    net_pass(net, 0);
    arp_reply(1000);
    net_pass(net, 1000);
    const size_t timers = 16u * 8u; /* TCP's deadline heap, allocated with the first connection and kept */
    /* Short of memory, a connect fails once: another port would need the same memory. */
    memory.limit = memory.bytes;
    CHECK(!net_tcp_connect(net, GW, 80, NULL, 1000) && memory.refused == 1);
    memory.limit = SIZE_MAX;
    const size_t before = memory.bytes + timers;
    for (unsigned busy = 0; busy < 2; busy++) {
        uint64_t at = 10000000u * (busy + 1u);
        struct net_sock_opts so = {.tx_size = 4096, .rx_size = 4096};
        struct ss_sock a;
        nframes = 0;
        struct net_sock *s = net_tcp_connect(net, GW, 80, &so, at);
        CHECK(s != NULL);
        attach(&a, s);
        net_pass(net, at);
        CHECK(nframes == 1);
        syn_ack(0, at + 1000);
        net_pass(net, at + 1000);
        CHECK(ss_sock_status(&a) & SS_ST_CONNECTED);
        nframes = 0;
        if (busy) {
            room = 0;
            CHECK(ss_sock_send(&a, "0123456789", 10) == 10);
            net_pass(net, at + 2000);
            CHECK(nframes == 0);
            room = 64;
        }
        net_link_down(net, at + 3000);
        net_sock_close(s);
        net_pass(net, at + 4000);
        CHECK(nframes == 0);
        CHECK(memory.bytes == before);
        net_link_up(net, at + 5000);
        net_set_address(net, ADDR, 0xffffff00u, GW);
        net_pass(net, at + 5000);
        arp_reply(at + 6000);
        net_pass(net, at + 6000);
    }
    /* The app published a send just before link loss. The owner sees its notification
     * only after the link returns. Keep the failed socket open across recovery. */
    struct net_sock *udp = net_udp_open(net, 5050, NULL);
    struct ss_sock client;
    CHECK(udp);
    attach(&client, udp);
    net_pass(net, 21000000);
    CHECK(ss_sock_sendto(&client, GW, 5051, "old", 3) == 3);
    net_link_down(net, 21000001);
    net_link_up(net, 21000002);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    arp_reply(21000003);
    nframes = 0;
    uint8_t packet[16], frame[64], data[3];
    size_t bytes, len = udp_dgram(packet, GW, ADDR, 5051, 5050, "new", 3);
    ip_frame(frame, &bytes, GW, ADDR, 17, 0, packet, len);
    net_rx(net, frame, bytes, 21000004);
    net_pass(net, 21000004);
    CHECK(nframes == 1 && rd16(frames[0] + 12) == 0x0806);
    CHECK(ss_sock_recvfrom(&client, data, sizeof data, NULL, NULL) == -1);
    CHECK((ss_sock_status(&client) >> SS_ST_ERROR_SHIFT) == STCP_ERR_LINK_LOST);
    CHECK(!net_udp_open(net, 5050, NULL));
    net_sock_close(udp);
    net_pass(net, 21000005);
    nframes = 0;
    udp = net_udp_open(net, 5050, NULL);
    CHECK(udp);
    attach(&client, udp);
    net_rx(net, frame, bytes, 21000006);
    CHECK(ss_sock_sendto(&client, GW, 5051, "new", 3) == 3);
    net_pass(net, 21000006);
    CHECK(nframes == 1 && rd16(frames[0] + 36) == 5051 && !memcmp(frames[0] + 42, "new", 3));
    CHECK(ss_sock_recvfrom(&client, data, sizeof data, NULL, NULL) == 3 && !memcmp(data, "new", 3));
    net_sock_close(udp);
    net_destroy(net);
    CHECK(memory.bytes == 0);
    nframes = 0;
}

/* Bytes written just before the close, with no pass between, are sent before the end of the stream. */
static void test_close_sends_last_bytes(void)
{
    struct net_env env = {.alloc = xalloc, .release = xfree, .wake_app = wake_app, .secret = {13}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 16384};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    net_pass(net, 0);
    arp_reply(1000);
    net_pass(net, 1000);
    struct net_sock_opts so = {.tx_size = 4096, .rx_size = 4096};
    struct ss_sock a;
    nframes = 0;
    struct net_sock *s = net_tcp_connect(net, GW, 80, &so, 2000);
    attach(&a, s);
    net_pass(net, 2000);
    syn_ack(0, 3000);
    net_pass(net, 3000);
    nframes = 0;
    CHECK(ss_sock_send(&a, "last words", 10) == 10);
    CHECK(ss_sock_wait_prepare(&a, SS_WAIT_RX));
    const unsigned before = wakes;
    net_sock_close(s);
    net_pass(net, 4000);
    bool sent = false;
    for (unsigned i = 0; i < nframes; i++)
        sent |= frame_len[i] >= 64 && !memcmp(frames[i] + frame_len[i] - 10, "last words", 10);
    CHECK(sent);
    /* Acknowledging the data after close must not notify the former reader. */
    gateway_tcp(80, rd16(frames[0] + 34), 65537, rd32(frames[0] + 38) + 10, 0x10, 65535, 4100);
    net_pass(net, 4100);
    CHECK(wakes == before);

    /* Request FIN before the handshake. The peer first grants room for only half the request. */
    nframes = 0;
    s = net_tcp_connect(net, GW, 80, &so, 5000);
    attach(&a, s);
    CHECK(ss_sock_send(&a, "last words", 10) == 10);
    ss_sock_shutdown(&a);
    net_pass(net, 5000);
    CHECK(nframes == 1 && (frames[0][47] & 2));
    const uint16_t port = rd16(frames[0] + 34);
    const uint32_t seq = rd32(frames[0] + 38) + 1;
    gateway_tcp(80, port, 65536, seq, 0x12, 5, 6000);
    nframes = 0;
    net_pass(net, 6000);
    CHECK(nframes == 1 && !(frames[0][47] & 1) && frame_len[0] == 59 && !memcmp(frames[0] + 54, "last ", 5));
    gateway_tcp(80, port, 65537, seq + 5, 0x10, 65535, 7000);
    nframes = 0;
    net_pass(net, 7000);
    CHECK(nframes == 1 && (frames[0][47] & 1) && frame_len[0] == 59 && !memcmp(frames[0] + 54, "words", 5));
    net_sock_close(s);
    nframes = 0;
    net_destroy(net);
}

/* Complete an outstanding discovery and use the original listener after recovery. */
static void accept_after_discovery(struct net_sock *listener, uint32_t dns_srv, uint64_t now)
{
    CHECK(dhcp_sent_type() == 1);
    dhcp_answer(2, &dns_srv, 1, now + 1000);
    net_pass(net, now + 1000);
    dhcp_answer(5, &dns_srv, 1, now + 2000);
    net_pass(net, now + 2000);
    CHECK(net_address(net) == ADDR);
    arp_reply(now + 3000);
    net_pass(net, now + 3000);
    nframes = 0;
    incoming_handshake(now + 4000);
    net_pass(net, now + 4001);
    struct net_sock *fresh = net_tcp_accept(listener);
    CHECK(fresh != NULL);
    if (fresh) {
        struct ss_sock a;
        attach(&a, fresh);
        CHECK(a.sh->peer_address == GW && a.sh->peer_port == 50000 && a.sh->local_port == 2222);
        net_sock_close(fresh);
    }
}

static void test_link_loss_and_recovery(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .wake_app = wake_app,
                          .ctx = &memory, .secret = {11}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 16384};
    memcpy(dev.mac, mac, 6);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    const uint32_t dns_srv = 0xc6336401u;
    net_dhcp_start(net, 0);
    net_pass(net, 0);
    dhcp_answer(2, &dns_srv, 1, 100000);
    net_pass(net, 100000);
    dhcp_answer(5, &dns_srv, 1, 200000);
    net_pass(net, 200000);
    CHECK(net_address(net) == ADDR);
    arp_reply(210000);
    nframes = 0;

    /* Open TCP client, UDP socket, TCP listener, pending DNS lookup, pending echo, and hold an IPv4 fragment. */
    struct net_sock_opts so = {.tx_size = 4096, .rx_size = 4096};
    struct net_sock *tcp_s = net_tcp_connect(net, GW, 80, &so, 220000);
    struct net_sock *udp_s = net_udp_open(net, 5050, &so);
    struct net_sock *lis_s = net_tcp_listen(net, 2222, &so, 1);
    CHECK(tcp_s && udp_s && lis_s);
    struct ss_sock ct, cu;
    attach(&ct, tcp_s);
    CHECK(ct.sh->peer_address == GW && ct.sh->peer_port == 80 && ct.sh->local_port >= 49152);
    attach(&cu, udp_s);
    CHECK(ss_sock_wait_prepare(&ct, SS_WAIT_RX));
    CHECK(ss_sock_wait_prepare(&cu, SS_WAIT_RX));

    struct dns_result dr = {0}, er = {0};
    net_resolve(net, "midtransfer.example", got_dns, &dr, 220000);
    net_echo(net, GW, got_dns, &er, 220000);
    uint8_t frag[64], payload[16] = {0};
    size_t flen = 0;
    ip_frame(frag, &flen, GW, ADDR, 17, 0x2000, payload, 8);
    net_rx(net, frag, flen, 220000);
    net_pass(net, 220000);
    nframes = 0;

    /* Reorder buffer with a held gap must drop held MPDUs and free store on reorder_reset. */
    struct reorder ro;
    reorder_init(&ro, 50000, 1600, collect, &memory, budget_alloc, budget_release);
    uint8_t dummy_eth[2] = {0x12, 0x34};
    reorder_rx(&ro, 0, 10, dummy_eth, sizeof dummy_eth, 220000);
    reorder_rx(&ro, 0, 12, dummy_eth, sizeof dummy_eth, 220000);
    CHECK(ro.tid[0].held == 1 && ro.tid[0].store != NULL);
    reorder_reset(&ro);
    CHECK(ro.tid[0].held == 0 && !ro.tid[0].started && ro.tid[0].store == NULL);

    /* Link loss tears down IPv4/DHCP/DNS/ARP/reassembly and wakes TCP and UDP sockets with STCP_ERR_LINK_LOST. */
    struct net_dev other = dev;
    other.mac[5]++;
    CHECK(!net_create(&env, &other, NULL));
    CHECK(net_address(net) == ADDR && net_dns_server(net) == dns_srv);
    unsigned wakes_before = wakes;
    net_link_down(net, 300000);
    CHECK(!net_create(&env, &other, NULL)); /* The listener still owns the interface. */
    CHECK(net_address(net) == 0 && net_gateway(net) == 0);
    CHECK(ip_addr_isany(dns_getserver(0)));
    CHECK(dr.calls == 1 && dr.answer == 0);
    CHECK(er.calls == 1 && er.answer == 0);
    CHECK((ss_sock_status(&ct) & SS_ST_ERROR) && (ss_sock_status(&ct) >> SS_ST_ERROR_SHIFT) == STCP_ERR_LINK_LOST);
    CHECK((ss_sock_status(&cu) & SS_ST_ERROR) && (ss_sock_status(&cu) >> SS_ST_ERROR_SHIFT) == STCP_ERR_LINK_LOST);
    CHECK(wakes >= wakes_before + 2);
    /* Closing failed sockets while down works cleanly and emits no wire frames. */
    net_sock_close(tcp_s);
    net_sock_close(udp_s);
    net_pass(net, 310000);
    CHECK(nframes == 0);

    /* Link recovery brings interface up, reacquires DHCP lease, resolves DNS and opens a fresh TCP connection.
     * Start DHCP 300 ms past a 125 ms tick boundary (matching board startup at arbitrary monotonic time) and verify
     * the first DHCP discover waits a full 125 ms before retransmitting rather than firing early. */
    net_link_up(net, 10800300);
    net_dhcp_start(net, 10800300);
    nframes = 0;
    uint64_t next = net_pass(net, 10800300);
    CHECK(nframes == 1);
    CHECK(next == 10800300 + 125000);
    nframes = 0;
    net_pass(net, next - 1); /* just before the first retransmission: must not resend yet */
    CHECK(nframes == 0);
    net_pass(net, next);
    CHECK(nframes == 1);
    dhcp_answer(2, &dns_srv, 1, 10930000);
    net_pass(net, 10930000);
    dhcp_answer(5, &dns_srv, 1, 10940000);
    net_pass(net, 10940000);
    CHECK(net_address(net) == ADDR);
    nframes = 0;
    struct dns_result dr2 = {0};
    net_resolve(net, "recovered.example", got_dns, &dr2, 10960000);
    net_pass(net, 10960000);
    arp_reply(10970000);
    net_pass(net, 10970000);
    dns_answer(dns_srv, 60, 0, 10980000);
    CHECK(dr2.calls == 1 && dr2.answer == GW);

    struct net_sock *tcp2 = net_tcp_connect(net, GW, 80, &so, 10990000);
    CHECK(tcp2 != NULL);
    nframes = 0;
    net_pass(net, 10990000);
    CHECK(nframes == 1 && frames[0][23] == 6 && (frames[0][47] & 0x02));

    /* The AP stays up. A renewal of the same address preserves the connection, but a NAK withdraws
     * its local endpoint. The listener is bound to a port and survives both changes. */
    attach(&ct, tcp2);
    struct ss_sock listener;
    attach(&listener, lis_s);
    syn_ack(0, 11000000);
    net_pass(net, 11000000);
    CHECK(ss_sock_status(&ct) & SS_ST_CONNECTED);
    nframes = 0;
    /* A connect already waiting for .200 on the /24 must try the new router
     * when renewal narrows the subnet to /25, even if .200 never answers ARP. */
    const uint32_t peer = 0xc00002c8u;
    struct net_sock *remote = net_tcp_connect(net, peer, 80, &so, 70800299);
    CHECK(remote);
    net_pass(net, 70800299);
    CHECK(nframes == 1 && rd16(frames[0] + 12) == 0x0806 && rd32(frames[0] + 38) == peer);
    net_pass(net, 70800300);
    dhcp_answer_route(5, &dns_srv, 1, 70800301, 0xffffff80u, GW + 1, GW);
    net_pass(net, 70800301);
    CHECK(net_address(net) == ADDR && !(ss_sock_status(&ct) & SS_ST_ERROR));
    CHECK(net_gateway(net) == GW + 1);
    CHECK(nframes == 1 && rd16(frames[0] + 12) == 0x0806 && rd32(frames[0] + 38) == GW + 1);
    net_sock_close(remote);
    CHECK(ss_sock_wait_prepare(&ct, SS_WAIT_RX));
    wakes_before = wakes;
    nframes = 0;
    net_pass(net, 130800300);
    /* Both the echo in lwIP and the application's UDP record wait on the same ARP entry. */
    udp_s = net_udp_open(net, 5050, &so);
    CHECK(udp_s);
    attach(&cu, udp_s);
    CHECK(ss_sock_sendto(&cu, GW + 1, 5051, "old", 3) == 3);
    const unsigned at = nframes;
    er = dr = (struct dns_result){0};
    net_echo(net, GW + 1, got_dns, &er, 130800300);
    net_pass(net, 130800300);
    CHECK(nframes > at && rd16(frames[at] + 12) == 0x0806 && rd32(frames[at] + 38) == GW + 1);
    CHECK(!atomic_load(&cu.sh->tx_cons));
    incoming_handshake(130800301);
    /* An echo to a resolved peer already reached the control ring when the device stalled. */
    room = 0;
    CHECK(!net_control_pending(net));
    net_echo(net, GW, got_dns, &dr, 130800302);
    CHECK(net_control_pending(net));
    /* The application queues a broadcast while the device is stalled. Only DHCP
     * can broadcast when transmission resumes without an address. */
    CHECK(ss_sock_sendto(&cu, 0xffffffffu, 5051, "old", 3) == 3);
    /* The first fragment belongs to the lease that the NAK withdraws. */
    udp_dgram(payload, GW, ADDR, 5051, 5050, "data", 4);
    ip_frame(frag, &flen, GW, ADDR, 17, 0x2000, payload, 8);
    net_rx(net, frag, flen, 130800302);
    CHECK(!er.calls && !dr.calls);
    dhcp_answer(6, NULL, 0, 130800303);
    CHECK(er.calls == 1 && !er.answer && dr.calls == 1 && !dr.answer);
    net_pass(net, 130800303);
    CHECK(nframes == 0);
    room = 64;
    net_pass(net, 130800303);
    CHECK(nframes == 1 && dhcp_sent_type() == 1);
    CHECK(atomic_load(&cu.sh->tx_cons) == 2 * (SS_RECORD_HEADER + 3) && !(ss_sock_status(&cu) & SS_ST_ERROR));
    /* A late reply must not send the queued echo from the withdrawn address. */
    arp_reply_from(GW + 1, 130800304);
    net_pass(net, 130800304);
    CHECK(nframes == 1 && dhcp_sent_type() == 1);
    CHECK(!net_address(net));
    CHECK(wakes > wakes_before && (ss_sock_status(&ct) & SS_ST_ERROR) &&
          (ss_sock_status(&ct) >> SS_ST_ERROR_SHIFT) == STCP_ERR_LINK_LOST);
    CHECK(!(ss_sock_status(&listener) & SS_ST_ERROR));
    CHECK(!net_tcp_accept(lis_s));
    net_sock_close(tcp2);
    accept_after_discovery(lis_s, dns_srv, 130800304);

    /* Reusing the address and IP ID must still require both fragments on the new lease. */
    ip_frame(frag, &flen, GW, ADDR, 17, 1, payload + 8, 4);
    net_rx(net, frag, flen, 130805000);
    net_pass(net, 130805000);
    CHECK(ss_sock_recvfrom(&cu, frag, sizeof frag, NULL, NULL) == -1);
    ip_frame(frag, &flen, GW, ADDR, 17, 0x2000, payload, 8);
    net_rx(net, frag, flen, 130805001);
    net_pass(net, 130805001);
    CHECK(ss_sock_recvfrom(&cu, frag, sizeof frag, NULL, NULL) == 4 && !memcmp(frag, "data", 4));
    net_sock_close(udp_s);

    /* TCP has allocated its rings but cannot schedule the SYN-ACK. The failed open must
     * return the only listener slot before the next association. */
    const size_t before = memory.bytes;
    memory.refuse_socket = true;
    CHECK(!net_tcp_connect(net, GW, 80, &so, 130809999));
    CHECK(memory.refused == 1 && memory.bytes == before);
    gateway_tcp(50001, 2222, 123, 0, 0x02, 65535, 130810000);
    memory.refuse_socket = false;
    CHECK(memory.refused == 2 && memory.bytes == before);
    memory.refused = 0;

    /* A second association starts when the allocator cannot supply DHCP's UDP socket.
     * No peer traffic or application command wakes the task to repair the failure. */
    net_link_down(net, 131000000);
    net_link_up(net, 132000000);
    nframes = 0;
    memory.limit = 0;
    net_dhcp_start(net, 132000000);
    CHECK(net_pass(net, 132000000) == 132125000);
    CHECK(net_pass(net, 132124999) == 132125000);
    CHECK(memory.refused == 1 && nframes == 0);
    CHECK(net_pass(net, 132125000) == 132375000);
    CHECK(memory.refused == 2 && nframes == 0);
    memory.limit = SIZE_MAX;
    CHECK(net_pass(net, 132374999) == 132375000 && nframes == 0);
    CHECK(net_pass(net, 132375000) == 132500000);
    accept_after_discovery(lis_s, dns_srv, 132375000);
    net_sock_close(lis_s);
    net_pass(net, 132380000);
    reorder_fini(&ro);
    net_destroy(net);
    CHECK(memory.bytes == 0);

    /* An allocation failure must leave the interface available to the next device. */
    memory.limit = 0;
    CHECK(!net_create(&env, &other, NULL));
    memory.limit = SIZE_MAX;
    net = net_create(&env, &other, NULL);
    CHECK(net && !net_address(net) && !net_dns_server(net));
    nframes = 0;
    net_dhcp_start(net, 0);
    net_pass(net, 0);
    CHECK(nframes == 1 && !memcmp(frames[find_udp_frame(67)] + 6, other.mac, 6));
    net_destroy(net);
    CHECK(memory.bytes == 0);
    nframes = 0;
}


/* The mDNS check sends wire datagrams through the normal Ethernet receive and transmit paths. */
#define MDNS_GROUP 0xe00000fbu
#define MDNS_PORT 5353u

static char discovery_log[128];

void os_log_ssh(void *context, const char *message)
{
    (void)context;
    snprintf(discovery_log, sizeof discovery_log, "%s", message);
}

static size_t dns_name_write(uint8_t *out, const char *name)
{
    size_t size = 0;
    while (*name) {
        size_t len = strcspn(name, ".");
        out[size++] = (uint8_t)len;
        memcpy(out + size, name, len);
        size += len;
        name += len + (name[len] == '.');
    }
    out[size++] = 0;
    return size;
}

/* DNS name compression keeps each pointer relative to the packet's header. */
static bool dns_name_read(const uint8_t *data, size_t len, size_t *offset, char out[256])
{
    size_t pos = *offset, used = 0;
    bool jumped = false;
    while (pos < len) {
        size_t label = data[pos++];
        if (!label) {
            if (!jumped)
                *offset = pos;
            out[used] = '\0';
            return true;
        }
        if ((label & 0xc0) == 0xc0 && pos < len) {
            size_t target = (label & 0x3f) * 256 + data[pos];
            if (target >= pos - 1)
                return false;
            if (!jumped)
                *offset = pos + 1;
            jumped = true;
            pos = target;
        } else {
            if (label > 63 || pos + label > len || used + label + 1 >= 256)
                return false;
            if (used)
                out[used++] = '.';
            memcpy(out + used, data + pos, label);
            used += label;
            pos += label;
        }
    }
    return false;
}

static void mdns_rx(const char *name, uint16_t type, uint16_t flags, uint64_t now)
{
    uint8_t dns[512] = {0}, udp[520], frame[554];
    const bool response = (flags & 0x8000u) != 0;
    wr16(dns + 2, flags);
    wr16(dns + (response ? 6 : 4), 1);
    size_t at = 12 + dns_name_write(dns + 12, name);
    wr16(dns + at, type);
    wr16(dns + at + 2, 1);
    at += 4;
    if (response) {
        wr32(dns + at, 120);
        wr16(dns + at + 4, 4);
        wr32(dns + at + 6, GW);
        at += 10;
    }
    size_t len;
    ip_frame(frame, &len, GW, MDNS_GROUP, 17, 0, udp, udp_dgram(udp, GW, MDNS_GROUP, MDNS_PORT, MDNS_PORT, dns, at));
    const uint8_t group_mac[] = {1, 0, 0x5e, 0, 0, 0xfb};
    memcpy(frame, group_mac, sizeof group_mac);
    net_rx(net, frame, len, now);
    net_rx_end(net, now);
}

static const uint8_t *mdns_frame(unsigned from, bool response, size_t *bytes)
{
    for (unsigned i = from; i < nframes; ++i) {
        const uint8_t *f = frames[i];
        if (frame_len[i] < 54 || f[23] != 17 || rd16(f + 34) != MDNS_PORT ||
            ((f[44] & 0x80u) != 0) != response)
            continue;
        CHECK(rd32(f + 30) == MDNS_GROUP && f[22] == 255);
        *bytes = frame_len[i] - 42;
        return f + 42;
    }
    return NULL;
}

static void mdns_check_records(const uint8_t *dns, size_t len, const char *host, bool goodbye, bool running)
{
    CHECK(dns != NULL && len >= 12);
    if (!dns || len < 12)
        return;
    unsigned need = 0;
    size_t at = 12;
    char instance[256];
    snprintf(instance, sizeof instance, "%.*s._ssh._tcp.local", (int)(strlen(host) - sizeof ".local" + 1), host);
    CHECK(rd16(dns + 4) == 0);
    unsigned records = rd16(dns + 6) + rd16(dns + 8) + rd16(dns + 10);
    for (unsigned i = 0; i < records; ++i) {
        char owner[256];
        if (!dns_name_read(dns, len, &at, owner) || at + 10 > len) {
            CHECK(0 && "DNS record header");
            return;
        }
        unsigned type = rd16(dns + at), cls = rd16(dns + at + 2), ttl = rd32(dns + at + 4);
        size_t bytes = rd16(dns + at + 8);
        at += 10;
        if (at + bytes > len) {
            CHECK(0 && "DNS record data");
            return;
        }
        CHECK((ttl == 0) == goodbye);
        size_t next = at;
        char target[256];
        if (type == 1 && !strcmp(owner, host)) {
            CHECK(bytes == 4 && rd32(dns + at) == ADDR && cls == 0x8001);
            need |= 1;
        } else if (type == 12 && !strcmp(owner, "_ssh._tcp.local")) {
            CHECK(cls == 1 && dns_name_read(dns, len, &next, target) && !strcmp(target, instance));
            need |= 2;
        } else if (type == 33 && !strcmp(owner, instance)) {
            CHECK(bytes > 6 && rd16(dns + at + 4) == 2222 && cls == 0x8001);
            next += 6;
            CHECK(dns_name_read(dns, len, &next, target) && !strcmp(target, host));
            need |= 4;
        } else if (type == 16 && !strcmp(owner, instance)) {
            char name[256];
            snprintf(name, sizeof name, "name=%.*s", (int)(strlen(host) - sizeof ".local" + 1), host);
            const char *txt[] = {name, "run=0123456789abcdef", "fp=SHA256:AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8"};
            for (unsigned item = 0; item < sizeof txt / sizeof txt[0]; ++item) {
                if (item == 1 && !running)
                    continue;
                size_t n = strlen(txt[item]);
                CHECK(next < at + bytes && dns[next] == n && next + 1 + n <= at + bytes &&
                      !memcmp(dns + next + 1, txt[item], n));
                next += 1 + n;
            }
            CHECK(next == at + bytes && cls == 0x8001);
            need |= 8;
        }
        at += bytes;
    }
    CHECK(need == 15 && at == len);
}

static void test_mdns(void)
{
    struct net_env env = {.alloc = xalloc, .release = xfree, .secret = {7, 0, 0, 0, 0, 0, 0, 0, 31}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 57344};
    memcpy(dev.mac, mac, sizeof mac);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    if (!net)
        return;
    uint8_t key[32];
    for (unsigned i = 0; i < sizeof key; ++i)
        key[i] = (uint8_t)i;
    char name[NET_SSH_NAME_MAX + 1];
    memset(name, 'a', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    char host[sizeof name + sizeof ".local" - 1];
    snprintf(host, sizeof host, "%s.local", name);
    CHECK(net_ssh_discovery(net, name, 2222, UINT64_C(0x0123456789abcdef), key));
    CHECK(net_pass(net, 0) == UINT64_MAX && nframes == 0);
    net_set_address(net, ADDR, 0xffffff00u, GW);
    uint64_t now = 0;
    uint64_t next = net_pass(net, now);
    size_t bytes = 0;
    unsigned before = 0;
    uint64_t last_probe = 0;
    unsigned probes = 0;
    do {
        const uint8_t *probe = mdns_frame(before, false, &bytes);
        if (probe) {
            CHECK(bytes >= 12 && rd16(probe + 4) == 2 && rd16(probe + 8) == 3);
            size_t at = 12;
            char owner[256];
            CHECK(dns_name_read(probe, bytes, &at, owner) && !strcmp(owner, host));
            CHECK(!last_probe || now - last_probe == 250000);
            last_probe = now;
            before = nframes;
            if (++probes == 3)
                break;
        }
        CHECK(next > now && next < 1000000);
        if (next <= now || next >= 1000000)
            break;
        now = next;
        next = net_pass(net, now);
    } while (true);
    CHECK(probes == 3 && !mdns_frame(0, true, &bytes));

    /* Simulate a station already using the name. The new claim restarts probing with -2. */
    mdns_rx(host, 1, 0x8400, now + 1);
    CHECK(strstr(discovery_log, "mDNS name conflict") != NULL);
    char effective[sizeof name];
    CHECK(net_ssh_hostname(net, NULL, effective));
    strcpy(name + sizeof name - 3, "-2");
    CHECK(!strcmp(effective, name));
    snprintf(host, sizeof host, "%s.local", name);
    next = net_pass(net, ++now);
    before = nframes;
    const uint8_t *announcement = NULL;
    probes = 0;
    const uint64_t announce_by = now + 1000000;
    while (next > now && next <= announce_by) {
        now = next;
        next = net_pass(net, now);
        if ((announcement = mdns_frame(before, true, &bytes)))
            break;
        if (mdns_frame(before, false, &bytes))
            ++probes;
        before = nframes;
    }
    CHECK(probes == 3);
    CHECK(announcement != NULL);
    mdns_check_records(announcement, bytes, host, false, true);

    /* Beyond the second announcement and its multicast rate limit, browse _ssh._tcp. */
    const uint64_t query_after = now + 2000001;
    while (next > now && next < query_after) {
        now = next;
        next = net_pass(net, now);
    }
    before = nframes;
    mdns_rx("_ssh._tcp.local", 12, 0, query_after);
    next = net_pass(net, query_after);
    CHECK(next >= query_after + 20000 && next <= query_after + 120000);
    net_pass(net, next);
    const uint8_t *answer = mdns_frame(before, true, &bytes);
    CHECK(answer != NULL);
    mdns_check_records(answer, bytes, host, false, true);

    /* Rename a claimed host. The old name gets a goodbye, then the new
     * host and service instance probe and announce with the same SSH identity. */
    static const char renamed[] = "test-rename";
    before = nframes;
    CHECK(net_ssh_hostname(net, renamed, effective) && !strcmp(effective, renamed));
    CHECK(net_control_pending(net));
    now = next + 1;
    next = net_pass(net, now);
    const uint8_t *withdrawal = mdns_frame(before, true, &bytes);
    CHECK(withdrawal != NULL);
    mdns_check_records(withdrawal, bytes, host, true, true);
    CHECK(net_ssh_hostname(net, NULL, effective) && !strcmp(effective, renamed));
    snprintf(host, sizeof host, "%s.local", renamed);
    before = nframes;
    announcement = NULL;
    const uint64_t renamed_by = now + 1000000;
    while (next > now && next <= renamed_by) {
        now = next;
        next = net_pass(net, now);
        if ((announcement = mdns_frame(before, true, &bytes)))
            break;
        before = nframes;
    }
    CHECK(announcement != NULL);
    mdns_check_records(announcement, bytes, host, false, true);

    /* Keep a truncated question pending at stop to exercise timeout and pbuf retirement. */
    mdns_rx("_ssh._tcp.local", 12, 0x0200, next + 1);
    before = nframes;
    net_ssh_discovery_stop(net);
    CHECK(net_control_pending(net));
    CHECK(net_pass(net, next + 1) == UINT64_MAX);
    const uint8_t *goodbye = mdns_frame(before, true, &bytes);
    CHECK(goodbye != NULL);
    mdns_check_records(goodbye, bytes, host, true, true);
    CHECK(!net_control_pending(net));
    net_destroy(net);
    nframes = 0;
}

/* The records of one DNS message that a check looks for: the first of a type and owner, with its data and class. */
struct mdns_record { bool found; unsigned cls, ttl; const uint8_t *data; size_t bytes; char target[256]; };
static void mdns_find(const uint8_t *dns, size_t len, unsigned type, const char *owner, struct mdns_record *out)
{
    size_t at = 12;
    *out = (struct mdns_record){0};
    const unsigned records = rd16(dns + 6) + rd16(dns + 8) + rd16(dns + 10);
    for (unsigned i = 0; i < records; ++i) {
        char name[256];
        if (!dns_name_read(dns, len, &at, name) || at + 10 > len)
            return;
        const unsigned t = rd16(dns + at);
        const size_t bytes = rd16(dns + at + 8);
        if (!out->found && t == type && !strcmp(name, owner)) {
            out->found = true;
            out->cls = rd16(dns + at + 2);
            out->ttl = rd32(dns + at + 4);
            out->data = dns + at + 10;
            out->bytes = bytes;
            size_t next = at + 10 + (type == 33 ? 6 : 0);
            if (type == 12 || type == 33)
                CHECK(dns_name_read(dns, len, &next, out->target));
        }
        at += 10 + bytes;
    }
}

/* From frame `from`: after the third probe, the first announcement (a response whose A record is not a goodbye), or NULL. */
static const uint8_t *mdns_announced(unsigned from, uint64_t *now, uint64_t *next, size_t *bytes)
{
    unsigned probes = 0;
    for (unsigned guard = 0; guard < 100; ++guard) {
        for (unsigned i = from; i < nframes; ++i) {
            const uint8_t *f = frames[i];
            if (frame_len[i] < 54 || f[23] != 17 || rd16(f + 34) != MDNS_PORT)
                continue;
            if (!(f[44] & 0x80u)) {
                ++probes;
                continue;
            }
            struct mdns_record a;
            *bytes = frame_len[i] - 42;
            mdns_find(f + 42, *bytes, 1, "bench.local", &a);
            if (probes >= 3 && a.found && a.ttl)
                return f + 42;
        }
        from = nframes;
        *now = *next;
        *next = net_pass(net, *now);
    }
    return NULL;
}

/* An application's service without SSH: the board's name answers, the service is announced under it, a second service
 * joins and a withdrawal leaves the other announced again, and a stop says goodbye to what is left. */
static void test_mdns_application(void)
{
    struct memory_budget memory = {.limit = SIZE_MAX};
    struct net_env env = {.alloc = budget_alloc, .release = budget_release, .ctx = &memory,
                          .secret = {7, 0, 0, 0, 0, 0, 0, 0, 31}};
    struct net_dev dev = {.ops = &ops, .mtu = 1500, .rx_burst = 57344};
    memcpy(dev.mac, mac, sizeof mac);
    net = net_create(&env, &dev, NULL);
    CHECK(net != NULL);
    if (!net)
        return;
    static const uint8_t text[] = {4, 'a', '=', 'b', 'c'};
    static const uint8_t split[] = {5, 'a'};
    CHECK(net_mdns_publish(net, "bench", "demo._tcp", 8080, text, sizeof text) == -1 &&
          net_mdns_publish(net, "bench", "_demo._icmp", 8080, text, sizeof text) == -1 &&
          net_mdns_publish(net, "bench", "_Demo._tcp", 8080, text, sizeof text) == -1 &&
          net_mdns_publish(net, "bench", "_a-service-name-too-long._tcp", 8080, text, sizeof text) == -1 &&
          net_mdns_publish(net, "bench", "_demo._tcp", 0, text, sizeof text) == -1 &&
          net_mdns_publish(net, "bench", "_demo._tcp", 8080, split, sizeof split) == -1 &&
          net_mdns_publish(net, "", "_demo._tcp", 8080, text, sizeof text) == -1);
    const int demo = net_mdns_publish(net, "bench", "_demo._tcp", 8080, text, sizeof text);
    CHECK(demo >= 0);
    CHECK(net_pass(net, 0) == UINT64_MAX && nframes == 0);       /* nothing leaves before an address */
    net_set_address(net, ADDR, 0xffffff00u, GW);
    uint64_t now = 0, next = net_pass(net, now);
    size_t bytes = 0;
    const uint8_t *announcement = mdns_announced(0, &now, &next, &bytes);
    CHECK(announcement != NULL);
    if (announcement) {
        struct mdns_record a, ptr, srv, txt, ssh;
        mdns_find(announcement, bytes, 1, "bench.local", &a);
        mdns_find(announcement, bytes, 12, "_demo._tcp.local", &ptr);
        mdns_find(announcement, bytes, 33, "bench._demo._tcp.local", &srv);
        mdns_find(announcement, bytes, 16, "bench._demo._tcp.local", &txt);
        mdns_find(announcement, bytes, 12, "_ssh._tcp.local", &ssh);
        CHECK(a.found && a.bytes == 4 && rd32(a.data) == ADDR && ptr.found && !strcmp(ptr.target, "bench._demo._tcp.local"));
        CHECK(srv.found && rd16(srv.data + 4) == 8080 && !strcmp(srv.target, "bench.local"));
        CHECK(txt.found && txt.bytes == sizeof text && !memcmp(txt.data, text, sizeof text) && !ssh.found);
    }
    /* SSH joins the same name, and both services are announced together, the second service under the same host. */
    uint8_t key[32] = {0};
    CHECK(net_ssh_discovery(net, "other-name", 2222, 0, key));
    char name[NET_SSH_NAME_MAX + 1];
    CHECK(net_ssh_hostname(net, NULL, name) && !strcmp(name, "bench"));
    announcement = mdns_announced(nframes, &now, &next, &bytes);
    CHECK(announcement != NULL);
    if (announcement) {
        struct mdns_record demo_ptr, ssh_ptr;
        mdns_find(announcement, bytes, 12, "_demo._tcp.local", &demo_ptr);
        mdns_find(announcement, bytes, 12, "_ssh._tcp.local", &ssh_ptr);
        CHECK(demo_ptr.found && ssh_ptr.found && !strcmp(ssh_ptr.target, "bench._ssh._tcp.local"));
    }
    /* The responder cannot allocate its interface after link recovery. Both publishers
     * keep their registrations and rely on the network task to probe the new address. */
    net_link_down(net, ++now);
    net_link_up(net, ++now);
    memory.limit = 0;
    net_set_address(net, ADDR + 1, 0xffffff00u, GW);
    next = net_pass(net, now);
    CHECK(memory.refused && next == now + 1000000);
    unsigned refused = memory.refused;
    CHECK(net_pass(net, now + 999999) == next && memory.refused == refused);
    CHECK(net_ssh_hostname(net, NULL, name) && !strcmp(name, "bench"));
    memory.limit = SIZE_MAX;
    /* Let the interface attach, then deny the first probe its next timer. */
    now += 1000000;
    net_pass(net, now);
    memory.limit = 0;
    now += 250000;
    next = net_pass(net, now);
    CHECK(memory.refused > refused && next == now + 1000000);
    memory.limit = SIZE_MAX;
    if (next == UINT64_MAX) {
        net_destroy(net);
        return;
    }
    announcement = mdns_announced(nframes, &now, &next, &bytes);
    CHECK(announcement != NULL);
    if (announcement) {
        struct mdns_record a, demo_ptr, ssh_srv;
        mdns_find(announcement, bytes, 1, "bench.local", &a);
        mdns_find(announcement, bytes, 12, "_demo._tcp.local", &demo_ptr);
        mdns_find(announcement, bytes, 33, "bench._ssh._tcp.local", &ssh_srv);
        CHECK(a.found && a.bytes == 4 && rd32(a.data) == ADDR + 1 && demo_ptr.found);
        CHECK(ssh_srv.found && ssh_srv.bytes >= 6 && rd16(ssh_srv.data + 4) == 2222);
    }
    /* The application's service goes: every record gets its goodbye, and the SSH listener is announced again. */
    unsigned before = nframes;
    net_mdns_unpublish(net, demo);
    CHECK(net_control_pending(net));
    now = next + 1;
    next = net_pass(net, now);
    const uint8_t *goodbye = mdns_frame(before, true, &bytes);
    CHECK(goodbye != NULL);
    if (goodbye) {
        struct mdns_record ptr;
        mdns_find(goodbye, bytes, 12, "bench._demo._tcp.local", &ptr);
        struct mdns_record srv;
        mdns_find(goodbye, bytes, 33, "bench._demo._tcp.local", &srv);
        CHECK(srv.found && srv.ttl == 0);
    }
    announcement = mdns_announced(before, &now, &next, &bytes);
    CHECK(announcement != NULL);
    if (announcement) {
        struct mdns_record demo_ptr, ssh_ptr;
        mdns_find(announcement, bytes, 12, "_demo._tcp.local", &demo_ptr);
        mdns_find(announcement, bytes, 12, "_ssh._tcp.local", &ssh_ptr);
        CHECK(!demo_ptr.found && ssh_ptr.found && ssh_ptr.ttl != 0);
    }
    /* The name alone, and every place taken: four services, then a refusal. */
    CHECK(net_mdns_publish(net, NULL, NULL, 0, NULL, 0) >= 0);
    CHECK(net_mdns_publish(net, NULL, "_a._udp", 1, NULL, 0) >= 0 && net_mdns_publish(net, NULL, "_b._udp", 2, NULL, 0) >= 0);
    CHECK(net_mdns_publish(net, NULL, "_c._udp", 3, NULL, 0) == -1);
    before = nframes;
    net_mdns_close(net);
    CHECK(net_control_pending(net));
    net_pass(net, next + 1);
    CHECK(mdns_frame(before, true, &bytes) != NULL);
    CHECK(!net_control_pending(net));
    net_destroy(net);
    CHECK(memory.bytes == 0);
    nframes = 0;
}

int main(void)
{
    test_reorder();
    test_reorder_amsdu();
    test_ring_indices();
    test_ring_threads();
    test_task();
    test_lwip_fragment_release();
    test_udp_fragments();
    test_idle_link();
    test_udp_reassembly();
    test_dns_config_and_expiry();
    test_dhcp_init_reboot();
    test_dhcp_schedule();
    test_first_dns_after_lease();
    test_link_loss_and_recovery();
    test_link_loss_frees_connections();
    test_close_sends_last_bytes();
    test_mdns();
    test_mdns_application();
    if (failures) {
        printf("FAIL: %d\n", failures);
        return 1;
    }
    printf("PASS: all\n");
    return 0;
}
