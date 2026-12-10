#include "counter_clock.h"
#include "a733_counter_time.h"
#define COUNTER_MASK ((UINT64_C(1) << 56) - 1)

int counter_clock_start(struct counter_clock *c, uint32_t frequency, uint64_t counter)
{
    if (!c || c->frequency || !frequency) return 0;
    const uint32_t fraction = 1000000u % frequency;
    *c = (struct counter_clock){
        .previous = counter & COUNTER_MASK,
        .multiplier = a733_counter_time_multiplier(frequency, fraction),
        .frequency = frequency,
        .whole_us_per_tick = 1000000u / frequency,
        .fractional_numerator = fraction,
    };
    return 1;
}
int counter_clock_sample(struct counter_clock *c, uint64_t counter)
{
    if (!c || !c->frequency) return 0;
    counter &= COUNTER_MASK;
    uint64_t elapsed = (counter - c->previous) & COUNTER_MASK;
    if (elapsed >= (UINT64_C(1) << 55)) return 0;
    uint64_t us = a733_counter_time_convert(elapsed, c->multiplier);
    /* Restore the exact fractional phase across samples. For elapsed < 2^55
     * the reciprocal adds less than 1/256 us, and the carry adds less than 1 us.
     * The exact quotient with the carry can differ by at most one. */
    __int128 remainder = (__int128)elapsed * c->fractional_numerator -
        (__int128)us * c->frequency + c->remainder;
    if (remainder < 0) {
        --us;
        remainder += c->frequency;
    } else if (remainder >= c->frequency) {
        ++us;
        remainder -= c->frequency;
    }
    c->microseconds += elapsed * c->whole_us_per_tick + us;
    c->remainder = (uint64_t)remainder;
    c->previous = counter;
    return 1;
}
