#ifndef ACCEL_OVERLAP_WAKE_H
#define ACCEL_OVERLAP_WAKE_H
#define CONTROL_CORE 7
#ifndef __ASSEMBLER__
#include "result.h"
/* Interrupt and task access stay on the same core. Place the volatile
 * stamps on one private cache line to avoid traffic from the streams. */
struct wake_stamps {
    _Alignas(64) volatile uint64_t due;
    volatile uint64_t vector, dispatch, serviced, saved, selected, resumed;
    _Alignas(64) void *task;
    void *competitor;
};
_Static_assert(__builtin_offsetof(struct wake_stamps, resumed) < 64, "keep interrupt and switch stamps on one cache line");
extern struct wake_stamps control_stamps;

/* Keep the competitor runnable without walking its array. The compiler
 * must keep each increment in a register across the empty assembly. */
static inline unsigned register_batch(unsigned count)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < count; ++i) {
        ++sum;
        __asm__ volatile("" : "+r"(sum));
    }
    return sum;
}

/* The board divider is fixed. Step the reference around the first reading
 * every 250 ms to exercise both signs. Hold the integral on skipped slots.
 * Clamp its contribution to +/-1024 and the command to signed 12-bit range.
 * The largest pre-clamp sum is 1024 * 128 + 4095 + 64, within int32_t. */
struct pi_state { int origin_plus_one, integral; };
static inline struct accel_pi_sample pi_step(struct pi_state *state, unsigned slot, uint16_t code)
{
    if (!state->origin_plus_one) state->origin_plus_one = code + 1;
    const int step = (slot / 250) % 2 ? -64 : 64;
    const int error = state->origin_plus_one - 1 + step - code;
    state->integral += error;
    if (state->integral > 1024 * 128) state->integral = 1024 * 128;
    if (state->integral < -1024 * 128) state->integral = -1024 * 128;
    int command = 2 * error + state->integral / 128;
    if (command > 2047) command = 2047;
    if (command < -2048) command = -2048;
    return (struct accel_pi_sample){code + 1, command};
}

/* Called after the response stamp. A direct return, a notification or
 * another interrupt can end the wait without a matching timer dispatch. */
static inline void record_wake(struct accel_wake_trace *t, unsigned release, uint64_t due,
                               const struct wake_stamps *w, uint64_t woke)
{
    const uint64_t at[] = {due, w->vector, w->dispatch, w->serviced, w->saved, w->selected, w->resumed, woke};
    struct accel_wake_sample s = {release, (uint32_t)(woke - due), {0}};
    unsigned i = 0;
    while (i < ACCEL_WAKE_SEGMENTS && at[i] <= at[i + 1]) ++i;
    if (i == ACCEL_WAKE_SEGMENTS) {
        ++t->paired;
        for (i = 0; i < ACCEL_WAKE_SEGMENTS; ++i) {
            const uint32_t ticks = (uint32_t)(at[i + 1] - at[i]);
            if (i + 1 < ACCEL_WAKE_SEGMENTS) s.boundary[i] = (uint32_t)(at[i + 1] - due);
            t->total[i] += ticks;
            if (t->maximum[i] < ticks) t->maximum[i] = ticks;
        }
    } else {
        for (i = 0; i + 1 < ACCEL_WAKE_SEGMENTS; ++i) s.boundary[i] = UINT32_MAX;
    }
    i = ACCEL_WAKE_TAIL;
    while (i && (!t->tail[i - 1].release || t->tail[i - 1].wake < s.wake)) {
        if (i < ACCEL_WAKE_TAIL) t->tail[i] = t->tail[i - 1];
        --i;
    }
    if (i < ACCEL_WAKE_TAIL) t->tail[i] = s;
}
#endif
#endif
