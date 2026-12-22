#ifndef ACCEL_OVERLAP_WAKE_H
#define ACCEL_OVERLAP_WAKE_H
#include "result.h"
enum { CONTROL_CORE = 7 };
/* Interrupt and task access stay on the same core. Place the volatile
 * stamps on one private cache line to avoid traffic from the streams. */
struct wake_stamps {
    _Alignas(64) volatile uint64_t due;
    volatile uint64_t dispatch, serviced, saved, selected, resumed;
    void *task, *stream;
};
_Static_assert(sizeof(struct wake_stamps) == 64, "keep interrupt and switch stamps on one cache line");
extern struct wake_stamps control_stamps;

/* Called after the ADC response stamp. A direct return, a notification or
 * another interrupt can end the wait without a matching timer dispatch. */
static inline void record_wake(struct accel_wake_trace *t, unsigned release, uint64_t due,
                               const struct wake_stamps *w, uint64_t woke)
{
    const uint64_t at[] = {due, w->dispatch, w->serviced, w->saved, w->selected, w->resumed, woke};
    struct accel_wake_sample s = {release, (uint32_t)(woke - due), {0}};
    unsigned i = 0;
    while (i < 6 && at[i] <= at[i + 1]) ++i;
    if (i == 6) {
        ++t->paired;
        for (i = 0; i < 6; ++i) {
            const uint32_t ticks = (uint32_t)(at[i + 1] - at[i]);
            if (i < 5) s.boundary[i] = (uint32_t)(at[i + 1] - due);
            t->total[i] += ticks;
            if (t->maximum[i] < ticks) t->maximum[i] = ticks;
        }
    } else {
        for (i = 0; i < 5; ++i) s.boundary[i] = UINT32_MAX;
    }
    i = ACCEL_WAKE_TAIL;
    while (i && (!t->tail[i - 1].release || t->tail[i - 1].wake < s.wake)) {
        if (i < ACCEL_WAKE_TAIL) t->tail[i] = t->tail[i - 1];
        --i;
    }
    if (i < ACCEL_WAKE_TAIL) t->tail[i] = s;
}
#endif
