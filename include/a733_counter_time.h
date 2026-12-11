#ifndef SUNSTONE_A733_COUNTER_TIME_H
#define SUNSTONE_A733_COUNTER_TIME_H
/* Convert between system counter ticks and time using a shared multiplier.
 *
 * The conversion is fixed by CNTFRQ_EL0, read once. CNTFRQ_EL0 records the counter's rate and does not set it; on the
 * A733 only the EL3 boot and continue code write it, always with the same value. A counter value t converts to
 * (t * mult) >> 63 with a 128-bit product, where mult = ceil(2^63 * 10^6 / f) for a rate of f Hz. The product cannot
 * overflow for any 64-bit t. mult exceeds the exact ratio by less than one, so the result exceeds the exact
 * floor(t * 10^6 / f) only when t * 10^6 / f is within t / 2^63 of an integer. When f is a whole number d of MHz,
 * that cannot happen below t = 2^63 / d: for 24 MHz, 3.8 * 10^17 ticks, about 500 years. The conversion is
 * nondecreasing in t. Rates below 1 MHz or from 2^32 Hz are refused: CNTFRQ_EL0 holds 32 bits.
 *
 * Each translation unit that includes this header keeps its own copy of the conversion, prepared on first use from
 * CNTFRQ_EL0. Every copy holds the same values, so a unit needs no initialization order with the others. */
#include <stdatomic.h>
#include <stdint.h>

/* On its own cache line: every clock read loads it, and a line shared with data that other cores write would move
 * between cores on reads (in the radio image, the linker placed it beside the cores' critical-nesting counters). */
struct a733_counter_time {
    _Alignas(64) _Atomic uint64_t mult;    /* ceil(2^63 * 10^6 / f) */
    _Atomic uint64_t inverse; /* ceil(f * 2^32 / 10^6): the first estimate of a counter value from microseconds */
    _Atomic uint32_t hz;      /* f; nonzero once mult and inverse are set */
};
static struct a733_counter_time a733_counter_time_state;

#ifdef SUNSTONE_COUNTER_MODEL
extern uint64_t a733_counter_model_frequency(void);
static inline uint64_t a733_counter_time_frequency(void) { return a733_counter_model_frequency(); }
#else
static inline uint64_t a733_counter_time_frequency(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}
#endif

/* Round 2^63 * numerator / hz up. The caller supplies 0 <= numerator <= hz < 2^32
 * and numerator <= 10^6. */
static inline uint64_t a733_counter_time_multiplier(uint32_t hz, uint32_t numerator)
{
    const uint64_t top = UINT64_C(1) << 63, q = top / hz, r = top % hz;
    const uint64_t spill = r * numerator;
    return q * numerator + spill / hz + (spill % hz != 0);
}
/* The parameters for a rate of hz, or 0 for a refused rate. */
static inline int a733_counter_time_parameters(uint64_t hz, uint64_t *mult, uint64_t *inverse)
{
    if (hz < 1000000u || hz > UINT32_MAX) return 0;
    *mult = a733_counter_time_multiplier((uint32_t)hz, 1000000u);
    const uint64_t scaled = hz << 32;
    *inverse = scaled / 1000000u + (scaled % 1000000u != 0);
    return 1;
}
static __attribute__((noinline, cold)) uint32_t a733_counter_time_prepare(void)
{
    const uint64_t hz = a733_counter_time_frequency();
    uint64_t mult, inverse;
    if (!a733_counter_time_parameters(hz, &mult, &inverse)) __builtin_trap();
    atomic_store_explicit(&a733_counter_time_state.mult, mult, memory_order_relaxed);
    atomic_store_explicit(&a733_counter_time_state.inverse, inverse, memory_order_relaxed);
    atomic_store_explicit(&a733_counter_time_state.hz, (uint32_t)hz, memory_order_release);
    return (uint32_t)hz;
}
static inline uint32_t a733_counter_time_ready(void)
{
    const uint32_t hz = atomic_load_explicit(&a733_counter_time_state.hz, memory_order_acquire);
    return hz ? hz : a733_counter_time_prepare();
}
static inline uint64_t a733_counter_time_convert(uint64_t ticks, uint64_t mult)
{
    return (uint64_t)(((unsigned __int128)ticks * mult) >> 63);
}
/* Keep ten fractional bits of the microseconds before scaling to nanoseconds.
 * The two truncations lose less than 1000/1024 + 1 ns. Rounding the multiplier
 * up adds less than ticks * 1000 / 2^63 ns, under 1 ns after 12 years at 24 MHz. */
static inline uint64_t a733_counter_time_convert_ns(uint64_t ticks, uint64_t mult)
{
    const unsigned __int128 ns = ((((unsigned __int128)ticks * mult) >> 53) * 1000u) >> 10;
    return ns > UINT64_MAX ? UINT64_MAX : (uint64_t)ns;
}
/* us * inverse >> 32, saturated: counter ticks for a span of microseconds, to within one part in 2^32. */
static inline uint64_t a733_counter_time_scale(uint64_t us, uint64_t inverse)
{
    const unsigned __int128 t = ((unsigned __int128)us * inverse) >> 32;
    return t > UINT64_MAX ? UINT64_MAX : (uint64_t)t;
}
/* Microseconds at counter value ticks. */
static inline uint64_t a733_counter_time_us(uint64_t ticks)
{
    (void)a733_counter_time_ready();
    return a733_counter_time_convert(ticks, atomic_load_explicit(&a733_counter_time_state.mult, memory_order_relaxed));
}
/* Nanoseconds at counter value ticks, saturated to preserve ordering. */
static inline uint64_t a733_counter_time_ns(uint64_t ticks)
{
    (void)a733_counter_time_ready();
    return a733_counter_time_convert_ns(ticks, atomic_load_explicit(&a733_counter_time_state.mult, memory_order_relaxed));
}
/* A duration of at most UINT32_MAX microseconds, rounded down to whole ticks. */
static inline uint64_t a733_counter_time_duration_ticks(uint32_t us, uint32_t hz)
{
    return (uint64_t)us * hz / 1000000u;
}
/* The first counter value whose microseconds reach us, or UINT64_MAX when no 64-bit value does. */
static inline uint64_t a733_counter_time_ticks(uint64_t us)
{
    (void)a733_counter_time_ready();
    const uint64_t mult = atomic_load_explicit(&a733_counter_time_state.mult, memory_order_relaxed);
    const uint64_t inverse = atomic_load_explicit(&a733_counter_time_state.inverse, memory_order_relaxed);
    if (a733_counter_time_convert(UINT64_MAX, mult) < us) return UINT64_MAX;
    /* The estimate is off by at most t / 2^32 ticks; each correction from the remaining microseconds divides that
     * by about 2^32, so two leave a few ticks, which the last loops step over. */
    uint64_t t = a733_counter_time_scale(us, inverse);
    for (unsigned i = 0; i < 2u; ++i) {
        const uint64_t at = a733_counter_time_convert(t, mult);
        if (at < us) {
            const uint64_t step = a733_counter_time_scale(us - at, inverse);
            t = step > UINT64_MAX - t ? UINT64_MAX : t + step;
        } else if (at > us) {
            const uint64_t step = a733_counter_time_scale(at - us, inverse);
            t = step > t ? 0 : t - step;
        }
    }
    while (t && a733_counter_time_convert(t - 1u, mult) >= us) --t;
    while (a733_counter_time_convert(t, mult) < us) ++t;
    return t;
}
#endif
