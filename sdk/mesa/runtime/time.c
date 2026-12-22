/* Relative waits used by Mesa's src/c11/impl/time.c and src/util/os_time.c.
 * The OS supplies clock_gettime() in runtime/wallclock.c. */
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_app.h"

/* ss_counter_ticks() and ss_sleep_until() share the A733 24 MHz counter. */
#define COUNTER_HZ UINT64_C(24000000)
#define NS_PER_SEC UINT64_C(1000000000)

int nanosleep(const struct timespec *request, struct timespec *remaining)
{
    (void)remaining; /* SunstoneOS has no asynchronous POSIX signal delivery. */
    if (!request) { errno = EFAULT; return -1; }
    if (request->tv_sec < 0 || (unsigned long)request->tv_nsec >= NS_PER_SEC) {
        errno = EINVAL;
        return -1;
    }
    uint64_t now = ss_counter_ticks();
    const uint64_t fraction = ((uint64_t)request->tv_nsec * COUNTER_HZ + NS_PER_SEC - 1) / NS_PER_SEC;
    const uint64_t seconds = request->tv_sec;
    if (fraction > UINT64_MAX - now || seconds > (UINT64_MAX - now - fraction) / COUNTER_HZ) {
        errno = EOVERFLOW;
        return -1;
    }
    const uint64_t end = now + seconds * COUNTER_HZ + fraction;
    if (end == now) return 0;
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) { errno = EAGAIN; return -1; }
    const uint64_t until_us = end / 24 + (end % 24 != 0);
    if (!ss_sleep_until(until_us)) { errno = EINVAL; return -1; }
    return 0;
}

int usleep(useconds_t us)
{
    const struct timespec delay = {.tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000};
    return nanosleep(&delay, NULL);
}

int sched_yield(void)
{
    taskYIELD();
    return 0;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old)
{
    /* Mesa's optional utility worker masks signals during creation on POSIX
     * hosts. Newlib on this target has no OS facility for per-task signals. */
    (void)how; (void)set; (void)old;
    return ENOTSUP;
}
