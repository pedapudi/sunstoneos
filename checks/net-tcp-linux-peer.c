/* The Linux end of checks/net-tcp-linux.py: a static program that runs as the guest's only process, under a stock
 * Linux kernel in QEMU, and serves the SunstoneOS TCP's interoperability tests with Linux's own TCP.
 *
 * It listens on port 5001. Each connection sends one command line:
 *   SINK n            read n bytes, check them against the pattern, answer "OK n errors" and close
 *   SOURCE n          send n bytes of the pattern, then close, and read until the peer's FIN
 *   ECHO count size   echo count messages of size bytes
 *   CONNECT port n    connect to the host at port, send n bytes of the pattern, close, read until its FIN
 *   CC name           make name (cubic, bbr) the congestion control of the connections that follow; answer "OK name"
 * After each transfer it prints the kernel's TCP_INFO and congestion control for that connection on the console as
 * one "INFO" line. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint8_t pattern(uint64_t off) { return (uint8_t)((off * 2654435761u) >> 13 ^ off >> 9); }

static void info(int fd, const char *what, unsigned long long bytes, unsigned long long errors)
{
    struct tcp_info t;
    socklen_t len = sizeof t;
    memset(&t, 0, sizeof t);
    getsockopt(fd, IPPROTO_TCP, TCP_INFO, &t, &len);
    char cc[16] = "";
    socklen_t cl = sizeof cc - 1;
    getsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, cc, &cl);
    printf("INFO %s cc=%s bytes=%llu errors=%llu sack=%d ts=%d wscale=%d snd_wscale=%u rcv_wscale=%u snd_mss=%u "
           "rcv_mss=%u total_retrans=%u reordering=%u dsack_dups=%u rcv_ooopack=%u rtt_us=%u lost=%u "
           "reord_seen=%u segs_out=%u segs_in=%u delivery_rate=%llu\n",
           what, cc, bytes, errors, !!(t.tcpi_options & TCPI_OPT_SACK), !!(t.tcpi_options & TCPI_OPT_TIMESTAMPS),
           !!(t.tcpi_options & TCPI_OPT_WSCALE), t.tcpi_snd_wscale, t.tcpi_rcv_wscale, t.tcpi_snd_mss,
           t.tcpi_rcv_mss, t.tcpi_total_retrans, t.tcpi_reordering, t.tcpi_dsack_dups, t.tcpi_rcv_ooopack,
           t.tcpi_rtt, t.tcpi_lost, t.tcpi_reord_seen, t.tcpi_segs_out, t.tcpi_segs_in,
           (unsigned long long)t.tcpi_delivery_rate);
    fflush(stdout);
}

static int readline(int fd, char *buf, size_t n)
{
    size_t i = 0;
    while (i + 1 < n) {
        ssize_t r = read(fd, buf + i, 1);
        if (r <= 0)
            return -1;
        if (buf[i] == '\n')
            break;
        i++;
    }
    buf[i] = 0;
    return (int)i;
}

static unsigned long long sink(int fd, unsigned long long n, unsigned long long *errors)
{
    static uint8_t buf[65536];
    unsigned long long got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r <= 0)
            break;
        for (ssize_t i = 0; i < r; i++)
            *errors += buf[i] != pattern(got + (unsigned long long)i);
        got += (unsigned long long)r;
    }
    return got;
}

static unsigned long long source(int fd, unsigned long long n)
{
    static uint8_t buf[65536];
    unsigned long long sent = 0;
    while (sent < n) {
        size_t k = n - sent < sizeof buf ? (size_t)(n - sent) : sizeof buf;
        for (size_t i = 0; i < k; i++)
            buf[i] = pattern(sent + i);
        ssize_t w = write(fd, buf, k);
        if (w <= 0)
            break;
        sent += (unsigned long long)w;
    }
    return sent;
}

static void drain_to_eof(int fd)
{
    char b[4096];
    while (read(fd, b, sizeof b) > 0)
        ;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(5001)};
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 8)) {
        printf("PEER-FAIL bind %d\n", errno);
        return 1;
    }
    printf("PEER-READY\n");
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int fd = accept(ls, (struct sockaddr *)&from, &fl);
        if (fd < 0)
            continue;
        char line[256];
        if (readline(fd, line, sizeof line) < 0) {
            close(fd);
            continue;
        }
        unsigned long long n = 0, errors = 0, count = 0, size = 0;
        unsigned port = 0;
        char name[16];
        if (sscanf(line, "CC %15s", name) == 1) {
            /* The system default applies to the listening socket's later connections and to new sockets. */
            FILE *f = fopen("/proc/sys/net/ipv4/tcp_congestion_control", "w");
            bool ok = f && fputs(name, f) >= 0;
            ok = f && fclose(f) == 0 && ok;
            char reply[64];
            int k = snprintf(reply, sizeof reply, "%s %s\n", ok ? "OK" : "FAIL", name);
            if (write(fd, reply, (size_t)k) != k)
                printf("PEER-FAIL reply\n");
            printf("PEER-CC %s %s\n", name, ok ? "set" : "refused");
            shutdown(fd, SHUT_WR);
            drain_to_eof(fd);
        } else if (sscanf(line, "SINK %llu", &n) == 1) {
            unsigned long long got = sink(fd, n, &errors);
            char reply[128];
            int k = snprintf(reply, sizeof reply, "OK %llu %llu\n", got, errors);
            if (write(fd, reply, (size_t)k) != k)
                printf("PEER-FAIL reply\n");
            info(fd, "sink", got, errors);
            shutdown(fd, SHUT_WR);
            drain_to_eof(fd);
        } else if (sscanf(line, "SOURCE %llu", &n) == 1) {
            unsigned long long sent = source(fd, n);
            shutdown(fd, SHUT_WR);
            drain_to_eof(fd);
            info(fd, "source", sent, 0);
        } else if (sscanf(line, "ECHO %llu %llu", &count, &size) == 2) {
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            static uint8_t buf[65536];
            for (unsigned long long i = 0; i < count; i++) {
                size_t have = 0;
                while (have < size) {
                    ssize_t r = read(fd, buf + have, size - have);
                    if (r <= 0)
                        break;
                    have += (size_t)r;
                }
                if (have < size || write(fd, buf, size) != (ssize_t)size)
                    break;
            }
            info(fd, "echo", count * size, 0);
            shutdown(fd, SHUT_WR);
            drain_to_eof(fd);
        } else if (sscanf(line, "CONNECT %u %llu", &port, &n) == 2) {
            int c = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                                     .sin_addr.s_addr = from.sin_addr.s_addr};
            if (write(fd, "OK\n", 3) != 3 || connect(c, (struct sockaddr *)&to, sizeof to)) {
                printf("PEER-FAIL connect %d\n", errno);
            } else {
                unsigned long long sent = source(c, n);
                shutdown(c, SHUT_WR);
                drain_to_eof(c);
                info(c, "connect", sent, 0);
            }
            close(c);
            drain_to_eof(fd);
        }
        close(fd);
    }
}
