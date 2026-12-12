/* The network task's time client (sntp.h). */
#include "sntp.h"
#include "../include/sunstone_stack_callbacks.h"

#include "../include/wallclock.h"

#include <string.h>

/* NTP time stamps count seconds from 1900; Unix time from 1970. */
#define NTP_UNIX_SECONDS INT64_C(2208988800)
/* The client's own reading precision: the network task's times are whole microseconds. */
#define CLIENT_PRECISION_NS 1000u

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static uint64_t magnitude(int64_t v) { return v < 0 ? -(uint64_t)v : (uint64_t)v; }

/* An NTP time stamp in nanoseconds since 1970. Its 32-bit seconds wrap in 2036: with the top bit set the time lies in
 * 1968 to 2036, otherwise in 2036 to 2104 (RFC 4330 3). */
static int64_t ntp_ns(const uint8_t *p)
{
    const uint32_t seconds = be32(p), fraction = be32(p + 4);
    const int64_t unix_seconds = (seconds & 0x80000000u ? (int64_t)seconds : (int64_t)seconds + (INT64_C(1) << 32)) -
                                 NTP_UNIX_SECONDS;
    return unix_seconds * 1000000000 + (int64_t)(((uint64_t)fraction * 1000000000u) >> 32);
}
/* NTP short format, 16.16 seconds, in nanoseconds. */
static uint64_t short_ns(const uint8_t *p) { return ((uint64_t)be32(p) * 1000000000u) >> 16; }
/* A precision field, log2 seconds, in nanoseconds (at least 1, at most 1 s for a nonnegative field). */
static uint64_t precision_ns(int8_t log2)
{
    if (log2 >= 0)
        return 1000000000u;
    return log2 <= -30 ? 1u : (1000000000u >> -log2) + 1u;
}

void sntp_init(struct sntp *s, uint32_t (*random32)(void))
{
    memset(s, 0, sizeof *s);
    s->next = UINT64_MAX;
    s->poll = SNTP_MIN_POLL;
    s->random32 = random32;
}

static int usable(const struct sntp *s) { return s->count && !s->server[s->current].refused; }

/* Start on the current server: a burst, once the network has an address. The filter's samples are the last server's. */
static void start(struct sntp *s, uint64_t now)
{
    s->nonce = 0;
    s->misses = 0;
    s->burst = SNTP_BURST;
    s->poll = SNTP_MIN_POLL;
    s->filled = s->head = 0;
    s->next = s->online && usable(s) ? now : UINT64_MAX;
}

/* The next server that has not refused, after the current one; none when every one has. */
static void advance(struct sntp *s, uint64_t now)
{
    for (unsigned i = 1; i <= s->count; i++) {
        const unsigned k = (s->current + i) % s->count;
        if (!s->server[k].refused) {
            s->current = k;
            start(s, now);
            wallclock_source(s->server[k].source);
            return;
        }
    }
    s->next = UINT64_MAX;
    wallclock_source(SS_TIME_SOURCE_NONE);
}

void sntp_servers(struct sntp *s, unsigned source, const uint32_t *addr, unsigned count, uint16_t port, uint64_t now)
{
    struct sntp_server list[SNTP_SERVERS];
    unsigned n = 0;
    const unsigned most = source == SS_TIME_SOURCE_DHCP ? SNTP_DHCP_SERVERS : 1u;
    /* DHCP's servers lead, the declared one follows. */
    for (unsigned pass = 0; pass < 2; pass++) {
        const unsigned take = pass ? SS_TIME_SOURCE_DECLARED : SS_TIME_SOURCE_DHCP;
        if (take != source) {
            for (unsigned i = 0; i < s->count; i++)
                if (s->server[i].source == take)
                    list[n++] = s->server[i];
            continue;
        }
        for (unsigned i = 0; i < count && i < most; i++)
            if (addr[i] && addr[i] != 0xffffffffu && port)
                list[n++] = (struct sntp_server){addr[i], port, (uint8_t)source, 0};
    }
    int same = n == s->count;
    for (unsigned i = 0; same && i < n; i++)
        same = list[i].addr == s->server[i].addr && list[i].port == s->server[i].port &&
               list[i].source == s->server[i].source;
    if (same)
        return;
    memcpy(s->server, list, sizeof list);
    s->count = n;
    s->current = 0;
    start(s, now);
    wallclock_source(n ? s->server[0].source : SS_TIME_SOURCE_NONE);
}

void sntp_online(struct sntp *s, unsigned online, uint64_t now)
{
    if (!!online == s->online)
        return;
    s->online = !!online;
    start(s, now);
}

uint64_t sntp_due(const struct sntp *s) { return s->online && usable(s) ? s->next : UINT64_MAX; }

int sntp_request(struct sntp *s, uint64_t now, uint8_t packet[SNTP_PACKET], uint32_t *addr, uint16_t *port)
{
    if (now < sntp_due(s))
        return 0;
    /* The last request went unanswered. */
    if (s->nonce && ++s->misses >= SNTP_UNREACHABLE) {
        advance(s, now);
        if (now < sntp_due(s))
            return 0;
    }
    memset(packet, 0, SNTP_PACKET);
    packet[0] = 0 << 6 | 4 << 3 | 3;  /* no leap warning, version 4, client */
    /* The transmit field carries a random number, not the client's time: the reply must echo it as its origin, which an
     * off-path sender cannot guess, and the request says nothing of the client's clock. */
    do
        s->nonce = (uint64_t)SS_STACK_CALL(lwip_sntp.random32, s->random32)() << 32 |
                   SS_STACK_CALL(lwip_sntp.random32, s->random32)();
    while (!s->nonce);
    for (unsigned i = 0; i < 8; i++)
        packet[40 + i] = (uint8_t)(s->nonce >> (56 - 8 * i));
    struct ss_time_status status;
    wallclock_status_at(now * 1000u, &status);
    s->sent = now;
    s->sent_steps = status.steps;
    if (s->burst)
        s->burst--;
    s->next = now + (s->burst ? SNTP_BURST_US : (UINT64_C(1000000) << s->poll));
    *addr = s->server[s->current].addr;
    *port = s->server[s->current].port;
    return 1;
}

/* What following sample k now would risk: half its delay, and what the clock may have drifted since it arrived. */
static uint64_t risk(const struct sntp_sample *k, uint64_t now)
{
    return k->delay / 2 + (now - k->at) * 1000u / 1000000000u * WALLCLOCK_MAX_PPB +
           (now - k->at) * 1000u % 1000000000u * WALLCLOCK_MAX_PPB / 1000000000u;
}

/* Follow the filter's sample of least risk when it is newer than the last one followed (RFC 5905 10, which ranks by
 * half the delay plus a dispersion that grows with age). Among equals the newest wins. */
static enum sntp_reply_result follow(struct sntp *s, uint64_t now)
{
    const struct sntp_sample *last = &s->filter[(s->head + SNTP_STAGES - 1) % SNTP_STAGES], *best = last;
    for (unsigned i = 0; i < s->filled; i++)
        if (risk(&s->filter[i], now) < risk(best, now))
            best = &s->filter[i];
    struct wallclock_update u = {.last_offset_ns = last->offset, .last_delay_ns = last->delay,
        .source = s->server[s->current].source, .stratum = last->stratum + 1};
    if (best->at <= s->used) {
        wallclock_update(&u);
        return SNTP_FILTERED;
    }
    /* The sample measured the clock when it arrived; the running slew has moved the clock since. */
    const int64_t offset = best->offset - wallclock_slewed(best->at * 1000u, now * 1000u);
    struct ss_time_status status;
    wallclock_status_at(best->at * 1000u, &status);
    const int step = !s->used || magnitude(offset) >= SNTP_STEP_NS;
    int64_t frequency = s->frequency;
    /* The frequency loop: what the slew still running at the sample does not explain accrued since the last sample
     * followed; RFC 5905 runs it above ALLAN / 2 and averages by AVG. */
    if (!step && best->at - s->used >= SNTP_FLL_US)
        frequency += (int64_t)((__int128)(offset - status.offset_ns) * 1000000 / (int64_t)(best->at - s->used)) /
                     SNTP_FLL_AVERAGE;
    if (frequency > WALLCLOCK_MAX_PPB - 1)
        frequency = WALLCLOCK_MAX_PPB - 1;
    if (frequency < -(WALLCLOCK_MAX_PPB - 1))
        frequency = -(WALLCLOCK_MAX_PPB - 1);
    s->frequency = frequency;
    u.adjust = 1;
    u.step_ns = step ? offset : 0;
    u.slew_ns = step ? 0 : offset;
    u.frequency_ppb = frequency;
    u.stratum = best->stratum + 1;
    /* Half the round trip bounds the offset's error from an asymmetric path (RFC 5905 8); the server's distance from its
     * root adds to the error from UTC (11.2.1). */
    u.est_error_ns = best->delay / 2 + best->precision;
    u.max_error_ns = u.est_error_ns + best->distance;
    wallclock_update(&u);
    s->used = best->at;
    if (step) {
        /* The filter's offsets were measured against the clock before the step. */
        s->filled = s->head = 0;
        s->poll = SNTP_MIN_POLL;
        return SNTP_STEPPED;
    }
    if (!s->burst && s->poll < SNTP_MAX_POLL)
        s->poll++;
    return SNTP_FOLLOWED;
}

enum sntp_reply_result sntp_reply(struct sntp *s, uint32_t addr, uint16_t port, const uint8_t *p, size_t bytes,
                                  uint64_t now)
{
    if (!s->nonce || !s->count || addr != s->server[s->current].addr || port != s->server[s->current].port)
        return SNTP_UNSOLICITED;
    if (bytes < SNTP_PACKET || be64(p + 24) != s->nonce)
        return SNTP_UNSOLICITED;
    s->nonce = 0;   /* One reply per request: a copy is unsolicited. */
    const unsigned leap = p[0] >> 6, version = p[0] >> 3 & 7, mode = p[0] & 7, stratum = p[1];
    const uint64_t transmit = be64(p + 40);
    if (mode != 4 || version < 3 || version > 4 || !transmit)
        return SNTP_MALFORMED;
    if (!stratum) {
        /* RFC 5905 7.4: the kiss code is the reference identifier's four ASCII bytes. */
        if (!memcmp(p + 12, "RATE", 4)) {
            s->burst = 0;
            if (s->poll < SNTP_MAX_POLL)
                s->poll++;
            s->next = now + (UINT64_C(1000000) << s->poll);
        } else if (!memcmp(p + 12, "DENY", 4) || !memcmp(p + 12, "RSTR", 4)) {
            s->server[s->current].refused = 1;
            advance(s, now);
        }
        return SNTP_KISS;
    }
    const uint64_t root_delay = short_ns(p + 4), root_dispersion = short_ns(p + 8);
    if (leap == 3 || stratum > 15 || root_delay / 2 + root_dispersion >= SNTP_MAX_DISTANCE_NS)
        return SNTP_UNUSABLE;
    struct ss_time_status status;
    wallclock_status_at(now * 1000u, &status);
    if (status.steps != s->sent_steps)
        return SNTP_UNSOLICITED;    /* The clock stepped while the request was out. */
    const int64_t t1 = wallclock_utc_ns(s->sent * 1000u), t4 = wallclock_utc_ns(now * 1000u);
    const int64_t t2 = ntp_ns(p + 32), t3 = ntp_ns(p + 40);
    if (t3 < t2)
        return SNTP_MALFORMED;
    s->misses = 0;
    const int64_t delay = (t4 - t1) - (t3 - t2);
    struct sntp_sample *sample = &s->filter[s->head];
    *sample = (struct sntp_sample){.offset = ((t2 - t1) + (t3 - t4)) / 2, .delay = delay > 0 ? (uint64_t)delay : 0,
        .at = now, .stratum = stratum, .distance = root_delay / 2 + root_dispersion,
        .precision = precision_ns((int8_t)p[3]) + CLIENT_PRECISION_NS}; /* RFC 5905 7.3, Figure 8 */
    s->head = (s->head + 1) % SNTP_STAGES;
    if (s->filled < SNTP_STAGES)
        s->filled++;
    return follow(s, now);
}
