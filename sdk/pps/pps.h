#ifndef SUNSTONE_SDK_PPS_H
#define SUNSTONE_SDK_PPS_H

#include "sunstone_gpio.h"

/* One writer per pulse source. Zero the record on startup, pin reopen or
 * source restart. The latest edge is timed at GPIO interrupt entry. */
struct ss_pps {
    uint64_t edges, ticks, second, span_ticks;
};

enum ss_pps_status { SS_PPS_REJECTED = -1, SS_PPS_FIRST, SS_PPS_PAIR, SS_PPS_GAP };

/* Match the latest counted edge to an independently known whole second.
 * A gap keeps only the new anchor. Reordered or duplicate input changes nothing.
 * tolerance_ticks is the allowed deviation from one nominal 24 MHz second. */
static inline enum ss_pps_status ss_pps_update(struct ss_pps *p, const struct ss_gpio_tally *edge,
                                               uint64_t second, uint32_t tolerance_ticks)
{
    if (!p || !edge || !edge->edges) return SS_PPS_REJECTED;
    enum ss_pps_status status = SS_PPS_FIRST;
    uint64_t span = 0;
    if (p->edges) {
        if (edge->edges <= p->edges || edge->last_ticks <= p->ticks || second <= p->second)
            return SS_PPS_REJECTED;
        const uint64_t dt = edge->last_ticks - p->ticks;
        const uint64_t deviation = dt > 24000000 ? dt - 24000000 : 24000000 - dt;
        if (edge->edges - p->edges == 1 && second - p->second == 1 && deviation <= tolerance_ticks) {
            span = dt;
            status = SS_PPS_PAIR;
        } else status = SS_PPS_GAP;
    }
    const struct ss_pps next = {edge->edges, edge->last_ticks, second, span};
    *p = next;
    return status;
}

struct ss_pps_time {
    uint64_t second, uncertainty_ns, age_ticks;
    uint32_t nanosecond;
};

/* Interpolate only inside the most recent pair. The caller supplies the
 * maximum age of the newer edge and the combined timing uncertainty in ns
 * before integer rounding (UINT64_MAX if unknown). Returns 1 with a result
 * or 0 without modifying it. All ticks use the ss_counter_ticks() epoch. */
static inline int ss_pps_at(const struct ss_pps *p, uint64_t sample_ticks, uint64_t now_ticks,
                            uint64_t max_age_ticks, uint64_t uncertainty_ns, struct ss_pps_time *out)
{
    if (!p || !out || !p->span_ticks || now_ticks < p->ticks || now_ticks - p->ticks > max_age_ticks ||
        sample_ticks > p->ticks || p->ticks - sample_ticks > p->span_ticks) return 0;
    /* Accepted spans are at most 24000000 + UINT32_MAX ticks, so multiplying
     * an offset by 10^9 fits in 64 bits even near counter rollover. */
    const uint64_t offset = p->span_ticks - (p->ticks - sample_ticks);
    const uint64_t scaled = offset * UINT64_C(1000000000);
    const uint64_t ns = scaled / p->span_ticks;
    if (scaled % p->span_ticks && uncertainty_ns != UINT64_MAX) ++uncertainty_ns;
    const struct ss_pps_time result = {p->second - (sample_ticks != p->ticks), uncertainty_ns,
                                       now_ticks - p->ticks, (uint32_t)(ns % 1000000000)};
    *out = result;
    return 1;
}
#endif
