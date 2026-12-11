/* The time client and the OS's UTC clock on the host (checks/sntp.py). A modeled server keeps UTC as the counter plus an
 * offset, optionally running at another rate; the network's one-way delays are set per exchange. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../network/sntp.h"
#include "../include/wallclock.h"

int wallclock_model_clock_gettime(clockid_t id, struct timespec *ts);
int wallclock_model_clock_getres(clockid_t id, struct timespec *res);

#define HZ 24000000u
static _Atomic uint64_t ticks;
void wallclock_model_counter(uint64_t *t, uint64_t *hz) { *t = atomic_load(&ticks), *hz = HZ; }
static uint64_t now_us;
static void at(uint64_t us) { now_us = us, atomic_store(&ticks, us * 24u); }

static unsigned changes;
void os_time_changed(void) { changes++; }

static uint64_t seed = 0x9e3779b97f4a7c15u;
static uint32_t random32(void) { seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17; return (uint32_t)seed; }

/* The server: UTC = counter time + offset + rate. 2026-12-10 is 1,796,860,800 s after 1970. */
static int64_t server_offset = INT64_C(1796860800) * 1000000000;
static int64_t server_ppb;
static int64_t server_ns(uint64_t mono_ns) { return (int64_t)mono_ns + server_offset + (int64_t)((__int128)mono_ns * server_ppb / 1000000000); }
static int64_t error_now(void) { return wallclock_utc_ns(now_us * 1000u) - server_ns(now_us * 1000u); }
static uint64_t mag(int64_t v) { return v < 0 ? -(uint64_t)v : (uint64_t)v; }

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v; }
static void put_ntp(uint8_t *p, int64_t unix_ns)
{
    const int64_t seconds = unix_ns / 1000000000 + INT64_C(2208988800);
    put32(p, (uint32_t)seconds);
    put32(p + 4, (uint32_t)((((uint64_t)(unix_ns % 1000000000)) << 32) / 1000000000u));
}

/* What a reply differs in, for the validation cases. */
struct twist { uint8_t first, stratum; int origin, transmit_zero, port, addr, short_reply, copy; uint32_t root_delay, root_dispersion; const char *kiss; };
static uint32_t server_addr = 0x0a000001u, declared_addr = 0x0a000002u;

static enum sntp_reply_result exchange_twisted(struct sntp *s, uint64_t up_us, uint64_t down_us, const struct twist *w)
{
    uint8_t q[SNTP_PACKET], r[SNTP_PACKET] = {0};
    uint32_t addr;
    uint16_t port;
    if (sntp_due(s) > now_us)
        at(sntp_due(s));
    assert(sntp_request(s, now_us, q, &addr, &port));
    assert(q[0] == 0x23);
    for (unsigned i = 1; i < 40; i++)
        assert(!q[i]);
    const uint64_t t1 = now_us;
    const int64_t t2 = server_ns((t1 + up_us) * 1000u), t3 = t2 + 50000;
    r[0] = w && w->first ? w->first : 0x24;
    r[1] = w && w->kiss ? 0 : w && w->stratum ? w->stratum : 2;
    r[2] = 6;                         /* poll exponent, 64 s */
    r[3] = (uint8_t)(int8_t)-20;       /* precision exponent, 954 ns rounded up */
    put32(r + 4, w ? w->root_delay : 0x00000400u);     /* 15.6 ms */
    put32(r + 8, w ? w->root_dispersion : 0x00000100u);
    memcpy(r + 12, w && w->kiss ? w->kiss : "GPS ", 4);
    put_ntp(r + 16, t2 - 1000000000);
    memcpy(r + 24, q + 40, 8);
    if (w && w->origin)
        r[31] ^= 1;
    put_ntp(r + 32, t2);
    put_ntp(r + 40, t3);
    if (w && w->transmit_zero)
        memset(r + 40, 0, 8);
    at(t1 + up_us + 50 + down_us);
    const uint32_t from = w && w->addr ? addr + 1 : addr;
    const uint16_t from_port = (uint16_t)(w && w->port ? port + 1 : port);
    enum sntp_reply_result result = sntp_reply(s, from, from_port, r, w && w->short_reply ? 47 : SNTP_PACKET, now_us);
    if (w && w->copy)
        result = sntp_reply(s, from, from_port, r, SNTP_PACKET, now_us);
    return result;
}
static enum sntp_reply_result exchange(struct sntp *s, uint64_t up_us, uint64_t down_us)
{
    return exchange_twisted(s, up_us, down_us, NULL);
}

static void before_sync(void)
{
    struct timespec real, mono, res;
    at(12345678);
    assert(!wallclock_model_clock_gettime(CLOCK_REALTIME, &real) && !wallclock_model_clock_gettime(CLOCK_MONOTONIC, &mono));
    /* The epoch plus uptime. */
    assert(real.tv_sec == 12 && real.tv_nsec == 345678000 && mono.tv_sec == real.tv_sec && mono.tv_nsec == real.tv_nsec);
    errno = 0;
    assert(wallclock_model_clock_gettime(12345, &real) == -1 && errno == EINVAL);
    assert(!wallclock_model_clock_getres(CLOCK_REALTIME, &res) && res.tv_sec == 0 && res.tv_nsec == 42);
    struct ss_time_status st;
    wallclock_status_at(now_us * 1000u, &st);
    assert(!st.synchronized && st.max_error_ns == UINT64_MAX && st.source == SS_TIME_SOURCE_NONE && !st.steps);
}

/* Servers: none means no request; DHCP's lead the declared one; the same list again changes nothing. */
static void servers(struct sntp *s)
{
    sntp_init(s, random32);
    assert(sntp_due(s) == UINT64_MAX);
    sntp_online(s, 1, now_us);
    assert(sntp_due(s) == UINT64_MAX);   /* no server: no request, and the clock stays unsynchronized */
    sntp_servers(s, SS_TIME_SOURCE_DECLARED, &declared_addr, 1, 41723, now_us);
    assert(sntp_due(s) == now_us && s->server[0].port == 41723);
    const uint32_t dhcp[2] = {server_addr, 0};
    sntp_servers(s, SS_TIME_SOURCE_DHCP, dhcp, 2, SNTP_PORT, now_us);
    assert(s->count == 2 && s->server[0].addr == server_addr && s->server[0].port == SNTP_PORT &&
           s->server[1].addr == declared_addr);
    uint8_t q[SNTP_PACKET];
    uint32_t addr;
    uint16_t port;
    assert(sntp_request(s, now_us, q, &addr, &port) && addr == server_addr && port == SNTP_PORT);
    const uint64_t next = sntp_due(s);
    sntp_servers(s, SS_TIME_SOURCE_DHCP, dhcp, 1, SNTP_PORT, now_us);
    assert(sntp_due(s) == next);
    /* A kiss of DENY moves to the declared server. */
    at(next);
    struct twist deny = {.kiss = "DENY"};
    assert(exchange_twisted(s, 1000, 1000, &deny) == SNTP_KISS);
    assert(s->current == 1 && s->server[0].refused && sntp_due(s) == now_us);
    struct ss_time_status st;
    wallclock_status_at(now_us * 1000u, &st);
    assert(st.source == SS_TIME_SOURCE_DECLARED);
}

static void validation(struct sntp *s)
{
    const struct { struct twist w; enum sntp_reply_result expected; } cases[] = {
        {{.origin = 1}, SNTP_UNSOLICITED}, {{.port = 1}, SNTP_UNSOLICITED}, {{.addr = 1}, SNTP_UNSOLICITED},
        {{.short_reply = 1}, SNTP_UNSOLICITED}, {{.copy = 1}, SNTP_UNSOLICITED},
        {{.first = 0x23}, SNTP_MALFORMED}, {{.first = 0x14}, SNTP_MALFORMED}, {{.transmit_zero = 1}, SNTP_MALFORMED},
        {{.first = 0xe4}, SNTP_UNUSABLE}, {{.stratum = 16}, SNTP_UNUSABLE},
        {{.root_delay = 0x00010000u, .root_dispersion = 0x00008000u}, SNTP_UNUSABLE},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct ss_time_status before, after;
        wallclock_status_at(now_us * 1000u, &before);
        const enum sntp_reply_result r = exchange_twisted(s, 2000, 2000, &cases[i].w);
        /* The copy case takes the first reply and refuses the copy. */
        assert(r == cases[i].expected);
        wallclock_status_at(now_us * 1000u, &after);
        if (!cases[i].w.copy)
            assert(after.samples == before.samples);
    }
}

/* The first sample steps the clock; later ones within 125 ms slew it at no more than 500 ppm. */
static void discipline(struct sntp *s)
{
    sntp_init(s, random32);
    sntp_online(s, 1, now_us);
    sntp_servers(s, SS_TIME_SOURCE_DECLARED, &declared_addr, 1, 41723, now_us);
    struct ss_time_status st;
    wallclock_status_at(now_us * 1000u, &st);
    const uint64_t steps = st.steps;
    /* Asymmetric delays, 3 ms up and 1 ms down: the clock's error is half the difference. */
    assert(exchange(s, 3000, 1000) == SNTP_STEPPED);
    wallclock_status_at(now_us * 1000u, &st);
    assert(st.steps == steps + 1 && st.synchronized && st.source == SS_TIME_SOURCE_DECLARED && st.stratum == 3);
    assert(mag(error_now() - 1000000) <= 2000);
    assert(st.max_error_ns >= mag(error_now()) && st.est_error_ns >= mag(error_now()));
    /* Half of the 4 ms round trip, the 1 us client resolution and the server's 2^-20 s precision. */
    assert(st.est_error_ns == 2000000u + 1000u + 954u);
    /* Half of the encoded root delay (1/64 s) plus the root dispersion (1/256 s). */
    assert(st.max_error_ns == st.est_error_ns + 7812500u + 3906250u);
    /* The filter starts over after a step: the next sample is followed, here by a slew of +1.5 ms (an asymmetry of
     * 2.5 ms less the clock's 1 ms ahead), within its half delay of 3.5 ms. */
    assert(exchange(s, 6000, 1000) == SNTP_FOLLOWED);
    wallclock_status_at(now_us * 1000u, &st);
    assert(st.steps == steps + 1 && mag(st.offset_ns - 1500000) <= 3000 && mag(st.last_offset_ns - 1500000) <= 3000);
    /* A sample of more delay stays in the filter. */
    assert(exchange(s, 9000, 1000) == SNTP_FILTERED);
    wallclock_status_at(now_us * 1000u, &st);
    assert(mag(error_now() + st.offset_ns - 2500000) <= 3000);
    /* A symmetric one, less delayed, is followed: the clock slews its whole error back, in place of the slew running. */
    assert(exchange(s, 500, 500) == SNTP_FOLLOWED);
    wallclock_status_at(now_us * 1000u, &st);
    assert(mag(st.offset_ns + error_now()) <= 3000 && mag(error_now()) > 1000000 && st.est_error_ns >= mag(error_now()));
    /* The slew runs at no more than 500 ppm and ends at the server's time. */
    int64_t last = wallclock_utc_ns(now_us * 1000u);
    for (unsigned i = 0; i < 600; i++) {
        at(now_us + 10000);
        const int64_t utc = wallclock_utc_ns(now_us * 1000u);
        assert(mag(utc - last - 10000000) <= 5000);
        last = utc;
    }
    assert(mag(error_now()) <= 2000);
    wallclock_status_at(now_us * 1000u, &st);
    assert(st.offset_ns == 0);
    /* An offset of 125 ms or more steps. */
    while (s->burst)
        (void)exchange(s, 500, 500);
    server_offset += 200000000;
    assert(exchange(s, 500, 500) == SNTP_STEPPED);
    wallclock_status_at(now_us * 1000u, &st);
    assert(st.steps == steps + 2 && mag(error_now()) <= 2000);
    server_offset -= 200000000;
    assert(exchange(s, 500, 500) == SNTP_STEPPED);
}

/* The error bound grows at 500 ppm without updates; past 16 s the clock is no longer synchronized. */
static void decay(void)
{
    struct ss_time_status a, b;
    wallclock_status_at(now_us * 1000u, &a);
    assert(a.synchronized);
    wallclock_status_at(now_us * 1000u + UINT64_C(1000000000000), &b);
    assert(b.max_error_ns - a.max_error_ns == 500000000u && b.synchronized);
    wallclock_status_at(now_us * 1000u + UINT64_C(32000000000000), &b);
    assert(!b.synchronized);
}

/* Unanswered polls: SNTP_UNREACHABLE in a row move to the next server. */
static void unreachable(struct sntp *s)
{
    sntp_init(s, random32);
    sntp_online(s, 1, now_us);
    sntp_servers(s, SS_TIME_SOURCE_DECLARED, &declared_addr, 1, 41723, now_us);
    const uint32_t dhcp[1] = {server_addr};
    sntp_servers(s, SS_TIME_SOURCE_DHCP, dhcp, 1, SNTP_PORT, now_us);
    uint8_t q[SNTP_PACKET];
    uint32_t addr;
    uint16_t port;
    for (unsigned i = 0; i <= SNTP_UNREACHABLE; i++) {
        at(sntp_due(s));
        assert(sntp_request(s, now_us, q, &addr, &port));
        assert(addr == (i < SNTP_UNREACHABLE ? server_addr : declared_addr));
    }
}

/* A server in the era after 2036 (RFC 4330 3): 2,240,000,000 s after 1970, whose NTP seconds have the top bit clear. */
static void era(struct sntp *s)
{
    server_offset = INT64_C(2240000000) * 1000000000;
    sntp_init(s, random32);
    sntp_online(s, 1, now_us);
    sntp_servers(s, SS_TIME_SOURCE_DECLARED, &declared_addr, 1, 41723, now_us);
    assert(exchange(s, 500, 500) == SNTP_STEPPED && mag(error_now()) <= 2000);
}

/* The frequency loop: a server 20 ppm fast is followed within 2 ppm after a day of polls, and the error stays within
 * what 20 ppm accrues over one poll. */
static void frequency(struct sntp *s)
{
    server_offset = INT64_C(1796860800) * 1000000000;
    server_ppb = 20000;
    sntp_init(s, random32);
    sntp_online(s, 1, now_us);
    sntp_servers(s, SS_TIME_SOURCE_DECLARED, &declared_addr, 1, 41723, now_us);
    for (unsigned i = 0; i < 120; i++)
        (void)exchange(s, 2000 + (i * 7919u) % 3000u, 2000 + (i * 104729u) % 3000u);
    struct ss_time_status st;
    wallclock_status_at(now_us * 1000u, &st);
    assert(s->poll == SNTP_MAX_POLL);
    assert(mag(st.frequency_ppb - 20000) <= 2000);
    assert(mag(error_now()) <= 3000000);
    server_ppb = 0;
}

/* Readers never see a torn line: with the counter stopped, every reading is one of the lines the writer publishes. */
static atomic_int stop;
static int64_t line_a, line_b;
static void *reader(void *arg)
{
    (void)arg;
    unsigned long n = 0;
    while (!atomic_load(&stop)) {
        const int64_t v = wallclock_utc_ns(now_us * 1000u);
        assert(v == line_a || v == line_b);
        n++;
    }
    return (void *)n;
}
static void latch(void)
{
    struct ss_time_status st;
    wallclock_status_at(now_us * 1000u, &st);
    const int64_t d = 300000000;
    line_a = wallclock_utc_ns(now_us * 1000u);
    line_b = line_a + d;
    pthread_t t[4];
    for (unsigned i = 0; i < 4; i++)
        assert(!pthread_create(&t[i], NULL, reader, NULL));
    for (unsigned i = 0; i < 200000; i++) {
        struct wallclock_update u = {.adjust = 1, .step_ns = i & 1 ? -d : d, .frequency_ppb = st.frequency_ppb,
                                     .est_error_ns = 1, .max_error_ns = 1, .source = 2, .stratum = 3};
        wallclock_update(&u);
    }
    atomic_store(&stop, 1);
    for (unsigned i = 0; i < 4; i++)
        assert(!pthread_join(t[i], NULL));
}

int main(void)
{
    struct sntp s;
    before_sync();
    servers(&s);
    validation(&s);
    discipline(&s);
    decay();
    unreachable(&s);
    era(&s);
    frequency(&s);
    latch();
    assert(changes > 0);
    printf("PASS: sntp\n");
    return 0;
}
