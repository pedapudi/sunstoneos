/* The wall clock for applications (docs/designs/wall-clock.md).
 *
 * clock_gettime and clock_getres of <time.h> serve CLOCK_REALTIME and CLOCK_MONOTONIC (with their _COARSE and
 * CLOCK_MONOTONIC_RAW forms), and time() and gettimeofday() follow CLOCK_REALTIME. They always succeed. CLOCK_MONOTONIC
 * is the system counter in nanoseconds since it started; it is never stepped or slewed. CLOCK_REALTIME starts equal to
 * CLOCK_MONOTONIC, the epoch plus the counter's uptime, as Linux's does without a valid RTC: the board's RTC has no
 * backup battery and loses its time when power is removed. Once the network task's time client takes a server's time,
 * CLOCK_REALTIME follows UTC: the first time and any offset of 125 ms or more step it, smaller offsets are slewed out at
 * no more than 500 ppm. A time before synchronization reads as 1970, which fails any certificate's validity period, so
 * TLS cannot take it for real time.
 *
 * Code that needs real time asks ss_time_status, as Linux code asks adjtimex: synchronized says whether the clock
 * follows a server, and the error fields bound how far it may be from UTC. */
#ifndef SUNSTONE_TIME_H
#define SUNSTONE_TIME_H
#include <stdint.h>

/* Where the server came from: none, DHCP option 42 (RFC 2132 8.3), or the volume's file /sunstone/time. */
enum { SS_TIME_SOURCE_NONE, SS_TIME_SOURCE_DHCP, SS_TIME_SOURCE_DECLARED };

struct ss_time_status {
    uint32_t synchronized;  /* 1: the clock follows a server and max_error_ns is below 16 s (RFC 5905 MAXDISP) */
    uint32_t source;        /* SS_TIME_SOURCE_* of the server in use */
    uint32_t stratum;       /* this clock's stratum, the server's plus one; 0 before the first sample */
    uint32_t reserved;
    uint64_t generation;    /* changes at every sample taken and every step: ss_time_wait's argument */
    uint64_t steps;         /* steps of CLOCK_REALTIME so far, the first synchronization included */
    uint64_t samples;       /* the server's replies taken */
    /* The last reply: the server's time less this clock's at the exchange (RFC 5905 8, offset), and the exchange's round
     * trip less the server's own time (delay). Half the delay bounds the offset's error. */
    int64_t last_offset_ns;
    uint64_t last_delay_ns;
    int64_t offset_ns;      /* the part of an offset still being slewed out */
    int64_t frequency_ppb;  /* the correction applied to the counter's rate */
    /* est_error_ns: half the round trip of the reply the clock follows, the two clocks' reading precision and the
     * offset still being slewed out (adjtimex esterror). max_error_ns: the same plus half the server's root delay, its
     * root dispersion and 500 ppm of the time since that reply (adjtimex maxerror); UINT64_MAX before the first one. */
    uint64_t est_error_ns, max_error_ns;
    uint64_t updated_ns;    /* CLOCK_MONOTONIC of the last clock update; 0 before the first */
};
#ifdef __cplusplus
extern "C" {
#endif
void ss_time_status(struct ss_time_status *status);
/* Wait until the status generation differs from generation, or until CLOCK_MONOTONIC reaches until_us microseconds.
 * Returns 1 when it differs, 0 at until_us. A task that subscribes to steps waits here and compares steps. */
int ss_time_wait(uint64_t generation, uint64_t until_us);
#ifdef __cplusplus
}
#endif
#endif
