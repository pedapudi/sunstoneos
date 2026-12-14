/* time-check: the application of the wall clock's board run (docs/designs/wall-clock.md). Its first ss_radio_status call
 * opens the Wi-Fi station; the time server comes from DHCP option 42 or the volume's file /sunstone/time, and the
 * network stays up while the network task's time client takes the server's time.
 *
 * The application reads CLOCK_REALTIME and CLOCK_MONOTONIC before the first synchronization, waits in ss_time_wait for
 * the clock's changes, reads both clocks again, with time() and gettimeofday(), at the first step it sees, and records
 * the status of every sample the client takes until SAMPLES have come (the burst's eight), the radio station has ended,
 * its sampling window (SAMPLE_WINDOW_US) has ended, or the OS stops. It finishes with those records and the radio
 * status. No address leaves the application. */
#define _POSIX_C_SOURCE 200809L /* clock_gettime and gettimeofday, as portable POSIX code asks for them */
#include "sunstone_app.h"
#include "sunstone_time.h"
#include <sys/time.h>
#include <time.h>

void time_check_main(void);

void time_check_init(void);

#define SAMPLES 8u
/* How long from the start of main the application waits for samples. 37 s is the window it had when the OS gave it a
 * finish time: a 60 s run left 52 s from main (after 3 s of startup and setup and a 5 s return reserve), of which the
 * application kept 15 s for the radio's shutdown and the return. */
#define SAMPLE_WINDOW_US 37000000u

struct sample {
    int64_t last_offset_ns, offset_ns, frequency_ppb;
    uint64_t last_delay_ns, est_error_ns, max_error_ns, monotonic_ns, samples, steps; /* monotonic_ns: when seen */
    uint32_t synchronized, source, stratum, reserved;
};
struct time_check_result {
    struct ss_radio_status radio;
    int64_t before_realtime_ns, before_monotonic_ns;    /* before any server: equal, the epoch plus uptime */
    int64_t step_realtime_ns, step_monotonic_ns;        /* at the first step seen; zero without one */
    int64_t step_time_s, step_timeofday_us;             /* time() and gettimeofday() just after */
    uint32_t taken, missed, waits, reserved;            /* samples recorded, samples passed between two looks, wakes */
    struct sample sample[SAMPLES];
};
_Static_assert(sizeof(struct time_check_result) == 16 + 48 + 16 + SAMPLES * 88, "the time-check result layout");

const uint32_t ss_result_bytes = sizeof(struct time_check_result);

static int64_t ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000 + t->tv_nsec; }

void time_check_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}

void time_check_main(void)
{
    static struct time_check_result result;
    struct timespec real, mono;
    if (clock_gettime(CLOCK_REALTIME, &real) || clock_gettime(CLOCK_MONOTONIC, &mono))
        ss_fail(3);
    const uint64_t until = (uint64_t)ns(&mono) / 1000u + SAMPLE_WINDOW_US;
    result.before_realtime_ns = ns(&real);
    result.before_monotonic_ns = ns(&mono);
    struct ss_time_status status;
    ss_time_status(&status);
    uint64_t seen = status.samples;
    /* The first call opens the Wi-Fi station; with the module or its files absent it reports the station done. */
    ss_radio_status(&result.radio);
    for (;;) {
        ss_progress();
        ss_time_status(&status);
        if (clock_gettime(CLOCK_MONOTONIC, &mono))
            ss_fail(3);
        const uint64_t now = (uint64_t)ns(&mono) / 1000u;
        if (status.steps && !result.step_realtime_ns) {
            struct timeval tv;
            if (clock_gettime(CLOCK_REALTIME, &real) || gettimeofday(&tv, NULL))
                ss_fail(4);
            result.step_realtime_ns = ns(&real);
            result.step_monotonic_ns = ns(&mono);
            result.step_time_s = (int64_t)time(NULL);
            result.step_timeofday_us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
        }
        if (status.samples != seen && result.taken < SAMPLES) {
            result.missed += (uint32_t)(status.samples - seen - 1u);
            seen = status.samples;
            result.sample[result.taken++] = (struct sample){status.last_offset_ns, status.offset_ns, status.frequency_ppb,
                status.last_delay_ns, status.est_error_ns, status.max_error_ns, (uint64_t)ns(&mono), status.samples,
                status.steps, status.synchronized, status.source, status.stratum, 0};
        }
        ss_radio_status(&result.radio);
        if (result.taken == SAMPLES || result.radio.done || now >= until || ss_stop_requested())
            break;
        result.waits++;
        /* Within the 1 s supervision window; a stop ends the wait (sunstone_app.h ss_stop_requested). */
        (void)ss_time_wait(status.generation, now + 1000000u < until ? now + 1000000u : until);
    }
    ss_finish(&result, sizeof result);
}
