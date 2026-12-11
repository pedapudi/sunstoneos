/* Newlib's bare-metal profile hides the optional POSIX clock declarations. */
#ifndef SUNSTONE_MESA_TIME_H
#define SUNSTONE_MESA_TIME_H
#include_next <time.h>
#include <sys/types.h>

/* Newlib's clock IDs in time.h. The A733 counter has no frequency adjustments. */
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 4
#endif
#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW 5
#endif
#ifdef __cplusplus
extern "C" {
#endif
int clock_gettime(clockid_t, struct timespec *);
int nanosleep(const struct timespec *, struct timespec *);
#ifdef __cplusplus
}
#endif
#endif
