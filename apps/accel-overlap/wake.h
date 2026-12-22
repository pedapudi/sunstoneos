#ifndef ACCEL_OVERLAP_WAKE_H
#define ACCEL_OVERLAP_WAKE_H
#include "result.h"
enum { CONTROL_CORE = 7 };
/* Interrupt and task access stay on the same core. Place the volatile
 * stamps on one private cache line to avoid traffic from the streams. */
struct wake_stamps {
    _Alignas(64) volatile uint64_t due;
    volatile uint64_t dispatch, resumed;
    void *task;
};
extern struct wake_stamps control_stamps;

/* Called after the ADC response stamp. A direct return, a notification or
 * another interrupt can end the wait without a matching timer dispatch. */
static inline void record_wake(struct accel_wake_trace *t, unsigned release, uint64_t due,
                               uint64_t dispatch, uint64_t resumed, uint64_t woke)
{
    struct accel_wake_sample s = {release, (uint32_t)(woke - due), UINT32_MAX, UINT32_MAX};
    if (due <= dispatch && dispatch <= resumed && resumed <= woke) {
        s.dispatch = (uint32_t)(dispatch - due);
        s.resumed = (uint32_t)(resumed - due);
        ++t->paired;
        const uint32_t ticks[] = {s.dispatch, s.resumed - s.dispatch, s.wake - s.resumed};
        for (unsigned i = 0; i < 3; ++i) {
            t->total[i] += ticks[i];
            if (t->maximum[i] < ticks[i]) t->maximum[i] = ticks[i];
        }
    }
    unsigned i = ACCEL_WAKE_TAIL;
    while (i && (!t->tail[i - 1].release || t->tail[i - 1].wake < s.wake)) {
        if (i < ACCEL_WAKE_TAIL) t->tail[i] = t->tail[i - 1];
        --i;
    }
    if (i < ACCEL_WAKE_TAIL) t->tail[i] = s;
}
#endif
