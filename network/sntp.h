/* The network task's time client (docs/designs/wall-clock.md): SNTP (RFC 4330) with the clock filter and the step, slew
 * and frequency rules of NTPv4 (RFC 5905), disciplining the OS's UTC clock (include/wallclock.h).
 *
 * Servers come from DHCP option 42 first, then from the file /sunstone/time on the volume; there is no default server. The client
 * asks one server at a time: a burst of BCOUNT requests 2 s apart when it starts on a server (RFC 5905 13, iburst), then
 * one request per poll interval, from 64 s, doubling after each update the clock follows, to 1,024 s. Eight polls in a
 * row without a usable reply, or a kiss of DENY or RSTR, move it to the next server.
 *
 * Times are the network task's microseconds (the counter clock); addresses and ports are in host byte order. The client
 * sends nothing itself: its owner asks for a request when sntp_due has come and sends the 48 bytes, and hands it each
 * datagram that arrives on its port. */
#ifndef SUNSTONE_NETWORK_SNTP_H
#define SUNSTONE_NETWORK_SNTP_H
#include <stddef.h>
#include <stdint.h>

#define SNTP_PACKET 48u
#define SNTP_PORT 123u
/* The servers DHCP may list that the client keeps (lwIP's LWIP_DHCP_MAX_NTP_SERVERS, network/lwip/lwipopts.h), and the
 * declared one. */
#define SNTP_DHCP_SERVERS 2u
#define SNTP_SERVERS (SNTP_DHCP_SERVERS + 1u)
/* RFC 5905: the clock filter's stages (NSTAGE), the burst (BCOUNT), the poll exponents (MINPOLL of the reference code,
 * and 10, ntpd's and chrony's default maximum, rather than MAXPOLL's 36 hours, for a counter whose frequency is not yet
 * known), the step threshold (STEPT), the distance threshold (MAXDIST), the poll interval above which the frequency
 * loop runs (ALLAN / 2) and its averaging constant (AVG). */
#define SNTP_STAGES 8u
#define SNTP_BURST 8u
#define SNTP_BURST_US 2000000u
#define SNTP_MIN_POLL 6u
#define SNTP_MAX_POLL 10u
#define SNTP_STEP_NS 125000000
#define SNTP_MAX_DISTANCE_NS 1000000000
#define SNTP_FLL_US UINT64_C(750000000)
#define SNTP_FLL_AVERAGE 4
/* Polls in a row without a usable reply before the next server: the width of RFC 5905's reach register. */
#define SNTP_UNREACHABLE 8u

struct sntp_server {
    uint32_t addr;
    uint16_t port;
    uint8_t source;     /* SS_TIME_SOURCE_DHCP or SS_TIME_SOURCE_DECLARED */
    uint8_t refused;    /* a kiss of DENY or RSTR came from it */
};
struct sntp_sample {
    int64_t offset;     /* nanoseconds: the server's time less the clock's */
    uint64_t delay;     /* nanoseconds: the round trip less the server's time */
    uint64_t at;        /* microseconds: when the reply arrived */
    uint64_t distance;  /* nanoseconds: half the server's root delay and its root dispersion */
    uint64_t precision; /* nanoseconds: the server's and the client's reading precision */
    uint32_t stratum;   /* the server's */
};
/* What sntp_reply did with a datagram. */
enum sntp_reply_result {
    SNTP_FOLLOWED,      /* a sample the clock followed by a slew */
    SNTP_STEPPED,       /* a sample the clock followed by a step */
    SNTP_FILTERED,      /* a sample kept in the filter; an earlier one with less delay stays the clock's */
    SNTP_UNSOLICITED,   /* not from the server asked, or not the answer to the request outstanding */
    SNTP_MALFORMED,     /* short, not a server's reply, of another version, or without a transmit time */
    SNTP_UNUSABLE,      /* the server is unsynchronized, beyond stratum 15, or too far from its root */
    SNTP_KISS,          /* a kiss-o'-death: RATE slows the polls, DENY and RSTR end the use of the server */
};

struct sntp {
    struct sntp_server server[SNTP_SERVERS];
    unsigned count, current;
    unsigned online;            /* the network has an address */
    uint64_t next;              /* when the next request is due; UINT64_MAX for none */
    uint64_t nonce;             /* the outstanding request's transmit field; 0 for none */
    uint64_t sent;              /* when it was sent */
    uint64_t sent_steps;        /* the clock's steps then: a reply across a step is dropped */
    unsigned burst;             /* requests left in the burst */
    unsigned poll;              /* the poll exponent: 2^poll seconds */
    unsigned misses;            /* polls in a row without a usable reply */
    struct sntp_sample filter[SNTP_STAGES];
    unsigned filled, head;
    uint64_t used;              /* arrival of the last sample the clock followed; 0 for none */
    int64_t frequency;          /* ppb */
    uint32_t (*random32)(void);
};

void sntp_init(struct sntp *s, uint32_t (*random32)(void));
/* The servers of one source, in order of preference, replacing that source's earlier list. A change starts over with the
 * first server; the same list again changes nothing. */
void sntp_servers(struct sntp *s, unsigned source, const uint32_t *addr, unsigned count, uint16_t port, uint64_t now);
/* The network has an address (1) or lost it (0). */
void sntp_online(struct sntp *s, unsigned online, uint64_t now);
/* When the next request is due; UINT64_MAX while there is none to send. */
uint64_t sntp_due(const struct sntp *s);
/* At or after sntp_due: the request to send now, to *addr and *port. 0 when none is due. */
int sntp_request(struct sntp *s, uint64_t now, uint8_t packet[SNTP_PACKET], uint32_t *addr, uint16_t *port);
/* A datagram from addr and port to the client's port, which arrived at now. */
enum sntp_reply_result sntp_reply(struct sntp *s, uint32_t addr, uint16_t port, const uint8_t *data, size_t bytes,
                                  uint64_t now);
#endif
