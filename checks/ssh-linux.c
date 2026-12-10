/* Host driver of the SSH engine (network/ssh) for checks/ssh.py: serves it on a TCP socket of the loopback interface
 * so that the host's OpenSSH client can connect. One thread, poll(2), no blocking call but poll.
 *
 *   ssh-linux --port-file FILE --authorized-keys FILE [--grace-ms N] [--window BYTES]
 *
 * The listening port is written to FILE once the socket listens. The authorized keys file is read at each
 * authentication. The engine's log lines go to standard error. */
#include "../network/ssh/ssh.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void *zalloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void release(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static int entropy(void *ctx, uint8_t out[32]) { (void)ctx; return getrandom(out, 32, 0) == 32; }

static const char *keys_path;
static uint8_t *keys;
static int authorized_keys(void *ctx, const uint8_t **data, size_t *n)
{
    (void)ctx;
    free(keys);
    keys = NULL;
    FILE *f = fopen(keys_path, "rb");
    if (!f) return 0;
    keys = malloc(1 << 20);
    size_t len = keys ? fread(keys, 1, 1 << 20, f) : 0;
    fclose(f);
    *data = keys;
    *n = len;
    return keys != NULL;
}
static void log_line(void *ctx, const char *line) { (void)ctx; fprintf(stderr, "ssh: %s\n", line); }

struct client {
    int fd;
    struct ssh_conn *conn;
    uint8_t pending[65536];     /* Bytes read and not yet taken by the engine. */
    size_t pending_off, pending_len;
    bool eof;
};

/* Moves bytes until nothing more moves; returns the connection's next deadline. */
static uint64_t service(struct client *k)
{
    for (;;) {
        bool moved = false;
        uint64_t t = now_us();
        if (k->pending_len) {
            size_t used = ssh_conn_input(k->conn, k->pending + k->pending_off, k->pending_len, t);
            k->pending_off += used;
            k->pending_len -= used;
            moved |= used > 0;
        }
        if (k->eof && !k->pending_len && !ssh_conn_done(k->conn)) ssh_conn_eof(k->conn, t);
        uint64_t next = ssh_conn_poll(k->conn, t);
        const uint8_t *out;
        size_t n = ssh_conn_output(k->conn, &out);
        if (n) {
            ssize_t sent = send(k->fd, out, n, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (sent > 0) { ssh_conn_sent(k->conn, (size_t)sent); moved = true; }
            else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { ssh_conn_eof(k->conn, t); k->eof = true; }
        }
        if (!moved) return next;
    }
}

int main(int argc, char **argv)
{
    const char *port_file = NULL;
    struct ssh_config config = { 0 };
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--port-file")) port_file = argv[i + 1];
        else if (!strcmp(argv[i], "--authorized-keys")) keys_path = argv[i + 1];
        else if (!strcmp(argv[i], "--grace-ms")) config.login_grace_us = strtoull(argv[i + 1], NULL, 10) * 1000;
        else if (!strcmp(argv[i], "--window")) config.channel_window = (uint32_t)strtoul(argv[i + 1], NULL, 10);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    if (!port_file || !keys_path) { fprintf(stderr, "usage: see the file's comment\n"); return 2; }
    struct ssh_env env = { zalloc, release, entropy, authorized_keys, log_line, NULL };
    struct ssh_server *server = ssh_server_create(&env, &config);
    if (!server) { fprintf(stderr, "server create failed\n"); return 1; }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t alen = sizeof a;
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) || listen(lfd, 8) || getsockname(lfd, (struct sockaddr *)&a, &alen)) {
        perror("listen");
        return 1;
    }
    FILE *pf = fopen(port_file, "w");
    if (!pf) { perror(port_file); return 1; }
    fprintf(pf, "%u\n", ntohs(a.sin_port));
    fclose(pf);

    struct client *clients[64] = { 0 };   /* The host check opens a few connections at a time. */
    for (;;) {
        struct pollfd fds[65];
        unsigned nfds = 0;
        uint64_t next = UINT64_MAX;
        fds[nfds++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        for (unsigned i = 0; i < 64; i++) {
            struct client *k = clients[i];
            if (!k) continue;
            uint64_t d = service(k);
            const uint8_t *out;
            size_t pending_out = ssh_conn_output(k->conn, &out);
            if ((ssh_conn_done(k->conn) && !pending_out) || (k->eof && ssh_conn_done(k->conn))) {
                close(k->fd);
                ssh_conn_free(k->conn);
                free(k);
                clients[i] = NULL;
                continue;
            }
            if (d < next) next = d;
            short ev = 0;
            if (!k->pending_len && !k->eof) ev |= POLLIN;
            if (pending_out) ev |= POLLOUT;
            fds[nfds++] = (struct pollfd){ .fd = k->fd, .events = ev };
        }
        int timeout = -1;
        if (next != UINT64_MAX) {
            uint64_t t = now_us();
            timeout = next <= t ? 0 : (int)((next - t + 999) / 1000);
        }
        if (poll(fds, nfds, timeout) < 0 && errno != EINTR) { perror("poll"); return 1; }
        if (fds[0].revents & POLLIN) {
            int fd = accept(lfd, NULL, NULL);
            unsigned slot = 0;
            while (slot < 64 && clients[slot]) slot++;
            if (fd >= 0 && slot < 64) {
                int one = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                fcntl(fd, F_SETFL, O_NONBLOCK);
                struct client *k = calloc(1, sizeof *k);
                k->fd = fd;
                k->conn = ssh_conn_open(server, now_us());
                clients[slot] = k;
            } else if (fd >= 0) close(fd);
        }
        for (unsigned i = 0, f = 1; i < 64; i++) {
            struct client *k = clients[i];
            if (!k || f >= nfds || fds[f].fd != k->fd) continue;
            short re = fds[f++].revents;
            if ((re & (POLLIN | POLLHUP | POLLERR)) && !k->pending_len && !k->eof) {
                ssize_t n = recv(k->fd, k->pending, sizeof k->pending, MSG_DONTWAIT);
                if (n > 0) { k->pending_off = 0; k->pending_len = (size_t)n; }
                else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) k->eof = true;
            }
        }
    }
}
