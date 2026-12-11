/* The OS's UTC clock (include/wallclock.h) and the POSIX clocks that read it (include/sunstone_time.h). */
#ifndef SUNSTONE_WALLCLOCK_MODEL
/* newlib's <time.h> declares clock_gettime, clock_getres and CLOCK_MONOTONIC only where sys/features.h defines the two
 * POSIX options below, which it does for RTEMS; this file implements them. The OS image's units define them on the
 * command line (cmake/smp-runtime.cmake); the QEMU checks compile this file without. */
#ifndef _POSIX_TIMERS
#define _POSIX_TIMERS 1
#endif
#ifndef _POSIX_MONOTONIC_CLOCK
#define _POSIX_MONOTONIC_CLOCK 200112L
#endif
#elif !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* glibc's clockid_t under -std=c11 */
#endif
#ifdef SUNSTONE_WALLCLOCK_MODEL
#define SUNSTONE_COUNTER_MODEL 1
#endif
#include "../include/a733_counter_time.h"
#include "../include/wallclock.h"

#include <errno.h>
#include <stdatomic.h>
#include <sys/time.h>
#include <time.h>

#ifdef SUNSTONE_WALLCLOCK_MODEL
/* Host checks supply the counter and its frequency, and the POSIX entry points take a prefix so that the host's own stay.
 * A check that never reads the clock links this stopped counter. */
__attribute__((weak)) void wallclock_model_counter(uint64_t *ticks, uint64_t *hz) { *ticks = 0, *hz = 24000000; }
uint64_t a733_counter_model_frequency(void)
{
    uint64_t ticks, hz;
    wallclock_model_counter(&ticks, &hz);
    return hz;
}
#define POSIX(name) wallclock_model_##name
#else
#define POSIX(name) name
#endif

/* The line and the status, as the writer keeps them and as readers copy them. */
struct line {
    uint64_t base, slew_end, updated, est_error, max_error, generation, steps, samples, last_delay;
    int64_t base_utc, frequency, slew, last_offset;
    uint32_t synchronized, source, stratum;
};
/* The published copies: two, so that a reader never waits for the writer (the latch of Linux's seqcount_latch). The
 * writer raises the count to odd and rewrites copy 0 while readers take copy 1, then raises it to even and rewrites
 * copy 1 while they take copy 0. A reader preempted across two whole updates sees the count change and reads again; a
 * reader on the writer's core that preempts it mid-update reads the other, complete copy. Every field is a relaxed
 * atomic, on lines of its own. */
struct copy {
    _Atomic uint64_t base, slew_end, updated, est_error, max_error, generation, steps, samples, last_delay;
    _Atomic int64_t base_utc, frequency, slew, last_offset;
    _Atomic uint32_t synchronized, source, stratum;
};
static struct {
    _Alignas(64) _Atomic uint32_t sequence;
    _Alignas(64) struct copy copy[2];
} published;
static struct line writer;  /* The writer's own copy: only the network task changes it. */

uint64_t wallclock_monotonic_ns(void)
{
    uint64_t t;
#ifdef SUNSTONE_WALLCLOCK_MODEL
    uint64_t hz;
    wallclock_model_counter(&t, &hz);
#else
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(t)::"memory");
#endif
    return a733_counter_time_ns(t);
}

#define LOAD(field) l->field = atomic_load_explicit(&c->field, memory_order_relaxed)
#define STORE(field) atomic_store_explicit(&c->field, writer.field, memory_order_relaxed)
static void read_line(struct line *l)
{
    for (;;) {
        const uint32_t sequence = atomic_load_explicit(&published.sequence, memory_order_acquire);
        const struct copy *c = &published.copy[sequence & 1];
        LOAD(base), LOAD(slew_end), LOAD(updated), LOAD(est_error), LOAD(max_error), LOAD(generation), LOAD(steps);
        LOAD(samples), LOAD(last_delay), LOAD(base_utc), LOAD(frequency), LOAD(slew), LOAD(last_offset);
        LOAD(synchronized), LOAD(source), LOAD(stratum);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&published.sequence, memory_order_relaxed) == sequence)
            return;
    }
}
static void write_copy(struct copy *c)
{
    STORE(base), STORE(slew_end), STORE(updated), STORE(est_error), STORE(max_error), STORE(generation), STORE(steps);
    STORE(samples), STORE(last_delay), STORE(base_utc), STORE(frequency), STORE(slew), STORE(last_offset);
    STORE(synchronized), STORE(source), STORE(stratum);
}
static void publish(void)
{
    const uint32_t sequence = atomic_load_explicit(&published.sequence, memory_order_relaxed);
    for (unsigned i = 0; i < 2; i++) {
        /* Readers leave copy i before it changes: the count's store is ordered before the copy's. */
        atomic_store_explicit(&published.sequence, sequence + 1 + i, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        write_copy(&published.copy[i]);
        atomic_thread_fence(memory_order_release);
    }
}

/* The part of the slew applied by counter time t; before base it extends the line backwards. */
static int64_t applied(const struct line *l, uint64_t t)
{
    if (!l->slew)
        return 0;
    const uint64_t until = t < l->slew_end ? t : l->slew_end;
    return (int64_t)((__int128)l->slew * (int64_t)(until - l->base) / (int64_t)(l->slew_end - l->base));
}
static int64_t utc_of(const struct line *l, uint64_t t)
{
    const int64_t d = (int64_t)(t - l->base);
    return (int64_t)((__int128)l->base_utc + d + (__int128)d * l->frequency / 1000000000 + applied(l, t));
}
static uint64_t magnitude(int64_t v) { return v < 0 ? -(uint64_t)v : (uint64_t)v; }
static uint64_t add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

int64_t wallclock_utc_ns(uint64_t t)
{
    struct line l;
    read_line(&l);
    return utc_of(&l, t);
}

void wallclock_status_at(uint64_t t, struct ss_time_status *s)
{
    struct line l;
    read_line(&l);
    const int64_t remaining = l.slew - (t > l.base ? applied(&l, t) : 0);
    *s = (struct ss_time_status){.source = l.source, .stratum = l.stratum, .generation = l.generation,
        .steps = l.steps, .samples = l.samples, .last_offset_ns = l.last_offset, .last_delay_ns = l.last_delay,
        .offset_ns = remaining, .frequency_ppb = l.frequency, .updated_ns = l.updated,
        .est_error_ns = UINT64_MAX, .max_error_ns = UINT64_MAX};
    if (!l.synchronized)
        return;
    const uint64_t age = t > l.updated ? t - l.updated : 0;
    const uint64_t growth = (uint64_t)((unsigned __int128)age * WALLCLOCK_MAX_PPB / 1000000000u);
    s->est_error_ns = add(l.est_error, magnitude(remaining));
    s->max_error_ns = add(add(l.max_error, magnitude(remaining)), growth);
    s->synchronized = s->max_error_ns < WALLCLOCK_MAX_ERROR_NS;
}

void wallclock_update(const struct wallclock_update *u)
{
    const uint64_t now = wallclock_monotonic_ns();
    writer.generation++;
    writer.samples++;
    writer.last_offset = u->last_offset_ns;
    writer.last_delay = u->last_delay_ns;
    writer.source = u->source;
    writer.stratum = u->stratum;
    if (u->adjust) {
        const int64_t utc = utc_of(&writer, now);
        const int64_t limit = WALLCLOCK_MAX_PPB - 1;
        writer.base = now;
        writer.base_utc = utc + u->step_ns;
        writer.steps += u->step_ns != 0;
        writer.frequency = u->frequency_ppb > limit ? limit : u->frequency_ppb < -limit ? -limit : u->frequency_ppb;
        /* The slew takes what the frequency correction leaves of the rate limit. */
        const uint64_t rate = WALLCLOCK_MAX_PPB - magnitude(writer.frequency);
        writer.slew = u->slew_ns;
        writer.slew_end = now + (uint64_t)(((unsigned __int128)magnitude(u->slew_ns) * 1000000000u + rate - 1) / rate);
        writer.updated = now;
        writer.est_error = u->est_error_ns;
        writer.max_error = u->max_error_ns;
        writer.synchronized = 1;
    }
    publish();
    if (os_time_changed)
        os_time_changed();
}

void wallclock_source(uint32_t source)
{
    writer.source = source;
    writer.generation++;
    publish();
    if (os_time_changed)
        os_time_changed();
}

int64_t wallclock_slewed(uint64_t a, uint64_t b) { return applied(&writer, b) - applied(&writer, a); }

void ss_time_status(struct ss_time_status *status) { wallclock_status_at(wallclock_monotonic_ns(), status); }

/* POSIX. */

static void to_timespec(int64_t ns, struct timespec *ts)
{
    int64_t seconds = ns / 1000000000, rest = ns % 1000000000;
    if (rest < 0)
        seconds--, rest += 1000000000;
    ts->tv_sec = (time_t)seconds;
    ts->tv_nsec = (long)rest;
}

/* 1 for CLOCK_REALTIME and its forms, 0 for CLOCK_MONOTONIC and its forms, -1 for another clock. */
static int realtime(clockid_t id)
{
    switch (id) {
    case CLOCK_REALTIME:
#ifdef CLOCK_REALTIME_COARSE
    case CLOCK_REALTIME_COARSE:
#endif
        return 1;
    case CLOCK_MONOTONIC:
#ifdef CLOCK_MONOTONIC_RAW
    case CLOCK_MONOTONIC_RAW:
#endif
#ifdef CLOCK_MONOTONIC_COARSE
    case CLOCK_MONOTONIC_COARSE:
#endif
#ifdef CLOCK_BOOTTIME
    case CLOCK_BOOTTIME:
#endif
        return 0;
    default:
        return -1;
    }
}

int POSIX(clock_gettime)(clockid_t id, struct timespec *ts)
{
    const int real = realtime(id);
    if (real < 0 || !ts) {
        errno = EINVAL;
        return -1;
    }
    const uint64_t t = wallclock_monotonic_ns();
    to_timespec(real ? wallclock_utc_ns(t) : (int64_t)t, ts);
    return 0;
}

int POSIX(clock_getres)(clockid_t id, struct timespec *res)
{
    if (realtime(id) < 0) {
        errno = EINVAL;
        return -1;
    }
    if (res) {
        const uint64_t hz = a733_counter_time_ready();
        const uint64_t ns = a733_counter_time_ns(1);
        /* One tick's approximation is at or below the exact period, within
         * 2 ns. Round up to the first whole nanosecond that covers it. */
        const uint64_t period = ns + (ns * hz < 1000000000u) + ((ns + 1) * hz < 1000000000u);
        to_timespec((int64_t)period, res);
    }
    return 0;
}

/* gettimeofday and time through newlib (runtime/newlib_syscalls_smp.c _gettimeofday_r). */
int wallclock_timeval(struct timeval *tv)
{
    struct timespec ts;
    to_timespec(wallclock_utc_ns(wallclock_monotonic_ns()), &ts);
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = (suseconds_t)(ts.tv_nsec / 1000);
    return 0;
}
