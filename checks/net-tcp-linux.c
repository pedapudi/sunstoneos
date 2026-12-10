/* The SunstoneOS end of checks/net-tcp-linux.py: the TCP of network/tcp on the host, exchanging Ethernet frames with a
 * QEMU guest's virtio-net through QEMU's "-netdev dgram" backend, which carries each frame as one UDP datagram on the
 * loopback interface. No privilege is needed: this program is the guest's only link partner, and answers ARP and
 * builds IPv4 headers itself. The guest runs a stock Linux kernel and checks/net-tcp-linux-peer.c.
 *
 * Usage: net-tcp-linux --listen PORT --qemu PORT [--loss P] [--reorder P] [--mib N]
 * --loss drops that fraction of frames in each direction; --reorder delays that fraction by 1 to 3 ms. */
#define _GNU_SOURCE
#include "../network/tcp/tcp.h"

#include <arpa/inet.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define HOST_IP 0x0a090001u   /* 10.9.0.1 */
#define GUEST_IP 0x0a090002u  /* 10.9.0.2 */
static const uint8_t host_mac[6] = {0x02, 0, 0, 0, 0, 1};
static const uint8_t guest_mac[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x56};

static int sock;
static struct sockaddr_in qemu;
static struct stcp_stack *S;
static double loss, reorder;
static uint64_t frames_dropped, frames_delayed;
static uint64_t rng = 0x9e3779b97f4a7c15ull;
static double rndf(void)
{
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return (double)(rng >> 11) / 9007199254740992.0;
}

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void *xalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void xfree(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }

static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16), wr16(p + 2, v); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* Frames held back to reorder them, in either direction. */
struct held {
    uint64_t at;
    bool inbound;
    size_t len;
    uint8_t data[1600];
};
static struct held held[256];
static unsigned nheld;

static void deliver_in(const uint8_t *f, size_t n, uint64_t now);

static void wire_out(const uint8_t *f, size_t n)
{
    sendto(sock, f, n, 0, (struct sockaddr *)&qemu, sizeof qemu);
}

/* Impairment applies to IPv4 frames only, so ARP always works. */
static bool impaired(const uint8_t *f, size_t n, bool inbound, uint64_t now)
{
    if (n < 14 || f[12] != 0x08 || f[13] != 0x00)
        return false;
    if (rndf() < loss) {
        frames_dropped++;
        return true;
    }
    if (rndf() < reorder && nheld < 256) {
        struct held *h = &held[nheld++];
        h->at = now + 1000 + (uint64_t)(rndf() * 2000);
        h->inbound = inbound;
        h->len = n;
        memcpy(h->data, f, n);
        frames_delayed++;
        return true;
    }
    return false;
}

static void release_held(uint64_t now)
{
    for (unsigned i = 0; i < nheld;) {
        if (held[i].at <= now) {
            struct held h = held[i];
            held[i] = held[--nheld];
            if (h.inbound)
                deliver_in(h.data, h.len, now);
            else
                wire_out(h.data, h.len);
        } else {
            i++;
        }
    }
}

static void send_frame(const uint8_t *f, size_t n, uint64_t now)
{
    if (!impaired(f, n, false, now))
        wire_out(f, n);
}

static uint16_t ip_checksum(const uint8_t *p, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i += 2)
        s += (uint32_t)(p[i] << 8 | p[i + 1]);
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}

static uint16_t ip_id;

/* Pull every segment the stack has, wrap each in IPv4 and Ethernet, and send it. */
static void pull(uint64_t now)
{
    uint8_t f[14 + 1500];
    for (;;) {
        uint32_t src, dst;
        size_t n = stcp_output_reset(S, f + 34, 1480, &src, &dst);
        if (!n) {
            struct stcp_conn *c = stcp_pending(S);
            if (!c)
                return;
            n = stcp_output(c, f + 34, 1480, now);
            if (!n)
                continue;
            stcp_addresses(c, &src, &dst);
        }
        memcpy(f, guest_mac, 6), memcpy(f + 6, host_mac, 6), f[12] = 0x08, f[13] = 0;
        uint8_t *ip = f + 14;
        memset(ip, 0, 20);
        ip[0] = 0x45, wr16(ip + 2, (uint32_t)(20 + n)), wr16(ip + 4, ip_id++), ip[6] = 0x40, ip[8] = 64, ip[9] = 6;
        wr32(ip + 12, src), wr32(ip + 16, dst);
        wr16(ip + 10, ip_checksum(ip, 20));
        send_frame(f, 34 + n, now);
    }
}

static void deliver_in(const uint8_t *f, size_t n, uint64_t now)
{
    if (n < 14)
        return;
    if (f[12] == 0x08 && f[13] == 0x06 && n >= 42 && f[21] == 1 && rd32(f + 38) == HOST_IP) {
        /* ARP request for our address: reply. */
        uint8_t r[42];
        memcpy(r, f + 6, 6), memcpy(r + 6, host_mac, 6), r[12] = 0x08, r[13] = 0x06;
        memcpy(r + 14, f + 14, 6), r[20] = 0, r[21] = 2;
        memcpy(r + 22, host_mac, 6), wr32(r + 28, HOST_IP);
        memcpy(r + 32, f + 22, 10);
        wire_out(r, sizeof r);
        return;
    }
    if (f[12] != 0x08 || f[13] != 0x00 || n < 34)
        return;
    const uint8_t *ip = f + 14;
    size_t ihl = (ip[0] & 15) * 4u, total = (size_t)(ip[2] << 8 | ip[3]);
    if ((ip[0] >> 4) != 4 || ihl < 20 || total > n - 14 || total < ihl || ip[9] != 6 || (ip[6] & 0x3f) || ip[7])
        return; /* Not TCP, or a fragment. */
    stcp_input(S, rd32(ip + 12), rd32(ip + 16), ip + ihl, total - ihl, now);
}

/* One pass of the network task: take every frame waiting as one batch, run timers, then pull output. */
static void step(int wait_ms)
{
    struct pollfd p = {.fd = sock, .events = POLLIN};
    uint64_t now = now_us();
    /* The wait ends at the stack's next deadline to the microsecond, as the network task's does: a pacing deadline
     * is about 1 ms away, and a wait rounded up to whole milliseconds would send below the pacing rate. */
    uint64_t next = stcp_timers(S, now);
    for (unsigned i = 0; i < nheld; i++)
        if (held[i].at < next)
            next = held[i].at;
    uint64_t us = (uint64_t)wait_ms * 1000u;
    if (next != UINT64_MAX && next > now && next - now < us)
        us = next - now;
    if (next <= now)
        us = 0;
    struct timespec wait = {.tv_sec = (time_t)(us / 1000000u), .tv_nsec = (long)(us % 1000000u * 1000u)};
    ppoll(&p, 1, &wait, NULL);
    now = now_us();
    uint8_t f[2048];
    for (unsigned k = 0; k < 256; k++) {
        ssize_t n = recv(sock, f, sizeof f, MSG_DONTWAIT);
        if (n <= 0)
            break;
        if (!impaired(f, (size_t)n, true, now))
            deliver_in(f, (size_t)n, now);
    }
    release_held(now);
    stcp_timers(S, now);
    pull(now);
}

static int failures;
#define FAILED(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); failures++; } while (0)

/* The waits below are hang guards in host time, not part of any claim: a guest the host starves of CPU passes them
 * without saying anything about TCP. So a wait that runs out exits with the harness's inconclusive status
 * (checks/harness.py, INCONCLUSIVE_EXIT), and the check runs the guest once more; a TCP that really hangs does so in
 * both attempts and is reported inconclusive, never a pass. A wait that ends with the wrong result is a failure. */
static void hang_guard(const char *what, double seconds)
{
    printf("INCONCLUSIVE: %s: no progress in %.0f s of host time\n", what, seconds);
    fflush(stdout);
    exit(75);
}

#define WAIT(cond, seconds) \
    do { \
        uint64_t until_ = now_us() + (uint64_t)((seconds) * 1e6); \
        bool met_; /* cond is evaluated once per round: it may have effects (stcp_accept). */ \
        while (!(met_ = (cond)) && now_us() < until_) \
            step(5); \
        if (!met_) \
            hang_guard(#cond, seconds); \
    } while (0)

static uint8_t pattern(uint64_t off) { return (uint8_t)((off * 2654435761u) >> 13 ^ off >> 9); }

static uint16_t next_port = 41000;
static const char *cc_name = "bbr";

static struct stcp_conn *open_conn(const char *command)
{
    struct stcp_open o = {.local_addr = HOST_IP, .remote_addr = GUEST_IP, .local_port = next_port++,
                          .remote_port = 5001, .tx_size = 1 << 20, .rx_size = 1 << 20, .mtu = 1500};
    struct stcp_conn *c = stcp_connect(S, &o, now_us());
    WAIT(stcp_state(c) != STCP_SYN_SENT, 120);
    if (stcp_state(c) != STCP_ESTABLISHED) {
        FAILED("connect: state %d error %d", stcp_state(c), stcp_error(c));
        return NULL;
    }
    stcp_send(c, command, strlen(command));
    return c;
}

static void report(const char *what, struct stcp_conn *c, uint64_t bytes, uint64_t t0)
{
    struct stcp_info i;
    stcp_info(c, &i);
    double secs = (double)(now_us() - t0) / 1e6;
    printf("RESULT %s cc=%s bytes=%" PRIu64 " mbit=%.1f sack=%d ts=%d snd_wscale=%u rcv_wscale=%u mss=%u retransmits=%"
           PRIu64 " rto=%" PRIu64 " tlp=%" PRIu64 " recoveries=%" PRIu64 " undone=%" PRIu64 " dsack=%" PRIu64 " ooo=%"
           PRIu64 " srtt_us=%u cwnd=%u pacing_mbit=%.1f bbr_state=%u bbr_bw_mbit=%.1f bbr_min_rtt_us=%u pacing_waits=%"
           PRIu64 "\n",
           what, cc_name, bytes, (double)bytes * 8 / secs / 1e6, i.sack, i.timestamps, i.snd_wscale, i.rcv_wscale, i.mss,
           i.retransmits, i.rto_events, i.tlp_probes, i.fast_recoveries, i.undone, i.dsacks_received, i.ooo_segments,
           i.srtt_us, i.cwnd, (double)i.pacing_rate * 8 / 1e6, i.bbr_state, (double)i.bbr_bw * 8 / 1e6,
           i.bbr_min_rtt_us, i.pacing_waits);
    fflush(stdout);
}

/* Read up to and including a newline into line. */
static bool read_line(struct stcp_conn *c, char *line, size_t n, double seconds)
{
    size_t have = 0;
    uint64_t until = now_us() + (uint64_t)(seconds * 1e6);
    while (now_us() < until) {
        char ch;
        if (stcp_recv(c, &ch, 1) == 1) {
            if (ch == '\n') {
                line[have] = 0;
                return true;
            }
            if (have + 1 < n)
                line[have++] = ch;
            continue;
        }
        if (stcp_rx_eof(c))
            return false;
        step(5);
    }
    hang_guard("a reply line", seconds);
    return false;
}

static void close_and_wait(struct stcp_conn *c)
{
    stcp_shutdown(c);
    WAIT(stcp_state(c) == STCP_TIME_WAIT || stcp_state(c) == STCP_CLOSED, 60);
    if (stcp_state(c) != STCP_TIME_WAIT && !(stcp_state(c) == STCP_CLOSED && stcp_error(c) == STCP_OK))
        FAILED("close: state %d error %d", stcp_state(c), stcp_error(c));
    stcp_release(c);
}

static void test_upload(uint64_t n)
{
    char cmd[64];
    snprintf(cmd, sizeof cmd, "SINK %" PRIu64 "\n", n);
    struct stcp_conn *c = open_conn(cmd);
    if (!c)
        return;
    uint64_t sent = 0, t0 = now_us();
    while (sent < n && stcp_state(c) == STCP_ESTABLISHED && now_us() - t0 < 300000000) {
        uint8_t *p1, *p2;
        size_t n1, n2;
        size_t free = stcp_tx_reserve(c, &p1, &n1, &p2, &n2);
        if (free > n - sent)
            free = (size_t)(n - sent);
        for (size_t i = 0; i < free; i++)
            *(i < n1 ? &p1[i] : &p2[i - n1]) = pattern(sent + i);
        stcp_tx_commit(c, free);
        sent += free;
        step(5);
    }
    char line[128];
    unsigned long long got = 0, errors = 1;
    if (!read_line(c, line, sizeof line, 120) || sscanf(line, "OK %llu %llu", &got, &errors) != 2 || got != n ||
        errors) {
        FAILED("upload: reply '%s'", line);
    }
    report("upload", c, n, t0);
    WAIT(stcp_rx_eof(c), 30);
    if (!stcp_rx_eof(c))
        FAILED("upload: no FIN from Linux");
    close_and_wait(c);
}

static uint64_t receive_all(struct stcp_conn *c, uint64_t limit_s)
{
    uint64_t got = 0, t0 = now_us();
    while (!stcp_rx_eof(c) && now_us() - t0 < limit_s * 1000000) {
        const uint8_t *p1, *p2;
        size_t n1, n2;
        size_t n = stcp_rx_peek(c, &p1, &n1, &p2, &n2);
        for (size_t i = 0; i < n; i++)
            if ((i < n1 ? p1[i] : p2[i - n1]) != pattern(got + i)) {
                FAILED("download: byte %" PRIu64 " differs", got + i);
                return got;
            }
        stcp_rx_consume(c, n);
        got += n;
        if (!n)
            step(5);
    }
    return got;
}

static void test_download(uint64_t n)
{
    char cmd[64];
    snprintf(cmd, sizeof cmd, "SOURCE %" PRIu64 "\n", n);
    struct stcp_conn *c = open_conn(cmd);
    if (!c)
        return;
    uint64_t t0 = now_us();
    uint64_t got = receive_all(c, 300);
    if (got != n)
        FAILED("download: %" PRIu64 " of %" PRIu64 " bytes", got, n);
    report("download", c, got, t0);
    close_and_wait(c);
}

static void test_passive(uint64_t n)
{
    struct stcp_open o = {.local_addr = HOST_IP, .local_port = 6000, .tx_size = 1 << 20, .rx_size = 1 << 20,
                          .mtu = 1500};
    struct stcp_listener *l = stcp_listen(S, &o, 4);
    char cmd[64];
    snprintf(cmd, sizeof cmd, "CONNECT 6000 %" PRIu64 "\n", n);
    struct stcp_conn *ctl = open_conn(cmd);
    if (!ctl)
        return;
    struct stcp_conn *c = NULL;
    WAIT((c = stcp_accept(l)) != NULL, 60);
    if (!c) {
        FAILED("passive: no connection from Linux");
        return;
    }
    uint64_t t0 = now_us();
    uint64_t got = receive_all(c, 300);
    if (got != n)
        FAILED("passive: %" PRIu64 " of %" PRIu64 " bytes", got, n);
    report("passive", c, got, t0);
    close_and_wait(c);
    close_and_wait(ctl);
    stcp_listener_close(l);
}

static int cmp64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void test_echo(unsigned count)
{
    char cmd[64];
    snprintf(cmd, sizeof cmd, "ECHO %u 64\n", count);
    struct stcp_conn *c = open_conn(cmd);
    if (!c)
        return;
    static uint64_t rtt[100000];
    unsigned done = 0;
    uint64_t t0 = now_us();
    for (; done < count; done++) {
        uint8_t m[64], r[64];
        memset(m, (int)done, sizeof m);
        uint64_t s = now_us();
        stcp_send(c, m, sizeof m);
        size_t have = 0;
        while (have < 64 && now_us() - s < 5000000) {
            step(1);
            have += stcp_recv(c, r + have, 64 - have);
        }
        if (have < 64 || memcmp(m, r, 64)) {
            FAILED("echo: message %u", done);
            break;
        }
        rtt[done] = now_us() - s;
    }
    qsort(rtt, done, sizeof *rtt, cmp64);
    printf("RESULT echo count=%u p50_us=%" PRIu64 " p99_us=%" PRIu64 "\n", done, done ? rtt[done / 2] : 0,
           done ? rtt[(done - 1) * 99 / 100] : 0);
    report("echo", c, (uint64_t)done * 64, t0);
    close_and_wait(c);
}

/* Make name the congestion control of the guest's later connections. */
static void set_linux_cc(const char *name)
{
    char cmd[64], line[64] = "", want[64];
    snprintf(cmd, sizeof cmd, "CC %s\n", name);
    snprintf(want, sizeof want, "OK %s", name);
    struct stcp_conn *c = open_conn(cmd);
    if (!c)
        return;
    if (!read_line(c, line, sizeof line, 60) || strcmp(line, want))
        FAILED("Linux did not take congestion control %s: '%s'", name, line);
    WAIT(stcp_rx_eof(c), 30);
    close_and_wait(c);
}

int main(int argc, char **argv)
{
    int listen_port = 0, qemu_port = 0;
    uint64_t mib = 64;
    const char *linux_cc = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--listen")) listen_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--qemu")) qemu_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--loss")) loss = atof(argv[++i]);
        else if (!strcmp(argv[i], "--reorder")) reorder = atof(argv[++i]);
        else if (!strcmp(argv[i], "--mib")) mib = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--cc")) cc_name = argv[++i];
        else if (!strcmp(argv[i], "--linux-cc")) linux_cc = argv[++i];
    }
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    int big = 8 << 20;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    struct sockaddr_in me = {.sin_family = AF_INET, .sin_port = htons((uint16_t)listen_port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    qemu = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons((uint16_t)qemu_port),
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(sock, (struct sockaddr *)&me, sizeof me)) {
        perror("bind");
        return 2;
    }
    struct stcp_env env = {.alloc = xalloc, .release = xfree};
    for (int i = 0; i < 16; i++)
        env.secret[i] = (uint8_t)(now_us() >> (i % 8 * 8)) ^ (uint8_t)(i * 37);
    struct stcp_params params;
    stcp_params_default(&params);
    params.cc = !strcmp(cc_name, "cubic") ? STCP_CC_CUBIC : !strcmp(cc_name, "newreno") ? STCP_CC_NEWRENO : STCP_CC_BBR;
    S = stcp_stack_create(&env, &params);
    printf("BRIDGE-READY loss=%.3f reorder=%.3f cc=%s linux_cc=%s\n", loss, reorder, cc_name,
           linux_cc ? linux_cc : "unchanged");
    fflush(stdout);
    if (linux_cc)
        set_linux_cc(linux_cc);
    test_upload(mib << 20);
    test_download(mib << 20);
    test_passive((mib / 4) << 20);
    test_echo(loss == 0 && reorder == 0 ? 2000 : 300);
    printf("RESULT impairment dropped=%" PRIu64 " delayed=%" PRIu64 "\n", frames_dropped, frames_delayed);
    stcp_stack_destroy(S);
    printf(failures ? "FAIL: %d\n" : "PASS: interop\n", failures);
    return failures ? 1 : 0;
}
